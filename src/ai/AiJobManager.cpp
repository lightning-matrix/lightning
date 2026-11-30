#include "ai/AiJobManager.h"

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
    job.runtime = runtime;
    m_jobs.insert(id, job);
    connectRuntime(runtime);

    if (m_running.contains(runtime))
        m_queue.append(id);
    else
        startJob(id);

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
                if (m_running.value(runtime) != jobId)
                    return;
                emit jobProgress(jobId, fraction);
            });
    connect(runtime, &AiRuntime::jobPartial, this,
            [this, runtime](quint64 jobId, const QString &text) {
                if (m_running.value(runtime) != jobId)
                    return;
                emit jobPartial(jobId, text);
            });
    connect(runtime, &AiRuntime::jobFinished, this,
            [this, runtime](const JobResult &result) {
                onRuntimeFinished(runtime, result);
            });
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

void AiJobManager::onRuntimeFinished(AiRuntime *runtime, const JobResult &result)
{
    auto it = m_jobs.find(result.jobId);
    if (it == m_jobs.end())
        return;

    const Job job = it.value();
    m_jobs.erase(it);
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
    emit jobFinished(finished);
    schedule();
}

void AiJobManager::schedule()
{
    while (true) {
        int chosen = -1;

        for (int i = 0; i < m_queue.size(); ++i) {
            auto it = m_jobs.find(m_queue.at(i));
            if (it == m_jobs.end()) {
                m_queue.removeAt(i);
                --i;
                continue;
            }
            if (it->request.capability == Capability::Dictation
                && !m_running.contains(it->runtime)) {
                chosen = i;
                break;
            }
        }

        if (chosen < 0) {
            for (int i = 0; i < m_queue.size(); ++i) {
                auto it = m_jobs.find(m_queue.at(i));
                if (it == m_jobs.end()) {
                    m_queue.removeAt(i);
                    --i;
                    continue;
                }
                if (!m_running.contains(it->runtime)) {
                    chosen = i;
                    break;
                }
            }
        }

        if (chosen < 0)
            return;
        startJob(m_queue.takeAt(chosen));
    }
}

void AiJobManager::dropQueued(quint64 jobId)
{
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
    if (it == m_jobs.end())
        return;

    if (m_queue.contains(jobId)) {
        dropQueued(jobId);
        return;
    }
    if (it->runtime && m_running.value(it->runtime) == jobId)
        it->runtime->cancel(jobId);
}

void AiJobManager::cancelAll()
{
    const QList<quint64> queued = m_queue;
    for (const quint64 id : queued)
        dropQueued(id);

    const QHash<AiRuntime *, quint64> running = m_running;
    for (auto it = running.constBegin(); it != running.constEnd(); ++it) {
        if (m_jobs.contains(it.value()))
            it.key()->cancel(it.value());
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
        it.key()->cancel(it.value());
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
        it.key()->cancel(it.value());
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
