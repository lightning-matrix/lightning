#include "calls/captions/CaptionAudioMixer.h"

#include <QMutexLocker>

#include <algorithm>
#include <limits>
#include <utility>

namespace {
constexpr qint64 kFrameUs = 20 * 1000;
constexpr qint64 kMaxPendingSamples =
    CaptionAudioMixer::kMaxPendingUs * CaptionAudioMixer::kSampleRate / 1000000;
// Each frame reserves full sample storage whether or not it is covered, so
// sparse input needs its own count bound.
constexpr qint64 kMaxPendingFrames =
    kMaxPendingSamples / CaptionAudioMixer::kFrameSamples;
// A missing frame half is abandoned once this many newer frames are queued.
constexpr qint64 kAbandonAfterFrames = 5;
constexpr qint64 kNoCutoff = std::numeric_limits<qint64>::min();
}

qint64 CaptionAudioMixer::pendingSamplesLocked() const
{
    qint64 samples = 0;
    for (const auto &track : std::as_const(m_tracks)) {
        for (const auto &frame : track.frames)
            samples += qint64(frame.coverage.count());
    }
    return samples;
}

void CaptionAudioMixer::push(const QString &trackKey, quint64 trackGeneration,
                             const qint16 *samples, int count, qint64 arrivalUs)
{
    if (!samples || count <= 0)
        return;
    QMutexLocker lock(&m_mutex);
    pushLocked(trackKey, trackGeneration, samples, count, arrivalUs);
}

void CaptionAudioMixer::push(const CaptionStreamId &stream,
                             const QString &trackKey, quint64 trackGeneration,
                             const qint16 *samples, int count, qint64 arrivalUs)
{
    if (!samples || count <= 0)
        return;
    QMutexLocker lock(&m_mutex);
    if (!m_streamAdmitted || stream != m_streamId)
        return;
    pushLocked(trackKey, trackGeneration, samples, count, arrivalUs);
}

void CaptionAudioMixer::pushLocked(const QString &trackKey,
                                   quint64 trackGeneration,
                                   const qint16 *samples, int count,
                                   qint64 arrivalUs)
{
    const auto removed = m_removedGenerations.constFind(trackKey);
    if (removed != m_removedGenerations.cend()
        && trackGeneration <= removed.value()) {
        return;
    }

    auto it = m_tracks.find(trackKey);
    if (it != m_tracks.end() && it->generation > trackGeneration)
        return;

    qint64 frame = arrivalUs > 0 ? arrivalUs / kFrameUs : 0;
    int offset = arrivalUs > 0
        ? int((arrivalUs % kFrameUs) * kSampleRate / 1000000)
        : 0;

    int skipped = 0;
    if (m_drainedThrough >= 0 && frame < m_drainedThrough) {
        const qint64 lateFrames = m_drainedThrough - frame;
        const qint64 lateSamples = qint64(kFrameSamples - offset)
            + (lateFrames - 1) * kFrameSamples;
        if (lateSamples >= count) {
            m_droppedSamples += quint64(count);
            m_gap = true;
            return;
        }
        skipped = int(lateSamples);
        m_droppedSamples += quint64(skipped);
        m_gap = true;
        frame = m_drainedThrough;
        offset = 0;
    }

    int remaining = count - skipped;
    if (remaining > kMaxPendingSamples) {
        const int trim = remaining - int(kMaxPendingSamples);
        m_droppedSamples += quint64(trim);
        m_gap = true;
        skipped += trim;
        remaining -= trim;
        const qint64 advanced = qint64(offset) + trim;
        frame += advanced / kFrameSamples;
        offset = int(advanced % kFrameSamples);
        m_drainedThrough = std::max(m_drainedThrough, frame);
    }
    const qint64 lastFrame =
        frame + (qint64(offset) + remaining - 1) / kFrameSamples;

    if (it != m_tracks.end() && it->generation < trackGeneration) {
        m_tracks.erase(it);
        it = m_tracks.end();
    }

    // Sum the coverage and frame storage each frame would have after the merge
    // without allocating sample storage for frames that the cap will discard.
    QMap<qint64, int> totals;
    QMap<qint64, int> frameSlots;
    for (const auto &track : std::as_const(m_tracks)) {
        for (auto fit = track.frames.cbegin(); fit != track.frames.cend();
             ++fit) {
            totals[fit.key()] += int(fit.value().coverage.count());
            frameSlots[fit.key()] += 1;
        }
    }
    int consumed = 0;
    for (qint64 f = frame; f <= lastFrame && consumed < remaining; ++f) {
        const int frameOffset = (f == frame) ? offset : 0;
        const int take = int(std::min<qint64>(
            kFrameSamples - frameOffset, remaining - consumed));
        int existingSame = 0;
        int merged = take;
        bool existing = false;
        if (it != m_tracks.end()) {
            const auto slot = it->frames.constFind(f);
            if (slot != it->frames.cend()) {
                existing = true;
                existingSame = int(slot.value().coverage.count());
                int added = 0;
                for (int index = 0; index < take; ++index) {
                    if (!slot.value().coverage.test(frameOffset + index))
                        ++added;
                }
                merged = existingSame + added;
            }
        }
        totals[f] += merged - existingSame;
        if (!existing)
            frameSlots[f] += 1;
        consumed += take;
    }

    qint64 coverageTotal = 0;
    for (const int value : std::as_const(totals))
        coverageTotal += value;
    qint64 slotTotal = 0;
    for (const int value : std::as_const(frameSlots))
        slotTotal += value;

    qint64 cutoff = kNoCutoff;
    if (coverageTotal > kMaxPendingSamples) {
        for (auto mit = totals.cbegin();
             mit != totals.cend() && coverageTotal > kMaxPendingSamples;
             ++mit) {
            coverageTotal -= mit.value();
            cutoff = std::max(cutoff, mit.key() + 1);
        }
    }
    if (slotTotal > kMaxPendingFrames) {
        for (auto sit = frameSlots.cbegin();
             sit != frameSlots.cend() && slotTotal > kMaxPendingFrames; ++sit) {
            slotTotal -= sit.value();
            cutoff = std::max(cutoff, sit.key() + 1);
        }
    }
    if (cutoff != kNoCutoff) {
        for (auto mit = totals.cbegin();
             mit != totals.cend() && mit.key() < cutoff; ++mit) {
            m_droppedSamples += quint64(mit.value());
        }
        for (auto &track : m_tracks) {
            auto fit = track.frames.begin();
            while (fit != track.frames.end() && fit.key() < cutoff)
                fit = track.frames.erase(fit);
        }
        m_drainedThrough = std::max(m_drainedThrough, cutoff);
        m_gap = true;
    }
    if (cutoff > lastFrame)
        return;

    consumed = 0;
    qint64 f = frame;
    int frameOffset = offset;
    while (consumed < remaining) {
        if (f >= cutoff) {
            if (it == m_tracks.end()) {
                m_removedGenerations.remove(trackKey);
                Track track;
                track.generation = trackGeneration;
                it = m_tracks.insert(trackKey, track);
            }
            auto slot = it->frames.find(f);
            if (slot == it->frames.end()) {
                slot = it->frames.insert(f, Frame());
                ++m_framesAllocated;
            }
            if (!slot.value().coverage.test(frameOffset)) {
                const int sum = int(slot.value().samples.at(frameOffset))
                    + int(samples[skipped + consumed]);
                slot.value().samples[frameOffset] =
                    qint16(std::clamp(sum, -32768, 32767));
                slot.value().coverage.set(frameOffset);
            }
        }
        ++consumed;
        if (++frameOffset >= kFrameSamples) {
            frameOffset = 0;
            ++f;
        }
    }
}

void CaptionAudioMixer::beginStream(const CaptionStreamId &id)
{
    QMutexLocker lock(&m_mutex);
    m_streamId = id;
    m_streamAdmitted = true;
    clearLocked();
}

void CaptionAudioMixer::endStream()
{
    QMutexLocker lock(&m_mutex);
    m_streamAdmitted = false;
    m_streamId = CaptionStreamId{};
    clearLocked();
}

void CaptionAudioMixer::removeTrack(const QString &trackKey,
                                    quint64 trackGeneration)
{
    QMutexLocker lock(&m_mutex);
    quint64 generation = trackGeneration;
    const auto it = m_tracks.find(trackKey);
    if (it != m_tracks.end()) {
        generation = std::max(generation, it->generation);
        m_tracks.erase(it);
    }
    if (generation > 0) {
        const auto removed = m_removedGenerations.find(trackKey);
        if (removed == m_removedGenerations.end()
            || removed.value() < generation) {
            m_removedGenerations.insert(trackKey, generation);
        }
    }
    m_tainted = true;
    m_gap = true;
}

void CaptionAudioMixer::removeTrack(const CaptionStreamId &stream,
                                    const QString &trackKey,
                                    quint64 trackGeneration)
{
    QMutexLocker lock(&m_mutex);
    if (!m_streamAdmitted || stream != m_streamId)
        return;
    quint64 generation = trackGeneration;
    const auto it = m_tracks.find(trackKey);
    if (it != m_tracks.end()) {
        if (it->generation > trackGeneration)
            return;
        generation = std::max(generation, it->generation);
        m_tracks.erase(it);
    }
    if (generation > 0) {
        const auto removed = m_removedGenerations.find(trackKey);
        if (removed == m_removedGenerations.end()
            || removed.value() < generation) {
            m_removedGenerations.insert(trackKey, generation);
        }
    }
    m_tainted = true;
    m_gap = true;
}

QList<CaptionPcmChunk> CaptionAudioMixer::take(const CaptionStreamId &id,
                                               qint64 maxUs)
{
    QList<CaptionPcmChunk> chunks;
    if (maxUs <= 0)
        return chunks;

    QMutexLocker lock(&m_mutex);
    qint64 head = 0;
    qint64 tail = 0;
    bool hasAudio = false;
    for (const auto &track : std::as_const(m_tracks)) {
        if (track.frames.isEmpty())
            continue;
        const qint64 first = track.frames.firstKey();
        const qint64 last = track.frames.lastKey();
        if (!hasAudio) {
            head = first;
            tail = last;
            hasAudio = true;
        } else {
            head = std::min(head, first);
            tail = std::max(tail, last);
        }
    }
    if (!hasAudio)
        return chunks;

    const qint64 maxSamples = maxUs * kSampleRate / 1000000;
    const qint64 maxFrames =
        (maxSamples + kFrameSamples - 1) / kFrameSamples;
    if (maxFrames <= 0)
        return chunks;

    qint64 emitted = 0;
    qint64 runStart = -1;
    qint64 runFrames = 0;

    auto flushRun = [&] {
        if (runFrames <= 0)
            return;
        const int sampleCount = int(runFrames) * kFrameSamples;
        QVector<qint32> mixed(sampleCount, 0);
        for (const auto &track : std::as_const(m_tracks)) {
            auto frameIt = track.frames.lowerBound(runStart);
            while (frameIt != track.frames.end()
                   && frameIt.key() < runStart + runFrames) {
                const int base = int(frameIt.key() - runStart) * kFrameSamples;
                const Frame &source = frameIt.value();
                for (int index = 0; index < kFrameSamples; ++index)
                    mixed[base + index] += int(source.samples.at(index));
                ++frameIt;
            }
        }

        QVector<qint16> pcm(sampleCount);
        for (int index = 0; index < sampleCount; ++index) {
            pcm[index] =
                qint16(std::clamp(int(mixed.at(index)), -32768, 32767));
        }

        for (auto &track : m_tracks) {
            auto frameIt = track.frames.lowerBound(runStart);
            while (frameIt != track.frames.end()
                   && frameIt.key() < runStart + runFrames) {
                m_consumedSamples += quint64(frameIt.value().coverage.count());
                frameIt = track.frames.erase(frameIt);
            }
        }

        CaptionPcmChunk chunk;
        chunk.id = id;
        chunk.pcm16 =
            QByteArray(reinterpret_cast<const char *>(pcm.constData()),
                       sampleCount * int(sizeof(qint16)));
        chunk.startUs = runStart * kFrameUs;
        chunk.gapBefore = m_gap;
        m_gap = false;
        m_drainedThrough = std::max(m_drainedThrough, runStart + runFrames);
        chunks.append(chunk);
        emitted += runFrames;
        runStart = -1;
        runFrames = 0;
    };

    qint64 cursor = head;
    while (cursor <= tail && emitted + runFrames < maxFrames) {
        bool incomplete = false;
        for (const auto &track : std::as_const(m_tracks)) {
            const auto frameIt = track.frames.constFind(cursor);
            if (frameIt != track.frames.cend()
                && frameIt.value().coverage.count()
                    < quint64(kFrameSamples)) {
                incomplete = true;
                break;
            }
        }
        if (incomplete) {
            if (tail - cursor < kAbandonAfterFrames)
                break;
            flushRun();
            qint64 missing = 0;
            for (auto &track : m_tracks) {
                const auto frameIt = track.frames.find(cursor);
                if (frameIt == track.frames.end())
                    continue;
                missing += kFrameSamples
                    - qint64(frameIt.value().coverage.count());
                track.frames.erase(frameIt);
            }
            m_droppedSamples += quint64(missing);
            m_gap = true;
            m_drainedThrough = std::max(m_drainedThrough, cursor + 1);
            ++cursor;
            continue;
        }
        if (runFrames == 0)
            runStart = cursor;
        ++runFrames;
        ++cursor;
    }
    flushRun();
    return chunks;
}

void CaptionAudioMixer::clear()
{
    QMutexLocker lock(&m_mutex);
    clearLocked();
}

void CaptionAudioMixer::clearLocked()
{
    m_tracks.clear();
    m_droppedSamples = 0;
    m_consumedSamples = 0;
    m_framesAllocated = 0;
    m_drainedThrough = -1;
    m_gap = false;
    m_tainted = false;
}

quint64 CaptionAudioMixer::pendingUs() const
{
    QMutexLocker lock(&m_mutex);
    return quint64(pendingSamplesLocked() * 1000000 / kSampleRate);
}

quint64 CaptionAudioMixer::pendingSamples() const
{
    QMutexLocker lock(&m_mutex);
    return quint64(pendingSamplesLocked());
}

quint64 CaptionAudioMixer::consumedSamples() const
{
    QMutexLocker lock(&m_mutex);
    return m_consumedSamples;
}

quint64 CaptionAudioMixer::droppedUs() const
{
    QMutexLocker lock(&m_mutex);
    return quint64(m_droppedSamples * 1000000 / kSampleRate);
}

quint64 CaptionAudioMixer::framesAllocated() const
{
    QMutexLocker lock(&m_mutex);
    return m_framesAllocated;
}

quint64 CaptionAudioMixer::retainedFrames() const
{
    QMutexLocker lock(&m_mutex);
    quint64 frames = 0;
    for (const auto &track : m_tracks)
        frames += quint64(track.frames.size());
    return frames;
}

bool CaptionAudioMixer::gap() const
{
    QMutexLocker lock(&m_mutex);
    return m_gap;
}

bool CaptionAudioMixer::takeTainted()
{
    QMutexLocker lock(&m_mutex);
    const bool tainted = m_tainted;
    m_tainted = false;
    return tainted;
}

bool CaptionAudioMixer::tainted() const
{
    QMutexLocker lock(&m_mutex);
    return m_tainted;
}

int CaptionAudioMixer::trackCount() const
{
    QMutexLocker lock(&m_mutex);
    return int(m_tracks.size());
}
