#include "ai/AiController.h"

#include "ai/AiJobManager.h"
#include "ai/AiLog.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"
#include "app/ResourcePolicy.h"

#include <QJsonArray>
#include <QTimer>

#include <algorithm>
#include <chrono>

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

std::optional<WorkOrigin> originFromId(const QString &id)
{
    if (id == QLatin1String("user_message"))
        return WorkOrigin::UserMessage;
    if (id == QLatin1String("dictation"))
        return WorkOrigin::Dictation;
    if (id == QLatin1String("call_captions"))
        return WorkOrigin::CallCaptions;
    if (id == QLatin1String("deferrable_work"))
        return WorkOrigin::DeferrableWork;
    if (id == QLatin1String("model_download"))
        return WorkOrigin::ModelDownload;
    return std::nullopt;
}

WorkOrigin defaultOrigin(Capability capability)
{
    return capability == Capability::Dictation ? WorkOrigin::Dictation
                                               : WorkOrigin::UserMessage;
}

QString originIdFor(WorkOrigin origin)
{
    switch (origin) {
    case WorkOrigin::UserMessage:
        return QStringLiteral("user_message");
    case WorkOrigin::Dictation:
        return QStringLiteral("dictation");
    case WorkOrigin::CallCaptions:
        return QStringLiteral("call_captions");
    case WorkOrigin::DeferrableWork:
        return QStringLiteral("deferrable_work");
    case WorkOrigin::ModelDownload:
        return QStringLiteral("model_download");
    }
    return QStringLiteral("user_message");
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

} // namespace

AiController::AiController(QObject *parent, AiRuntimeFactory *runtimeFactory,
                           lightning::ResourcePolicy *policy)
    : QObject(parent)
    , m_policy(policy)
{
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
    if (m_policy) {
        m_policy->setAiEnabled(m_settings->enabled());
        connect(m_policy, &lightning::ResourcePolicy::changed, this, [this] {
            drainDescriptors();
            drainModelAdmissions();
            m_jobs->recheckAdmissions();
        });
    }
    m_models->setInUseChecker([this](const QString &id) {
        for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
            if (it->state == QLatin1String("queued")
                || it->state == QLatin1String("running")) {
                if (it->modelIds.contains(id))
                    return true;
            }
        }
        return false;
    });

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
            }
            if (!anyEnabled && m_ownedRuntimes)
                m_ownedRuntimes->shutdownAll();
            else if (m_settings->enabled())
                shutdownUnusedEngines();
        }
        if (m_settings->enabled() && m_labsVisible && !m_registryScanned)
            refreshRegistry();
        Q_EMIT settingsChanged();
        bump();
    });
    connect(m_registry, &AiEngineRegistry::enginesChanged, this, [this] { bump(); });
    connect(m_models, &AiModelManager::modelsChanged, this, [this] { bump(); });
    connect(m_models, &AiModelManager::downloadProgress, this,
            [this](const QString &id, qint64 received, qint64 total) {
                m_modelProgress.insert(id, total > 0
                        ? double(received) / double(total) : 0.0);
                bump();
            });
    connect(m_models, &AiModelManager::downloadFinished, this,
            [this](const QString &id, bool ok, const QString &, const QString &) {
                m_modelProgress.remove(id);
                auto it = m_modelAdmissions.find(id);
                if (it != m_modelAdmissions.end()) {
                    releaseModelAdmission(id);
                    if (ok || it->state != QLatin1String("paused")
                        && it->state != QLatin1String("held")) {
                        m_modelAdmissions.erase(it);
                    }
                }
                bump();
            });
    connect(m_models, &AiModelManager::importFinished, this,
            [this](const QString &, bool, const QString &, const QString &) {
                bump();
            });
    connect(m_jobs, &AiJobManager::jobFinished, this,
            [this](const JobResult &result) { onJobFinished(result); });
    connect(m_jobs, &AiJobManager::jobStarted, this, [this](quint64 jobId) {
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

AiController::~AiController() = default;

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
}

int AiController::spawnCountForTest() const
{
    return m_registry ? m_registry->spawnCountForTest() : 0;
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
    if (modelId.isEmpty())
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
    it->reason = QStringLiteral("interaction_active");
    it->requiresRetry = true;
    // v1 has no byte-range resume: the owned .part staging is removed and the
    // interrupted file set must be restarted explicitly.
    m_models->cancelModelDownload(modelId);
    releaseModelAdmission(modelId);
    m_modelProgress.remove(modelId);
    bump();
}

void AiController::drainModelAdmissions()
{
    if (!m_policy)
        return;
    const bool held = m_policy->holds() != 0;
    const QStringList ids = m_modelAdmissions.keys();
    for (const QString &id : ids) {
        auto it = m_modelAdmissions.find(id);
        if (it == m_modelAdmissions.end())
            continue;
        if (it->state == QLatin1String("downloading")) {
            if (held)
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
                it->granted = false;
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
    requestModelDownload(modelId);
}

void AiController::cancelModelDownload(const QString &modelId)
{
    releaseModelAdmission(modelId);
    m_modelAdmissions.remove(modelId);
    m_models->cancelDownload(modelId);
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
    m_jobRequested = true;
    m_models->importModel(localPath.toLocalFile(), *cap);
    bump();
}

double AiController::modelProgress(const QString &modelId) const
{
    return m_modelProgress.value(modelId, 0.0);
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
    for (const EngineInfo &engine : m_registry->allEngines()) {
        if (!used.contains(engine.id))
            m_runtimes->shutdownEngine(engine.id);
    }
}

void AiController::refreshRegistry()
{
    if (!m_settings->enabled() || !(m_labsVisible || m_jobRequested))
        return;
    m_registryScanned = true;
    m_registry->refresh();
    for (const EngineInfo &engine : m_registry->allEngines()) {
        m_registry->ensureHello(engine.id, [this](const EngineInfo &) { bump(); });
    }
}

QString AiController::availabilityFor(Capability capability) const
{
    if (!m_settings->enabled() || !m_settings->capabilityEnabled(capability))
        return QStringLiteral("disabled");
    if (!m_registryScanned) {
        m_registry->refresh();
        m_registryScanned = true;
    }
    if (!hasEngineFor(capability))
        return QStringLiteral("runtime_missing");
    if (installedFor(capability).isEmpty())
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
    for (const EngineInfo &engine : m_registry->allEngines()) {
        if (!engine.installed)
            continue;
        if (engine.capabilities.isEmpty() || engine.capabilities.contains(capability))
            return true;
        for (const CatalogEntry &entry : m_models->catalog().entries(capability)) {
            if (entry.engine == engine.id)
                return true;
        }
    }
    return false;
}

QList<ModelInfo> AiController::installedFor(Capability capability) const
{
    QList<ModelInfo> result;
    for (const ModelInfo &info : m_models->models(capability)) {
        if (info.state == ModelInfo::State::Installed)
            result.append(info);
    }
    return result;
}

std::optional<ModelInfo> AiController::selectedInfo(Capability capability) const
{
    const QList<ModelInfo> installed = installedFor(capability);
    if (installed.isEmpty())
        return std::nullopt;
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
    for (const QString &id : m_settings->selectedModels(capability)) {
        for (const ModelInfo &info : candidates) {
            if (info.id == id)
                return info;
        }
    }
    const QString single = m_settings->model(capability);
    for (const ModelInfo &info : candidates) {
        if (info.id == single)
            return info;
    }
    return candidates.first();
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
    for (const EngineInfo &engine : m_registry->allEngines()) {
        if (!engine.installed)
            continue;
        bool matches = engine.capabilities.isEmpty()
            || engine.capabilities.contains(*cap);
        if (!matches) {
            for (const CatalogEntry &entry : m_models->catalog().entries(*cap)) {
                matches = matches || entry.engine == engine.id;
            }
        }
        if (!matches)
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
    for (const ModelInfo &info : m_models->models(*cap)) {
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
    m_settings->setModel(*cap, id);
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
    const QList<ModelInfo> installed = installedFor(*cap);
    QStringList result;
    for (const QString &id : m_settings->selectedModels(*cap)) {
        for (const ModelInfo &info : installed) {
            if (info.id == id)
                result.append(id);
        }
    }
    if (result.isEmpty() && !installed.isEmpty())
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
        if (maximum == 1 && m_settings->model(*cap) == id)
            m_settings->setModel(*cap, QString());
        return true;
    }
    if (maximum == 1) {
        m_settings->setSelectedModels(*cap, { id });
        m_settings->setModel(*cap, id);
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
    const auto cap = capabilityFromId(capability);
    if (!cap || availabilityFor(*cap) != QLatin1String("ready"))
        return false;
    const auto it = m_preparers.constFind(*cap);
    return it != m_preparers.constEnd() && it.value()
        && it.value()->accepts(roomId, eventId);
}

void AiController::registerPreparer(Capability capability,
                                    std::unique_ptr<SourcePreparer> preparer)
{
    m_preparers[capability] = std::shared_ptr<SourcePreparer>(std::move(preparer));
    bump();
}

QString AiController::resultKey(const QString &eventId, const QString &capability)
{
    return eventId + QChar(0x1f) + capability;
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
    return runForEventWithOrigin(
        capability, roomId, eventId, params,
        defaultOrigin(*cap) == WorkOrigin::Dictation
            ? QStringLiteral("dictation") : QStringLiteral("user_message"));
}

quint64 AiController::runForEventWithOrigin(const QString &capability,
                                            const QString &roomId,
                                            const QString &eventId,
                                            const QVariantMap &params,
                                            const QString &origin)
{
    const auto cap = capabilityFromId(capability);
    const auto workOrigin = originFromId(origin);
    if (!cap || !workOrigin || roomId.isEmpty() || eventId.isEmpty())
        return 0;
    const auto preparer = m_preparers.constFind(*cap);
    if (preparer == m_preparers.constEnd() || !preparer.value()
        || !preparer.value()->accepts(roomId, eventId))
        return 0;

    m_jobRequested = true;
    refreshRegistry();
    if (availabilityFor(*cap) != QLatin1String("ready"))
        return 0;

    const QString key = resultKey(eventId, capability);
    const auto existing = m_pending.find(key);
    if (existing != m_pending.end() && existing->jobId != 0)
        m_jobs->cancel(existing->jobId);
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        if (m_descriptors.at(i).key == key)
            m_descriptors.removeAt(i);
    }

    PendingResult pending;
    pending.state = QStringLiteral("queued");
    pending.roomId = roomId;
    pending.eventId = eventId;
    pending.params = params;
    pending.capability = capability;
    pending.attempt = ++m_nextAttempt;
    pending.origin = *workOrigin;
    m_pending.insert(key, pending);
    bump();

    PrepareDescriptor descriptor;
    descriptor.key = key;
    descriptor.capability = capability;
    descriptor.roomId = roomId;
    descriptor.eventId = eventId;
    descriptor.params = params;
    descriptor.attempt = pending.attempt;
    descriptor.generation = m_generation;
    descriptor.origin = *workOrigin;

    if (!m_policy || m_accountId.isEmpty()) {
        startPreparation(descriptor);
        return 0;
    }

    descriptor.admissionId = ++m_nextDescriptorId;
    AiWorkRequest request;
    request.origin = *workOrigin;
    request.accountId = m_accountId;
    request.sessionGeneration = m_generation;
    request.jobId = descriptor.admissionId;
    const AiAdmission decision = m_policy->requestAiWork(request, nowMs());
    if (decision.state == AiAdmissionState::Admit) {
        m_policy->releaseAiWork(descriptor.admissionId, m_accountId,
                                m_generation, nowMs());
        startPreparation(descriptor);
        return 0;
    }
    if (decision.state == AiAdmissionState::Hold) {
        m_descriptors.append(descriptor);
        return 0;
    }
    finishWithError(key, refusalFor(decision.reason));
    return 0;
}

void AiController::drainDescriptors()
{
    if (!m_policy || m_descriptors.isEmpty())
        return;
    const QList<PrepareDescriptor> descriptors = m_descriptors;
    const auto removeDescriptor = [this](quint64 admissionId) {
        for (int i = m_descriptors.size() - 1; i >= 0; --i) {
            if (m_descriptors.at(i).admissionId == admissionId)
                m_descriptors.removeAt(i);
        }
    };
    for (const PrepareDescriptor &descriptor : descriptors) {
        if (!attemptCurrent(descriptor.key, descriptor.attempt,
                            descriptor.generation)) {
            removeDescriptor(descriptor.admissionId);
            continue;
        }
        AiWorkRequest request;
        request.origin = descriptor.origin;
        request.accountId = m_accountId;
        request.sessionGeneration = descriptor.generation;
        request.jobId = descriptor.admissionId;
        const AiAdmission decision = m_policy->requestAiWork(request, nowMs());
        if (decision.state == AiAdmissionState::Admit) {
            m_policy->releaseAiWork(descriptor.admissionId, m_accountId,
                                    descriptor.generation, nowMs());
            removeDescriptor(descriptor.admissionId);
            startPreparation(descriptor);
        } else if (decision.state == AiAdmissionState::Busy) {
            removeDescriptor(descriptor.admissionId);
            finishWithError(descriptor.key, refusalFor(decision.reason));
        }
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
    const QString room = descriptor.roomId;
    const QString event = descriptor.eventId;
    const quint64 generation = descriptor.generation;
    const quint64 attempt = descriptor.attempt;
    const WorkOrigin origin = descriptor.origin;
    preparer.value()->prepare(
        room, event, descriptor.params,
        [this, key, room, event, generation, attempt, origin](
            std::optional<JobRequest> request, ErrorCode error) {
            if (!attemptCurrent(key, attempt, generation))
                return;
            if (!request || error != ErrorCode::None) {
                finishWithError(key, error == ErrorCode::None
                                        ? ErrorCode::SourceUnavailable
                                        : error);
                return;
            }
            request->origin = origin;
            request->source.roomId = request->source.roomId.isEmpty()
                ? room : request->source.roomId;
            if (request->source.eventIds.isEmpty())
                request->source.eventIds = {event};
            QTimer::singleShot(0, this, [this, key, request = *request,
                                          attempt, generation] {
                if (!attemptCurrent(key, attempt, generation))
                    return;
                submitRequest(key, request, attempt, generation);
            });
        });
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
    if (!resolved->capabilities.isEmpty()
        && !resolved->capabilities.contains(capability)) {
        *error = ErrorCode::RuntimeMissing;
        return false;
    }
    *engine = *resolved;
    return true;
}

void AiController::submitRequest(const QString &key, JobRequest request,
                                 quint64 attempt, quint64 generation)
{
    if (!attemptCurrent(key, attempt, generation))
        return;
    auto pendingIt = m_pending.find(key);
    if (pendingIt == m_pending.end())
        return;

    EngineInfo engine;
    QStringList paths;
    QStringList ids;
    ErrorCode error = ErrorCode::None;
    if (!resolveModels(request, &engine, &paths, &ids, &error)) {
        finishWithError(key, error);
        return;
    }
    if (m_jobs->queuedCount(request.capability) >= 4) {
        finishWithError(key, ErrorCode::Busy);
        return;
    }

    request.source.sessionGeneration = generation;
    if (request.source.accountId.isEmpty())
        request.source.accountId = m_accountId;
    if (request.source.eventIds.isEmpty())
        request.source.eventIds = {pendingIt->eventId};
    request.params.insert(QStringLiteral("models"),
                          QJsonArray::fromStringList(paths));

    m_resolveOverride.insert(request.capability,
                             std::make_pair(engine, paths.first()));
    m_earlyResults.clear();
    const QMetaObject::Connection early = connect(
        m_jobs, &AiJobManager::jobFinished, this,
        [this](const JobResult &result) {
            m_earlyResults.insert(result.jobId, result);
        });
    const quint64 jobId = m_jobs->submit(request);
    disconnect(early);
    m_resolveOverride.remove(request.capability);

    JobIdentity identity;
    identity.key = key;
    identity.attempt = attempt;
    identity.generation = generation;
    m_jobKeys.insert(jobId, identity);

    pendingIt = m_pending.find(key);
    if (pendingIt != m_pending.end()) {
        pendingIt->jobId = jobId;
        pendingIt->accountId = request.source.accountId;
        pendingIt->modelIds = ids;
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
    pendingIt->state = m_jobs->isAdmitted(jobId)
        ? QStringLiteral("running") : QStringLiteral("queued");
    pendingIt->progress = 0;
    pendingIt->accountId = request.source.accountId;
    pendingIt->modelIds = ids;
    bump();
    Q_EMIT resultReady(jobId);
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
        const auto submit = m_submitJobs.find(result.jobId);
        if (submit == m_submitJobs.end())
            return;
        const bool current = submit.value() == m_generation;
        m_submitJobs.erase(submit);
        if (current && result.source.sessionGeneration == m_generation) {
            m_submitResults.insert(result.jobId, result);
            Q_EMIT resultReady(result.jobId);
        }
        return;
    }

    const JobIdentity job = identity.value();
    m_jobKeys.erase(identity);
    if (job.generation != m_generation
        || result.source.sessionGeneration != m_generation
        || !attemptCurrent(job.key, job.attempt, job.generation))
        return;

    auto it = m_pending.find(job.key);
    if (it == m_pending.end() || it->attempt != job.attempt)
        return;
    it->progress = 1;
    if (result.error != ErrorCode::None) {
        it->state = QStringLiteral("failed");
        it->error = result.error;
    } else {
        it->state = QStringLiteral("done");
        it->error = ErrorCode::None;
        m_results.put(result);
    }
    bump();
    Q_EMIT resultReady(result.jobId);
}

QVariantMap AiController::result(const QString &eventId,
                                 const QString &capability) const
{
    QVariantMap map;
    map.insert(QStringLiteral("state"), QStringLiteral("none"));
    map.insert(QStringLiteral("progress"), 0.0);
    map.insert(QStringLiteral("jobId"), 0);

    auto it = m_pending.constFind(resultKey(eventId, capability));
    if (it == m_pending.constEnd())
        return map;

    map.insert(QStringLiteral("state"), it->state);
    map.insert(QStringLiteral("progress"), it->progress);
    map.insert(QStringLiteral("jobId"), QVariant::fromValue(it->jobId));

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

    const auto stored = m_results.get(it->accountId, it->roomId, {eventId},
                                      *capabilityValue);
    if (!stored) {
        map.insert(QStringLiteral("state"), QStringLiteral("none"));
        return map;
    }
    map.insert(QStringLiteral("text"), stored->text);
    map.insert(QStringLiteral("language"), stored->language);
    map.insert(QStringLiteral("confidence"), stored->confidence);
    map.insert(QStringLiteral("engineLabel"), engineLabelFor(*stored));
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
    const auto submit = m_submitJobs.find(jobId);
    if (submit != m_submitJobs.end()) {
        m_submitJobs.erase(submit);
        m_jobs->cancel(jobId);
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
    const QString key = resultKey(eventId, capability);
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        if (m_descriptors.at(i).key == key)
            m_descriptors.removeAt(i);
    }
    auto it = m_pending.find(key);
    if (it == m_pending.end())
        return;
    const quint64 jobId = it->jobId;
    for (auto job = m_jobKeys.begin(); job != m_jobKeys.end();) {
        if (job->key == key)
            job = m_jobKeys.erase(job);
        else
            ++job;
    }
    const auto capabilityValue = capabilityFromId(capability);
    if (!it->roomId.isEmpty()) {
        if (capabilityValue)
            m_results.removeEventCapability(it->roomId, eventId, *capabilityValue);
        else
            m_results.removeEvent(it->roomId, eventId);
    }
    m_pending.erase(it);
    if (jobId != 0)
        m_jobs->cancel(jobId);
    Q_EMIT resultReady(0);
    bump();
}

void AiController::discard(const QString &eventId, const QString &capability)
{
    const QString key = resultKey(eventId, capability);
    for (int i = m_descriptors.size() - 1; i >= 0; --i) {
        if (m_descriptors.at(i).key == key)
            m_descriptors.removeAt(i);
    }
    auto it = m_pending.find(key);
    if (it == m_pending.end())
        return;
    const quint64 jobId = it->jobId;
    for (auto job = m_jobKeys.begin(); job != m_jobKeys.end();) {
        if (job->key == key)
            job = m_jobKeys.erase(job);
        else
            ++job;
    }
    const auto capabilityValue = capabilityFromId(capability);
    if (!it->roomId.isEmpty()) {
        if (capabilityValue)
            m_results.removeEventCapability(it->roomId, eventId, *capabilityValue);
        else
            m_results.removeEvent(it->roomId, eventId);
    }
    m_pending.erase(it);
    if (jobId != 0)
        m_jobs->cancel(jobId);
    Q_EMIT resultReady(0);
    bump();
}

void AiController::retry(const QString &eventId, const QString &capability)
{
    const QString key = resultKey(eventId, capability);
    const auto it = m_pending.constFind(key);
    if (it == m_pending.constEnd())
        return;
    const QString room = it->roomId;
    const QString cap = it->capability;
    const QVariantMap params = it->params;
    const QString origin = originIdFor(it->origin);
    const quint64 jobId = it->jobId;
    for (auto job = m_jobKeys.begin(); job != m_jobKeys.end();) {
        if (job->key == key)
            job = m_jobKeys.erase(job);
        else
            ++job;
    }
    m_pending.remove(key);
    if (jobId != 0)
        m_jobs->cancel(jobId);
    runForEventWithOrigin(cap, room, eventId, params, origin);
}

quint64 AiController::submit(JobRequest request)
{
    m_jobRequested = true;
    refreshRegistry();
    if (!m_settings->enabled()
        || !m_settings->capabilityEnabled(request.capability))
        return 0;

    EngineInfo engine;
    QStringList paths;
    QStringList ids;
    ErrorCode error = ErrorCode::None;
    if (!resolveModels(request, &engine, &paths, &ids, &error)) {
        Q_UNUSED(ids);
        const quint64 refusedId = ++m_nextRefusedId;
        JobResult refused;
        refused.jobId = refusedId;
        refused.capability = request.capability;
        refused.error = error;
        refused.source = request.source;
        m_submitResults.insert(refusedId, refused);
        Q_EMIT resultReady(refusedId);
        return refusedId;
    }

    request.source.sessionGeneration = m_generation;
    if (request.source.accountId.isEmpty())
        request.source.accountId = m_accountId;
    request.params.insert(QStringLiteral("models"),
                          QJsonArray::fromStringList(paths));
    m_resolveOverride.insert(request.capability,
                             std::make_pair(engine, paths.first()));
    m_earlyResults.clear();
    const QMetaObject::Connection early = connect(
        m_jobs, &AiJobManager::jobFinished, this,
        [this](const JobResult &result) {
            m_earlyResults.insert(result.jobId, result);
        });
    const quint64 jobId = m_jobs->submit(request);
    disconnect(early);
    m_resolveOverride.remove(request.capability);
    m_submitJobs.insert(jobId, m_generation);
    if (m_earlyResults.contains(jobId)) {
        const JobResult rejected = m_earlyResults.take(jobId);
        onJobFinished(rejected);
    }
    return jobId;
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

void AiController::clearAll()
{
    const quint64 retiredGeneration = m_generation;
    const QString retiredAccount = m_accountId;
    ++m_generation;
    m_descriptors.clear();
    const QStringList models = m_modelAdmissions.keys();
    for (const QString &id : models)
        m_models->cancelDownload(id);
    m_modelAdmissions.clear();
    m_modelProgress.clear();
    if (m_jobs)
        m_jobs->cancelAll();
    if (m_policy && !retiredAccount.isEmpty())
        m_policy->retireAiSession(retiredAccount, retiredGeneration);
    m_results.clearAll();
    m_pending.clear();
    m_jobKeys.clear();
    m_submitJobs.clear();
    m_submitResults.clear();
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
        const PrepareDescriptor &descriptor = m_descriptors.at(i);
        if (descriptor.roomId == roomId && descriptor.eventId == eventId)
            m_descriptors.removeAt(i);
    }
    m_jobs->invalidateEvent(roomId, eventId);
    m_results.removeEvent(roomId, eventId);

    const QStringList keys = m_pending.keys();
    for (const QString &key : keys) {
        auto it = m_pending.find(key);
        if (it == m_pending.end() || it->roomId != roomId
            || it->eventId != eventId)
            continue;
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
    bump();
}

void AiController::bump()
{
    ++m_revision;
    Q_EMIT revisionChanged();
}

} // namespace lightning::ai
