#include "ai/DictationController.h"

#include "ai/AiController.h"
#include "ai/AiSettings.h"
#include "ai/DictationAudioInput.h"
#include "ai/UtteranceSegmenter.h"

#include <QJsonObject>
#include <QtMath>

namespace lightning::ai {

namespace {

const QString kReasonStopped = QStringLiteral("stopped");
const QString kReasonCancelled = QStringLiteral("cancelled");
const QString kReasonTimeLimit = QStringLiteral("time_limit");
const QString kReasonDeviceLost = QStringLiteral("device_lost");
const QString kReasonCapabilityDisabled =
    QStringLiteral("capability_disabled");
const QString kReasonCallStarted = QStringLiteral("call_started");

constexpr int kLevelIntervalMs = 100;
constexpr double kLevelGain = 4.0;

bool isNonSpeechTag(const QString &text)
{
    if (!text.startsWith(QLatin1Char('[')) || !text.endsWith(QLatin1Char(']')))
        return false;
    const QString inner = text.mid(1, text.size() - 2).trimmed().toUpper();
    return inner == QLatin1String("BLANK_AUDIO")
        || inner == QLatin1String("SILENCE")
        || inner == QLatin1String("NO SPEECH")
        || inner == QLatin1String("MUSIC")
        || inner == QLatin1String("APPLAUSE")
        || inner == QLatin1String("LAUGHTER");
}

QString normalizedUtterance(const QString &text)
{
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() || isNonSpeechTag(trimmed))
        return {};
    return trimmed;
}

QString errorForAvailability(const QString &availability)
{
    if (availability == QLatin1String("disabled"))
        return QStringLiteral("disabled");
    if (availability == QLatin1String("runtime_missing"))
        return QStringLiteral("runtime_missing");
    if (availability == QLatin1String("model_missing"))
        return QStringLiteral("model_missing");
    return availability;
}

} // namespace

QString DictationOwner::kind() const
{
    if (isThread())
        return QStringLiteral("thread");
    return roomId.isEmpty() ? QString() : QStringLiteral("room");
}

QString DictationOwner::microphoneKey() const
{
    return QStringLiteral("dictation:%1:%2:%3:%4")
        .arg(accountId, paneId, roomId, threadRootId);
}

QVariantMap DictationOwner::toVariantMap() const
{
    return QVariantMap{
        { QStringLiteral("accountId"), accountId },
        { QStringLiteral("paneId"), paneId },
        { QStringLiteral("roomId"), roomId },
        { QStringLiteral("threadRootId"), threadRootId },
        { QStringLiteral("composerGeneration"),
          QVariant::fromValue(composerGeneration) },
    };
}

std::optional<DictationOwner> DictationOwner::fromVariantMap(
    const QVariantMap &map)
{
    DictationOwner owner;
    owner.accountId = map.value(QStringLiteral("accountId")).toString();
    owner.paneId = map.value(QStringLiteral("paneId")).toString();
    owner.roomId = map.value(QStringLiteral("roomId")).toString();
    owner.threadRootId = map.value(QStringLiteral("threadRootId")).toString();
    owner.composerGeneration =
        map.value(QStringLiteral("composerGeneration")).toULongLong();
    if (!owner.isValid())
        return std::nullopt;
    return owner;
}

DictationController::DictationController(AiController *ai, QObject *parent)
    : QObject(parent)
    , m_ai(ai)
{
    m_ownedInput = std::make_unique<QtDictationAudioInput>(this);
    m_input = m_ownedInput.get();
    connect(m_input, &DictationAudioInput::pcm, this,
            &DictationController::onPcm);
    connect(m_input, &DictationAudioInput::failed, this,
            [this](const QString &id) {
                if (!m_active && !m_processing && !m_micHeld)
                    return;
                setError(id.isEmpty()
                             ? QStringLiteral("microphone_failed")
                             : id);
                interrupt(kReasonDeviceLost);
            });

    m_segmenter = new UtteranceSegmenter(
        UtteranceSegmenter::kDefaultMaxUtteranceMs, this);
    connect(m_segmenter, &UtteranceSegmenter::utteranceReady, this,
            &DictationController::onUtterance);

    m_captureTimer.setSingleShot(true);
    connect(&m_captureTimer, &QTimer::timeout, this,
            [this] { interrupt(kReasonTimeLimit); });
    m_levelClock.start();

    if (m_ai) {
        if (auto *settings = m_ai->settings()) {
            connect(settings, &AiSettings::changed, this,
                    &DictationController::onSettingsChanged);
        }
        connect(m_ai, &AiController::resultReady, this,
                [this](quint64 jobId) { onResultReady(jobId); });
    }
}

DictationController::~DictationController()
{
    ++m_session;
    m_captureTimer.stop();
    if (m_input)
        m_input->stop();
    if (m_micHeld && m_release) {
        m_release(m_micKey);
        m_micHeld = false;
    }
}

QString DictationController::owner() const
{
    return m_owner.kind();
}

QString DictationController::language() const
{
    if (!m_ai || !m_ai->settings())
        return QStringLiteral("auto");
    return m_ai->settings()->language(Capability::Dictation);
}

void DictationController::setLanguage(const QString &language)
{
    if (!m_ai || !m_ai->settings() || language.isEmpty())
        return;
    m_ai->settings()->setLanguage(Capability::Dictation, language);
}

void DictationController::setSettingsManager(SettingsManager *settings)
{
    if (m_input)
        m_input->setSettingsManager(settings);
}

void DictationController::setAudioInputForTest(QObject *input)
{
    auto *typed = qobject_cast<DictationAudioInput *>(input);
    if (!typed)
        return;
    if (m_active || m_processing || m_micHeld)
        interrupt(kReasonDeviceLost);
    if (m_input && m_input != typed)
        m_input->disconnect(this);
    if (m_ownedInput && m_input == m_ownedInput.get())
        m_ownedInput.reset();
    m_input = typed;
    if (!typed->parent())
        typed->setParent(this);
    connect(m_input, &DictationAudioInput::pcm, this,
            &DictationController::onPcm);
    connect(m_input, &DictationAudioInput::failed, this,
            [this](const QString &id) {
                if (!m_active && !m_processing && !m_micHeld)
                    return;
                setError(id.isEmpty()
                             ? QStringLiteral("microphone_failed")
                             : id);
                interrupt(kReasonDeviceLost);
            });
}

bool DictationController::start(const QVariantMap &ownerMap)
{
    if (m_active || m_processing || m_micHeld) {
        setError(QStringLiteral("microphone_busy"));
        return false;
    }
    const auto parsed = DictationOwner::fromVariantMap(ownerMap);
    if (!parsed) {
        setError(QStringLiteral("source_unavailable"));
        return false;
    }
    if (!m_ai) {
        setError(QStringLiteral("disabled"));
        return false;
    }
    const QString availability = m_ai->availability(QStringLiteral("dictation"));
    if (availability != QLatin1String("ready")) {
        setError(errorForAvailability(availability));
        return false;
    }
    if (m_validator) {
        const QString reason = m_validator(*parsed);
        if (!reason.isEmpty()) {
            setError(reason);
            return false;
        }
    }
    const QString micKey = parsed->microphoneKey();
    if (m_acquire) {
        const QString refusal = m_acquire(micKey);
        if (!refusal.isEmpty()) {
            setError(refusal);
            return false;
        }
    }

    ++m_session;
    m_owner = *parsed;
    m_micKey = micKey;
    m_micHeld = true;
    m_jobs.clear();
    m_stopReason.clear();
    m_errorId.clear();
    m_errorText.clear();
    Q_EMIT errorChanged();
    m_segmenter->reset();
    if (m_pausePlayback)
        m_pausePlayback();

    m_active = true;
    Q_EMIT stateChanged();
    if (!m_input || !m_input->start()) {
        const QString id = m_input ? m_input->errorId() : QString();
        setError(id.isEmpty() ? QStringLiteral("microphone_unavailable") : id);
        m_active = false;
        releaseDevice();
        Q_EMIT stateChanged();
        return false;
    }
    m_captureTimer.start(m_captureCapMs);
    return true;
}

void DictationController::stop()
{
    if (!m_active)
        return;
    m_stopReason = kReasonStopped;
    m_active = false;
    m_segmenter->flush();
    releaseDevice();
    if (m_jobs.isEmpty())
        finalizeStop();
    else
        Q_EMIT stateChanged();
}

void DictationController::cancel()
{
    interrupt(kReasonCancelled);
}

void DictationController::interrupt(const QString &reasonId)
{
    const bool capturing = m_active || m_processing || m_micHeld;
    if (!capturing)
        return;
    ++m_session;
    m_active = false;
    m_stopReason.clear();
    cancelPendingJobs();
    if (m_segmenter)
        m_segmenter->reset();
    releaseDevice();
    m_owner = DictationOwner{};
    setProcessing(false);
    Q_EMIT stateChanged();
    Q_EMIT stopped(reasonId);
}

void DictationController::revalidate()
{
    if (!m_active && !m_processing)
        return;
    if (!m_validator)
        return;
    const QString reason = m_validator(m_owner);
    if (!reason.isEmpty())
        interrupt(reason);
}

void DictationController::callStateChanged()
{
    if (m_active || m_processing || m_micHeld)
        interrupt(kReasonCallStarted);
}

void DictationController::onPcm(const QByteArray &pcm)
{
    if (!m_active || pcm.isEmpty())
        return;
    updateLevel(pcm);
    m_segmenter->push(pcm);
}

void DictationController::onUtterance(const QByteArray &pcm)
{
    if (pcm.isEmpty())
        return;
    if (!m_active && m_stopReason != kReasonStopped)
        return;
    submitUtterance(pcm);
}

void DictationController::submitUtterance(const QByteArray &pcm)
{
    if (!m_ai) {
        setError(QStringLiteral("disabled"));
        interrupt(kReasonCapabilityDisabled);
        return;
    }
    JobRequest request;
    request.capability = Capability::Dictation;
    request.source.accountId = m_owner.accountId;
    request.source.roomId = m_owner.roomId;
    request.source.threadRootId = m_owner.threadRootId;
    request.payloadInfo = QJsonObject{
        { QStringLiteral("kind"), QStringLiteral("pcm16") },
        { QStringLiteral("sampleRate"),
          m_input ? DictationAudioInput::kSampleRate : 16000 },
        { QStringLiteral("channels"), 1 },
    };
    request.params = QJsonObject{
        { QStringLiteral("language"),
          m_ai->settings()->language(Capability::Dictation) },
    };
    request.payload = pcm;

    setProcessing(true);
    const quint64 jobId = m_ai->submit(request);
    if (jobId == 0) {
        setError(QStringLiteral("disabled"));
        interrupt(kReasonCapabilityDisabled);
        return;
    }
    m_jobs.insert(jobId, m_session);
    if (m_ai->submitResult(jobId).has_value())
        onResultReady(jobId);
}

void DictationController::onResultReady(quint64 jobId)
{
    const auto pending = m_jobs.constFind(jobId);
    if (pending == m_jobs.constEnd())
        return;
    m_jobs.erase(pending);
    const auto result = m_ai ? m_ai->submitResult(jobId) : std::nullopt;
    if (!result) {
        setProcessing(!m_jobs.isEmpty());
        return;
    }
    if (!ownerCurrent()) {
        const QString reason = m_validator ? m_validator(m_owner) : QString();
        interrupt(reason.isEmpty() ? QStringLiteral("source_changed") : reason);
        return;
    }
    if (result->error == ErrorCode::None) {
        const QString text = normalizedUtterance(result->text);
        if (!text.isEmpty())
            Q_EMIT utteranceReady(m_owner.toVariantMap(), text);
    } else if (result->error != ErrorCode::Cancelled) {
        setError(lightning::ai::errorId(result->error));
    }
    if (result->error == ErrorCode::FeatureDisabled
        || result->error == ErrorCode::RuntimeMissing
        || result->error == ErrorCode::ModelMissing) {
        interrupt(kReasonCapabilityDisabled);
        return;
    }
    setProcessing(!m_jobs.isEmpty());
    if (m_stopReason == kReasonStopped && m_jobs.isEmpty())
        finalizeStop();
}

bool DictationController::ownerCurrent() const
{
    if (!m_owner.isValid())
        return false;
    if (!m_validator)
        return true;
    return m_validator(m_owner).isEmpty();
}

void DictationController::finalizeStop()
{
    releaseDevice();
    m_owner = DictationOwner{};
    m_stopReason.clear();
    setProcessing(false);
    setActive(false);
    Q_EMIT stopped(kReasonStopped);
}

void DictationController::releaseDevice()
{
    m_captureTimer.stop();
    if (m_input)
        m_input->stop();
    if (m_micHeld && m_release) {
        m_release(m_micKey);
        m_micHeld = false;
    }
    m_micKey.clear();
    setLevel(0.0);
}

void DictationController::cancelPendingJobs()
{
    if (m_ai) {
        const QList<quint64> jobs = m_jobs.keys();
        for (quint64 jobId : jobs)
            m_ai->cancel(jobId);
    }
    m_jobs.clear();
    setProcessing(false);
}

void DictationController::setError(const QString &id)
{
    if (m_errorId == id)
        return;
    m_errorId = id;
    m_errorText.clear();
    auto code = lightning::ai::errorFromId(id);
    if (code) {
        m_errorText = lightning::ai::errorText(*code, Capability::Dictation);
    } else if (id == QLatin1String("disabled")) {
        m_errorText = lightning::ai::errorText(
            ErrorCode::FeatureDisabled, Capability::Dictation);
    } else if (id == QLatin1String("runtime_missing")) {
        m_errorText = lightning::ai::errorText(
            ErrorCode::RuntimeMissing, Capability::Dictation);
    } else if (id == QLatin1String("model_missing")) {
        m_errorText = lightning::ai::errorText(
            ErrorCode::ModelMissing, Capability::Dictation);
    } else if (id == QLatin1String("microphone_failed")
               || id == QLatin1String("device_lost")) {
        m_errorText = lightning::ai::errorText(
            ErrorCode::MicrophoneUnavailable, Capability::Dictation);
    }
    Q_EMIT errorChanged();
}

void DictationController::setActive(bool active)
{
    if (m_active == active)
        return;
    m_active = active;
    Q_EMIT stateChanged();
}

void DictationController::setProcessing(bool processing)
{
    if (m_processing == processing)
        return;
    m_processing = processing;
    Q_EMIT stateChanged();
}

void DictationController::setLevel(double level)
{
    level = qBound(0.0, level, 1.0);
    if (qFuzzyCompare(m_level + 1.0, level + 1.0))
        return;
    m_level = level;
    Q_EMIT levelChanged();
}

void DictationController::updateLevel(const QByteArray &pcm)
{
    if (m_levelClock.elapsed() < kLevelIntervalMs)
        return;
    m_levelClock.restart();
    const auto *samples = reinterpret_cast<const qint16 *>(pcm.constData());
    const qsizetype count = pcm.size() / qsizetype(sizeof(qint16));
    if (count <= 0)
        return;
    double energy = 0.0;
    for (qsizetype i = 0; i < count; ++i) {
        const double sample = samples[i] / 32768.0;
        energy += sample * sample;
    }
    const double rms = std::sqrt(energy / double(count));
    setLevel(rms * kLevelGain);
}

void DictationController::onSettingsChanged()
{
    if (!m_ai)
        return;
    Q_EMIT languageChanged();
    if (!m_ai->enabled()
        || !m_ai->capabilityEnabled(QStringLiteral("dictation"))) {
        if (m_active || m_processing || m_micHeld) {
            setError(QStringLiteral("disabled"));
            interrupt(kReasonCapabilityDisabled);
        }
    }
}

} // namespace lightning::ai
