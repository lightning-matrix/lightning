#include "calls/captions/CallCaptionController.h"

#include <QLoggingCategory>
#include <QStringList>

#include <algorithm>

Q_LOGGING_CATEGORY(lcCallCaptions, "lightning.calls.captions")

namespace {
constexpr int kDrainIntervalMs = 250;
constexpr qint64 kDrainUs = kDrainIntervalMs * 1000;
constexpr int kMaxSegmentChars = 500;

const QStringList &knownFailureCategories()
{
    static const QStringList categories = {
        QStringLiteral("feature_disabled"),
        QStringLiteral("runtime_missing"),
        QStringLiteral("model_missing"),
        QStringLiteral("model_incompatible"),
        QStringLiteral("unsupported_format"),
        QStringLiteral("unsupported_language"),
        QStringLiteral("input_too_large"),
        QStringLiteral("source_unavailable"),
        QStringLiteral("source_changed"),
        QStringLiteral("busy"),
        QStringLiteral("cancelled"),
        QStringLiteral("timeout"),
        QStringLiteral("runtime_crashed"),
        QStringLiteral("engine_failed"),
        QStringLiteral("microphone_unavailable"),
        QStringLiteral("microphone_busy"),
        QStringLiteral("call_active"),
    };
    return categories;
}

QString boundedFailureCategory(const QString &category)
{
    return knownFailureCategories().contains(category)
        ? category
        : QStringLiteral("unknown");
}
}

CallCaptionController::CallCaptionController(QObject *parent)
    : QObject(parent)
{
    m_timer.setInterval(kDrainIntervalMs);
    connect(&m_timer, &QTimer::timeout, this, &CallCaptionController::drain);
}

QString CallCaptionController::stateText() const
{
    if (m_state == QStringLiteral("unavailable"))
        return tr("Captions aren't available in this build.");
    if (m_state == QStringLiteral("model_missing"))
        return tr("Captions need a speech model. Open Local AI settings to download one.");
    if (m_state == QStringLiteral("ready"))
        return tr("Captions are ready.");
    if (m_state == QStringLiteral("loading"))
        return tr("Starting captions…");
    if (m_state == QStringLiteral("running"))
        return tr("Captions are on. Audio is processed on this device.");
    if (m_state == QStringLiteral("lagging"))
        return tr("Captions are behind and some audio was skipped.");
    if (m_state == QStringLiteral("failed"))
        return tr("Captions stopped after an error.");
    if (m_state == QStringLiteral("unsupported_language"))
        return tr("The installed speech model doesn't support this language.");
    if (m_state == QStringLiteral("stopped"))
        return tr("Captions are off.");
    return tr("Captions are off.");
}

QString CallCaptionController::availabilityDetail() const
{
    return m_recognizer ? m_recognizer->availabilityText() : QString();
}

bool CallCaptionController::wantsAudio() const
{
    return m_state == QStringLiteral("loading")
        || m_state == QStringLiteral("running")
        || m_state == QStringLiteral("lagging");
}

void CallCaptionController::setRecognizer(CaptionRecognizer *recognizer)
{
    if (m_recognizer.data() == recognizer)
        return;
    stopStream();
    if (m_recognizer)
        disconnect(m_recognizer.data(), nullptr, this, nullptr);
    m_recognizer = recognizer;
    m_userEnabled = false;
    if (m_recognizer) {
        connect(m_recognizer.data(), &QObject::destroyed, this,
                &CallCaptionController::onRecognizerDestroyed);
        connect(m_recognizer.data(), &CaptionRecognizer::availabilityChanged,
                this, &CallCaptionController::onAvailabilityChanged);
        connect(m_recognizer.data(), &CaptionRecognizer::loading, this,
                &CallCaptionController::onLoading);
        connect(m_recognizer.data(), &CaptionRecognizer::running, this,
                &CallCaptionController::onRunning);
        connect(m_recognizer.data(), &CaptionRecognizer::segment, this,
                &CallCaptionController::onSegment);
        connect(m_recognizer.data(), &CaptionRecognizer::lagging, this,
                &CallCaptionController::onLagging);
        connect(m_recognizer.data(), &CaptionRecognizer::failed, this,
                &CallCaptionController::onFailed);
    }
    updateIdleState();
    Q_EMIT availabilityDetailChanged();
}

void CallCaptionController::setCallContext(quint64 accountEpoch,
                                           quint64 callGeneration,
                                           bool callActive)
{
    if (accountEpoch == m_accountEpoch
        && callGeneration == m_callGeneration) {
        if (callActive == m_callActive)
            return;
        m_callActive = callActive;
        if (!callActive) {
            m_userEnabled = false;
            stopStream();
        }
        updateIdleState();
        return;
    }

    stopStream();
    m_accountEpoch = accountEpoch;
    m_callGeneration = callGeneration;
    m_callActive = callActive;
    m_userEnabled = false;
    updateIdleState();
}

void CallCaptionController::setEnabledForCall(bool enabled)
{
    if (!enabled) {
        m_userEnabled = false;
        stopStream();
        setState(m_recognizer ? QStringLiteral("stopped")
                              : QStringLiteral("unavailable"));
        return;
    }

    if (!m_callActive) {
        updateIdleState();
        return;
    }
    m_userEnabled = true;
    if (!m_recognizer) {
        setState(QStringLiteral("unavailable"));
        return;
    }
    const QString availability = m_recognizer->availability();
    if (availability != QStringLiteral("ready")) {
        setState(availability == QStringLiteral("model_missing")
                     ? QStringLiteral("model_missing")
                     : QStringLiteral("unavailable"));
        return;
    }
    if (m_streamStarted)
        return;
    beginSession();
}

void CallCaptionController::retry()
{
    if (!m_recognizer) {
        setState(QStringLiteral("unavailable"));
        return;
    }
    if (!m_callActive) {
        updateIdleState();
        return;
    }
    const QString availability = m_recognizer->availability();
    if (availability != QStringLiteral("ready")) {
        setState(availability == QStringLiteral("model_missing")
                     ? QStringLiteral("model_missing")
                     : QStringLiteral("unavailable"));
        return;
    }
    m_userEnabled = true;
    restartSession(true);
}

void CallCaptionController::setLanguage(const QString &language)
{
    if (language == m_language)
        return;
    m_language = language;
    Q_EMIT languageChanged();
    if (!m_userEnabled || !m_callActive || !m_recognizer)
        return;
    if (m_recognizer->availability() != QStringLiteral("ready"))
        return;
    if (m_state == QStringLiteral("loading")
        || m_state == QStringLiteral("running")
        || m_state == QStringLiteral("lagging")) {
        restartSession(false);
    }
}

void CallCaptionController::drain()
{
    m_model.expire();
    if (!m_recognizer || !wantsAudio())
        return;

    if (m_mixer->takeTainted()) {
        const bool wasStarted = m_streamStarted;
        m_streamStarted = false;
        if (wasStarted)
            m_recognizer->stop();
        m_model.dropProvisional();
        setGap(true);
        startStream();
        return;
    }

    const bool gapBefore = m_mixer->gap();
    const QList<CaptionPcmChunk> chunks = m_mixer->take(streamId(), kDrainUs);
    bool sawGap = gapBefore || m_mixer->gap();
    for (const CaptionPcmChunk &chunk : chunks) {
        if (!m_recognizer || !m_streamStarted || chunk.id != streamId())
            break;
        if (chunk.gapBefore)
            sawGap = true;
        m_recognizer->feed(chunk);
    }
    if (sawGap && !m_gap && m_streamStarted) {
        setGap(true);
        if (m_state == QStringLiteral("running"))
            setState(QStringLiteral("lagging"));
    }
}

void CallCaptionController::startStream()
{
    ++m_requestSerial;
    Q_EMIT announcementStreamReset();
    m_mixer->beginStream(streamId());
    m_streamStarted = true;
    m_timer.start();
    setState(QStringLiteral("loading"));
    m_recognizer->start(streamId(), m_language);
}

void CallCaptionController::beginSession()
{
    m_model.clear();
    startStream();
}

void CallCaptionController::restartSession(bool clearModel)
{
    const bool wasStarted = m_streamStarted;
    m_streamStarted = false;
    if (wasStarted)
        m_recognizer->stop();
    if (clearModel)
        m_model.clear();
    else
        m_model.dropProvisional();
    startStream();
}

void CallCaptionController::stopStream()
{
    const bool wasStarted = m_streamStarted;
    m_streamStarted = false;
    m_timer.stop();
    if (wasStarted && m_recognizer)
        m_recognizer->stop();
    ++m_requestSerial;
    m_mixer->endStream();
    m_model.clear();
    setGap(false);
}

void CallCaptionController::updateIdleState()
{
    if (!m_recognizer) {
        setState(QStringLiteral("unavailable"));
        return;
    }
    const QString availability = m_recognizer->availability();
    if (availability == QStringLiteral("ready"))
        setState(QStringLiteral("ready"));
    else if (availability == QStringLiteral("model_missing"))
        setState(QStringLiteral("model_missing"));
    else
        setState(QStringLiteral("unavailable"));
}

CaptionStreamId CallCaptionController::streamId() const
{
    return CaptionStreamId{ m_accountEpoch, m_callGeneration, m_requestSerial };
}

void CallCaptionController::onAvailabilityChanged()
{
    Q_EMIT availabilityDetailChanged();
    if (!m_recognizer)
        return;
    if (m_recognizer->availability() != QStringLiteral("ready")) {
        if (m_streamStarted)
            stopStream();
        updateIdleState();
        return;
    }
    if (m_userEnabled && m_callActive && !m_streamStarted)
        beginSession();
    else if (!m_userEnabled || !m_callActive)
        updateIdleState();
}

void CallCaptionController::onLoading(const CaptionStreamId &id)
{
    if (id != streamId() || !m_streamStarted || !m_userEnabled
        || !m_callActive || m_mixer->tainted())
        return;
    setState(QStringLiteral("loading"));
}

void CallCaptionController::onRunning(const CaptionStreamId &id)
{
    if (id != streamId() || !m_streamStarted || !m_userEnabled
        || !m_callActive || m_mixer->tainted())
        return;
    setState(QStringLiteral("running"));
}

void CallCaptionController::onSegment(const CaptionSegment &segment)
{
    if (segment.id != streamId() || !m_streamStarted
        || m_mixer->tainted())
        return;
    CaptionSegment clean = segment;
    clean.text = sanitize(segment.text);
    if (clean.text.isEmpty()) {
        if (clean.final)
            m_model.removeProvisional(clean.id, clean.sequence);
        return;
    }
    const auto &history = m_model.segments();
    const bool announce = clean.final && std::none_of(
        history.cbegin(), history.cend(), [&clean](const CaptionSegment &row) {
            return row.final && row.id == clean.id
                && row.sequence == clean.sequence;
        });
    m_model.append(clean);
    if (announce && m_streamStarted && clean.id == streamId())
        Q_EMIT finalSegmentReady(clean.text);
}

void CallCaptionController::onLagging(const CaptionStreamId &id, bool lagging)
{
    if (id != streamId() || !m_streamStarted || m_mixer->tainted())
        return;
    if (lagging) {
        setGap(true);
        setState(QStringLiteral("lagging"));
    } else if (m_state == QStringLiteral("lagging")) {
        setState(QStringLiteral("running"));
    }
}

void CallCaptionController::onFailed(const CaptionStreamId &id,
                                     const QString &category)
{
    if (id != streamId() || !m_streamStarted || m_mixer->tainted())
        return;
    m_streamStarted = false;
    m_userEnabled = false;
    m_timer.stop();
    if (m_recognizer)
        m_recognizer->stop();
    m_mixer->endStream();
    const QString bounded = boundedFailureCategory(category);
    qCInfo(lcCallCaptions) << "recognition failed" << bounded;
    setState(bounded == QStringLiteral("unsupported_language")
                 ? QStringLiteral("unsupported_language")
                 : QStringLiteral("failed"));
}

void CallCaptionController::onRecognizerDestroyed()
{
    m_recognizer = nullptr;
    m_userEnabled = false;
    m_streamStarted = false;
    m_timer.stop();
    ++m_requestSerial;
    m_mixer->endStream();
    m_model.clear();
    setGap(false);
    setState(QStringLiteral("unavailable"));
    Q_EMIT availabilityDetailChanged();
}

QString CallCaptionController::sanitize(const QString &text)
{
    QString clean;
    clean.reserve(qMin(text.size(), qsizetype(kMaxSegmentChars)));
    for (const QChar character : text) {
        if (character.category() == QChar::Other_Control) {
            if (character.isSpace() && !clean.endsWith(QLatin1Char(' ')))
                clean.append(QLatin1Char(' '));
            continue;
        }
        clean.append(character);
        if (clean.size() >= kMaxSegmentChars)
            break;
    }
    return clean;
}

void CallCaptionController::setState(const QString &state)
{
    if (m_state == state)
        return;
    m_state = state;
    qCDebug(lcCallCaptions) << "state" << state;
    Q_EMIT stateChanged();
}

void CallCaptionController::setGap(bool gap)
{
    if (m_gap == gap)
        return;
    m_gap = gap;
    Q_EMIT gapChanged();
}
