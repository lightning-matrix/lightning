#include "ai/AiJobManager.h"

#include <QJsonArray>
#include <QJsonValue>
#include <QTimer>

#include <algorithm>
#include <chrono>

namespace lightning::ai {

namespace {

int originRank(WorkOrigin origin)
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

AiJobManager::AiJobManager(AiRuntimeFactory *runtimes, SelectionResolver resolver,
                           lightning::ResourcePolicy *policy, QObject *parent)
    : QObject(parent)
    , m_runtimes(runtimes)
    , m_resolver(std::move(resolver))
    , m_policy(policy)
    , m_admissionTimer(new QTimer(this))
{
    m_admissionTimer->setSingleShot(true);
    connect(m_admissionTimer, &QTimer::timeout, this,
            [this] { recheckAdmissions(); });
}

AiJobManager::~AiJobManager() = default;

quint64 AiJobManager::nowMs() const
{
    if (m_clock)
        return m_clock();
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
        .count();
}

void AiJobManager::setClockForTest(std::function<quint64()> clock)
{
    m_clock = std::move(clock);
}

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

void AiJobManager::refuse(quint64 jobId, const JobRequest &request, ErrorCode error,
                          const QString &admissionReason)
{
    JobResult result;
    result.jobId = jobId;
    result.capability = request.capability;
    result.error = error;
    result.source = request.source;
    if (!admissionReason.isEmpty()) {
        result.extra.insert(QStringLiteral("admissionReason"), admissionReason);
        result.extra.insert(QStringLiteral("requiresRetry"), true);
    }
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
    connect(runtime, &AiRuntime::loadFinished, this,
            [this, runtime](quint64 requestId, bool ok, const QString &errorId) {
                onLoadFinished(runtime, requestId, ok, errorId);
            });
    connect(runtime, &AiRuntime::exited, this,
            [this, runtime] { onRuntimeExited(runtime); });
}

bool AiJobManager::authorize(Job &job)
{
    if (!m_policy)
        return true;

    const qint64 preparedBytes =
        qMax<qint64>(0, job.request.payload.size());
    AiWorkRequest request;
    request.origin = job.request.origin;
    request.accountId = job.request.source.accountId;
    request.sessionGeneration = job.request.source.sessionGeneration;
    request.jobId = job.id;
    request.preparedBytes = preparedBytes;

    const AiAdmission decision = m_policy->requestAiWork(request, nowMs());
    job.admission = decision;
    if (decision.state == AiAdmissionState::Admit)
        return true;

    if (decision.cancelJobId != 0)
        cancelTarget(decision.cancelJobId);
    if (decision.terminateJobId != 0)
        terminateTarget(decision.terminateJobId);
    if (decision.state == AiAdmissionState::Hold) {
        if (decision.reason == AiAdmissionReason::CancellingLowerPriority
            || decision.cancelJobId != 0 || decision.terminateJobId != 0) {
            armAdmissionTimer();
        }
        return false;
    }

    const quint64 refusedId = job.id;
    const JobRequest refusedRequest = job.request;
    m_queue.removeOne(refusedId);
    m_jobs.erase(m_jobs.find(refusedId));
    refuse(refusedId, refusedRequest, refusalFor(decision.reason),
           aiAdmissionReasonId(decision.reason));
    return false;
}

void AiJobManager::startJob(quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;
    AiRuntime *runtime = it->runtime;
    const Capability capability = it->request.capability;
    const QStringList paths = it->modelPaths.isEmpty()
        ? QStringList{ it->modelPath } : it->modelPaths;
    m_running.insert(runtime, jobId);
    it->started = true;

    const auto loaded = m_loaded.value(runtime);
    if (loaded.first == capability && loaded.second == paths) {
        runJob(runtime, jobId);
        return;
    }

    m_loaded.remove(runtime);
    LoadState load;
    load.jobId = jobId;
    load.generation = m_processGeneration.value(runtime);
    load.capability = capability;
    load.paths = paths;
    m_loads.insert(runtime, load);
    const quint64 requestId = runtime->loadModels(paths, capability, 0);
    auto pending = m_loads.find(runtime);
    if (pending == m_loads.end() || pending->jobId != jobId
        || pending->generation != load.generation)
        return;
    pending->requestId = requestId;
    const auto early = pending->earlyReplies;
    pending->earlyReplies.clear();
    const auto reply = early.constFind(requestId);
    if (reply != early.constEnd())
        onLoadFinished(runtime, requestId, reply->first, reply->second);
}

void AiJobManager::runJob(AiRuntime *runtime, quint64 jobId)
{
    emit jobStarted(jobId);
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end() || it->runtime != runtime
        || m_running.value(runtime) != jobId || it->cancelRequested)
        return;
    it->dispatched = true;
    const JobRequest request = it->request;
    runtime->run(jobId, request);
}

void AiJobManager::onLoadFinished(AiRuntime *runtime, quint64 requestId,
                                  bool ok, const QString &errorId)
{
    auto loadIt = m_loads.find(runtime);
    if (loadIt == m_loads.end())
        return;
    LoadState load = loadIt.value();
    if (load.generation != m_processGeneration.value(runtime))
        return;
    if (load.requestId == 0) {
        loadIt->earlyReplies.insert(requestId, qMakePair(ok, errorId));
        return;
    }
    if (requestId != load.requestId)
        return;
    m_loads.erase(loadIt);

    auto it = m_jobs.find(load.jobId);
    if (it == m_jobs.end()) {
        schedule();
        return;
    }
    Job &job = it.value();
    if (m_running.value(runtime) != load.jobId) {
        schedule();
        return;
    }
    if (job.cancelRequested) {
        deferScheduling();
        release(job);
        JobResult result;
        result.jobId = job.id;
        result.capability = job.request.capability;
        result.error = ErrorCode::Cancelled;
        result.source = job.request.source;
        m_jobs.erase(it);
        m_running.remove(runtime);
        emit jobFinished(result);
        schedule();
        return;
    }
    if (!ok) {
        deferScheduling();
        release(job);
        JobResult result;
        result.jobId = job.id;
        result.capability = job.request.capability;
        result.error = ErrorCode::EngineFailed;
        result.source = job.request.source;
        result.extra.insert(QStringLiteral("loadError"), errorId);
        m_jobs.erase(it);
        m_running.remove(runtime);
        emit jobFinished(result);
        schedule();
        return;
    }
    m_loaded.insert(runtime, qMakePair(load.capability, load.paths));
    runJob(runtime, load.jobId);
}

void AiJobManager::onRuntimeExited(AiRuntime *runtime)
{
    ++m_processGeneration[runtime];
    m_loaded.remove(runtime);
    const auto loadIt = m_loads.find(runtime);
    if (loadIt == m_loads.end()) {
        schedule();
        return;
    }
    const LoadState load = loadIt.value();
    m_loads.erase(loadIt);
    auto it = m_jobs.find(load.jobId);
    if (it == m_jobs.end()) {
        schedule();
        return;
    }
    Job &job = it.value();
    release(job);
    JobResult result;
    result.jobId = job.id;
    result.capability = job.request.capability;
    result.error = job.cancelRequested ? ErrorCode::Cancelled
                                       : ErrorCode::RuntimeCrashed;
    result.source = job.request.source;
    m_jobs.erase(it);
    m_running.remove(runtime);
    emit jobFinished(result);
    schedule();
}

void AiJobManager::forgetLoadedModels()
{
    m_loaded.clear();
}

void AiJobManager::release(Job &job)
{
    if (!m_policy || !job.granted)
        return;
    job.granted = false;
    m_policy->releaseAiWork(job.id, job.request.source.accountId,
                            job.request.source.sessionGeneration, nowMs());
}

void AiJobManager::cancelTarget(quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end() || it->cancelSent)
        return;
    it->cancelSent = true;
    if (it->runtime && m_running.value(it->runtime) == jobId)
        cancelRunning(it->runtime, jobId);
    armAdmissionTimer();
}

void AiJobManager::terminateTarget(quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end() || it->terminateSent)
        return;
    it->terminateSent = true;
    if (it->runtime)
        it->runtime->shutdown();
    armAdmissionTimer();
}

void AiJobManager::armAdmissionTimer()
{
    if (!m_policy || m_clock)
        return;
    if (!m_admissionTimer->isActive())
        m_admissionTimer->start(int(lightning::ResourcePolicy::kAiStopGraceMs));
}

void AiJobManager::cancelRunning(AiRuntime *runtime, quint64 jobId)
{
    const auto load = m_loads.find(runtime);
    if (load != m_loads.end() && load->jobId == jobId) {
        auto it = m_jobs.find(jobId);
        if (it != m_jobs.end())
            it->cancelRequested = true;
        // A load cannot be cancelled in place; stop the process and keep the
        // permit until its exit or load acknowledgement settles the job.
        runtime->shutdown();
        return;
    }
    const auto job = m_jobs.constFind(jobId);
    if (job != m_jobs.constEnd() && !job->dispatched) {
        JobResult result;
        result.jobId = jobId;
        result.error = ErrorCode::Cancelled;
        onRuntimeFinished(runtime, result);
        return;
    }
    m_running.remove(runtime);
    runtime->cancel(jobId);
}

void AiJobManager::onRuntimeFinished(AiRuntime *runtime, const JobResult &result)
{
    auto it = m_jobs.find(result.jobId);
    if (it == m_jobs.end())
        return;

    Job &job = it.value();
    if (job.runtime != runtime)
        return;
    deferScheduling();
    release(job);
    JobResult finished = result;
    finished.jobId = job.id;
    finished.capability = job.request.capability;
    finished.source = job.request.source;
    if (finished.engineId.isEmpty())
        finished.engineId = job.engine.id;
    if (finished.engineVersion.isEmpty())
        finished.engineVersion = job.engine.version;
    m_jobs.erase(it);
    if (m_running.value(runtime) == result.jobId)
        m_running.remove(runtime);
    m_queue.removeOne(result.jobId);
    emit jobFinished(finished);
    schedule();
}

void AiJobManager::deferScheduling()
{
    if (m_scheduleDeferred)
        return;
    // A runtime can emit its terminal result before the process-exit signal.
    m_scheduleDeferred = true;
    QTimer::singleShot(0, this, [this] {
        m_scheduleDeferred = false;
        schedule();
    });
}

void AiJobManager::schedule()
{
    if (m_scheduling || m_scheduleDeferred)
        return;
    m_scheduling = true;
    scheduleOnce();
    m_scheduling = false;
}

void AiJobManager::scheduleOnce()
{
    if (m_queue.isEmpty())
        return;

    // Interactive origins first: a caption request must reach the policy even
    // while a lower-priority job owns the slot, so it can ask for preemption.
    std::stable_sort(m_queue.begin(), m_queue.end(),
                     [this](quint64 a, quint64 b) {
                         const auto ia = m_jobs.constFind(a);
                         const auto ib = m_jobs.constFind(b);
                         if (ia == m_jobs.constEnd() || ib == m_jobs.constEnd())
                             return ia != m_jobs.constEnd();
                         return originRank(ia->request.origin)
                             < originRank(ib->request.origin);
                     });

    while (!m_queue.isEmpty() && !m_scheduleDeferred) {
        const quint64 id = m_queue.first();
        auto it = m_jobs.find(id);
        if (it == m_jobs.end()) {
            m_queue.removeFirst();
            continue;
        }
        Job &job = it.value();
        if (job.started) {
            m_queue.removeFirst();
            continue;
        }
        if (!authorize(job))
            return;
        job.granted = m_policy != nullptr;
        if (m_running.contains(job.runtime)) {
            release(job);
            return;
        }
        m_queue.removeFirst();
        startJob(id);
    }
}

void AiJobManager::dropQueued(quint64 jobId)
{
    if (!m_queue.removeOne(jobId))
        return;
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;
    Job &job = it.value();
    release(job);
    JobResult result;
    result.jobId = job.id;
    result.capability = job.request.capability;
    result.error = ErrorCode::Cancelled;
    result.source = job.request.source;
    m_jobs.erase(it);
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

bool AiJobManager::isAdmitted(quint64 jobId) const
{
    const auto it = m_jobs.constFind(jobId);
    return it != m_jobs.constEnd() && it->dispatched;
}

AiAdmission AiJobManager::admissionForJob(quint64 jobId) const
{
    const auto it = m_jobs.constFind(jobId);
    return it == m_jobs.constEnd() ? AiAdmission{} : it->admission;
}

qint64 AiJobManager::queuedPreparedBytes() const
{
    qint64 bytes = 0;
    for (const quint64 id : m_queue) {
        const auto it = m_jobs.constFind(id);
        if (it != m_jobs.constEnd())
            bytes += qMax<qint64>(0, it->request.payload.size());
    }
    return bytes;
}

void AiJobManager::terminate(quint64 jobId)
{
    terminateTarget(jobId);
}

void AiJobManager::recheckAdmissions()
{
    schedule();
}

} // namespace lightning::ai
