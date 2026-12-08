#include "ai/UtteranceSegmenter.h"

#include <QtGlobal>
#include <QtMath>

#include <algorithm>
#include <utility>

namespace lightning::ai {

namespace {
constexpr double kStartMarginDb = 10.0;
constexpr double kSilenceFloorDb = -120.0;
constexpr double kMinimumFloorDb = -55.0;
constexpr double kBackgroundExcessDb = 6.0;
// Speech starts 16 dB above the floor; nearer background trains it.
constexpr double kInitialFloorDb = -45.0;
}

UtteranceSegmenter::UtteranceSegmenter(qint64 maxUtteranceMs, QObject *parent)
    : QObject(parent)
    , m_maxFrames(int(std::max<qint64>(kStartMs, maxUtteranceMs) / kFrameMs))
    , m_startFrames(std::max(1, kStartMs / kFrameMs))
    , m_endSilenceFrames(std::max(1, kEndSilenceMs / kFrameMs))
{
}

void UtteranceSegmenter::push(const QByteArray &pcm16le16kMono)
{
    if (pcm16le16kMono.isEmpty())
        return;

    const quint64 generation = m_generation;
    qsizetype at = 0;
    if (!m_pending.isEmpty()) {
        const qsizetype take =
            std::min(qsizetype(kFrameBytes - m_pending.size()),
                     pcm16le16kMono.size());
        m_pending.append(pcm16le16kMono.constData(), take);
        at += take;
        if (m_pending.size() == kFrameBytes) {
            QByteArray frame;
            std::swap(frame, m_pending);
            processFrame(
                reinterpret_cast<const qint16 *>(frame.constData()));
        }
        if (generation != m_generation || at >= pcm16le16kMono.size())
            return;
    }

    while (pcm16le16kMono.size() - at >= kFrameBytes) {
        processFrame(reinterpret_cast<const qint16 *>(
            pcm16le16kMono.constData() + at));
        at += kFrameBytes;
        if (generation != m_generation)
            return;
    }
    if (generation == m_generation && at < pcm16le16kMono.size())
        m_pending.append(pcm16le16kMono.constData() + at,
                         pcm16le16kMono.size() - at);
}

void UtteranceSegmenter::flush()
{
    const quint64 generation = m_generation;
    if (m_inUtterance && !m_utterance.isEmpty())
        finishUtterance();
    if (generation == m_generation)
        reset();
}

void UtteranceSegmenter::reset()
{
    ++m_generation;
    m_pending.clear();
    m_utterance.clear();
    m_trailingSilence.clear();
    m_onsetFrames = 0;
    m_activeFrames = 0;
    m_silenceFrames = 0;
    m_inUtterance = false;
    m_floorDb = kInitialFloorDb;
    m_frameIndex = 0;
    m_onsetStartMs = 0;
    m_lastVoicedMs = 0;
    m_lastStartMs = -1;
    m_lastEndMs = -1;
}

qint64 UtteranceSegmenter::bufferedBytesForTest() const
{
    return m_pending.size() + m_utterance.size() + m_trailingSilence.size();
}

void UtteranceSegmenter::processFrame(const qint16 *samples)
{
    const qint64 now = m_clock ? m_clock() : m_frameIndex * kFrameMs;
    ++m_frameIndex;

    double energy = 0.0;
    for (int i = 0; i < kFrameSamples; ++i) {
        const double sample = samples[i] / 32768.0;
        energy += sample * sample;
    }
    double level = 10.0 * std::log10(std::max(energy / kFrameSamples, 1e-12));
    level = std::max(level, kSilenceFloorDb);
    const double excess = level - (m_floorDb + kStartMarginDb);
    const bool voiced = excess > 0.0;
    const bool speech = excess > kBackgroundExcessDb;

    if (!m_inUtterance) {
        beginCandidate(samples, now, level, voiced, speech);
        return;
    }
    if (m_activeFrames >= m_maxFrames) {
        const quint64 generation = m_generation;
        finishUtterance();
        if (generation == m_generation)
            beginCandidate(samples, now, level, voiced, speech);
        return;
    }
    if (!voiced) {
        m_trailingSilence.append(reinterpret_cast<const char *>(samples),
                                 kFrameBytes);
        ++m_silenceFrames;
        if (m_silenceFrames >= m_endSilenceFrames)
            finishUtterance();
        return;
    }

    if (!m_trailingSilence.isEmpty()) {
        const int pausedFrames = int(m_trailingSilence.size() / kFrameBytes);
        const int room = m_maxFrames - m_activeFrames;
        if (pausedFrames >= room) {
            if (room > 0)
                m_utterance.append(m_trailingSilence.constData(),
                                   qsizetype(room) * kFrameBytes);
            m_activeFrames += room;
            const quint64 generation = m_generation;
            finishUtterance();
            if (generation == m_generation)
                beginCandidate(samples, now, level, true, true);
            return;
        }
        m_utterance.append(m_trailingSilence);
        m_activeFrames += pausedFrames;
        m_trailingSilence.clear();
    }

    m_utterance.append(reinterpret_cast<const char *>(samples), kFrameBytes);
    ++m_activeFrames;
    m_lastVoicedMs = now + kFrameMs;
    m_silenceFrames = 0;
    if (m_activeFrames >= m_maxFrames)
        finishUtterance();
}

void UtteranceSegmenter::beginCandidate(const qint16 *samples, qint64 now,
                                        double level, bool voiced, bool speech)
{
    if (!voiced || !speech) {
        m_onsetFrames = 0;
        m_utterance.clear();
        updateFloor(level);
        return;
    }
    if (m_onsetFrames == 0)
        m_onsetStartMs = now;
    m_utterance.append(reinterpret_cast<const char *>(samples), kFrameBytes);
    ++m_onsetFrames;
    if (m_onsetFrames < m_startFrames)
        return;
    m_inUtterance = true;
    m_activeFrames = m_onsetFrames;
    m_lastVoicedMs = now + kFrameMs;
    m_silenceFrames = 0;
    m_trailingSilence.clear();
}

void UtteranceSegmenter::finishUtterance()
{
    QByteArray utterance;
    std::swap(utterance, m_utterance);
    const bool hasUtterance = !utterance.isEmpty();
    if (hasUtterance) {
        m_lastStartMs = m_onsetStartMs;
        m_lastEndMs = m_lastVoicedMs;
    }
    m_trailingSilence.clear();
    m_onsetFrames = 0;
    m_activeFrames = 0;
    m_silenceFrames = 0;
    m_inUtterance = false;
    if (hasUtterance)
        Q_EMIT utteranceReady(utterance);
}

void UtteranceSegmenter::updateFloor(double levelDb)
{
    const double rate = levelDb < m_floorDb ? 0.5 : 0.05;
    m_floorDb += (levelDb - m_floorDb) * rate;
    m_floorDb = std::clamp(m_floorDb, kMinimumFloorDb, -20.0);
}

} // namespace lightning::ai
