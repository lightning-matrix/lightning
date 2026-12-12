#include "calls/captions/AiCaptionRecognizer.h"

#include "ai/AiController.h"

#include <QCryptographicHash>
#include <QJsonValue>
#include <QStringList>

#include <utility>

AiCaptionRecognizer::AiCaptionRecognizer(
    lightning::ai::AiController *ai, std::function<QString()> callRoomId,
    QObject *parent)
    : CaptionRecognizer(parent)
    , m_ai(ai)
    , m_segmenter(kMaxUtteranceMs)
    , m_callRoomId(std::move(callRoomId))
{
    connect(&m_segmenter, &lightning::ai::UtteranceSegmenter::utteranceReady,
            this, &AiCaptionRecognizer::onUtterance);
    if (m_ai) {
        connect(m_ai, &lightning::ai::AiController::settingsChanged, this,
                &CaptionRecognizer::availabilityChanged);
        connect(m_ai, &lightning::ai::AiController::revisionChanged, this,
                &CaptionRecognizer::availabilityChanged);
        connect(m_ai, &lightning::ai::AiController::jobResult, this,
                &AiCaptionRecognizer::onJobResult);
    }
}

AiCaptionRecognizer::~AiCaptionRecognizer() = default;

QString AiCaptionRecognizer::availability() const
{
    if (!m_ai)
        return QStringLiteral("unavailable");
    const QString value =
        m_ai->availability(QStringLiteral("transcription"));
    if (value == QLatin1String("ready"))
        return QStringLiteral("ready");
    if (value == QLatin1String("model_missing"))
        return QStringLiteral("model_missing");
    return QStringLiteral("unavailable");
}

QString AiCaptionRecognizer::availabilityText() const
{
    const QString transcription = QStringLiteral("transcription");
    if (m_ai && m_ai->availability(transcription) == QLatin1String("runtime_missing"))
        return m_ai->availabilityText(transcription);
    return {};
}

void AiCaptionRecognizer::start(const CaptionStreamId &id,
                                const QString &language)
{
    stop();
    m_stream = id;
    m_language = language.isEmpty() ? QStringLiteral("auto") : language;
    m_nextSequence = 0;
    m_restarts = 0;
    m_onTimeStreak = 0;
    if (availability() != QLatin1String("ready")) {
        Q_EMIT availabilityChanged();
        return;
    }
    m_active = true;
    Q_EMIT loading(id);
    Q_EMIT running(id);
}

void AiCaptionRecognizer::feed(const CaptionPcmChunk &chunk)
{
    if (!m_active || chunk.id != m_stream || chunk.pcm16.isEmpty())
        return;
    constexpr qsizetype frameBytes = 320 * 2;
    for (qsizetype offset = 0; offset < chunk.pcm16.size()
         && m_active && chunk.id == m_stream; offset += frameBytes) {
        const QByteArray frame = chunk.pcm16.mid(offset, frameBytes);
        if (bufferedBytesForTest() + frame.size() > kMaxBufferedBytes) {
            m_hasWaiting = false;
            m_waiting = Utterance{};
            if (bufferedBytesForTest() + frame.size() > kMaxBufferedBytes) {
                m_segmenter.reset();
                m_segmenterOffsetMs = m_samplesFed * 1000 / 16000;
            }
            setLagging(true);
        }
        if (!m_active || chunk.id != m_stream)
            return;
        m_samplesFed += frame.size() / 2;
        m_segmenter.push(frame);
    }
}

void AiCaptionRecognizer::stop()
{
    const quint64 job = m_inFlightJob;
    m_active = false;
    m_inFlightJob = 0;
    m_hasInFlight = false;
    m_inFlight = Utterance{};
    m_hasWaiting = false;
    m_waiting = Utterance{};
    m_segmenter.reset();
    m_samplesFed = 0;
    m_segmenterOffsetMs = 0;
    m_lagging = false;
    m_onTimeStreak = 0;
    m_restarts = 0;
    if (m_ai && job != 0)
        m_ai->cancel(job);
}

void AiCaptionRecognizer::onUtterance(const QByteArray &pcm)
{
    if (!m_active || !m_ai || pcm.isEmpty())
        return;

    Utterance utterance;
    utterance.pcm = pcm;
    utterance.sequence = ++m_nextSequence;
    utterance.startMs = m_segmenterOffsetMs
        + m_segmenter.lastUtteranceStartMsForTest();
    utterance.endMs = m_segmenterOffsetMs
        + m_segmenter.lastUtteranceEndMsForTest();

    if (!m_hasInFlight) {
        submit(utterance);
        return;
    }

    if (m_hasWaiting)
        setLagging(true);
    m_waiting = utterance;
    m_hasWaiting = true;
}

void AiCaptionRecognizer::submit(const Utterance &utterance)
{
    if (!m_ai)
        return;

    lightning::ai::JobRequest request;
    request.capability = lightning::ai::Capability::Transcription;
    request.origin = lightning::ai::WorkOrigin::CallCaptions;
    request.source.accountId = m_ai->accountId();
    request.source.roomId = m_callRoomId ? m_callRoomId() : QString();
    request.source.contentHash = QCryptographicHash::hash(
        utterance.pcm, QCryptographicHash::Sha256);
    request.params = m_extraParams;
    request.params.insert(QStringLiteral("language"), m_language);
    request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("pcm16"));
    request.payloadInfo.insert(QStringLiteral("sampleRate"), 16000);

    const CaptionStreamId stream = m_stream;
    const QByteArray pcm = utterance.pcm;
    const quint64 jobId = m_ai->submitCallCaptions(
        request, pcm.size(),
        [pcm](QByteArray &out) {
            out = pcm;
            return lightning::ai::ErrorCode::None;
        },
        [this, stream] { return m_active && m_stream == stream; });
    if (!m_active || m_stream != stream) {
        if (jobId != 0)
            m_ai->cancel(jobId);
        return;
    }
    if (jobId == 0) {
        m_hasInFlight = false;
        Q_EMIT availabilityChanged();
        return;
    }

    m_inFlightJob = jobId;
    m_inFlight = utterance;
    m_hasInFlight = true;

    CaptionSegment provisional;
    provisional.id = m_stream;
    provisional.sequence = utterance.sequence;
    provisional.startMs = utterance.startMs;
    provisional.endMs = utterance.endMs;
    provisional.text = QStringLiteral("…");
    provisional.final = false;
    Q_EMIT segment(provisional);

}

void AiCaptionRecognizer::onJobResult(
    const lightning::ai::JobResult &result)
{
    if (!m_active || !m_hasInFlight || result.jobId != m_inFlightJob)
        return;
    // Pending message transcription jobs reuse direct ids; captions have no
    // event ids and never carry another capability.
    if (result.capability != lightning::ai::Capability::Transcription
        || !result.source.eventIds.isEmpty())
        return;

    const Utterance finished = m_inFlight;
    m_inFlightJob = 0;
    m_hasInFlight = false;
    m_inFlight = Utterance{};

    if (result.error == lightning::ai::ErrorCode::None) {
        QString text = result.text;
        if (text.isEmpty()) {
            QStringList parts;
            for (const lightning::ai::Segment &segment : result.segments) {
                const QString part = plainText(segment.text);
                if (!part.isEmpty())
                    parts.append(part);
            }
            text = parts.join(QLatin1Char(' '));
        }
        text = plainText(text);
        CaptionSegment caption;
        caption.id = m_stream;
        caption.sequence = finished.sequence;
        caption.startMs = finished.startMs;
        caption.endMs = finished.endMs;
        caption.text = text;
        caption.final = true;
        Q_EMIT segment(caption);
        if (m_hasWaiting) {
            const Utterance next = m_waiting;
            m_hasWaiting = false;
            m_waiting = Utterance{};
            m_onTimeStreak = 0;
            submit(next);
        } else if (++m_onTimeStreak >= 2 && m_lagging) {
            setLagging(false);
        }
        return;
    }

    switch (result.error) {
    case lightning::ai::ErrorCode::Cancelled:
        if (m_hasWaiting) {
            const Utterance next = m_waiting;
            m_hasWaiting = false;
            m_waiting = Utterance{};
            submit(next);
        }
        return;
    case lightning::ai::ErrorCode::UnsupportedLanguage:
        fail(QStringLiteral("unsupported_language"));
        return;
    case lightning::ai::ErrorCode::ModelMissing:
        m_hasWaiting = false;
        m_waiting = Utterance{};
        Q_EMIT availabilityChanged();
        return;
    case lightning::ai::ErrorCode::RuntimeCrashed:
    case lightning::ai::ErrorCode::Timeout:
    case lightning::ai::ErrorCode::EngineFailed:
        if (m_restarts < 2) {
            ++m_restarts;
            submit(finished);
            return;
        }
        fail(QStringLiteral("runtime"));
        return;
    default:
        fail(lightning::ai::errorId(result.error));
        return;
    }
}

void AiCaptionRecognizer::fail(const QString &category)
{
    m_active = false;
    m_inFlightJob = 0;
    m_hasInFlight = false;
    m_inFlight = Utterance{};
    m_hasWaiting = false;
    m_waiting = Utterance{};
    m_segmenter.reset();
    Q_EMIT failed(m_stream, category);
}

void AiCaptionRecognizer::setLagging(bool value)
{
    if (value)
        m_onTimeStreak = 0;
    if (m_lagging == value)
        return;
    m_lagging = value;
    Q_EMIT lagging(m_stream, value);
}

qint64 AiCaptionRecognizer::bufferedBytesForTest() const
{
    qint64 bytes = m_segmenter.bufferedBytesForTest();
    if (m_hasInFlight)
        bytes += m_inFlight.pcm.size();
    if (m_hasWaiting)
        bytes += m_waiting.pcm.size();
    return bytes;
}

QString AiCaptionRecognizer::plainText(const QString &text)
{
    QString stripped;
    stripped.reserve(text.size());
    for (int i = 0; i < text.size(); ++i) {
        const QChar character = text.at(i);
        if (character == QLatin1Char('[') || character == QLatin1Char('(')) {
            const QChar close = character == QLatin1Char('[')
                ? QLatin1Char(']') : QLatin1Char(')');
            const int end = text.indexOf(close, i + 1);
            if (end > i) {
                i = end;
                continue;
            }
        }
        if (character.category() == QChar::Other_Control) {
            if (character.isSpace()
                && !stripped.endsWith(QLatin1Char(' '))) {
                stripped.append(QLatin1Char(' '));
            }
            continue;
        }
        stripped.append(character);
    }
    stripped = stripped.simplified();
    if (stripped.size() > 500)
        stripped.truncate(500);
    return stripped;
}
