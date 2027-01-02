#include "ai/AiController.h"

#include "ai/AiJobManager.h"
#include "ai/AiLog.h"
#include "ai/DictationController.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"
#include "ai/TranslationPairs.h"
#include "app/ResourcePolicy.h"

#include <QJsonArray>
#include <QLocale>
#include <QPointer>
#include <QScopeGuard>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <utility>

namespace lightning::ai {

namespace {

const QList<Capability> kAllCapabilities = {
    Capability::Transcription, Capability::Ocr, Capability::Translation,
    Capability::Dictation, Capability::Summarization,
};

QString engineLabelFor(const JobResult &result)
{
    QStringList parts;
    if (!result.engineId.isEmpty())
        parts.append(result.engineId);
    if (!result.engineVersion.isEmpty())
        parts.append(result.engineVersion);
    if (!result.modelId.isEmpty())
        parts.append(result.modelId);
    return parts.join(QStringLiteral(" · "));
}

bool isUncertain(const Segment &segment)
{
    return segment.confidence >= 0.0 && segment.confidence < 0.6;
}

WorkOrigin defaultOrigin(Capability capability)
{
    return capability == Capability::Dictation ? WorkOrigin::Dictation
                                               : WorkOrigin::UserMessage;
}

ErrorCode refusalFor(lightning::AiAdmissionReason reason)
{
    switch (reason) {
    case lightning::AiAdmissionReason::FeatureDisabled:
        return ErrorCode::FeatureDisabled;
    case lightning::AiAdmissionReason::CallActive:
        return ErrorCode::CallActive;
    case lightning::AiAdmissionReason::InvalidSource:
        return ErrorCode::SourceUnavailable;
    case lightning::AiAdmissionReason::InvalidOrigin:
    case lightning::AiAdmissionReason::InvalidRequest:
        return ErrorCode::EngineFailed;
    default:
        return ErrorCode::Busy;
    }
}

qint64 resultTextBytes(const JobResult &result)
{
    qint64 bytes = result.text.toUtf8().size();
    for (const Segment &segment : result.segments)
        bytes += segment.text.toUtf8().size();
    return bytes;
}

} // namespace

qint64 SourcePreparer::preparedReservationBytes(const QVariantMap &params) const
{
    Q_UNUSED(params);
    return ResourcePolicy::kAiPreparedByteBudget;
}

AiController::AiController(QObject *parent, AiRuntimeFactory *runtimeFactory,
                           lightning::ResourcePolicy *policy)
    : QObject(parent)
    , m_policy(policy)
{
    m_descriptorTimer = new QTimer(this);
    m_descriptorTimer->setSingleShot(true);
    m_descriptorTimer->setTimerType(Qt::PreciseTimer);
    connect(m_descriptorTimer, &QTimer::timeout, this,
            [this] { drainDescriptors(); });
    if (!runtimeFactory) {
        m_ownedRuntimes = std::make_unique<ProcessRuntimeFactory>(this);
        runtimeFactory = m_ownedRuntimes.get();
    }
    m_runtimes = runtimeFactory;
    m_settings = new AiSettings(this);
    m_registry = new AiEngineRegistry(m_runtimes, this);
    m_models = new AiModelManager(m_registry, m_settings, m_runtimes, this);
    m_jobs = new AiJobManager(
        m_runtimes,
        [this](Capability capability)
            -> std::optional<std::pair<EngineInfo, QString>> {
            if (m_resolveOverride.contains(capability))
                return m_resolveOverride.value(capability);
            return resolveSelection(capability);
        },
        m_policy, this);
    for (Capability capability : kAllCapabilities)
        m_jobs->setCapabilityEnabled(capability, m_settings->enabled()
                                     && m_settings->capabilityEnabled(capability));
    if (m_policy) {
        m_policy->setAiEnabled(m_settings->enabled());
        connect(m_policy, &lightning::ResourcePolicy::changed, this, [this] {
            drainDescriptors();
            drainModelAdmissions();
            m_jobs->recheckAdmissions();
        });
    }
    m_models->setInUseChecker([this](const QString &id) { return modelInUse(id); });
    m_models->setImportAllowed([this](Capability capability) {
        return m_settings->enabled()
            && m_settings->capabilityEnabled(capability);
    });
    for (Capability capability : kAllCapabilities) {
        m_jobs->setCapabilityEnabled(capability,
                                     m_settings->capabilityEnabled(capability));
    }

    connect(m_settings, &AiSettings::changed, this, [this] {
        if (m_policy)
            m_policy->setAiEnabled(m_settings->enabled());
        if (!m_settings->enabled()) {
            clearAll();
        } else {
            bool anyEnabled = false;
            for (Capability capability : kAllCapabilities) {
                const bool capabilityOn =
                    m_settings->capabilityEnabled(capability);
                anyEnabled = anyEnabled || capabilityOn;
                m_jobs->setCapabilityEnabled(capability, capabilityOn);
                if (capabilityOn)
                    continue;
                const QString id = capabilityId(capability);
                const QStringList keys = m_pending.keys();
                for (const QString &key : keys) {
                    auto it = m_pending.find(key);
                    if (it == m_pending.end() || it->capability != id)
                        continue;
                    if (it->jobId != 0)
                        m_jobs->cancel(it->jobId);
                    if (!it->roomId.isEmpty())
                        m_results.removeEventCapability(it->roomId, it->eventId,
                                                       capability);
                    m_pending.erase(it);
                }
                removeDirectJobsFor(capability, true);
                removeDirectResultsFor(capability);
            }
            if (!anyEnabled && m_ownedRuntimes)
                m_ownedRuntimes->shutdownAll();
            else if (m_settings->enabled())
                shutdownUnusedEngines();
        }
        if (m_settings->enabled() && m_labsVisible && !m_registryScanned)
            refreshRegistry();
        m_models->invalidateDisabledImports();
        Q_EMIT settingsChanged();
        bump();
    });
    connect(m_registry, &AiEngineRegistry::enginesChanged, this, [this] {
        if (m_scanningInQuery)
            QMetaObject::invokeMethod(this, [this] { bump(); }, Qt::QueuedConnection);
        else
            bump();
    });
    connect(m_registry, &AiEngineRegistry::runtimeRestarted, this,
            [this](const QString &) { m_jobs->forgetLoadedModels(); });
    connect(m_models, &AiModelManager::modelsChanged, this, [this] { bump(); });
    connect(m_models, &AiModelManager::downloadProgress, this,
            [this](const QString &id, qint64 received, qint64 total) {
                m_modelProgress.insert(id, total > 0
                        ? double(received) / double(total) : 0.0);
                bump();
            });
    connect(m_models, &AiModelManager::downloadFinished, this,
            [this](const QString &id, bool ok, const QString &errorId,
                   const QString &message) {
                m_modelProgress.remove(id);
                auto it = m_modelAdmissions.find(id);
                if (it != m_modelAdmissions.end()) {
                    releaseModelAdmission(id);
                    if (ok || (it->state != QLatin1String("paused")
                        && it->state != QLatin1String("held"))) {
                        m_modelAdmissions.erase(it);
                    }
                }
                if (!ok && errorId != QLatin1String("cancelled"))
                    m_downloadErrors.insert(id, message.isEmpty()
                        ? tr("The model could not be downloaded.") : message);
                if (ok) {
                    m_downloadErrors.remove(id);
                    keepModelChoice(id);
                    for (Capability capability : kAllCapabilities) {
                        if (m_pendingModelChoices.value(capability) != id)
                            continue;
                        m_pendingModelChoices.remove(capability);
                        if (capability != Capability::Translation)
                            setModelSelected(capabilityId(capability), id, true);
                    }
                }
                bump();
            });
    connect(m_models, &AiModelManager::importFinished, this,
            [this](const QString &id, bool ok, const QString &errorId,
                   const QString &message, Capability capability) {
                ImportStatus &status = m_importStatus[capability];
                status.running = false;
                status.error.clear();
                if (ok) {
                    keepModelChoice(id);
                    setModelSelected(capabilityId(capability), id, true);
                } else if (errorId != QLatin1String("feature_disabled")) {
                    status.error = message.isEmpty()
                        ? errorText(errorFromId(errorId).value_or(ErrorCode::EngineFailed),
                                    capability) : message;
                }
                bump();
            });
    connect(m_jobs, &AiJobManager::jobFinished, this,
            [this](const JobResult &result) { onJobFinished(result); });
    connect(m_jobs, &AiJobManager::jobFinished, this, [this] {
        drainDescriptors();
        drainModelAdmissions();
    });
    connect(m_jobs, &AiJobManager::cancelExternalAdmission, this,
            [this](quint64 admissionId) {
                for (PrepareDescriptor &descriptor : m_descriptors) {
                    if (descriptor.admissionId == admissionId) {
                        descriptor.canceled = true;
                        break;
                    }
                }
            });
    connect(m_jobs, &AiJobManager::jobDispatched, this, [this](quint64 jobId) {
        const auto direct = m_directInternal.constFind(jobId);
        if (direct != m_directInternal.constEnd()) {
            if (isSubmissionAdmitted(direct.value()))
                Q_EMIT submissionAdmitted(direct.value());
            return;
        }
        const auto identity = m_jobKeys.constFind(jobId);
        if (identity == m_jobKeys.constEnd())
            return;
        auto it = m_pending.find(identity->key);
        if (it == m_pending.end() || it->attempt != identity->attempt
            || identity->generation != m_generation)
            return;
        it->state = QStringLiteral("running");
        it->progress = 0;
        bump();
    });
    connect(m_jobs, &AiJobManager::jobProgress, this,
            [this](quint64 jobId, double fraction) {
                const auto identity = m_jobKeys.constFind(jobId);
                if (identity == m_jobKeys.constEnd())
                    return;
                auto it = m_pending.find(identity->key);
                if (it == m_pending.end() || it->attempt != identity->attempt
                    || identity->generation != m_generation)
                    return;
                it->progress = fraction;
                bump();
            });
}

AiController::~AiController()
{
    disconnect(this, nullptr, nullptr, nullptr);
    clearAll();
    m_retiring = true;
    m_ownedRuntimes.reset();
    m_preparers.clear();
}

quint64 AiController::nowMs() const
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
        .count();
}

void AiController::setAccount(const QString &accountId)
{
    if (m_accountId == accountId)
        return;
    clearAll();
    m_accountId = accountId;
    bump();
}

int AiController::spawnCountForTest() const
{
    return m_registry ? m_registry->spawnCountForTest() : 0;
}

QObject *AiController::dictationObject()
{
    return dictation();
}

DictationController *AiController::dictation()
{
    if (!m_dictation)
        m_dictation = std::make_unique<DictationController>(this);
    return m_dictation.get();
}

bool AiController::enabled() const
{
    return m_settings->enabled();
}

void AiController::setEnabled(bool enabled)
{
    m_settings->setEnabled(enabled);
}

bool AiController::capabilityEnabled(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    return cap && m_settings->capabilityEnabled(*cap);
}

void AiController::setCapabilityEnabled(const QString &capability, bool enabled)
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return;
    m_settings->setCapabilityEnabled(*cap, enabled);
}

void AiController::requestModelDownload(const QString &modelId)
{
    if (modelId.isEmpty() || m_retiring || !m_settings->enabled()
        || (m_policy && m_accountId.isEmpty()))
        return;
    const auto existing = m_modelAdmissions.constFind(modelId);
    if (existing != m_modelAdmissions.constEnd()
        && existing->state != QLatin1String("paused")
        && existing->state != QLatin1String("failed")) {
        return;
    }
    if (existing != m_modelAdmissions.constEnd())
        releaseModelAdmission(modelId);

    if (!m_policy) {
        m_models->startDownload(modelId);
        return;
    }

    // Model transfers are optional: they never take the heavyweight inference
    // slot, and they do not reserve the prepared-byte budget (a real model is
    // larger than that budget).
    ModelAdmission admission;
    admission.jobId = ++m_nextModelJobId;
    admission.generation = m_generation;
    admission.accountId = m_accountId;

    AiWorkRequest request;
    request.origin = WorkOrigin::ModelDownload;
    request.accountId = admission.accountId;
    request.sessionGeneration = admission.generation;
    request.jobId = admission.jobId;
    request.preparedBytes = 0;
    const AiAdmission decision = m_policy->requestAiWork(request, nowMs());
    admission.state = decision.state == AiAdmissionState::Admit
        ? QStringLiteral("downloading")
        : decision.state == AiAdmissionState::Hold
            ? QStringLiteral("held")
            : QStringLiteral("paused");
    admission.reason = aiAdmissionReasonId(decision.reason);
    admission.requiresRetry = decision.requiresRetry;
    admission.granted = decision.state == AiAdmissionState::Admit;
    m_modelAdmissions.insert(modelId, admission);

    if (decision.state != AiAdmissionState::Admit) {
        bump();
        return;
    }
    if (!m_models->startDownload(modelId)) {
        releaseModelAdmission(modelId);
        m_modelAdmissions.remove(modelId);
    }
    bump();
}

void AiController::releaseModelAdmission(const QString &modelId)
{
    auto it = m_modelAdmissions.find(modelId);
    if (it == m_modelAdmissions.end() || !it->granted || !m_policy)
        return;
    it->granted = false;
    m_policy->releaseAiWork(it->jobId, it->accountId, it->generation, nowMs());
}

void AiController::pauseModelDownload(const QString &modelId)
{
    auto it = m_modelAdmissions.find(modelId);
    if (it == m_modelAdmissions.end()
        || it->state != QLatin1String("downloading")) {
        return;
    }
    it->state = QStringLiteral("paused");
    it->reason = aiAdmissionReasonId(m_policy->holds() & ResourcePolicy::HoldCall
        ? AiAdmissionReason::CallActive : AiAdmissionReason::LowResource);
    it->requiresRetry = true;
    // v1 has no byte-range resume: the owned .part staging is removed and the
    // interrupted file set must be restarted explicitly.
    m_models->cancelDownload(modelId);
    releaseModelAdmission(modelId);
    m_modelProgress.remove(modelId);
    bump();
}

void AiController::drainModelAdmissions()
{
    if (!m_policy || m_retiring || m_accountId.isEmpty())
        return;
    const bool mustPause = (m_policy->holds()
                            & (ResourcePolicy::HoldCall
                               | ResourcePolicy::HoldLowResource)) != 0;
    const QStringList ids = m_modelAdmissions.keys();
    for (const QString &id : ids) {
        auto it = m_modelAdmissions.find(id);
        if (it == m_modelAdmissions.end())
            continue;
        if (it->state == QLatin1String("downloading")) {
            if (mustPause)
                pauseModelDownload(id);
            continue;
        }
        if (it->state != QLatin1String("held"))
            continue;

        AiWorkRequest request;
        request.origin = WorkOrigin::ModelDownload;
        request.accountId = it->accountId;
        request.sessionGeneration = it->generation;
        request.jobId = it->jobId;
        request.preparedBytes = 0;
        const AiAdmission decision = m_policy->requestAiWork(request, nowMs());
        it->reason = aiAdmissionReasonId(decision.reason);
        it->requiresRetry = decision.requiresRetry;
        if (decision.state == AiAdmissionState::Admit) {
            it->state = QStringLiteral("downloading");
            it->granted = true;
            if (!m_models->startDownload(id)) {
                releaseModelAdmission(id);
                m_modelAdmissions.remove(id);
            }
        } else if (decision.state == AiAdmissionState::Busy) {
            it->state = QStringLiteral("paused");
        }
        bump();
    }
}

QString AiController::modelAdmissionState(const QString &modelId) const
{
    const auto it = m_modelAdmissions.constFind(modelId);
    return it == m_modelAdmissions.constEnd() ? QString() : it->state;
}

void AiController::downloadModel(const QString &modelId)
{
    m_downloadErrors.remove(modelId);
    requestModelDownload(modelId);
}

void AiController::chooseModel(const QString &capability, const QString &modelId)
{
    const auto cap = capabilityFromId(capability);
    if (!cap || !enabled() || !m_settings->capabilityEnabled(*cap))
        return;
    if (*cap == Capability::Dictation && modelId.isEmpty()) {
        m_pendingModelChoices.remove(*cap);
        m_importStatus[*cap].error.clear();
        selectModel(capability, {});
        bump();
        return;
    }
    const auto info = m_models->model(modelId);
    if (!info || !info->capabilities.contains(*cap)
        || info->compatibility != QLatin1String("ok"))
        return;
    m_importStatus[*cap].error.clear();
    if (info->state == ModelInfo::State::Installed) {
        m_pendingModelChoices.remove(*cap);
        setModelSelected(capability, modelId, true);
    } else {
        m_pendingModelChoices.insert(*cap, modelId);
        downloadModel(modelId);
    }
    bump();
}

QString AiController::pendingModel(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    return cap ? m_pendingModelChoices.value(*cap) : QString();
}

void AiController::cancelModelDownload(const QString &modelId)
{
    for (Capability capability : kAllCapabilities) {
        if (m_pendingModelChoices.value(capability) == modelId)
            m_pendingModelChoices.remove(capability);
    }
    m_downloadErrors.remove(modelId);
    m_models->cancelDownload(modelId);
    releaseModelAdmission(modelId);
    m_modelAdmissions.remove(modelId);
    m_modelProgress.remove(modelId);
    bump();
}

void AiController::removeModel(const QString &modelId)
{
    m_models->remove(modelId);
}

void AiController::importModel(const QUrl &localPath, const QString &capability)
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return;
    if (!m_settings->enabled() || !m_settings->capabilityEnabled(*cap))
        return;
    m_pendingModelChoices.remove(*cap);
    m_jobRequested = true;
    m_importStatus[*cap] = { true, {} };
    m_models->importModel(localPath.toLocalFile(), *cap);
    bump();
}

QVariantMap AiController::importStatus(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    const ImportStatus status = cap ? m_importStatus.value(*cap) : ImportStatus{};
    return { { QStringLiteral("running"), status.running },
             { QStringLiteral("error"), status.error } };
}

void AiController::keepModelChoice(const QString &newId)
{
    // Without a stored choice the first model of the list is used, so a new one
    // could take the place of the one in use.
    for (const Capability capability : { Capability::Transcription, Capability::Ocr,
                                         Capability::Summarization }) {
        if (capability == Capability::Ocr && m_settings->hasModelSelection(capability))
            continue;
        if (!m_settings->selectedModels(capability).isEmpty()
            || !m_settings->model(capability).isEmpty())
            continue;
        QString first;
        bool offersNew = false;
        for (const ModelInfo &info : installedFor(capability)) {
            if (info.id == newId)
                offersNew = true;
            else if (first.isEmpty())
                first = info.id;
        }
        if (offersNew)
            setModelSelected(capabilityId(capability), first.isEmpty() ? newId : first, true);
    }
}

double AiController::modelProgress(const QString &modelId) const
{
    return m_modelProgress.value(modelId, 0.0);
}

QString AiController::translationTarget() const
{
    return m_settings ? m_settings->translationTarget() : QString();
}

QVariantMap AiController::translationRoutes() const
{
    if (!m_settings->enabled())
        return {};

    const auto installed = installedFor(Capability::Translation);
    QSet<QString> sources;
    QSet<QString> targets;
    for (const ModelInfo &model : installed) {
        for (const auto &pair : model.languagePairs) {
            sources.insert(pair.first.toLower());
            targets.insert(pair.second.toLower());
        }
    }
    QVariantMap routes;
    for (const QString &source : sources) {
        QStringList available;
        for (const QString &target : targets) {
            if (TranslationPairs::resolve(installed, source, target).usable())
                available.append(target);
        }
        if (!available.isEmpty()) {
            available.sort();
            routes.insert(source, available);
        }
    }
    return routes;
}

QString AiController::languageName(const QString &code, const QString &uiLocale) const
{
    const QLocale language(code);
    if (language.language() == QLocale::C)
        return code;

    // CLDR names for the OCR catalog in Lightning's interface languages.
    static constexpr const char *locales[] = {
        "en", "zh", "hi", "es", "ar", "fr", "bn", "pt", "ru", "id", "lt", "de", "pl", "bg",
    };
    static constexpr struct { const char *code; const char *names; } names[] = {
        { "ar",
          "Arabic|阿拉伯语|अरबी|árabe|العربية|"
          "arabe|আরবি|árabe|арабский|Arab|"
          "arabų|Arabisch|arabski|арабски" },
        { "cs",
          "Czech|捷克语|चेक|checo|التشيكية|"
          "tchèque|চেক|tcheco|чешский|Ceko|"
          "čekų|Tschechisch|czeski|чешки" },
        { "de",
          "German|德语|जर्मन|alemán|الألمانية|"
          "allemand|জার্মান|alemão|немецкий|Jerman|"
          "vokiečių|Deutsch|niemiecki|немски" },
        { "en",
          "English|英语|अंग्रेज़ी|inglés|الإنجليزية|"
          "anglais|ইংরেজি|inglês|английский|Inggris|"
          "anglų|Englisch|angielski|английски" },
        { "es",
          "Spanish|西班牙语|स्पेनिश|español|الإسبانية|"
          "espagnol|স্প্যানিশ|espanhol|испанский|Spanyol|"
          "ispanų|Spanisch|hiszpański|испански" },
        { "et",
          "Estonian|爱沙尼亚语|एस्टोनियाई|estonio|الإستونية|"
          "estonien|এস্তোনীয়|estoniano|эстонский|Estonia|"
          "estų|Estnisch|estoński|естонски" },
        { "fi",
          "Finnish|芬兰语|फ़िनिश|finés|الفنلندية|"
          "finnois|ফিনিশ|finlandês|финский|Suomi|"
          "suomių|Finnisch|fiński|фински" },
        { "fr",
          "French|法语|फ़्रेंच|francés|الفرنسية|"
          "français|ফরাসি|francês|французский|Prancis|"
          "prancūzų|Französisch|francuski|френски" },
        { "he",
          "Hebrew|希伯来语|हिब्रू|hebreo|العبرية|"
          "hébreu|হিব্রু|hebraico|иврит|Ibrani|"
          "hebrajų|Hebräisch|hebrajski|иврит" },
        { "it",
          "Italian|意大利语|इतालवी|italiano|الإيطالية|"
          "italien|ইতালীয়|italiano|итальянский|Italia|"
          "italų|Italienisch|włoski|италиански" },
        { "ja",
          "Japanese|日语|जापानी|japonés|اليابانية|"
          "japonais|জাপানি|japonês|японский|Jepang|"
          "japonų|Japanisch|japoński|японски" },
        { "lt",
          "Lithuanian|立陶宛语|लिथुआनियाई|lituano|الليتوانية|"
          "lituanien|লিথুয়ানীয়|lituano|литовский|Lituania|"
          "lietuvių|Litauisch|litewski|литовски" },
        { "lv",
          "Latvian|拉脱维亚语|लातवियाई|letón|اللاتفية|"
          "letton|লাটভিয়|letão|латышский|Latvia|"
          "latvių|Lettisch|łotewski|латвийски" },
        { "nl",
          "Dutch|荷兰语|डच|neerlandés|الهولندية|"
          "néerlandais|ওলন্দাজ|holandês|нидерландский|Belanda|"
          "olandų|Niederländisch|niderlandzki|нидерландски" },
        { "pl",
          "Polish|波兰语|पोलिश|polaco|البولندية|"
          "polonais|পোলিশ|polonês|польский|Polski|"
          "lenkų|Polnisch|polski|полски" },
        { "pt",
          "Portuguese|葡萄牙语|पुर्तगाली|portugués|البرتغالية|"
          "portugais|পর্তুগিজ|português|португальский|Portugis|"
          "portugalų|Portugiesisch|portugalski|португалски" },
        { "ru",
          "Russian|俄语|रूसी|ruso|الروسية|"
          "russe|রুশ|russo|русский|Rusia|"
          "rusų|Russisch|rosyjski|руски" },
        { "sv",
          "Swedish|瑞典语|स्वीडिश|sueco|السويدية|"
          "suédois|সুইডিশ|sueco|шведский|Swedia|"
          "švedų|Schwedisch|szwedzki|шведски" },
        { "tr",
          "Turkish|土耳其语|तुर्की|turco|التركية|"
          "turc|তুর্কি|turco|турецкий|Turki|"
          "turkų|Türkisch|turecki|турски" },
        { "uk",
          "Ukrainian|乌克兰语|यूक्रेनियाई|ucraniano|الأوكرانية|"
          "ukrainien|ইউক্রেনীয়|ucraniano|украинский|Ukraina|"
          "ukrainiečių|Ukrainisch|ukraiński|украински" },
        { "zh-Hans",
          "Simplified Chinese|简体中文|सरलीकृत चीनी|chino simplificado|الصينية المبسطة|"
          "chinois simplifié|চীনা (সরলীকৃত)|chinês simplificado|китайский, упрощенное письмо|Tionghoa (Sederhana)|"
          "supaprastintoji kinų|Chinesisch (vereinfacht)|chiński uproszczony|китайски (опростен)" },
    };
    QString tag = language.bcp47Name().section(u'-', 0, 0);
    if (code.compare(QLatin1String("zh-Hans"), Qt::CaseInsensitive) == 0)
        tag = QStringLiteral("zh-Hans");
    const auto row = std::find_if(std::begin(names), std::end(names),
                                  [&](const auto &entry) { return tag == QLatin1StringView(entry.code); });
    if (row == std::end(names)) {
        const QLocale ui(uiLocale);
        return ui.language() == language.language() ? language.nativeLanguageName()
                                                     : QLocale::languageToString(language.language());
    }
    const QString uiCode = QLocale(uiLocale).bcp47Name().section(u'-', 0, 0);
    const auto column = std::find_if(std::begin(locales), std::end(locales),
                                     [&](const char *locale) { return uiCode == QLatin1StringView(locale); });
    const int index = column == std::end(locales) ? 0 : int(column - std::begin(locales));
    return QString::fromUtf8(row->names).section(u'|', index, index);
}

void AiController::setTranslationTarget(const QString &language)
{
    if (m_settings)
        m_settings->setTranslationTarget(language);
}

void AiController::setLabsVisible(bool visible)
{
    if (m_labsVisible == visible)
        return;
    m_labsVisible = visible;
    if (visible)
        refreshRegistry();
}

void AiController::shutdownUnusedEngines()
{
    if (!m_runtimes)
        return;
    QSet<QString> used;
    for (Capability capability : kAllCapabilities) {
        if (!m_settings->capabilityEnabled(capability))
            continue;
        const auto selected = selectedInfo(capability);
        if (selected)
            used.insert(selected->engine);
    }
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        if (it->state != QLatin1String("queued")
            && it->state != QLatin1String("running"))
            continue;
        for (const QString &id : it->modelIds) {
            if (const auto info = m_models->model(id))
                used.insert(info->engine);
        }
    }
    for (const DirectJob &job : std::as_const(m_directJobs))
        used.insert(job.engineId);
    for (const EngineInfo &engine : m_registry->allEngines()) {
        if (!used.contains(engine.id))
            m_runtimes->shutdownEngine(engine.id);
    }
}

bool AiController::modelInUse(const QString &modelId) const
{
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        if ((it->state == QLatin1String("queued")
             || it->state == QLatin1String("running"))
            && it->modelIds.contains(modelId))
            return true;
    }
    for (const DirectJob &job : m_directJobs) {
        if (job.modelIds.contains(modelId))
            return true;
    }
    return false;
}

void AiController::ensureEngineVerified(
    const QString &engineId, Capability capability,
    std::function<void(std::optional<EngineInfo>)> done)
{
    const auto current = m_registry->engine(engineId);
    if (!current) {
        done(std::nullopt);
        return;
    }
    const QString path = current->path;
    m_registry->ensureHello(
        engineId, [this, engineId, capability, path, done = std::move(done)](
                      const EngineInfo &answer) {
            const auto now = m_registry->engine(engineId);
            if (!now || !now->verified || !answer.verified
                || now->path != path || answer.path != path
                || !answer.capabilities.contains(capability)) {
                done(std::nullopt);
                return;
            }
            done(answer);
        });
}

void AiController::refreshRegistry()
{
    if (!m_settings->enabled() || !(m_labsVisible || m_jobRequested))
        return;
    m_registryScanned = true;
    m_registry->refresh();
}

QString AiController::availabilityFor(Capability capability) const
{
    if (!m_settings->enabled() || !m_settings->capabilityEnabled(capability))
        return QStringLiteral("disabled");
    if (!m_registryScanned) {
        // A binding asks this: a revision change inside it is a binding loop.
        m_scanningInQuery = true;
        m_registry->refresh();
        m_scanningInQuery = false;
        m_registryScanned = true;
    }
    if (!hasEngineFor(capability))
        return QStringLiteral("runtime_missing");
    if (selectedModels(capabilityId(capability)).isEmpty())
        return QStringLiteral("model_missing");
    return QStringLiteral("ready");
}

QString AiController::availability(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return QStringLiteral("disabled");
    return availabilityFor(*cap);
}

QString AiController::availabilityText(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return QString();
    const QString state = availabilityFor(*cap);
    if (state == QLatin1String("disabled"))
        return tr("Off. Turn on Local AI and this capability in Settings › Labs.");
    if (state == QLatin1String("runtime_missing"))
        return tr("Not installed in this build. The package lacks the engine for this capability.");
    if (state == QLatin1String("model_missing"))
        return tr("No model installed. Download one below or import a model file.");
    return tr("Ready.");
}

bool AiController::hasEngineFor(Capability capability) const
{
    for (const EngineInfo &engine : m_registry->engines(capability)) {
        if (engine.installed)
            return true;
    }
    for (const CatalogEntry &entry : m_models->catalog().entries(capability)) {
        const auto engine = m_registry->engine(entry.engine);
        if (engine && engine->installed)
            return true;
    }
    return false;
}

QList<ModelInfo> AiController::modelsFor(Capability capability) const
{
    auto models = m_models->models(capability);
    if (capability != Capability::Transcription && capability != Capability::Dictation)
        return models;
    const auto other = capability == Capability::Transcription
        ? Capability::Dictation : Capability::Transcription;
    for (const ModelInfo &info : m_models->models(other)) {
        if (info.imported && info.capabilities.contains(capability)
            && std::none_of(models.cbegin(), models.cend(),
                            [&](const ModelInfo &model) { return model.id == info.id; }))
            models.append(info);
    }
    return models;
}

QList<ModelInfo> AiController::installedFor(Capability capability) const
{
    QList<ModelInfo> result;
    for (const ModelInfo &info : modelsFor(capability)) {
        if (info.state == ModelInfo::State::Installed)
            result.append(info);
    }
    return result;
}

std::optional<ModelInfo> AiController::selectedInfo(Capability capability) const
{
    if (capability == Capability::Dictation) {
        if (auto shared = sharedDictationModel())
            return shared;
    }
    const QList<ModelInfo> installed = installedFor(capability);
    if (installed.isEmpty())
        return std::nullopt;
    for (const QString &id : m_settings->selectedModels(capability)) {
        for (const ModelInfo &info : installed) {
            if (info.id == id)
                return info;
        }
    }
    QList<ModelInfo> candidates = installed;
    const QString preferredEngine = m_settings->engine(capability);
    if (!preferredEngine.isEmpty()) {
        QList<ModelInfo> filtered;
        for (const ModelInfo &info : installed) {
            if (info.engine == preferredEngine)
                filtered.append(info);
        }
        if (!filtered.isEmpty())
            candidates = filtered;
    }
    return candidates.first();
}

std::optional<ModelInfo> AiController::sharedDictationModel() const
{
    if (!m_settings->capabilityEnabled(Capability::Transcription))
        return std::nullopt;
    for (const QString &id : m_settings->selectedModels(Capability::Dictation)) {
        const auto info = m_models->model(id);
        if (info && info->state == ModelInfo::State::Installed)
            return std::nullopt;
    }
    const auto voice = selectedInfo(Capability::Transcription);
    if (voice && voice->capabilities.contains(Capability::Dictation)
        && voice->compatibility == QLatin1String("ok"))
        return voice;
    return std::nullopt;
}

bool AiController::usesTranscriptionModel() const
{
    return sharedDictationModel().has_value();
}

std::optional<std::pair<EngineInfo, QString>>
AiController::resolveSelection(Capability capability) const
{
    const auto selected = selectedInfo(capability);
    if (!selected)
        return std::nullopt;
    const auto engine = m_registry->engine(selected->engine);
    if (!engine || !engine->installed)
        return std::nullopt;
    const QString path = m_models->modelPath(selected->id);
    if (path.isEmpty())
        return std::nullopt;
    return std::make_pair(*engine, path);
}

QVariantList AiController::engines(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap || !m_settings->enabled())
        return {};
    QVariantList result;
    for (const EngineInfo &engine : m_registry->engines(*cap)) {
        if (!engine.installed)
            continue;
        QVariantMap map;
        map.insert(QStringLiteral("id"), engine.id);
        map.insert(QStringLiteral("version"), engine.version);
        map.insert(QStringLiteral("installed"), true);
        result.append(map);
    }
    std::sort(result.begin(), result.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value(QStringLiteral("id")).toString()
            < b.toMap().value(QStringLiteral("id")).toString();
    });
    return result;
}

void AiController::selectEngine(const QString &capability, const QString &id)
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return;
    m_settings->setEngine(*cap, id);
    if (id.isEmpty())
        return;
    for (const ModelInfo &info : installedFor(*cap)) {
        if (info.engine != id)
            continue;
        m_settings->setSelectedModels(*cap, { info.id });
        m_settings->setModel(*cap, info.id);
        return;
    }
}

QVariantList AiController::models(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap || !m_settings->enabled())
        return {};
    QVariantList result;
    for (const ModelInfo &info : modelsFor(*cap)) {
        QVariantMap map;
        map.insert(QStringLiteral("id"), info.id);
        map.insert(QStringLiteral("engine"), info.engine);
        map.insert(QStringLiteral("format"), info.format);
        map.insert(QStringLiteral("displayName"), info.displayName);
        map.insert(QStringLiteral("publisher"), info.publisher);
        map.insert(QStringLiteral("license"), info.license);
        map.insert(QStringLiteral("licenseUrl"), info.licenseUrl);
        map.insert(QStringLiteral("homepage"), info.homepage);
        map.insert(QStringLiteral("sizeBytes"), info.sizeBytes);
        map.insert(QStringLiteral("languages"), info.languages);
        map.insert(QStringLiteral("languagePairs"), info.languagePairs.size());
        QVariantList pairs;
        for (const auto &pair : info.languagePairs) {
            pairs.append(QVariantMap{{ QStringLiteral("source"), pair.first },
                                     { QStringLiteral("target"), pair.second }});
        }
        map.insert(QStringLiteral("pairs"), pairs);
        map.insert(QStringLiteral("minEngineVersion"), info.minEngineVersion);
        map.insert(QStringLiteral("imported"), info.imported);
        map.insert(QStringLiteral("recommended"), info.recommended);
        QString state = info.state == ModelInfo::State::Installed
            ? QStringLiteral("installed")
            : info.state == ModelInfo::State::Downloading
                ? QStringLiteral("downloading")
                : info.state == ModelInfo::State::Failed
                    ? QStringLiteral("failed")
                    : QStringLiteral("available");
        const auto admission = m_modelAdmissions.constFind(info.id);
        if (admission != m_modelAdmissions.constEnd()) {
            map.insert(QStringLiteral("downloadState"), admission->state);
            map.insert(QStringLiteral("downloadReason"), admission->reason);
            map.insert(QStringLiteral("downloadRequiresRetry"),
                       admission->requiresRetry);
            if (admission->state == QLatin1String("paused"))
                state = QStringLiteral("failed");
            else if (admission->state == QLatin1String("held")
                     || admission->state == QLatin1String("downloading"))
                state = QStringLiteral("downloading");
        }
        map.insert(QStringLiteral("state"), state);
        map.insert(QStringLiteral("downloadError"), m_downloadErrors.value(info.id));
        map.insert(QStringLiteral("compatibility"), info.compatibility);
        result.append(map);
    }
    return result;
}

void AiController::selectModel(const QString &capability, const QString &id)
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return;
    m_settings->setSelectedModels(*cap, id.isEmpty() ? QStringList{} : QStringList{id});
}

QString AiController::selectedModel(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return {};
    const auto selected = selectedInfo(*cap);
    return selected ? selected->id : QString();
}

int AiController::maxSelectedModels(const QString &capability) const
{
    return capability == QLatin1String("ocr") ? 3 : 1;
}

QStringList AiController::selectedModels(const QString &capability) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return {};
    if (*cap != Capability::Ocr) {
        const auto info = selectedInfo(*cap);
        return info ? QStringList{info->id} : QStringList{};
    }
    const QList<ModelInfo> installed = installedFor(*cap);
    QStringList result;
    for (const QString &id : m_settings->selectedModels(*cap)) {
        for (const ModelInfo &info : installed) {
            if (info.id == id)
                result.append(id);
        }
    }
    if (result.isEmpty() && !installed.isEmpty() && !m_settings->hasModelSelection(*cap))
        result.append(installed.first().id);
    return result;
}

bool AiController::setModelSelected(const QString &capability, const QString &id,
                                    bool selected)
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return false;
    const int maximum = maxSelectedModels(capability);
    QStringList current = selectedModels(capability);
    if (!selected) {
        current.removeAll(id);
        m_settings->setSelectedModels(*cap, current);
        return true;
    }
    if (maximum == 1) {
        m_settings->setSelectedModels(*cap, { id });
        return true;
    }
    if (current.contains(id))
        return true;
    if (current.size() >= maximum)
        return false;
    current.append(id);
    m_settings->setSelectedModels(*cap, current);
    return true;
}

bool AiController::canRun(const QString &capability, const QString &roomId,
                          const QString &eventId) const
{
    return canRunInView(capability, roomId, eventId, QString());
}

bool AiController::canRunInView(const QString &capability, const QString &roomId,
                                const QString &eventId,
                                const QString &viewRootId) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap || m_admissionBlocked || m_retiring
        || availabilityFor(*cap) != QLatin1String("ready"))
        return false;
    const auto it = m_preparers.constFind(*cap);
    return it != m_preparers.constEnd() && it.value()
        && it.value()->accepts(roomId, eventId)
        && (viewRootId.isEmpty() || it.value()->acceptsCapturedSource());
}

bool AiController::canRunForEventInView(
    const QString &paneId, const QString &viewRootId, const QString &capability,
    const QString &roomId, const QString &eventId) const
{
    const auto cap = capabilityFromId(capability);
    if (!cap || m_admissionBlocked || m_retiring || !m_captureSource
        || availabilityFor(*cap) != QLatin1String("ready"))
        return false;
    const auto preparer = m_preparers.value(*cap);
    if (!preparer)
        return false;
    const SourceScope scope = m_captureSource(paneId, viewRootId, roomId, eventId);
    return scope.isValid() && !sourceStale(scope) && preparer->acceptsSource(scope, eventId);
}

void AiController::registerPreparer(Capability capability,
                                    std::unique_ptr<SourcePreparer> preparer)
{
    m_preparers[capability] = std::shared_ptr<SourcePreparer>(std::move(preparer));
    bump();
}

QString AiController::resultKey(const QString &eventId, const QString &capability,
                                const QString &roomId, const SourceScope &scope)
{
    return scope.accountId + QChar(0x1f) + roomId + QChar(0x1f) + scope.paneId
        + QChar(0x1f) + scope.threadRootId + QChar(0x1f) + eventId
        + QChar(0x1f) + capability;
}

bool AiController::attemptCurrent(const QString &key, quint64 attempt,
                                  quint64 generation) const
{
    if (generation != m_generation)
        return false;
    const auto it = m_pending.constFind(key);
    return it != m_pending.constEnd() && it->attempt == attempt;
}

quint64 AiController::runForEvent(const QString &capability, const QString &roomId,
                                  const QString &eventId, const QVariantMap &params)
{
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return 0;
    return runForEventInternal(capability, roomId, eventId, params,
                               defaultOrigin(*cap));
}

quint64 AiController::runForEventInPane(
    const QString &paneId, const QString &capability, const QString &roomId,
    const QString &eventId, const QVariantMap &params)
{
    if (paneId.isEmpty())
        return 0;
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return 0;
    return runForEventInternal(capability, roomId, eventId, params,
                               defaultOrigin(*cap), paneId);
}

quint64 AiController::runForEventInView(
    const QString &paneId, const QString &viewRootId, const QString &capability,
    const QString &roomId, const QString &eventId, const QVariantMap &params)
{
    if (paneId.isEmpty())
        return 0;
    const auto cap = capabilityFromId(capability);
    if (!cap)
        return 0;
    return runForEventInternal(capability, roomId, eventId, params,
                               defaultOrigin(*cap), paneId, viewRootId);
}

quint64 AiController::runForCallCaptions(const QString &roomId,
                                         const QString &eventId,
                                         const QVariantMap &params)
{
    return runForEventInternal(QStringLiteral("transcription"), roomId, eventId,
                               params, WorkOrigin::CallCaptions);
}

quint64 AiController::runForEventInternal(const QString &capability,
                                          const QString &roomId,
                                          const QString &eventId,
                                          const QVariantMap &params,
                                          WorkOrigin origin,
                                          const QString &paneId,
                                          const QString &viewRootId)
{
    return startForEvent(paneId, viewRootId, capability, roomId, eventId, params,
                         nullptr, origin);
}

quint64 AiController::startForEvent(const QString &paneId,
                                    const QString &viewRootId,
                                    const QString &capability,
                                    const QString &roomId,
                                    const QString &eventId,
                                    const QVariantMap &params,
                                    const SourceScope *preset,
                                    WorkOrigin origin)
{
    const auto cap = capabilityFromId(capability);
    if (!cap || m_retiring || origin == WorkOrigin::ModelDownload
        || roomId.isEmpty() || eventId.isEmpty() || m_admissionBlocked)
        return 0;
    const auto preparer = m_preparers.value(*cap);
    if (!preparer)
        return 0;
    const SourceScope scope = preset
        ? *preset
        : (m_captureSource
               ? m_captureSource(paneId, viewRootId, roomId, eventId)
               : SourceScope{});
    if (!paneId.isEmpty()) {
        if (!scope.isValid() || sourceStale(scope)
            || !preparer->acceptsSource(scope, eventId))
            return 0;
    } else if (!preparer->accepts(roomId, eventId)) {
        return 0;
    }
    m_jobRequested = true;
    refreshRegistry();
    if (m_admissionBlocked || availabilityFor(*cap) != QLatin1String("ready"))
        return 0;
    const QString key = resultKey(eventId, capability, roomId, scope);
    const auto existing = m_pending.constFind(key);
    const quint64 previousJob = existing == m_pending.constEnd()
        ? 0 : existing->jobId;
    if (previousJob != 0)
        m_jobKeys.remove(previousJob);
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        PrepareDescriptor &descriptor = m_descriptors[i];
        if (descriptor.key != key)
            continue;
        if (descriptor.admissionId == m_preparingAdmissionId
            && descriptor.admissionId != 0) {
            descriptor.canceled = true;
            continue;
        }
        releaseDescriptorReservation(descriptor);
        m_descriptors.removeAt(i);
    }

    PendingResult pending;
    pending.state = QStringLiteral("queued");
    pending.roomId = roomId;
    pending.eventId = eventId;
    pending.params = params;
    pending.capability = capability;
    pending.attempt = ++m_nextAttempt;
    pending.origin = origin;
    pending.scope = scope;
    m_pending.insert(key, pending);
    bump();
    if (previousJob != 0)
        m_jobs->cancel(previousJob);

    if (m_admissionBlocked || !pendingQueued(key, pending.attempt))
        return 0;
    if (sourceStale(scope)) {
        finishWithError(key, ErrorCode::SourceChanged);
        return 0;
    }
    if (scope.isValid())
        Q_EMIT operationStarted(scope, eventId);

    const QString admissionAccount = m_accountId.isEmpty() && !m_policy
            && scope.isValid()
        ? scope.accountId : m_accountId;
    if (m_policy && admissionAccount.isEmpty()) {
        finishWithError(key, ErrorCode::SourceUnavailable);
        return pending.attempt;
    }
    PrepareDescriptor descriptor;
    descriptor.key = key;
    descriptor.accountId = admissionAccount;
    descriptor.capability = capability;
    descriptor.roomId = roomId;
    descriptor.eventId = eventId;
    descriptor.params = params;
    descriptor.attempt = pending.attempt;
    descriptor.generation = m_generation;
    descriptor.origin = origin;
    descriptor.scope = scope;
    descriptor.reservedBytes = preparer->preparedReservationBytes(params);
    if (descriptor.reservedBytes < 0
        || descriptor.reservedBytes > ResourcePolicy::kAiPreparedByteBudget) {
        finishWithError(key, ErrorCode::InputTooLarge);
        return pending.attempt;
    }

    if (!m_policy) {
        startPreparation(descriptor);
        return pending.attempt;
    }

    if (origin == WorkOrigin::UserMessage || origin == WorkOrigin::Dictation) {
        const auto waiting = std::count_if(
            m_descriptors.cbegin(), m_descriptors.cend(),
            [this, &capability](const PrepareDescriptor &candidate) {
                return candidate.capability == capability && !candidate.canceled
                    && candidate.admissionId != m_preparingAdmissionId;
            });
        if (m_jobs->queuedCount(*cap) + waiting >= AiJobManager::kMaxQueuedPerCapability) {
            finishWithError(key, ErrorCode::Busy);
            return pending.attempt;
        }
    }
    descriptor.admissionId = ++m_nextDescriptorId;
    m_descriptors.append(descriptor);
    drainDescriptors();
    return pending.attempt;
}

namespace {
int descriptorRank(WorkOrigin origin)
{
    switch (origin) {
    case WorkOrigin::CallCaptions:
        return 0;
    case WorkOrigin::Dictation:
        return 1;
    case WorkOrigin::UserMessage:
        return 2;
    case WorkOrigin::DeferrableWork:
        return 3;
    case WorkOrigin::ModelDownload:
        return 4;
    }
    return 5;
}
} // namespace

bool AiController::descriptorCurrent(const PrepareDescriptor &descriptor) const
{
    if (!attemptCurrent(descriptor.key, descriptor.attempt,
                        descriptor.generation)) {
        return false;
    }
    for (const PrepareDescriptor &candidate : m_descriptors) {
        if (candidate.admissionId == descriptor.admissionId
            && candidate.attempt == descriptor.attempt) {
            return !candidate.canceled;
        }
    }
    return false;
}

void AiController::releaseDescriptorReservation(
    const PrepareDescriptor &descriptor)
{
    if (!m_policy || descriptor.admissionId == 0)
        return;
    m_policy->releaseAiWork(descriptor.admissionId, descriptor.accountId,
                            descriptor.generation, nowMs());
    m_policy->retireAiWork(descriptor.admissionId, descriptor.accountId,
                           descriptor.generation);
}

quint64 AiController::retainPreparedCharge(qint64 bytes, quint64 generation)
{
    const quint64 id = ++m_nextPreparedChargeId;
    PreparedCharge charge;
    charge.bytes = qMax<qint64>(0, bytes);
    charge.generation = generation;
    m_preparedCharges.insert(id, charge);
    return id;
}

void AiController::resizePreparedCharge(quint64 chargeId, qint64 bytes)
{
    const auto it = m_preparedCharges.find(chargeId);
    if (it != m_preparedCharges.end())
        it->bytes = qMax<qint64>(0, bytes);
}

void AiController::releasePreparedCharge(quint64 chargeId)
{
    m_preparedCharges.remove(chargeId);
}

qint64 AiController::preparedHeldBytes() const
{
    qint64 bytes = 0;
    for (const PreparedCharge &charge : m_preparedCharges)
        bytes += charge.bytes;
    return bytes;
}

bool AiController::preparedBudgetBlocked(qint64 reservationBytes) const
{
    if (!m_policy)
        return false;
    const qint64 outstanding =
        m_policy->aiPreparedBytesUsed() + preparedHeldBytes()
        + (m_jobs ? m_jobs->queuedPreparedBytes() : 0);
    return qMax<qint64>(0, reservationBytes)
        > lightning::ResourcePolicy::kAiPreparedByteBudget - outstanding;
}

void AiController::drainDescriptors()
{
    if (m_retiring)
        return;
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        PrepareDescriptor &descriptor = m_descriptors[i];
        const bool current = attemptCurrent(descriptor.key, descriptor.attempt,
                                            descriptor.generation);
        const bool preparing = descriptor.admissionId != 0
            && descriptor.admissionId == m_preparingAdmissionId;
        if (!current) {
            if (!preparing)
                releaseDescriptorReservation(descriptor);
            m_descriptors.removeAt(i);
        } else if (descriptor.canceled && !preparing) {
            releaseDescriptorReservation(descriptor);
            m_descriptors.removeAt(i);
        }
    }
    if (m_descriptors.isEmpty())
        return;

    int chosen = -1;
    for (int i = 0; i < m_descriptors.size(); ++i) {
        const PrepareDescriptor &candidate = m_descriptors.at(i);
        if (candidate.canceled
            || (candidate.admissionId != 0
                && candidate.admissionId == m_preparingAdmissionId)) {
            continue;
        }
        if (chosen < 0
            || descriptorRank(candidate.origin)
                < descriptorRank(m_descriptors.at(chosen).origin)) {
            chosen = i;
        }
    }
    if (chosen < 0)
        return;
    PrepareDescriptor descriptor = m_descriptors.at(chosen);

    if (!m_policy) {
        if (m_preparingAdmissionId != 0)
            return;
        m_descriptors.removeAt(chosen);
        startPreparation(descriptor);
        return;
    }

    const bool preparing = m_preparingAdmissionId != 0;
    const bool interactive = ai::workOriginIsInteractive(descriptor.origin);
    if (preparing && !interactive)
        return;
    if (!preparing && !interactive
        && preparedBudgetBlocked(descriptor.reservedBytes)) {
        return;
    }

    AiWorkRequest request;
    request.origin = descriptor.origin;
    request.accountId = descriptor.accountId;
    request.sessionGeneration = descriptor.generation;
    request.jobId = descriptor.admissionId;
    request.preparedBytes = 0;
    const AiAdmission decision = m_policy->requestAiWork(request, nowMs());

    if (decision.state == AiAdmissionState::Admit) {
        if (preparing) {
            m_policy->releaseAiWork(descriptor.admissionId, descriptor.accountId,
                                    descriptor.generation, nowMs());
            return;
        }
        if (preparedBudgetBlocked(descriptor.reservedBytes)) {
            m_policy->releaseAiWork(descriptor.admissionId, descriptor.accountId,
                                    descriptor.generation, nowMs());
            return;
        }
        for (PrepareDescriptor &candidate : m_descriptors) {
            if (candidate.admissionId == descriptor.admissionId)
                candidate.granted = true;
        }
        descriptor.granted = true;
        m_preparingAdmissionId = descriptor.admissionId;
        startPreparation(descriptor);
        return;
    }

    if (decision.cancelJobId != 0) {
        bool descriptorTarget = false;
        for (PrepareDescriptor &candidate : m_descriptors) {
            if (candidate.admissionId != decision.cancelJobId)
                continue;
            descriptorTarget = true;
            if (candidate.admissionId == m_preparingAdmissionId) {
                // The preparation still owns its lease; hold it until the
                // preparer settles.
                candidate.canceled = true;
            } else {
                candidate.canceled = true;
                releaseDescriptorReservation(candidate);
            }
        }
        if (!descriptorTarget && m_jobs)
            m_jobs->cancel(decision.cancelJobId);
    }
    if (decision.terminateJobId != 0
        && decision.terminateJobId != m_preparingAdmissionId && m_jobs) {
        m_jobs->terminate(decision.terminateJobId);
    }
    if (decision.state == AiAdmissionState::Hold
        && (decision.cancelJobId != 0 || decision.terminateJobId != 0
            || decision.reason == AiAdmissionReason::CancellingLowerPriority)
        && !m_descriptorTimer->isActive()) {
        m_descriptorTimer->start(
            int(lightning::ResourcePolicy::kAiStopGraceMs));
    }
    if (decision.state == AiAdmissionState::Busy) {
        if (decision.reason == AiAdmissionReason::SlotBusy
            && (descriptor.origin == WorkOrigin::UserMessage
                || descriptor.origin == WorkOrigin::Dictation)) {
            return;
        }
        for (int i = m_descriptors.size() - 1; i >= 0; --i) {
            if (m_descriptors.at(i).admissionId == descriptor.admissionId)
                m_descriptors.removeAt(i);
        }
        releaseDescriptorReservation(descriptor);
        if (attemptCurrent(descriptor.key, descriptor.attempt, descriptor.generation))
            finishWithError(descriptor.key, refusalFor(decision.reason));
        QTimer::singleShot(0, this, [this] { drainDescriptors(); });
    }
}

void AiController::startPreparation(const PrepareDescriptor &descriptor)
{
    const auto cap = capabilityFromId(descriptor.capability);
    if (!cap)
        return;
    const auto preparer = m_preparers.constFind(*cap);
    if (preparer == m_preparers.constEnd() || !preparer.value())
        return;

    const QString key = descriptor.key;
    const QString accountId = descriptor.accountId;
    const QString room = descriptor.roomId;
    const QString event = descriptor.eventId;
    const quint64 generation = descriptor.generation;
    const quint64 attempt = descriptor.attempt;
    const quint64 admissionId = descriptor.admissionId;
    const WorkOrigin origin = descriptor.origin;
    const bool granted = descriptor.granted;
    const qint64 reservedBytes = descriptor.reservedBytes;
    const SourceScope scope = descriptor.scope;
    const quint64 chargeId = retainPreparedCharge(reservedBytes, generation);
    preparer.value()->prepareForSource(
        scope, room, event, descriptor.params,
        [this, guard = QPointer<AiController>(this), key, accountId, room, event,
         generation, attempt, admissionId, origin, granted, reservedBytes, chargeId,
         scope](std::optional<JobRequest> request, ErrorCode error) {
            if (!guard)
                return;
            PrepareDescriptor reserved;
            reserved.accountId = accountId;
            reserved.admissionId = admissionId;
            reserved.generation = generation;
            reserved.granted = granted;
            const auto clearPreparing = [this, admissionId] {
                if (m_preparingAdmissionId == admissionId)
                    m_preparingAdmissionId = 0;
            };
            int descriptorIndex = -1;
            for (int i = 0; i < m_descriptors.size(); ++i) {
                if (m_descriptors.at(i).admissionId == admissionId) {
                    descriptorIndex = i;
                    break;
                }
            }
            const bool tracked = descriptorIndex >= 0;
            const bool canceled = tracked
                && m_descriptors.at(descriptorIndex).canceled;
            const bool stillWanted = !m_admissionBlocked
                && attemptCurrent(key, attempt, generation)
                && pendingQueued(key, attempt)
                && (tracked ? !canceled : admissionId == 0);
            if (!stillWanted) {
                request.reset();
                releasePreparedCharge(chargeId);
                releaseDescriptorReservation(reserved);
                if (descriptorIndex >= 0)
                    m_descriptors.removeAt(descriptorIndex);
                clearPreparing();
                if (canceled && attemptCurrent(key, attempt, generation))
                    finishWithError(key, ErrorCode::Cancelled);
                if (!m_retiring)
                    m_jobs->recheckAdmissions();
                drainDescriptors();
                return;
            }
            if (tracked)
                m_descriptors.removeAt(descriptorIndex);
            releaseDescriptorReservation(reserved);
            clearPreparing();
            if (!request || error != ErrorCode::None) {
                request.reset();
                releasePreparedCharge(chargeId);
                finishWithError(key, error == ErrorCode::None
                                        ? ErrorCode::SourceUnavailable
                                        : error);
                drainDescriptors();
                return;
            }
            if (sourceStale(scope)) {
                request.reset();
                releasePreparedCharge(chargeId);
                finishWithError(key, ErrorCode::SourceChanged);
                drainDescriptors();
                return;
            }
            const qint64 actualBytes =
                qMax<qint64>(0, request->payload.size());
            if (actualBytes > reservedBytes) {
                request.reset();
                releasePreparedCharge(chargeId);
                finishWithError(key, ErrorCode::InputTooLarge);
                drainDescriptors();
                return;
            }
            if (m_policy) {
                const qint64 others = m_policy->aiPreparedBytesUsed()
                    + qMax<qint64>(0, preparedHeldBytes() - reservedBytes)
                    + (m_jobs ? m_jobs->queuedPreparedBytes() : 0);
                if (others + actualBytes
                    > lightning::ResourcePolicy::kAiPreparedByteBudget) {
                    request.reset();
                    releasePreparedCharge(chargeId);
                    finishWithError(key, ErrorCode::Busy);
                    drainDescriptors();
                    return;
                }
            }
            resizePreparedCharge(chargeId, actualBytes);
            request->origin = origin;
            if (request->source.accountId.isEmpty())
                request->source.accountId = accountId;
            request->source.roomId = request->source.roomId.isEmpty()
                ? room : request->source.roomId;
            if (request->source.eventIds.isEmpty())
                request->source.eventIds = {event};
            QTimer::singleShot(0, this, [this, key, request = std::move(*request),
                                          attempt, generation, chargeId]() mutable {
                if (!attemptCurrent(key, attempt, generation)) {
                    request.payload.clear();
                    releasePreparedCharge(chargeId);
                    drainDescriptors();
                    return;
                }
                submitRequest(key, std::move(request), attempt, generation, chargeId);
                drainDescriptors();
            });
        });
}

void AiController::setSourceValidator(SourceValidator validator)
{
    m_sourceValidator = std::move(validator);
}

bool AiController::pendingMatches(const QString &key, quint64 attempt) const
{
    if (attempt == 0)
        return false;
    const auto it = m_pending.constFind(key);
    return it != m_pending.constEnd() && it->attempt == attempt;
}

bool AiController::pendingQueued(const QString &key, quint64 attempt) const
{
    return pendingMatches(key, attempt)
        && m_pending.constFind(key)->state == QLatin1String("queued");
}

void AiController::setDirectResultLimitsForTest(int maxEntries,
                                                qint64 maxTextBytes)
{
    m_maxDirectEntries = std::max(1, maxEntries);
    m_maxDirectBytes = std::max<qint64>(1, maxTextBytes);
    trimDirectResults();
}

void AiController::finishDirectJob(const JobResult &result, WorkOrigin origin)
{
    if (origin == WorkOrigin::CallCaptions) {
        const quint64 generation = m_generation;
        QMetaObject::invokeMethod(this, [this, result, generation] {
            if (generation == m_generation && !m_admissionBlocked
                && m_settings->enabled()
                && m_settings->capabilityEnabled(Capability::Transcription)) {
                Q_EMIT jobResult(result);
            }
        }, Qt::QueuedConnection);
        return;
    }
    insertDirectResult(result.jobId, result);
    Q_EMIT jobResult(result);
    Q_EMIT resultReady(result.jobId);
}

void AiController::insertDirectResult(quint64 jobId, const JobResult &result)
{
    eraseDirectResult(jobId);
    m_submitResults.insert(jobId, result);
    m_directUsed.insert(jobId, ++m_directClock);
    m_directBytes += resultTextBytes(result);
    trimDirectResults();
}

void AiController::eraseDirectResult(quint64 jobId)
{
    const auto it = m_submitResults.find(jobId);
    if (it == m_submitResults.end())
        return;
    m_directBytes -= resultTextBytes(it.value());
    m_submitResults.erase(it);
    m_directUsed.remove(jobId);
}

void AiController::trimDirectResults()
{
    while (!m_submitResults.isEmpty()
           && (m_submitResults.size() > m_maxDirectEntries
               || m_directBytes > m_maxDirectBytes)) {
        quint64 oldestId = 0;
        quint64 oldest = std::numeric_limits<quint64>::max();
        for (auto it = m_directUsed.constBegin(); it != m_directUsed.constEnd();
             ++it) {
            if (it.value() < oldest) {
                oldest = it.value();
                oldestId = it.key();
            }
        }
        if (oldestId == 0)
            break;
        eraseDirectResult(oldestId);
    }
}

bool AiController::validateSource(const JobSource &source,
                                  Capability capability) const
{
    if (m_sourceValidator && !m_sourceValidator(source))
        return false;
    const auto preparer = m_preparers.constFind(capability);
    return preparer == m_preparers.constEnd() || !preparer.value()
        || preparer.value()->sourceCurrent(source);
}

bool AiController::modelsCompatible(const QStringList &ids, Capability capability,
                                    const QString &engineId,
                                    ErrorCode *error) const
{
    for (const QString &id : ids) {
        const auto info = m_models->model(id);
        if (!info || info->state != ModelInfo::State::Installed
            || !info->capabilities.contains(capability)) {
            *error = ErrorCode::ModelMissing;
            return false;
        }
        if (info->engine != engineId
            || info->compatibility != QLatin1String("ok")) {
            *error = ErrorCode::ModelIncompatible;
            return false;
        }
    }
    return true;
}

bool AiController::resolveModels(const JobRequest &request, EngineInfo *engine,
                                 QStringList *paths, QStringList *ids,
                                 ErrorCode *error) const
{
    const Capability capability = request.capability;
    const QJsonValue overrideValue =
        request.params.value(QStringLiteral("modelIds"));
    if (!overrideValue.isUndefined() && !overrideValue.isNull())
        *ids = overrideValue.toVariant().toStringList();
    else
        *ids = selectedModels(capabilityId(capability));
    if (ids->isEmpty()) {
        *error = ErrorCode::ModelMissing;
        return false;
    }

    QString engineId;
    for (const QString &id : *ids) {
        const auto info = m_models->model(id);
        if (!info || info->state != ModelInfo::State::Installed
            || !info->capabilities.contains(capability)) {
            *error = ErrorCode::ModelMissing;
            return false;
        }
        const QString path = m_models->modelPath(id);
        if (path.isEmpty()) {
            *error = ErrorCode::ModelMissing;
            return false;
        }
        if (!engineId.isEmpty() && info->engine != engineId) {
            *error = ErrorCode::ModelIncompatible;
            return false;
        }
        engineId = info->engine;
        paths->append(path);
        if (info->compatibility != QLatin1String("ok")) {
            *error = ErrorCode::ModelIncompatible;
            return false;
        }
        const auto candidate = m_registry->engine(engineId);
        if (candidate && !candidate->modelFormats.isEmpty()
            && !candidate->modelFormats.contains(info->format)) {
            *error = ErrorCode::ModelIncompatible;
            return false;
        }
    }

    const auto resolved = m_registry->engine(engineId);
    if (!resolved || !resolved->installed) {
        *error = ErrorCode::RuntimeMissing;
        return false;
    }
    if (resolved->verified && !resolved->capabilities.contains(capability)) {
        *error = ErrorCode::RuntimeMissing;
        return false;
    }
    *engine = *resolved;
    return true;
}

void AiController::submitRequest(const QString &key, JobRequest request,
                                 quint64 attempt, quint64 generation,
                                 quint64 chargeId)
{
    const auto fail = [this, key, attempt, generation](ErrorCode error) {
        if (attemptCurrent(key, attempt, generation))
            finishWithError(key, error);
    };
    bool handedOff = false;
    const auto settle = qScopeGuard([this, &request, &handedOff, chargeId] {
        if (!handedOff) {
            request.payload.clear();
            releasePreparedCharge(chargeId);
            drainDescriptors();
            drainModelAdmissions();
        }
    });
    if (!attemptCurrent(key, attempt, generation))
        return;
    if (m_admissionBlocked)
        return;
    auto pendingIt = m_pending.find(key);
    if (pendingIt != m_pending.end() && sourceStale(pendingIt->scope)) {
        finishWithError(key, ErrorCode::SourceChanged);
        return;
    }
    if (pendingIt == m_pending.end())
        return;

    if (request.source.accountId.isEmpty())
        request.source.accountId = m_accountId;
    if ((request.source.sessionGeneration != 0
         && request.source.sessionGeneration != generation)
        || request.origin == WorkOrigin::ModelDownload) {
        fail(ErrorCode::SourceUnavailable);
        return;
    }

    EngineInfo engine;
    QStringList paths;
    QStringList ids;
    ErrorCode error = ErrorCode::None;
    if (!resolveModels(request, &engine, &paths, &ids, &error)) {
        fail(error);
        return;
    }
    pendingIt = m_pending.find(key);
    if (pendingIt != m_pending.end()) {
        pendingIt->modelIds = ids;
        if (request.capability == Capability::Translation) {
            pendingIt->translationLanguages = {
                { QStringLiteral("source"), request.params.value(QStringLiteral("source")).toString() },
                { QStringLiteral("target"), request.params.value(QStringLiteral("target")).toString() },
            };
        }
    }
    handedOff = true;
    ensureEngineVerified(
        engine.id, request.capability,
        [this, key, request = std::move(request), attempt, generation, paths, ids,
         chargeId, fail](std::optional<EngineInfo> verified) mutable {
            const auto settle = qScopeGuard([this, &request, chargeId] {
                request.payload.clear();
                releasePreparedCharge(chargeId);
                drainDescriptors();
                drainModelAdmissions();
            });
            if (!attemptCurrent(key, attempt, generation))
                return;
            if (!m_settings->enabled()
                || !m_settings->capabilityEnabled(request.capability)) {
                fail(ErrorCode::FeatureDisabled);
                return;
            }
            if (!verified) {
                fail(ErrorCode::RuntimeMissing);
                return;
            }
            ErrorCode modelError = ErrorCode::None;
            if (!modelsCompatible(ids, request.capability, verified->id,
                                  &modelError)) {
                fail(modelError);
                return;
            }
            if (m_jobs->queuedCount(request.capability) >= 4) {
                fail(ErrorCode::Busy);
                return;
            }

            request.source.sessionGeneration = generation;
            const auto scoped = m_pending.constFind(key);
            if (scoped != m_pending.constEnd() && scoped->scope.isValid()) {
                request.source.accountId = scoped->scope.accountId;
                request.source.roomId = scoped->scope.roomId;
                request.source.threadRootId = scoped->scope.threadRootId;
                request.source.paneId = scoped->scope.paneId;
            }
            if (!m_accountId.isEmpty() && request.source.accountId != m_accountId) {
                fail(ErrorCode::SourceUnavailable);
                return;
            }
            if (request.source.eventIds.isEmpty()) {
                const auto pending = m_pending.constFind(key);
                if (pending != m_pending.constEnd())
                    request.source.eventIds = { pending->eventId };
            }
            request.params.insert(QStringLiteral("models"),
                                  QJsonArray::fromStringList(paths));

            m_resolveOverride.insert(request.capability,
                                     std::make_pair(*verified, paths.first()));
            m_earlyResults.clear();
            const QMetaObject::Connection early = connect(
                m_jobs, &AiJobManager::jobFinished, this,
                [this](const JobResult &result) {
                    m_earlyResults.insert(result.jobId, result);
                });
            const Capability capability = request.capability;
            const QString accountId = request.source.accountId;
            const quint64 jobId = m_jobs->submit(request);
            disconnect(early);
            m_resolveOverride.remove(capability);
            if (!attemptCurrent(key, attempt, generation)) {
                m_jobs->cancel(jobId);
                return;
            }

            JobIdentity identity;
            identity.key = key;
            identity.attempt = attempt;
            identity.generation = generation;
            m_jobKeys.insert(jobId, identity);

            auto pendingIt = m_pending.find(key);
            if (pendingIt != m_pending.end()) {
                pendingIt->jobId = jobId;
                pendingIt->accountId = accountId;
                pendingIt->modelIds = ids;
                pendingIt->revision = request.source.revision;
            }
            if (m_earlyResults.contains(jobId)) {
                const JobResult rejected = m_earlyResults.take(jobId);
                onJobFinished(rejected);
                return;
            }

            pendingIt = m_pending.find(key);
            if (pendingIt == m_pending.end())
                return;
            pendingIt->jobId = jobId;
            pendingIt->state = (!m_policy || m_jobs->isAdmitted(jobId))
                ? QStringLiteral("running") : QStringLiteral("queued");
            pendingIt->progress = 0;
            pendingIt->accountId = accountId;
            pendingIt->modelIds = ids;
            bump();
            Q_EMIT resultReady(jobId);
        });
}

void AiController::finishWithError(const QString &key, ErrorCode error)
{
    auto it = m_pending.find(key);
    if (it == m_pending.end())
        return;
    it->state = QStringLiteral("failed");
    it->error = error;
    it->progress = 0;
    bump();
}

void AiController::onJobFinished(const JobResult &result)
{
    const auto identity = m_jobKeys.find(result.jobId);
    if (identity == m_jobKeys.end()) {
        const auto internal = m_directInternal.find(result.jobId);
        if (internal == m_directInternal.end())
            return;
        const quint64 publicId = internal.value();
        m_directInternal.erase(internal);
        auto directIt = m_directJobs.find(publicId);
        if (directIt == m_directJobs.end())
            return;
        const DirectJob direct = directIt.value();
        m_directJobs.erase(directIt);
        if ((direct.current && !direct.current())
            || m_admissionBlocked || direct.generation != m_generation
            || result.source.sessionGeneration != m_generation
            || (!m_accountId.isEmpty()
                && result.source.accountId != m_accountId)
            || !m_settings->enabled()
            || !m_settings->capabilityEnabled(direct.capability))
            return;
        JobResult stored = result;
        stored.jobId = publicId;
        stored.capability = direct.capability;
        if (stored.error == ErrorCode::None
            && !validateSource(direct.source, direct.capability)) {
            stored.error = ErrorCode::SourceChanged;
            stored.text.clear();
            stored.segments.clear();
            stored.language.clear();
        }
        if (stored.source.roomId.isEmpty())
            stored.source.roomId = direct.source.roomId;
        if (stored.source.eventIds.isEmpty())
            stored.source.eventIds = direct.source.eventIds;
        if (stored.engineId.isEmpty())
            stored.engineId = direct.engineId;
        if (stored.modelId.isEmpty() && !direct.modelIds.isEmpty())
            stored.modelId = direct.modelIds.first();
        finishDirectJob(stored, direct.origin);
        return;
    }

    const JobIdentity job = identity.value();
    m_jobKeys.erase(identity);
    if (m_admissionBlocked || job.generation != m_generation
        || result.source.sessionGeneration != m_generation
        || (!m_accountId.isEmpty()
            && result.source.accountId != m_accountId)
        || !attemptCurrent(job.key, job.attempt, job.generation))
        return;

    auto it = m_pending.find(job.key);
    if (it == m_pending.end() || it->attempt != job.attempt)
        return;
    if (sourceStale(it->scope)) {
        m_pending.erase(it);
        bump();
        return;
    }
    if (m_sourceRevision && !it->revision.isEmpty()
        && m_sourceRevision(it->scope, it->eventId) != it->revision) {
        m_pending.erase(it);
        bump();
        return;
    }
    it->progress = 1;
    const auto capability = capabilityFromId(it->capability);
    JobResult published = result;
    if (result.error != ErrorCode::None
        || (capability && !validateSource(result.source, *capability))) {
        it->state = QStringLiteral("failed");
        it->error = result.error != ErrorCode::None
            ? result.error : ErrorCode::SourceChanged;
        published.error = it->error;
        published.text.clear();
        published.segments.clear();
        published.language.clear();
        published.extra = QJsonObject{};
    } else {
        it->state = QStringLiteral("done");
        it->error = ErrorCode::None;
        m_results.put(result);
    }
    bump();
    if (!attemptCurrent(job.key, job.attempt, job.generation))
        return;
    Q_EMIT jobResult(published);
    Q_EMIT resultReady(result.jobId);
}

QVariantMap AiController::result(const QString &eventId,
                                 const QString &capability) const
{
    return resultForView(eventId, capability, QString());
}

QString AiController::pendingKeyFor(const QString &eventId,
                                    const QString &capability,
                                    const QString &viewRootId,
                                    const QString &paneId) const
{
    QString match;
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        if (it->eventId != eventId || it->capability != capability)
            continue;
        if ((!viewRootId.isEmpty() || !paneId.isEmpty())
            && it->scope.threadRootId != viewRootId)
            continue;
        if (!paneId.isEmpty() && it->scope.paneId != paneId)
            continue;
        if (!match.isEmpty())
            return {};
        match = it.key();
    }
    return match;
}

QVariantMap AiController::resultForView(const QString &eventId,
                                        const QString &capability,
                                        const QString &viewRootId) const
{
    QVariantMap map;
    map.insert(QStringLiteral("state"), QStringLiteral("none"));
    map.insert(QStringLiteral("progress"), 0.0);
    map.insert(QStringLiteral("jobId"), 0);

    QString key = pendingKeyFor(eventId, capability, viewRootId);
    auto it = key.isEmpty() ? m_pending.constEnd() : m_pending.constFind(key);
    if (it == m_pending.constEnd())
        return map;

    map.insert(QStringLiteral("state"), it->state);
    map.insert(QStringLiteral("progress"), it->progress);
    map.insert(QStringLiteral("jobId"), QVariant::fromValue(it->jobId));
    if (!it->translationLanguages.isEmpty())
        map.insert(QStringLiteral("params"), it->translationLanguages);

    const auto capabilityValue = capabilityFromId(capability);
    if (!capabilityValue)
        return map;
    if (it->state == QLatin1String("failed")) {
        map.insert(QStringLiteral("errorId"), errorId(it->error));
        map.insert(QStringLiteral("errorText"),
                   errorText(it->error, *capabilityValue));
        return map;
    }
    if (it->state != QLatin1String("done"))
        return map;

    const auto stored = m_results.get(
        it->accountId, it->roomId, {eventId}, *capabilityValue, {},
        viewRootId.isEmpty() ? it->scope.threadRootId : viewRootId,
        it->scope.paneId);
    if (!stored) {
        map.insert(QStringLiteral("state"), QStringLiteral("none"));
        return map;
    }
    map.insert(QStringLiteral("text"), stored->text);
    map.insert(QStringLiteral("language"), stored->language);
    map.insert(QStringLiteral("confidence"), stored->confidence);
    map.insert(QStringLiteral("engineLabel"), engineLabelFor(*stored));
    if (const auto model = m_models->model(stored->modelId))
        map.insert(QStringLiteral("modelName"), model->displayName);
    map.insert(QStringLiteral("extra"), stored->extra.toVariantMap());
    map.insert(QStringLiteral("errorId"), errorId(stored->error));
    QVariantList segments;
    for (const Segment &segment : stored->segments) {
        QVariantMap entry;
        entry.insert(QStringLiteral("startMs"), segment.startMs);
        entry.insert(QStringLiteral("endMs"), segment.endMs);
        entry.insert(QStringLiteral("text"), segment.text);
        entry.insert(QStringLiteral("uncertain"), isUncertain(segment));
        segments.append(entry);
    }
    map.insert(QStringLiteral("segments"), segments);
    return map;
}

QVariantMap AiController::resultForPane(const QString &paneId,
                                          const QString &eventId,
                                          const QString &capability,
                                          const QString &viewRootId) const
{
    QVariantMap map;
    map.insert(QStringLiteral("state"), QStringLiteral("none"));
    map.insert(QStringLiteral("progress"), 0.0);
    map.insert(QStringLiteral("jobId"), 0);
    const QString key = pendingKeyFor(eventId, capability, viewRootId, paneId);
    const auto it = key.isEmpty() ? m_pending.constEnd() : m_pending.constFind(key);
    if (it == m_pending.constEnd())
        return map;
    map.insert(QStringLiteral("state"), it->state);
    map.insert(QStringLiteral("progress"), it->progress);
    map.insert(QStringLiteral("jobId"), QVariant::fromValue(it->jobId));
    if (!it->translationLanguages.isEmpty())
        map.insert(QStringLiteral("params"), it->translationLanguages);
    const auto capabilityValue = capabilityFromId(capability);
    if (!capabilityValue)
        return map;
    if (it->state == QLatin1String("failed")) {
        map.insert(QStringLiteral("errorId"), errorId(it->error));
        map.insert(QStringLiteral("errorText"),
                   errorText(it->error, *capabilityValue));
        return map;
    }
    if (it->state != QLatin1String("done"))
        return map;
    const auto stored = m_results.get(
        it->accountId, it->roomId, {eventId}, *capabilityValue, {},
        viewRootId.isEmpty() ? it->scope.threadRootId : viewRootId,
        it->scope.paneId);
    if (!stored) {
        map.insert(QStringLiteral("state"), QStringLiteral("none"));
        return map;
    }
    map.insert(QStringLiteral("text"), stored->text);
    map.insert(QStringLiteral("language"), stored->language);
    map.insert(QStringLiteral("confidence"), stored->confidence);
    map.insert(QStringLiteral("engineLabel"), engineLabelFor(*stored));
    if (const auto model = m_models->model(stored->modelId))
        map.insert(QStringLiteral("modelName"), model->displayName);
    map.insert(QStringLiteral("extra"), stored->extra.toVariantMap());
    map.insert(QStringLiteral("errorId"), errorId(stored->error));
    QVariantList segments;
    for (const Segment &segment : stored->segments) {
        QVariantMap entry;
        entry.insert(QStringLiteral("startMs"), segment.startMs);
        entry.insert(QStringLiteral("endMs"), segment.endMs);
        entry.insert(QStringLiteral("text"), segment.text);
        entry.insert(QStringLiteral("uncertain"), isUncertain(segment));
        segments.append(entry);
    }
    map.insert(QStringLiteral("segments"), segments);
    return map;
}

void AiController::cancel(quint64 jobId)
{
    const auto directInternal = m_directInternal.find(jobId);
    if (directInternal != m_directInternal.end()) {
        const quint64 publicId = directInternal.value();
        m_directInternal.erase(directInternal);
        const auto direct = m_directJobs.find(publicId);
        if (direct != m_directJobs.end()) {
            if (direct->internalJobId != 0)
                m_jobs->cancel(direct->internalJobId);
            m_directJobs.remove(publicId);
        }
        return;
    }
    const auto direct = m_directJobs.find(jobId);
    if (direct != m_directJobs.end()) {
        if (direct->internalJobId != 0)
            m_jobs->cancel(direct->internalJobId);
        m_directJobs.remove(jobId);
        return;
    }

    const auto identity = m_jobKeys.find(jobId);
    if (identity == m_jobKeys.end()) {
        m_jobs->cancel(jobId);
        return;
    }
    const JobIdentity job = identity.value();
    m_jobKeys.erase(identity);
    auto it = m_pending.find(job.key);
    if (it != m_pending.end() && it->attempt == job.attempt) {
        it->state = QStringLiteral("failed");
        it->error = ErrorCode::Cancelled;
        it->progress = 0;
        it->attempt = 0;
        bump();
    }
    m_jobs->cancel(jobId);
}

void AiController::cancelEvent(const QString &eventId, const QString &capability)
{
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        PrepareDescriptor &descriptor = m_descriptors[i];
        if (descriptor.eventId != eventId
            || descriptor.capability != capability)
            continue;
        if (descriptor.admissionId != 0
            && descriptor.admissionId == m_preparingAdmissionId) {
            descriptor.canceled = true;
        } else {
            releaseDescriptorReservation(descriptor);
            m_descriptors.removeAt(i);
        }
    }
    QList<quint64> cancel;
    const QStringList keys = m_pending.keys();
    for (const QString &key : keys) {
        auto it = m_pending.find(key);
        if (it == m_pending.end() || it->eventId != eventId
            || it->capability != capability)
            continue;
        for (auto job = m_jobKeys.begin(); job != m_jobKeys.end();) {
            if (job->key == key)
                job = m_jobKeys.erase(job);
            else
                ++job;
        }
        if (it->jobId != 0)
            cancel.append(it->jobId);
        removeStoredResult(*it);
        m_pending.erase(it);
    }
    for (const quint64 jobId : cancel)
        m_jobs->cancel(jobId);
    Q_EMIT resultReady(0);
    bump();
}

void AiController::discard(const QString &eventId, const QString &capability)
{
    discardForView(eventId, capability, QString());
}

void AiController::discardForView(const QString &eventId,
                                  const QString &capability,
                                  const QString &viewRootId)
{
    discardForPane(QString(), eventId, capability, viewRootId);
}

void AiController::discardForPane(const QString &paneId,
                                  const QString &eventId,
                                  const QString &capability,
                                  const QString &viewRootId)
{
    const QString key = pendingKeyFor(eventId, capability, viewRootId, paneId);
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        PrepareDescriptor &descriptor = m_descriptors[i];
        if (descriptor.key != key)
            continue;
        if (descriptor.admissionId != 0
            && descriptor.admissionId == m_preparingAdmissionId) {
            descriptor.canceled = true;
        } else {
            releaseDescriptorReservation(descriptor);
            m_descriptors.removeAt(i);
        }
    }
    auto it = key.isEmpty() ? m_pending.end() : m_pending.find(key);
    if (it == m_pending.end())
        return;
    const PendingResult discarded = *it;
    for (auto job = m_jobKeys.begin(); job != m_jobKeys.end();) {
        if (job->key == key)
            job = m_jobKeys.erase(job);
        else
            ++job;
    }
    removeStoredResult(discarded);
    m_pending.erase(it);
    if (discarded.jobId != 0)
        m_jobs->cancel(discarded.jobId);
    const SourceScope &scope = discarded.scope;
    const bool sourceStillUsed = std::any_of(
        m_pending.cbegin(), m_pending.cend(), [&](const PendingResult &other) {
            return other.eventId == eventId && other.roomId == discarded.roomId
                && other.scope.paneId == scope.paneId
                && other.scope.threadRootId == scope.threadRootId;
        });
    if (!sourceStillUsed)
        Q_EMIT operationDiscarded(scope.paneId, scope.threadRootId, discarded.roomId, eventId);
    Q_EMIT resultReady(0);
    bump();
}

void AiController::removeStoredResult(const PendingResult &pending)
{
    if (const auto capability = capabilityFromId(pending.capability)) {
        m_results.removeEventViewCapability(
            pending.accountId, pending.roomId, pending.eventId, *capability,
            pending.scope.threadRootId, pending.scope.paneId);
    }
}

void AiController::retry(const QString &eventId, const QString &capability)
{
    retryForView(eventId, capability, QString());
}

void AiController::retryForView(const QString &eventId,
                                const QString &capability,
                                const QString &viewRootId)
{
    retryForPane(QString(), eventId, capability, viewRootId);
}

void AiController::retryForPane(const QString &paneId,
                                const QString &eventId,
                                const QString &capability,
                                const QString &viewRootId)
{
    if (m_admissionBlocked)
        return;
    const QString key = pendingKeyFor(eventId, capability, viewRootId, paneId);
    const auto it = key.isEmpty() ? m_pending.constEnd() : m_pending.constFind(key);
    if (it == m_pending.constEnd())
        return;
    const QString room = it->roomId;
    const QString cap = it->capability;
    const QVariantMap params = it->params;
    const SourceScope scope = it->scope;
    const WorkOrigin origin = it->origin;
    startForEvent(scope.paneId, scope.threadRootId, cap, room, eventId, params,
                  scope.isValid() ? &scope : nullptr, origin);
}

quint64 AiController::submit(JobRequest request)
{
    return submitInternal(std::move(request), {});
}

quint64 AiController::submitCallCaptions(JobRequest metadata, qint64 maxBytes,
                                        std::function<ErrorCode(QByteArray &)> fill,
                                        std::function<bool()> current)
{
    if (!metadata.payload.isEmpty() || metadata.capability != Capability::Transcription
        || !fill || !current || !current() || maxBytes <= 0
        || maxBytes > ResourcePolicy::kAiPreparedByteBudget)
        return 0;
    metadata.origin = WorkOrigin::CallCaptions;
    auto deferred = std::make_shared<DeferredAiInput>();
    deferred->maxBytes = maxBytes;
    deferred->fill = std::move(fill);
    deferred->current = std::move(current);
    return submitInternal(std::move(metadata), std::move(deferred));
}

quint64 AiController::submitInternal(JobRequest request,
                                     std::shared_ptr<DeferredAiInput> deferred)
{
    if (m_retiring || m_admissionBlocked
        || (m_policy && m_accountId.isEmpty())
        || !m_settings->enabled()
        || !m_settings->capabilityEnabled(request.capability))
        return 0;
    if (request.capability == Capability::Dictation) {
        if (request.origin == WorkOrigin::CallCaptions
            || request.origin == WorkOrigin::ModelDownload)
            return 0;
        request.origin = WorkOrigin::Dictation;
    } else if (request.origin == WorkOrigin::CallCaptions && !deferred) {
        return 0;
    }
    m_jobRequested = true;
    refreshRegistry();

    EngineInfo engine;
    QStringList paths;
    QStringList ids;
    ErrorCode error = ErrorCode::None;
    const quint64 publicId = ++m_nextDirectId;
    if (request.source.accountId.isEmpty())
        request.source.accountId = m_accountId;
    if (request.origin == WorkOrigin::ModelDownload
        || (!m_accountId.isEmpty()
            && request.source.accountId != m_accountId)
        || (request.source.sessionGeneration != 0
            && request.source.sessionGeneration != m_generation)) {
        JobResult refused;
        refused.jobId = publicId;
        refused.capability = request.capability;
        refused.error = ErrorCode::SourceUnavailable;
        refused.source = request.source;
        finishDirectJob(refused, request.origin);
        return publicId;
    }
    if (!resolveModels(request, &engine, &paths, &ids, &error)) {
        JobResult refused;
        refused.jobId = publicId;
        refused.capability = request.capability;
        refused.error = error;
        refused.source = request.source;
        finishDirectJob(refused, request.origin);
        return publicId;
    }

    if (!deferred && m_policy && request.origin == WorkOrigin::CallCaptions
        && request.payload.size() <= ResourcePolicy::kAiPreparedByteBudget
        && preparedBudgetBlocked(request.payload.size())) {
        // An eager caller cannot keep PCM while the old holder settles. Request
        // the handoff anyway, then require a fresh submission after release.
        deferred = std::make_shared<DeferredAiInput>();
        deferred->maxBytes = request.payload.size();
        deferred->current = [] { return true; };
        deferred->fill = [](QByteArray &) { return ErrorCode::Busy; };
        request.payload.clear();
    }
    if (!deferred && m_policy && preparedBudgetBlocked(request.payload.size())) {
        JobResult refused;
        refused.jobId = publicId;
        refused.capability = request.capability;
        refused.source = request.source;
        refused.error = request.payload.size() > ResourcePolicy::kAiPreparedByteBudget
            ? ErrorCode::InputTooLarge : ErrorCode::Busy;
        if (refused.error == ErrorCode::Busy) {
            refused.extra.insert(QStringLiteral("admissionReason"),
                                 aiAdmissionReasonId(AiAdmissionReason::PreparedByteBudget));
            refused.extra.insert(QStringLiteral("requiresRetry"), true);
        }
        finishDirectJob(refused, request.origin);
        return publicId;
    }
    const quint64 chargeId = deferred ? 0
        : retainPreparedCharge(request.payload.size(), m_generation);

    DirectJob direct;
    direct.origin = request.origin;
    direct.capability = request.capability;
    direct.source = request.source;
    direct.engineId = engine.id;
    direct.modelIds = ids;
    direct.generation = m_generation;
    if (deferred) {
        deferred->current = [this, generation = m_generation,
                             current = std::move(deferred->current)] {
            return !m_retiring && generation == m_generation && current();
        };
        direct.current = deferred->current;
        deferred->budgetAvailable = [this] { return !preparedBudgetBlocked(0); };
    }
    m_directJobs.insert(publicId, direct);

    request.source.sessionGeneration = m_generation;
    const quint64 generation = m_generation;
    const Capability capability = request.capability;
    ensureEngineVerified(
        engine.id, capability,
        [this, publicId, request = std::move(request), generation, paths, chargeId,
         deferred = std::move(deferred)](
            std::optional<EngineInfo> verified) mutable {
            const auto settle = qScopeGuard([this, &request, chargeId] {
                request.payload.clear();
                releasePreparedCharge(chargeId);
                drainDescriptors();
                drainModelAdmissions();
            });
            auto directIt = m_directJobs.find(publicId);
            if (directIt == m_directJobs.end())
                return;
            if ((directIt->current && !directIt->current())
                || directIt->generation != m_generation
                || generation != m_generation
                || (!m_accountId.isEmpty()
                    && directIt->source.accountId != m_accountId)
                || !m_settings->enabled()
                || !m_settings->capabilityEnabled(directIt->capability)) {
                m_directJobs.erase(directIt);
                return;
            }
            if (!verified) {
                JobResult failed;
                failed.jobId = publicId;
                failed.capability = directIt->capability;
                failed.error = ErrorCode::RuntimeMissing;
                failed.source = directIt->source;
                const WorkOrigin origin = directIt->origin;
                m_directJobs.erase(directIt);
                finishDirectJob(failed, origin);
                return;
            }
            ErrorCode modelError = ErrorCode::None;
            if (!modelsCompatible(directIt->modelIds, directIt->capability,
                                  verified->id, &modelError)) {
                JobResult failed;
                failed.jobId = publicId;
                failed.capability = directIt->capability;
                failed.error = modelError;
                failed.source = directIt->source;
                const WorkOrigin origin = directIt->origin;
                m_directJobs.erase(directIt);
                finishDirectJob(failed, origin);
                return;
            }
            if (m_jobs->queuedCount(request.capability) >= 4) {
                JobResult failed;
                failed.jobId = publicId;
                failed.capability = directIt->capability;
                failed.error = ErrorCode::Busy;
                failed.source = directIt->source;
                const WorkOrigin origin = directIt->origin;
                m_directJobs.erase(directIt);
                finishDirectJob(failed, origin);
                return;
            }

            request.params.insert(QStringLiteral("models"),
                                  QJsonArray::fromStringList(paths));
            m_resolveOverride.insert(request.capability,
                                     std::make_pair(*verified, paths.first()));
            m_earlyResults.clear();
            const QMetaObject::Connection early = connect(
                m_jobs, &AiJobManager::jobFinished, this,
                [this](const JobResult &result) {
                    m_earlyResults.insert(result.jobId, result);
                });
            const Capability capability = request.capability;
            const quint64 jobId = m_jobs->submit(request, std::move(deferred));
            disconnect(early);
            m_resolveOverride.remove(capability);

            directIt = m_directJobs.find(publicId);
            if (directIt == m_directJobs.end()) {
                if (jobId != 0)
                    m_jobs->cancel(jobId);
                return;
            }
            directIt->internalJobId = jobId;
            m_directInternal.insert(jobId, publicId);
            if (m_earlyResults.contains(jobId)) {
                const JobResult rejected = m_earlyResults.take(jobId);
                onJobFinished(rejected);
            } else if (isSubmissionAdmitted(publicId)) {
                Q_EMIT submissionAdmitted(publicId);
            }
        });
    return publicId;
}

bool AiController::isSubmissionAdmitted(quint64 publicId) const
{
    const auto direct = m_directJobs.constFind(publicId);
    return direct != m_directJobs.constEnd() && direct->generation == m_generation
        && (!direct->current || direct->current())
        && m_jobs->isAdmitted(direct->internalJobId);
}

std::optional<JobResult> AiController::submitResult(quint64 jobId) const
{
    const auto it = m_submitResults.constFind(jobId);
    if (it == m_submitResults.constEnd())
        return std::nullopt;
    return it.value();
}

QVariantMap AiController::submittedResult(quint64 jobId) const
{
    QVariantMap map;
    const auto result = submitResult(jobId);
    if (!result)
        return map;
    map.insert(QStringLiteral("state"),
               result->error == ErrorCode::None ? QStringLiteral("done")
                                                : QStringLiteral("failed"));
    map.insert(QStringLiteral("text"), result->text);
    map.insert(QStringLiteral("errorId"), errorId(result->error));
    map.insert(QStringLiteral("errorText"), errorText(result->error, result->capability));
    map.insert(QStringLiteral("language"), result->language);
    map.insert(QStringLiteral("extra"), result->extra.toVariantMap());
    return map;
}

void AiController::removeDirectJobsFor(Capability capability, bool cancel)
{
    for (auto it = m_directJobs.begin(); it != m_directJobs.end();) {
        if (it->capability != capability) {
            ++it;
            continue;
        }
        const quint64 internalJobId = it->internalJobId;
        if (internalJobId != 0)
            m_directInternal.remove(internalJobId);
        it = m_directJobs.erase(it);
        if (cancel && internalJobId != 0)
            m_jobs->cancel(internalJobId);
    }
}

void AiController::removeDirectResultsFor(Capability capability)
{
    for (auto it = m_submitResults.begin(); it != m_submitResults.end();) {
        if (it->capability == capability) {
            const quint64 id = it.key();
            m_directBytes -= resultTextBytes(it.value());
            m_directUsed.remove(id);
            it = m_submitResults.erase(it);
        } else {
            ++it;
        }
    }
}

void AiController::removeDirectJobsForSource(const QString &roomId,
                                             const QString &eventId)
{
    for (auto it = m_directJobs.begin(); it != m_directJobs.end();) {
        if (it->source.roomId != roomId
            || !it->source.eventIds.contains(eventId)) {
            ++it;
            continue;
        }
        const quint64 internalJobId = it->internalJobId;
        if (internalJobId != 0)
            m_directInternal.remove(internalJobId);
        it = m_directJobs.erase(it);
        if (internalJobId != 0)
            m_jobs->cancel(internalJobId);
    }
}

void AiController::removeDirectResultsForSource(const QString &roomId,
                                                const QString &eventId)
{
    for (auto it = m_submitResults.begin(); it != m_submitResults.end();) {
        if (it->source.roomId == roomId && it->source.eventIds.contains(eventId)) {
            const quint64 id = it.key();
            m_directBytes -= resultTextBytes(it.value());
            m_directUsed.remove(id);
            it = m_submitResults.erase(it);
        } else {
            ++it;
        }
    }
}

void AiController::clearAll()
{
    if (m_retiring)
        return;
    m_retiring = true;
    const auto finishRetirement = qScopeGuard([this] { m_retiring = false; });
    const quint64 retiredGeneration = m_generation;
    const QString retiredAccount = m_accountId;
    ++m_generation;
    if (m_dictation) {
        m_dictation->interrupt(m_settings && m_settings->enabled()
                                   ? QStringLiteral("account_changed")
                                   : QStringLiteral("capability_disabled"));
    }
    // A retiring preparer keeps its lease until its callback settles.
    for (const PrepareDescriptor &descriptor : m_descriptors) {
        if (descriptor.admissionId != m_preparingAdmissionId)
            releaseDescriptorReservation(descriptor);
    }
    m_descriptors.clear();
    const QStringList models = m_modelAdmissions.keys();
    for (const QString &id : models) {
        auto it = m_modelAdmissions.find(id);
        if (it != m_modelAdmissions.end()) {
            it->state = QStringLiteral("paused");
            it->reason = QStringLiteral("account_changed");
            it->requiresRetry = true;
        }
        m_models->cancelDownload(id);
        releaseModelAdmission(id);
    }
    m_modelProgress.clear();
    m_pendingModelChoices.clear();
    m_downloadErrors.clear();
    m_pending.clear();
    m_jobKeys.clear();
    m_results.clearAll();
    if (m_jobs)
        m_jobs->cancelAll();
    if (m_policy && !retiredAccount.isEmpty())
        m_policy->retireAiSession(retiredAccount, retiredGeneration);
    m_directJobs.clear();
    m_directInternal.clear();
    m_submitResults.clear();
    m_directUsed.clear();
    m_directBytes = 0;
    m_earlyResults.clear();
    if (m_ownedRuntimes)
        m_ownedRuntimes->shutdownAll();
    bump();
}

void AiController::accountChanged()
{
    clearAll();
}

void AiController::invalidateSource(const QString &roomId, const QString &eventId,
                                    bool redacted)
{
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        PrepareDescriptor &descriptor = m_descriptors[i];
        if (descriptor.roomId == roomId && descriptor.eventId == eventId) {
            if (descriptor.admissionId != 0
                && descriptor.admissionId == m_preparingAdmissionId) {
                descriptor.canceled = true;
                continue;
            }
            releaseDescriptorReservation(descriptor);
            m_descriptors.removeAt(i);
        }
    }
    removeDirectJobsForSource(roomId, eventId);
    removeDirectResultsForSource(roomId, eventId);

    const QStringList keys = m_pending.keys();
    QList<quint64> cancel;
    for (const QString &key : keys) {
        auto it = m_pending.find(key);
        if (it == m_pending.end() || it->roomId != roomId
            || it->eventId != eventId)
            continue;
        if (it->jobId != 0)
            cancel.append(it->jobId);
        for (auto job = m_jobKeys.begin(); job != m_jobKeys.end();) {
            if (job->key == key)
                job = m_jobKeys.erase(job);
            else
                ++job;
        }
        if (redacted) {
            m_pending.erase(it);
        } else {
            it->state = QStringLiteral("failed");
            it->error = ErrorCode::SourceChanged;
            it->attempt = 0;
            it->jobId = 0;
        }
    }
    m_results.removeEvent(roomId, eventId);
    for (const quint64 jobId : cancel)
        m_jobs->cancel(jobId);
    // Jobs submitted directly through submit() have no pending entry.
    m_jobs->invalidateEvent(roomId, eventId);
    bump();
}

void AiController::setSourceResolver(SourceCapture capture,
                                     SourceIsCurrent isCurrent)
{
    m_captureSource = std::move(capture);
    m_sourceIsCurrent = std::move(isCurrent);
}

void AiController::setSourceRevision(SourceRevision revision)
{
    m_sourceRevision = std::move(revision);
}

void AiController::setAdmissionBlocked(bool blocked)
{
    m_admissionBlocked = blocked;
}

bool AiController::sourceStale(const SourceScope &scope) const
{
    return scope.isValid() && m_sourceIsCurrent && !m_sourceIsCurrent(scope);
}

void AiController::revalidateSources()
{
    if (!m_sourceIsCurrent)
        return;
    bool changed = false;
    QList<quint64> cancel;
    const QStringList keys = m_pending.keys();
    for (const QString &key : keys) {
        auto it = m_pending.find(key);
        if (it == m_pending.end() || !it->scope.isValid())
            continue;
        if (m_sourceIsCurrent(it->scope))
            continue;
        if (it->jobId != 0) {
            cancel.append(it->jobId);
            m_jobKeys.remove(it->jobId);
        }
        removeStoredResult(*it);
        m_pending.erase(it);
        changed = true;
    }
    // Cancel after the slot is gone so a synchronous Cancelled result is
    // ignored instead of touching the erased entry.
    for (const quint64 jobId : cancel)
        m_jobs->cancel(jobId);
    if (changed)
        bump();
}

void AiController::invalidateRoom(const QString &roomId)
{
    if (roomId.isEmpty())
        return;
    QList<quint64> cancel;
    const QStringList keys = m_pending.keys();
    for (const QString &key : keys) {
        auto it = m_pending.find(key);
        if (it == m_pending.end() || it->roomId != roomId)
            continue;
        if (it->jobId != 0) {
            cancel.append(it->jobId);
            m_jobKeys.remove(it->jobId);
        }
        m_pending.erase(it);
    }
    m_results.removeRoom(roomId);
    for (const quint64 jobId : cancel)
        m_jobs->cancel(jobId);
    bump();
}

void AiController::bump()
{
    ++m_revision;
    Q_EMIT revisionChanged();
}

} // namespace lightning::ai
