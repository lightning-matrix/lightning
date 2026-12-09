#include "ai/AiJobManager.h"

#include <QJsonArray>
#include <QJsonValue>

namespace lightning::ai {

AiJobManager::AiJobManager(AiRuntimeFactory *runtimes, SelectionResolver resolver,
                           QObject *parent)
    : QObject(parent)
    , m_runtimes(runtimes)
    , m_resolver(std::move(resolver))
{
}

AiJobManager::~AiJobManager() = default;

quint64 AiJobManager::submit(JobRequest request)
{
    const quint64 id = ++m_nextJobId;

    if (!m_enabled.contains(request.capability)) {
        refuse(id, request, ErrorCode::FeatureDisabled);
        return id;
    }
    if (queuedCount(request.capability) >= kMaxQueuedPerCapability) {
        refuse(id, request, ErrorCode::Busy);
        return id;
    }

    std::optional<std::pair<EngineInfo, QString>> selection;
    if (m_resolver)
        selection = m_resolver(request.capability);
    if (!selection || !selection->first.installed) {
        refuse(id, request, ErrorCode::RuntimeMissing);
        return id;
    }
    if (selection->second.isEmpty()) {
        refuse(id, request, ErrorCode::ModelMissing);
        return id;
    }

    AiRuntime *runtime = m_runtimes
        ? m_runtimes->runtimeFor(selection->first.id, selection->first.path)
        : nullptr;
    if (!runtime) {
        refuse(id, request, ErrorCode::RuntimeMissing);
        return id;
    }

    Job job;
    job.id = id;
    job.request = std::move(request);
    job.engine = selection->first;
    job.modelPath = selection->second;
    const QJsonArray models =
        job.request.params.value(QStringLiteral("models")).toArray();
    for (const QJsonValue &value : models)
        job.modelPaths.append(value.toString());
    if (job.modelPaths.isEmpty())
        job.modelPaths.append(job.modelPath);
    job.runtime = runtime;
    m_jobs.insert(id, job);
    connectRuntime(runtime);
    m_queue.append(id);
    schedule();

    return id;
}

void AiJobManager::refuse(quint64 jobId, const JobRequest &request, ErrorCode error)
{
    JobResult result;
    result.jobId = jobId;
    result.capability = request.capability;
    result.error = error;
    result.source = request.source;
    emit jobFinished(result);
}

void AiJobManager::connectRuntime(AiRuntime *runtime)
{
    if (m_connected.contains(runtime))
        return;
    m_connected.insert(runtime);

    connect(runtime, &AiRuntime::jobProgress, this,
            [this, runtime](quint64 jobId, double fraction) {
                auto it = m_jobs.find(jobId);
                if (it == m_jobs.end() || it->cancelled)
                    return;
                if (m_running.value(runtime) != jobId)
                    return;
                emit jobProgress(jobId, fraction);
            });
    connect(runtime, &AiRuntime::jobPartial, this,
            [this, runtime](quint64 jobId, const QString &text) {
                auto it = m_jobs.find(jobId);
                if (it == m_jobs.end() || it->cancelled)
                    return;
                if (m_running.value(runtime) != jobId)
                    return;
                emit jobPartial(jobId, text);
            });
    connect(runtime, &AiRuntime::loadFinished, this,
            [this, runtime](quint64 requestId, bool ok, const QString &errorId) {
                onLoadFinished(runtime, requestId, ok, errorId);
            });
    connect(runtime, &AiRuntime::jobFinished, this,
            [this, runtime](const JobResult &result) {
                onRuntimeFinished(runtime, result);
            });
    connect(runtime, &AiRuntime::exited, this,
            [this, runtime] { onRuntimeExited(runtime); });
    connect(runtime, &QObject::destroyed, this,
            [this, runtime](QObject *) { onRuntimeDestroyed(runtime); });
}

void AiJobManager::startJob(quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;
    const Job job = it.value();
    m_running.insert(job.runtime, jobId);
    job.runtime->run(jobId, job.request);
}

void AiJobManager::onLoadFinished(AiRuntime *runtime, quint64 requestId, bool ok,
                                  const QString &errorId)
{
    const auto loadIt = m_loads.find(runtime);
    if (loadIt == m_loads.end())
        return;
    if (loadIt->requestId != 0 && loadIt->requestId != requestId)
        return;
    const LoadState load = loadIt.value();
    m_loads.erase(loadIt);

    auto it = m_jobs.find(load.jobId);
    if (it == m_jobs.end() || it->cancelled || m_running.contains(runtime)) {
        schedule();
        return;
    }
    if (!ok) {
        m_loaded.remove(runtime);
        const Job job = it.value();
        m_queue.removeOne(job.id);
        m_jobs.erase(it);

        JobResult result;
        result.jobId = job.id;
        result.capability = job.request.capability;
        result.source = job.request.source;
        result.error = errorFromId(errorId).value_or(ErrorCode::EngineFailed);
        result.extra.insert(QStringLiteral("loadError"), errorId);
        emit jobFinished(result);
        schedule();
        return;
    }
    m_loaded.insert(runtime, qMakePair(load.capability, load.paths));
    schedule();
}

void AiJobManager::cancelRunning(AiRuntime *runtime, quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;
    it->cancelled = true;
    runtime->cancel(jobId);
}

void AiJobManager::onRuntimeFinished(AiRuntime *runtime, const JobResult &result)
{
    auto it = m_jobs.find(result.jobId);
    if (it == m_jobs.end() || it->runtime != runtime)
        return;

    const Job job = it.value();
    m_jobs.erase(it);
    m_queue.removeOne(result.jobId);
    if (m_running.value(runtime) == result.jobId)
        m_running.remove(runtime);

    JobResult finished = result;
    finished.jobId = job.id;
    finished.capability = job.request.capability;
    finished.source = job.request.source;
    if (finished.engineId.isEmpty())
        finished.engineId = job.engine.id;
    if (finished.engineVersion.isEmpty())
        finished.engineVersion = job.engine.version;
    if (job.cancelled) {
        finished.error = ErrorCode::Cancelled;
        finished.text.clear();
        finished.segments.clear();
        finished.language.clear();
        finished.confidence = -1;
        finished.extra = {};
    }
    emit jobFinished(finished);
    schedule();
}

void AiJobManager::onRuntimeExited(AiRuntime *runtime)
{
    if (runtime->isRunning()) {
        schedule();
        return;
    }
    m_loads.remove(runtime);
    m_loaded.remove(runtime);

    QList<quint64> lost;
    for (auto it = m_jobs.constBegin(); it != m_jobs.constEnd(); ++it) {
        if (it->runtime == runtime && m_running.value(runtime) != it->id)
            lost.append(it->id);
    }
    for (const quint64 id : lost) {
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            continue;
        const Job job = it.value();
        m_queue.removeOne(id);
        m_jobs.erase(it);

        JobResult result;
        result.jobId = job.id;
        result.capability = job.request.capability;
        result.source = job.request.source;
        result.error = ErrorCode::RuntimeCrashed;
        emit jobFinished(result);
    }
    schedule();
}

void AiJobManager::onRuntimeDestroyed(AiRuntime *runtime)
{
    m_connected.remove(runtime);
    m_loads.remove(runtime);
    m_loaded.remove(runtime);
    m_running.remove(runtime);

    QList<quint64> lost;
    for (auto it = m_jobs.constBegin(); it != m_jobs.constEnd(); ++it) {
        if (it->runtime == runtime)
            lost.append(it->id);
    }
    for (const quint64 id : lost) {
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            continue;
        const Job job = it.value();
        m_queue.removeOne(id);
        m_jobs.erase(it);

        JobResult result;
        result.jobId = job.id;
        result.capability = job.request.capability;
        result.source = job.request.source;
        result.error = ErrorCode::RuntimeCrashed;
        emit jobFinished(result);
    }
    schedule();
}

void AiJobManager::schedule()
{
    while (true) {
        int chosen = -1;

        for (int pass = 0; pass < 2 && chosen < 0; ++pass) {
            for (int i = 0; i < m_queue.size(); ++i) {
                auto it = m_jobs.find(m_queue.at(i));
                if (it == m_jobs.end()) {
                    m_queue.removeAt(i);
                    --i;
                    continue;
                }
                if (pass == 0 && it->request.capability != Capability::Dictation)
                    continue;
                if (it->cancelled) {
                    dropQueued(it->id);
                    --i;
                    continue;
                }
                if (m_running.contains(it->runtime) || m_loads.contains(it->runtime))
                    continue;
                const QStringList paths = it->modelPaths.isEmpty()
                    ? QStringList{it->modelPath} : it->modelPaths;
                const auto loaded = m_loaded.value(it->runtime);
                if (loaded.first != it->request.capability || loaded.second != paths
                    || it->runtime->loadedModel() != paths.value(0)) {
                    LoadState load;
                    load.jobId = it->id;
                    load.capability = it->request.capability;
                    load.paths = paths;
                    m_loaded.remove(it->runtime);
                    m_loads.insert(it->runtime, load);
                    const quint64 jobId = it->id;
                    AiRuntime *const runtime = it->runtime;
                    const quint64 requestId =
                        runtime->loadModels(paths, load.capability, 0);
                    const auto loadIt = m_loads.find(runtime);
                    if (loadIt != m_loads.end() && loadIt->jobId == jobId
                        && loadIt->requestId == 0)
                        loadIt->requestId = requestId;
                    return;
                }
                chosen = i;
                break;
            }
        }

        if (chosen < 0)
            return;
        startJob(m_queue.takeAt(chosen));
    }
}

void AiJobManager::dropQueued(quint64 jobId)
{
    // A cancelled load still owns the runtime until its reply or exit.
    if (!m_queue.removeOne(jobId))
        return;
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;
    const Job job = it.value();
    m_jobs.erase(it);

    JobResult result;
    result.jobId = job.id;
    result.capability = job.request.capability;
    result.error = ErrorCode::Cancelled;
    result.source = job.request.source;
    emit jobFinished(result);
}

void AiJobManager::cancel(quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end() || it->cancelled)
        return;

    if (m_queue.contains(jobId)) {
        dropQueued(jobId);
        return;
    }
    if (it->runtime && m_running.value(it->runtime) == jobId)
        cancelRunning(it->runtime, jobId);
}

void AiJobManager::cancelAll()
{
    const QList<quint64> queued = m_queue;
    for (const quint64 id : queued)
        dropQueued(id);

    const QHash<AiRuntime *, quint64> running = m_running;
    for (auto it = running.constBegin(); it != running.constEnd(); ++it) {
        if (m_jobs.contains(it.value()))
            cancelRunning(it.key(), it.value());
    }
}

void AiJobManager::invalidateEvent(const QString &roomId, const QString &eventId)
{
    const QList<quint64> queued = m_queue;
    for (const quint64 id : queued) {
        auto it = m_jobs.find(id);
        if (it == m_jobs.end() || !matchesEvent(it.value(), roomId, eventId))
            continue;
        dropQueued(id);
    }

    const QHash<AiRuntime *, quint64> running = m_running;
    for (auto it = running.constBegin(); it != running.constEnd(); ++it) {
        auto job = m_jobs.find(it.value());
        if (job == m_jobs.end() || !matchesEvent(job.value(), roomId, eventId))
            continue;
        cancelRunning(it.key(), it.value());
    }
}

bool AiJobManager::matchesEvent(const Job &job, const QString &roomId,
                                const QString &eventId)
{
    return job.request.source.roomId == roomId
        && job.request.source.eventIds.contains(eventId);
}

void AiJobManager::setCapabilityEnabled(Capability capability, bool enabled)
{
    if (enabled) {
        m_enabled.insert(capability);
        return;
    }

    m_enabled.remove(capability);

    const QList<quint64> queued = m_queue;
    for (const quint64 id : queued) {
        auto it = m_jobs.find(id);
        if (it != m_jobs.end() && it->request.capability == capability)
            dropQueued(id);
    }

    const QHash<AiRuntime *, quint64> running = m_running;
    for (auto it = running.constBegin(); it != running.constEnd(); ++it) {
        auto job = m_jobs.find(it.value());
        if (job == m_jobs.end() || job->request.capability != capability)
            continue;
        cancelRunning(it.key(), it.value());
    }
}

int AiJobManager::queuedCount(Capability capability) const
{
    int count = 0;
    for (const quint64 id : m_queue) {
        auto it = m_jobs.constFind(id);
        if (it != m_jobs.constEnd() && it->request.capability == capability)
            ++count;
    }
    return count;
}

bool AiJobManager::isRunning(quint64 jobId) const
{
    for (auto it = m_running.constBegin(); it != m_running.constEnd(); ++it) {
        if (it.value() == jobId)
            return true;
    }
    return false;
}

} // namespace lightning::ai
