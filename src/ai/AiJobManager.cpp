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
    m_admissionTimer->setTimerType(Qt::PreciseTimer);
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

quint64 AiJobManager::submit(JobRequest request,
                             std::shared_ptr<DeferredAiInput> deferred)
{
    const quint64 id = ++m_nextJobId;

    if (deferred && (!request.payload.isEmpty() || !deferred->current
        || !deferred->budgetAvailable || !deferred->fill
        || deferred->maxBytes < 0
        || deferred->maxBytes > ResourcePolicy::kAiPreparedByteBudget)) {
        refuse(id, request, ErrorCode::InputTooLarge);
        return id;
    }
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
    job.deferred = std::move(deferred);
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
    const bool successorWaiting = m_scheduleDeferred && std::any_of(
        m_queue.cbegin(), m_queue.cend(), [this, runtime](quint64 queued) {
            const auto candidate = m_jobs.constFind(queued);
            return candidate != m_jobs.cend() && candidate->runtime == runtime;
        });
    m_queue.append(id);
    if (m_scheduleDeferred && !successorWaiting && !m_crashed.contains(runtime)
        && !m_running.contains(runtime) && !m_loads.contains(runtime)) {
        auto fresh = m_jobs.find(id);
        if (fresh != m_jobs.end() && (!m_policy || authorize(fresh.value()))) {
            fresh = m_jobs.find(id);
            if (fresh != m_jobs.end()
                && !m_running.contains(fresh->runtime)
                && !m_loads.contains(fresh->runtime)) {
                fresh->granted = m_policy != nullptr;
                m_queue.removeOne(id);
                startJob(id);
                return id;
            }
            if (fresh != m_jobs.end() && m_policy)
                release(fresh.value());
        }
    }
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
                if (m_running.value(runtime) != jobId
                    || !isAdmitted(jobId))
                    return;
                emit jobProgress(jobId, fraction);
            });
    connect(runtime, &AiRuntime::jobPartial, this,
            [this, runtime](quint64 jobId, const QString &text) {
                if (m_running.value(runtime) != jobId
                    || !isAdmitted(jobId))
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
    connect(runtime, &QObject::destroyed, this,
            [this, runtime] { onRuntimeDestroyed(runtime); });
}

bool AiJobManager::authorize(Job &job)
{
    if (job.deferred && !job.deferred->current()) {
        dropQueued(job.id);
        return false;
    }
    if (!m_policy)
        return true;

    const qint64 preparedBytes =
        job.deferred ? job.deferred->maxBytes
                     : qMax<qint64>(0, job.request.payload.size());
    AiWorkRequest request;
    request.origin = job.request.origin;
    request.accountId = job.request.source.accountId;
    request.sessionGeneration = job.request.source.sessionGeneration;
    request.jobId = job.id;
    request.preparedBytes = preparedBytes;

    const quint64 id = job.id;
    const bool deferred = bool(job.deferred);
    const JobRequest refusedRequest = job.request;
    const AiAdmission decision = m_policy->requestAiWork(request, nowMs());
    job.admission = decision;
    if (decision.state == AiAdmissionState::Admit)
        return true;
    if (decision.state == AiAdmissionState::Busy
        && decision.reason == AiAdmissionReason::SlotBusy
        && (request.origin == WorkOrigin::UserMessage
            || request.origin == WorkOrigin::Dictation)) {
        return false;
    }

    if (decision.cancelJobId != 0)
        cancelTarget(decision.cancelJobId);
    if (decision.terminateJobId != 0)
        terminateTarget(decision.terminateJobId);
    if (decision.state == AiAdmissionState::Hold
        && !(deferred && decision.reason == AiAdmissionReason::PreparedByteBudget)) {
        if (decision.reason == AiAdmissionReason::CancellingLowerPriority
            || decision.cancelJobId != 0 || decision.terminateJobId != 0) {
            armAdmissionTimer();
        }
        return false;
    }

    auto current = m_jobs.find(id);
    if (current == m_jobs.end())
        return false;
    release(current.value());
    m_queue.removeOne(id);
    m_jobs.erase(current);
    refuse(id, refusedRequest, refusalFor(decision.reason),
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
    it->started = true;

    if (it->deferred) {
        // The policy has charged the maximum before the producer can allocate.
        const auto deferred = it->deferred;
        ErrorCode error = ErrorCode::None;
        if (!deferred->current())
            error = ErrorCode::Cancelled;
        else if (!deferred->budgetAvailable())
            error = ErrorCode::Busy;
        QByteArray payload;
        if (error == ErrorCode::None)
            error = deferred->fill(payload);
        it = m_jobs.find(jobId);
        if (it == m_jobs.end())
            return;
        if (payload.size() > deferred->maxBytes)
            error = ErrorCode::InputTooLarge;
        else if (it->cancelRequested || !deferred->current())
            error = ErrorCode::Cancelled;
        else if (error == ErrorCode::None && payload.isEmpty())
            error = ErrorCode::SourceUnavailable;
        if (error != ErrorCode::None) {
            payload.clear();
            JobResult result;
            result.jobId = jobId;
            result.error = error;
            if (error == ErrorCode::Busy) {
                result.extra.insert(QStringLiteral("admissionReason"),
                                    aiAdmissionReasonId(AiAdmissionReason::PreparedByteBudget));
                result.extra.insert(QStringLiteral("requiresRetry"), true);
            }
            m_running.insert(runtime, jobId);
            onRuntimeFinished(runtime, result);
            return;
        }
        it->request.payload = std::move(payload);
        deferred->fill = {};
    }

    const auto loaded = m_loaded.value(runtime);
    if (loaded.first == capability && loaded.second == paths
        && runtime->loadedModel() == paths.first()) {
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
    auto it = m_jobs.find(jobId);
    if (it != m_jobs.end())
        m_running.insert(runtime, jobId);
    if (it != m_jobs.end() && it->deferred && !it->deferred->current()) {
        cancelRunning(runtime, jobId);
        return;
    }
    emit jobStarted(jobId);
    it = m_jobs.find(jobId);
    if (it == m_jobs.end() || it->runtime != runtime
        || m_running.value(runtime) != jobId || it->cancelRequested)
        return;
    if (it->deferred && !it->deferred->current()) {
        cancelRunning(runtime, jobId);
        return;
    }
    it->dispatched = true;
    const JobRequest request = it->request;
    runtime->run(jobId, request);
    if (isAdmitted(jobId))
        emit jobDispatched(jobId);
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
    if (m_running.contains(runtime) && m_running.value(runtime) != load.jobId) {
        schedule();
        return;
    }
    if (job.cancelRequested) {
        deferScheduling(runtime);
        release(job);
        JobResult result;
        result.jobId = job.id;
        result.capability = job.request.capability;
        result.error = ErrorCode::Cancelled;
        result.source = job.request.source;
        const bool emitResult = !job.resultSent;
        m_jobs.erase(it);
        m_running.remove(runtime);
        if (emitResult)
            emit jobFinished(result);
        schedule();
        return;
    }
    if (!ok) {
        deferScheduling(runtime);
        release(job);
        JobResult result;
        result.jobId = job.id;
        result.capability = job.request.capability;
        result.error = errorFromId(errorId).value_or(ErrorCode::EngineFailed);
        result.source = job.request.source;
        result.extra.insert(QStringLiteral("loadError"), errorId);
        m_jobs.erase(it);
        m_running.remove(runtime);
        emit jobFinished(result);
        schedule();
        return;
    }
    m_loaded.insert(runtime, qMakePair(load.capability, load.paths));
    m_running.insert(runtime, load.jobId);
    runJob(runtime, load.jobId);
}

void AiJobManager::onRuntimeExited(AiRuntime *runtime)
{
    const bool crashed = m_crashed.remove(runtime);
    // The client may already have dispatched deferred requests into a new process.
    if (runtime->isRunning()) {
        m_loaded.remove(runtime);
        schedule();
        return;
    }
    ++m_processGeneration[runtime];
    m_loaded.remove(runtime);
    const bool hadLoad = m_loads.remove(runtime) != 0;
    const quint64 runningId = m_running.value(runtime);

    QList<quint64> lost;
    if (runningId != 0 || hadLoad || crashed) {
        for (auto it = m_jobs.constBegin(); it != m_jobs.constEnd(); ++it) {
            if (it->runtime == runtime && runningId != it->id)
                lost.append(it->id);
        }
    }
    for (const quint64 jobId : lost) {
        auto it = m_jobs.find(jobId);
        if (it == m_jobs.end())
            continue;
        Job job = it.value();
        release(it.value());
        m_jobs.erase(it);
        m_queue.removeOne(jobId);
        JobResult result;
        result.jobId = jobId;
        result.capability = job.request.capability;
        result.source = job.request.source;
        result.error = job.cancelRequested ? ErrorCode::Cancelled
                                           : ErrorCode::RuntimeCrashed;
        emit jobFinished(result);
    }
    if (runningId != 0) {
        JobResult result;
        result.jobId = runningId;
        result.error = ErrorCode::RuntimeCrashed;
        onRuntimeFinished(runtime, result, true);
    }
    schedule();
}

void AiJobManager::onRuntimeDestroyed(AiRuntime *runtime)
{
    m_connected.remove(runtime);
    m_crashed.remove(runtime);
    m_processGeneration.remove(runtime);
    m_loaded.remove(runtime);
    m_loads.remove(runtime);
    m_running.remove(runtime);
    const QList<quint64> ids = m_jobs.keys();
    for (quint64 id : ids) {
        auto it = m_jobs.find(id);
        if (it == m_jobs.end() || it->runtime != runtime)
            continue;
        const Job job = it.value();
        release(it.value());
        m_jobs.erase(it);
        m_queue.removeOne(id);
        JobResult result;
        result.jobId = id;
        result.capability = job.request.capability;
        result.source = job.request.source;
        result.error = job.cancelRequested ? ErrorCode::Cancelled
                                           : ErrorCode::RuntimeCrashed;
        emit jobFinished(result);
    }
    schedule();
}

void AiJobManager::forgetLoadedModels()
{
    m_loaded.clear();
}

void AiJobManager::release(Job &job)
{
    if (!m_policy)
        return;
    job.granted = false;
    m_policy->releaseAiWork(job.id, job.request.source.accountId,
                            job.request.source.sessionGeneration, nowMs());
    m_policy->retireAiWork(job.id, job.request.source.accountId,
                           job.request.source.sessionGeneration);
}

void AiJobManager::cancelTarget(quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end()) {
        Q_EMIT cancelExternalAdmission(jobId);
        return;
    }
    if (it->cancelRequested)
        return;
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
    auto job = m_jobs.find(jobId);
    if (job == m_jobs.end() || job->cancelRequested)
        return;
    job->cancelRequested = true;
    const auto load = m_loads.constFind(runtime);
    if (load != m_loads.constEnd() && load->jobId == jobId) {
        m_loaded.remove(runtime);
        runtime->shutdown();
        if (!m_policy) {
            if (!job->resultSent) {
                job->resultSent = true;
                JobResult result;
                result.jobId = jobId;
                result.capability = job->request.capability;
                result.error = ErrorCode::Cancelled;
                result.source = job->request.source;
                emit jobFinished(result);
            }
            m_jobs.erase(job);
        }
        return;
    }
    if (!job->dispatched) {
        JobResult result;
        result.jobId = jobId;
        result.error = ErrorCode::Cancelled;
        onRuntimeFinished(runtime, result);
        return;
    }
    runtime->cancel(jobId);
    if (!m_policy && !job->resultSent) {
        job->resultSent = true;
        JobResult result;
        result.jobId = jobId;
        result.capability = job->request.capability;
        result.error = ErrorCode::Cancelled;
        result.source = job->request.source;
        if (m_running.value(runtime) == jobId)
            m_running.remove(runtime);
        m_jobs.erase(job);
        emit jobFinished(result);
        schedule();
    }
}

void AiJobManager::onRuntimeFinished(AiRuntime *runtime, const JobResult &result,
                                     bool processExited)
{
    auto it = m_jobs.find(result.jobId);
    if (it == m_jobs.end())
        return;

    Job &job = it.value();
    if (job.runtime != runtime || m_running.value(runtime) != result.jobId)
        return;
    if (!processExited) {
        if (result.error == ErrorCode::RuntimeCrashed)
            m_crashed.insert(runtime);
        deferScheduling(runtime);
    }
    release(job);
    JobResult finished = result;
    finished.jobId = job.id;
    finished.capability = job.request.capability;
    finished.source = job.request.source;
    if (finished.engineId.isEmpty())
        finished.engineId = job.engine.id;
    if (finished.engineVersion.isEmpty())
        finished.engineVersion = job.engine.version;
    if (job.cancelRequested) {
        finished.error = ErrorCode::Cancelled;
        finished.text.clear();
        finished.segments.clear();
        finished.language.clear();
        finished.confidence = -1;
        finished.extra = {};
    }
    const bool emitResult = !job.resultSent;
    m_jobs.erase(it);
    if (m_running.value(runtime) == result.jobId)
        m_running.remove(runtime);
    m_queue.removeOne(result.jobId);
    if (emitResult)
        emit jobFinished(finished);
    schedule();
}

void AiJobManager::deferScheduling(AiRuntime *runtime)
{
    if ((!m_policy && !qobject_cast<AiRuntimeClient *>(runtime)) || m_scheduleDeferred)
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
    if (m_scheduleDeferred)
        return;
    if (m_scheduling) {
        m_scheduleAgain = true;
        return;
    }
    m_scheduling = true;
    do {
        m_scheduleAgain = false;
        scheduleOnce();
    } while (m_scheduleAgain && !m_scheduleDeferred);
    m_scheduling = false;
}

void AiJobManager::scheduleOnce()
{
    const auto rank = [this](const Job &job) {
        if (!m_policy)
            return job.request.capability == Capability::Dictation ? 0 : 1;
        return originRank(job.request.origin);
    };
    QList<quint64> ordered = m_queue;
    std::stable_sort(ordered.begin(), ordered.end(), [this, &rank](quint64 a, quint64 b) {
        return rank(m_jobs.value(a)) < rank(m_jobs.value(b));
    });
    for (quint64 id : ordered) {
        if (m_scheduleDeferred)
            return;
        auto it = m_jobs.find(id);
        if (it == m_jobs.end() || it->started)
            continue;
        if (!m_policy
            && (m_running.contains(it->runtime) || m_loads.contains(it->runtime)))
            continue;
        if (!authorize(it.value())) {
            it = m_jobs.find(id);
            if (it != m_jobs.end() && it->admission.reason != AiAdmissionReason::SlotBusy)
                return;
            continue;
        }
        it = m_jobs.find(id);
        if (it == m_jobs.end())
            continue;
        it->granted = m_policy != nullptr;
        if (m_running.contains(it->runtime) || m_loads.contains(it->runtime)) {
            release(it.value());
            continue;
        }
        m_queue.removeOne(id);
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
        schedule();
        return;
    }
    for (auto load = m_loads.constBegin(); load != m_loads.constEnd(); ++load) {
        if (load.value().jobId == jobId) {
            cancelRunning(load.key(), jobId);
            return;
        }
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
    const QHash<AiRuntime *, LoadState> loads = m_loads;
    for (auto it = loads.constBegin(); it != loads.constEnd(); ++it) {
        if (!running.contains(it.key()) && m_jobs.contains(it.value().jobId))
            cancelRunning(it.key(), it.value().jobId);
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
    const QHash<AiRuntime *, LoadState> loads = m_loads;
    for (auto it = loads.constBegin(); it != loads.constEnd(); ++it) {
        if (running.contains(it.key()))
            continue;
        auto job = m_jobs.find(it.value().jobId);
        if (job == m_jobs.end() || !matchesEvent(job.value(), roomId, eventId))
            continue;
        cancelRunning(it.key(), it.value().jobId);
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
    return it != m_jobs.constEnd() && it->dispatched && !it->cancelRequested;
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
