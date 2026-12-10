#include "ai/AiRuntimeClient.h"

#include "ai/AiLog.h"

#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonValue>
#include <QLoggingCategory>

#include <utility>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif
#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace lightning::ai {

namespace {

constexpr int kCancelKillMs = 2000;
constexpr int kIdleKillMs = 2000;
constexpr int kQuitKillMs = 1000;
constexpr int kMaxFramesPerTurn = 256;
constexpr int kMaxProgressFramesPerJob = 4096;

} // namespace

AiRuntimeClient::AiRuntimeClient(QString executablePath, QObject *parent)
    : AiRuntime(parent)
    , m_executablePath(std::move(executablePath))
{
    m_clock.start();
    connect(&m_process, &QProcess::started, this, &AiRuntimeClient::flushOutbox);
    connect(&m_process, &QProcess::readyReadStandardOutput, this,
            &AiRuntimeClient::onReadyRead);
    connect(&m_process, &QProcess::readyReadStandardError, this,
            &AiRuntimeClient::onStandardError);
    connect(&m_process, &QProcess::finished, this,
            [this](int, QProcess::ExitStatus) { onProcessStopped(); });
    connect(&m_process, &QProcess::errorOccurred, this,
            [this](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart)
                    queueLaunchFailure();
            });
}

AiRuntimeClient::~AiRuntimeClient()
{
    m_deadlines.clear();
    disconnect(&m_process, nullptr, this, nullptr);
    if (m_process.state() != QProcess::NotRunning) {
        m_process.kill();
        m_process.waitForFinished(kQuitKillMs);
    }
    m_runtimeTempDir.reset();
}

void AiRuntimeClient::setIdleTimeoutForTest(int milliseconds)
{
    m_idleMs = milliseconds;
}

void AiRuntimeClient::setWatchdogTimeoutForTest(int milliseconds)
{
    m_watchdogOverrideMs = milliseconds;
}

void AiRuntimeClient::setExtraEnvironment(const QHash<QString, QString> &values)
{
    m_extraEnvironment = values;
}

void AiRuntimeClient::setClockForTest(std::function<qint64()> clock)
{
    m_testClock = std::move(clock);
}

void AiRuntimeClient::runDueTimersForTest()
{
    for (;;) {
        const qint64 now = clockNow();
        int due = -1;
        for (int i = 0; i < m_deadlines.size(); ++i) {
            if (m_deadlines.at(i).at <= now) {
                due = i;
                break;
            }
        }
        if (due < 0)
            return;
        std::function<void()> action = std::move(m_deadlines[due].action);
        m_deadlines.removeAt(due);
        action();
    }
}

void AiRuntimeClient::setLaunchFailureForTest(bool fail)
{
    m_launchFailureForTest = fail;
}

int AiRuntimeClient::spawnCount() const
{
    return m_spawnCount;
}

QString AiRuntimeClient::runtimeTempPathForTest() const
{
    return m_runtimeTempDir ? m_runtimeTempDir->path() : QString();
}

int AiRuntimeClient::watchdogMs(Capability capability) const
{
    if (m_watchdogOverrideMs > 0)
        return m_watchdogOverrideMs;
    switch (capability) {
    case Capability::Transcription:
        return 10 * 60 * 1000;
    case Capability::Ocr:
        return 2 * 60 * 1000;
    case Capability::Translation:
        return 60 * 1000;
    case Capability::Dictation:
        return 30 * 1000;
    case Capability::Summarization:
        return 5 * 60 * 1000;
    }
    return 60 * 1000;
}

qint64 AiRuntimeClient::clockNow() const
{
    return m_testClock ? m_testClock() : m_clock.elapsed();
}

int AiRuntimeClient::scheduleDeadline(int milliseconds, std::function<void()> action)
{
    const int id = ++m_nextDeadlineId;
    const int delay = qMax(0, milliseconds);
    Deadline deadline;
    deadline.id = id;
    deadline.at = clockNow() + delay;
    deadline.action = std::move(action);
    m_deadlines.append(std::move(deadline));
    if (!m_testClock)
        QTimer::singleShot(delay, this, [this, id] { fireDeadline(id); });
    return id;
}

void AiRuntimeClient::cancelDeadline(int id)
{
    if (id == 0)
        return;
    for (int i = 0; i < m_deadlines.size(); ++i) {
        if (m_deadlines.at(i).id == id) {
            m_deadlines.removeAt(i);
            return;
        }
    }
}

void AiRuntimeClient::fireDeadline(int id)
{
    for (int i = 0; i < m_deadlines.size(); ++i) {
        if (m_deadlines.at(i).id != id)
            continue;
        const qint64 remaining = m_deadlines.at(i).at - clockNow();
        if (remaining > 0) {
            if (!m_testClock)
                QTimer::singleShot(int(remaining), this, [this, id] { fireDeadline(id); });
            return;
        }
        std::function<void()> action = std::move(m_deadlines[i].action);
        m_deadlines.removeAt(i);
        action();
        return;
    }
}

QProcessEnvironment AiRuntimeClient::minimalEnvironment() const
{
    QProcessEnvironment environment;
    for (const QString &key :
         {QStringLiteral("LANG"), QStringLiteral("LC_ALL"),
          QStringLiteral("OMP_NUM_THREADS")}) {
        const QString value = qEnvironmentVariable(key.toUtf8().constData());
        if (!value.isEmpty())
            environment.insert(key, value);
    }
#ifdef Q_OS_WIN
    const QString systemRoot = qEnvironmentVariable("SystemRoot");
    if (!systemRoot.isEmpty())
        environment.insert(QStringLiteral("SystemRoot"), systemRoot);
    // CreateProcess supplies the parent PATH when an environment block omits
    // it; point the loader at the directory holding the runtime's DLLs instead.
    environment.insert(QStringLiteral("PATH"),
                       QDir::toNativeSeparators(QCoreApplication::applicationDirPath()));
#endif
    if (m_runtimeTempDir && m_runtimeTempDir->isValid()) {
        environment.insert(QStringLiteral("LIGHTNING_AI_RUNTIME_TMPDIR"),
                           m_runtimeTempDir->path());
    }
    for (auto it = m_extraEnvironment.constBegin(); it != m_extraEnvironment.constEnd();
         ++it) {
        environment.insert(it.key(), it.value());
    }
    return environment;
}

bool AiRuntimeClient::startIfNeeded()
{
    if (m_process.state() != QProcess::NotRunning)
        return true;
    if (m_executablePath.isEmpty())
        return false;

    ++m_generation;
    m_reader = runtime::FrameReader();
    m_loadedModel.clear();
    m_stderrBytes = 0;
    m_stopHandled = false;
    m_shuttingDown = false;
    m_protocolFailed = false;
    m_progressFrames.clear();
    m_runtimeTempDir = std::make_unique<QTemporaryDir>(
        QDir(QDir::tempPath()).filePath(QStringLiteral("lightning-ai-runtime-XXXXXX")));
    if (!m_runtimeTempDir->isValid())
        m_runtimeTempDir.reset();
    m_process.setProgram(m_executablePath);
    m_process.setArguments({});
    m_process.setProcessEnvironment(minimalEnvironment());
#ifdef Q_OS_UNIX
    m_process.setChildProcessModifier(
        [] { setpriority(PRIO_PROCESS, 0, 10); });
#endif
#ifdef Q_OS_WIN
    m_process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *arguments) {
            arguments->flags |= BELOW_NORMAL_PRIORITY_CLASS;
        });
#endif
    ++m_spawnCount;
    if (m_launchFailureForTest)
        return false;
    m_process.start();
    if (m_process.state() == QProcess::NotRunning)
        return false;
    armIdle();
    return true;
}

int AiRuntimeClient::generationForRequest(bool defer) const
{
    if (defer || m_process.state() == QProcess::NotRunning)
        return m_generation + 1;
    return m_generation;
}

void AiRuntimeClient::queueLaunchFailure()
{
    const int generation = m_generation;
    QTimer::singleShot(0, this, [this, generation] {
        if (m_generation == generation)
            onProcessStopped();
    });
}

bool AiRuntimeClient::shouldDefer() const
{
    return m_shuttingDown || m_inStopHandler
        || (!m_stopHandled && m_process.state() == QProcess::NotRunning);
}

void AiRuntimeClient::queueFrame(const QByteArray &frame, quint64 runJobId,
                                 quint64 loadWatchId)
{
    if (frame.isEmpty())
        return;
    if (shouldDefer()) {
        m_deferredFrames.append({frame, runJobId, loadWatchId});
        return;
    }
    m_outbox.append({frame, runJobId, loadWatchId});
    if (m_process.state() == QProcess::Running)
        flushOutbox();
}

void AiRuntimeClient::sendFrame(const QJsonObject &header, const QByteArray &payload)
{
    queueFrame(runtime::encodeFrame(header, payload), 0);
}

void AiRuntimeClient::dispatchDeferred()
{
    if (m_deferredFrames.isEmpty())
        return;

    const QList<DeferredFrame> frames = m_deferredFrames;
    m_deferredFrames.clear();
    for (const DeferredFrame &deferred : frames)
        m_outbox.append({deferred.bytes, deferred.runJobId, deferred.loadWatchId});
    if (!startIfNeeded()) {
        queueLaunchFailure();
        return;
    }
    for (const DeferredFrame &deferred : frames) {
        if (deferred.runJobId != 0 && m_jobs.contains(deferred.runJobId)) {
            startWatchdog(deferred.runJobId, m_generation);
            stopIdle();
        }
        if (deferred.loadWatchId != 0)
            startLoadWatchdog(deferred.loadWatchId, m_generation);
    }
    if (m_process.state() == QProcess::Running)
        flushOutbox();
}

void AiRuntimeClient::flushOutbox()
{
    if (m_outbox.isEmpty())
        return;
    if (m_process.state() != QProcess::Running)
        return;
    QByteArray bytes;
    for (const OutboxFrame &frame : m_outbox)
        bytes.append(frame.bytes);
    m_process.write(bytes);
    m_outbox.clear();
}

quint64 AiRuntimeClient::hello()
{
    const quint64 id = m_nextRequestId++;
    if (m_executablePath.isEmpty()) {
        emit helloFinished(id, false, {});
        return id;
    }
    if (m_helloValid) {
        emit helloFinished(id, true, m_hello);
        touchIdle();
        return id;
    }

    const bool defer = shouldDefer();
    m_requests.insert(id, {RequestKind::Hello, Capability::Transcription,
                           generationForRequest(defer), ++m_helloEpoch});
    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("hello"));
    header.insert(QStringLiteral("protocol"), 1);
    header.insert(QStringLiteral("re"), QJsonValue(double(id)));
    sendFrame(header);
    if (defer)
        return id;
    if (!startIfNeeded()) {
        queueLaunchFailure();
        return id;
    }
    if (m_process.state() == QProcess::Running)
        flushOutbox();
    return id;
}

quint64 AiRuntimeClient::probe(const QString &modelPath, Capability capability)
{
    const quint64 id = m_nextRequestId++;
    if (m_executablePath.isEmpty()) {
        emit probeFinished(id, false, {});
        return id;
    }

    const bool defer = shouldDefer();
    m_requests.insert(id, {RequestKind::Probe, capability,
                           generationForRequest(defer)});
    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("probe"));
    header.insert(QStringLiteral("re"), QJsonValue(double(id)));
    header.insert(QStringLiteral("modelPath"), modelPath);
    header.insert(QStringLiteral("capability"), capabilityId(capability));
    sendFrame(header);
    if (defer)
        return id;
    if (!startIfNeeded()) {
        queueLaunchFailure();
        return id;
    }
    if (m_process.state() == QProcess::Running)
        flushOutbox();
    return id;
}

quint64 AiRuntimeClient::load(const QString &modelPath, Capability capability, int threads)
{
    return loadModels({modelPath}, capability, threads);
}

quint64 AiRuntimeClient::loadModels(const QStringList &modelPaths,
                                    Capability capability, int threads)
{
    const quint64 id = m_nextRequestId++;
    if (m_executablePath.isEmpty()) {
        m_loadedModel.clear();
        emit loadFinished(id, false, QStringLiteral("runtime_missing"));
        return id;
    }

    const bool defer = shouldDefer();
    const int generation = generationForRequest(defer);
    const QString first = modelPaths.value(0);
    if (m_loadedModel != first)
        m_loadedModel.clear();
    m_requests.insert(id, {RequestKind::Load, capability, generation});
    m_loadModels.insert(id, first);
    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("load"));
    header.insert(QStringLiteral("re"), QJsonValue(double(id)));
    header.insert(QStringLiteral("modelPath"), first);
    header.insert(QStringLiteral("models"), QJsonArray::fromStringList(modelPaths));
    header.insert(QStringLiteral("capability"), capabilityId(capability));
    header.insert(QStringLiteral("threads"), threads);
    queueFrame(runtime::encodeFrame(header), 0, id);
    if (defer)
        return id;
    if (!startIfNeeded()) {
        queueLaunchFailure();
        return id;
    }
    if (m_requests.contains(id))
        startLoadWatchdog(id, generation);
    if (m_process.state() == QProcess::Running)
        flushOutbox();
    return id;
}

void AiRuntimeClient::run(quint64 jobId, const JobRequest &request)
{
    if (m_jobs.contains(jobId))
        return;
    if (!m_jobs.isEmpty()) {
        JobResult result;
        result.jobId = jobId;
        result.error = ErrorCode::Busy;
        result.capability = request.capability;
        result.source = request.source;
        emit jobFinished(result);
        return;
    }

    if (m_executablePath.isEmpty()) {
        JobResult result;
        result.jobId = jobId;
        result.error = ErrorCode::RuntimeMissing;
        result.capability = request.capability;
        result.source = request.source;
        emit jobFinished(result);
        return;
    }

    const bool defer = shouldDefer();
    const int generation = generationForRequest(defer);

    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("run"));
    header.insert(QStringLiteral("job"), QJsonValue(double(jobId)));
    header.insert(QStringLiteral("capability"), capabilityId(request.capability));
    header.insert(QStringLiteral("params"), request.params);
    header.insert(QStringLiteral("payloadInfo"), request.payloadInfo);
    const QByteArray frame = runtime::encodeFrame(header, request.payload);
    if (frame.isEmpty()) {
        JobResult result;
        result.jobId = jobId;
        result.error = ErrorCode::InputTooLarge;
        result.capability = request.capability;
        result.source = request.source;
        emit jobFinished(result);
        return;
    }

    ActiveJob job;
    job.request = request;
    job.generation = generation;
    m_jobs.insert(jobId, job);

    queueFrame(frame, jobId);
    if (defer)
        return;
    if (!startIfNeeded()) {
        queueLaunchFailure();
        return;
    }
    if (m_jobs.contains(jobId)) {
        startWatchdog(jobId, generation);
        stopIdle();
    }
    if (m_process.state() == QProcess::Running)
        flushOutbox();
}

void AiRuntimeClient::startWatchdog(quint64 jobId, int generation)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;
    const int timeout = watchdogMs(it->request.capability);
    scheduleDeadline(timeout, [this, jobId, generation] {
        auto current = m_jobs.find(jobId);
        if (current == m_jobs.end() || current->killReason != ErrorCode::None
            || current->cancelled || current->generation != generation
            || m_generation != generation)
            return;
        current->killReason = ErrorCode::Timeout;
        m_process.kill();
    });
}

void AiRuntimeClient::startLoadWatchdog(quint64 requestId, int generation)
{
    auto it = m_requests.find(requestId);
    if (it == m_requests.end() || it->kind != RequestKind::Load)
        return;
    const int timeout = watchdogMs(it->capability);
    scheduleDeadline(timeout, [this, requestId, generation] {
        auto current = m_requests.find(requestId);
        if (current == m_requests.end() || current->kind != RequestKind::Load
            || current->generation != generation || m_generation != generation)
            return;
        m_requests.erase(current);
        m_loadModels.remove(requestId);
        m_loadedModel.clear();
        m_shuttingDown = true;
        emit loadFinished(requestId, false, QStringLiteral("timeout"));
        m_process.kill();
    });
}

void AiRuntimeClient::cancel(quint64 jobId)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end() || it->cancelled
        || it->killReason != ErrorCode::None)
        return;

    bool queuedOnly = false;
    for (int i = m_deferredFrames.size() - 1; i >= 0; --i) {
        if (m_deferredFrames.at(i).runJobId == jobId) {
            m_deferredFrames.removeAt(i);
            queuedOnly = true;
        }
    }
    for (int i = m_outbox.size() - 1; i >= 0; --i) {
        if (m_outbox.at(i).runJobId == jobId) {
            m_outbox.removeAt(i);
            queuedOnly = true;
        }
    }
    if (queuedOnly) {
        JobResult result;
        result.jobId = jobId;
        result.capability = it->request.capability;
        result.source = it->request.source;
        result.error = ErrorCode::Cancelled;
        finishJob(jobId, result);
        return;
    }

    it->cancelled = true;
    const int generation = it->generation;

    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("cancel"));
    header.insert(QStringLiteral("job"), QJsonValue(double(jobId)));
    sendFrame(header);

    QTimer::singleShot(kCancelKillMs, this, [this, jobId, generation] {
        auto current = m_jobs.find(jobId);
        if (current == m_jobs.end() || current->killReason != ErrorCode::None)
            return;
        if (m_generation != generation || m_process.state() == QProcess::NotRunning)
            return;
        current->killReason = ErrorCode::Cancelled;
        m_process.kill();
    });
}

void AiRuntimeClient::shutdown()
{
    if (m_process.state() == QProcess::NotRunning)
        return;
    const int generation = m_generation;
    sendFrame(QJsonObject{{QStringLiteral("op"), QStringLiteral("shutdown")}});
    m_shuttingDown = true;
    QTimer::singleShot(kIdleKillMs, this, [this, generation] {
        if (m_generation == generation && m_process.state() != QProcess::NotRunning)
            m_process.kill();
    });
}

void AiRuntimeClient::restart()
{
    m_helloValid = false;
    m_hello = {};
    ++m_helloEpoch;
    if (m_process.state() != QProcess::NotRunning)
        shutdown();
}

void AiRuntimeClient::shutdownNow()
{
    if (m_process.state() == QProcess::NotRunning)
        return;
    const int generation = m_generation;
    sendFrame(QJsonObject{{QStringLiteral("op"), QStringLiteral("shutdown")}});
    m_shuttingDown = true;
    QTimer::singleShot(kQuitKillMs, this, [this, generation] {
        if (m_generation == generation && m_process.state() != QProcess::NotRunning)
            m_process.kill();
    });
}

void AiRuntimeClient::stopIdle()
{
    cancelDeadline(m_idleDeadline);
    m_idleDeadline = 0;
}

void AiRuntimeClient::armIdle()
{
    stopIdle();
    if (m_shuttingDown)
        return;
    if (m_idleMs > 0 && m_process.state() != QProcess::NotRunning)
        m_idleDeadline = scheduleDeadline(m_idleMs, [this] { onIdleTimeout(); });
}

void AiRuntimeClient::touchIdle()
{
    armIdle();
}

void AiRuntimeClient::onIdleTimeout()
{
    m_idleDeadline = 0;
    if (!m_jobs.isEmpty() || !m_requests.isEmpty())
        return;
    if (m_process.state() == QProcess::NotRunning)
        return;
    const int generation = m_generation;
    sendFrame(QJsonObject{{QStringLiteral("op"), QStringLiteral("shutdown")}});
    m_shuttingDown = true;
    QTimer::singleShot(kIdleKillMs, this, [this, generation] {
        if (m_generation == generation && m_process.state() != QProcess::NotRunning)
            m_process.kill();
    });
}

void AiRuntimeClient::onStandardError()
{
    const QByteArray data = m_process.readAllStandardError();
    m_stderrBytes += data.size();
}

void AiRuntimeClient::onReadyRead()
{
    if (m_process.state() != QProcess::Running) {
        m_process.readAllStandardOutput();
        return;
    }
    readFrames(m_generation);
}

void AiRuntimeClient::readFrames(int generation)
{
    if (m_protocolFailed) {
        m_process.readAllStandardOutput();
        return;
    }
    m_reader.feed(m_process.readAllStandardOutput());
    if (m_reader.failed()) {
        m_process.kill();
        return;
    }
    if (processFrames(generation)) {
        QTimer::singleShot(0, this, [this, generation] {
            if (m_protocolFailed || generation != m_generation || m_inStopHandler)
                return;
            if (processFrames(generation))
                readFrames(generation);
        });
    }
}

bool AiRuntimeClient::processFrames(int generation)
{
    if (m_protocolFailed)
        return false;

    QHash<quint64, double> pendingProgress;
    int processed = 0;
    while (auto frame = m_reader.next()) {
        handleFrame(*frame, generation, pendingProgress);
        if (m_protocolFailed)
            return false;
        if (++processed >= kMaxFramesPerTurn) {
            const bool more = m_reader.hasReadyFrame();
            for (auto it = pendingProgress.constBegin();
                 it != pendingProgress.constEnd(); ++it)
                emit jobProgress(it.key(), it.value());
            return more;
        }
    }
    for (auto it = pendingProgress.constBegin(); it != pendingProgress.constEnd(); ++it)
        emit jobProgress(it.key(), it.value());
    return false;
}

void AiRuntimeClient::handleFrame(const runtime::Frame &frame, int generation,
                                  QHash<quint64, double> &pendingProgress)
{
    const QJsonObject header = frame.header;

    if (header.contains(QStringLiteral("re"))) {
        const quint64 id = quint64(header.value(QStringLiteral("re")).toInteger());
        auto request = m_requests.find(id);
        if (request == m_requests.end() || request->generation != generation)
            return;
        const RequestState state = request.value();
        m_requests.erase(request);

        if (state.kind == RequestKind::Hello) {
            if (state.helloEpoch != m_helloEpoch)
                return;
            const bool ok = header.value(QStringLiteral("protocol")).toInt() == 1;
            if (ok) {
                m_hello = header;
                m_helloValid = true;
            }
            emit helloFinished(id, ok, header);
        } else if (state.kind == RequestKind::Probe) {
            emit probeFinished(id, header.value(QStringLiteral("ok")).toBool(), header);
        } else {
            const bool ok = header.value(QStringLiteral("ok")).toBool();
            const QString model = m_loadModels.take(id);
            if (ok)
                m_loadedModel = model;
            else
                m_loadedModel.clear();
            emit loadFinished(id, ok, header.value(QStringLiteral("error")).toString());
        }
        touchIdle();
        return;
    }

    if (!header.contains(QStringLiteral("job")))
        return;

    const quint64 jobId = quint64(header.value(QStringLiteral("job")).toInteger());
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end() || it->generation != generation)
        return;

    if (header.contains(QStringLiteral("fraction"))) {
        if (it->cancelled)
            return;
        if (++m_progressFrames[jobId] > kMaxProgressFramesPerJob) {
            m_protocolFailed = true;
            JobResult result;
            result.jobId = jobId;
            result.capability = it->request.capability;
            result.source = it->request.source;
            result.error = ErrorCode::EngineFailed;
            finishJob(jobId, result);
            m_reader = runtime::FrameReader();
            m_process.kill();
            return;
        }
        pendingProgress.insert(jobId, header.value(QStringLiteral("fraction")).toDouble());
        return;
    }
    if (!header.contains(QStringLiteral("ok"))) {
        if (!it->cancelled && header.contains(QStringLiteral("text")))
            emit jobPartial(jobId, header.value(QStringLiteral("text")).toString());
        return;
    }

    pendingProgress.remove(jobId);
    JobResult result;
    result.jobId = jobId;
    result.capability = it->request.capability;
    result.source = it->request.source;
    result.error = header.value(QStringLiteral("ok")).toBool()
        ? ErrorCode::None
        : errorFromId(header.value(QStringLiteral("error")).toString())
              .value_or(ErrorCode::EngineFailed);
    result.text = header.value(QStringLiteral("text")).toString();
    result.language = header.value(QStringLiteral("language")).toString();
    result.confidence = header.value(QStringLiteral("confidence")).toDouble(-1);
    result.engineId = header.value(QStringLiteral("engine")).toString();
    result.engineVersion = header.value(QStringLiteral("engineVersion")).toString();
    result.modelId = header.value(QStringLiteral("model")).toString();
    result.extra = header.value(QStringLiteral("extra")).toObject();

    const QJsonArray segments = header.value(QStringLiteral("segments")).toArray();
    for (const QJsonValue &value : segments) {
        const QJsonObject object = value.toObject();
        Segment segment;
        segment.startMs = object.value(QStringLiteral("startMs")).toInteger(-1);
        segment.endMs = object.value(QStringLiteral("endMs")).toInteger(-1);
        segment.text = object.value(QStringLiteral("text")).toString();
        segment.confidence = object.value(QStringLiteral("confidence")).toDouble(-1);
        result.segments.append(segment);
    }

    finishJob(jobId, result);
}

void AiRuntimeClient::finishJob(quint64 jobId, JobResult result)
{
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;
    const ErrorCode terminal = it->killReason != ErrorCode::None
        ? it->killReason
        : (it->cancelled ? ErrorCode::Cancelled : ErrorCode::None);
    m_jobs.erase(it);
    m_progressFrames.remove(jobId);
    result.jobId = jobId;
    if (terminal != ErrorCode::None)
        result.error = terminal;
    if (result.error == ErrorCode::Cancelled) {
        result.text.clear();
        result.segments.clear();
        result.language.clear();
        result.confidence = -1;
        result.extra = {};
    }
    emit jobFinished(result);
    touchIdle();
}

void AiRuntimeClient::onProcessStopped()
{
    if (m_stopHandled || m_inStopHandler)
        return;
    m_stopHandled = true;
    m_inStopHandler = true;
    m_runtimeTempDir.reset();
    onStandardError();
    m_shuttingDown = false;
    stopIdle();
    drainStopped(m_generation);
}

void AiRuntimeClient::drainStopped(int generation)
{
    if (!m_stopHandled || generation != m_generation) {
        m_inStopHandler = false;
        return;
    }
    if (!m_protocolFailed) {
        m_reader.feed(m_process.readAllStandardOutput());
        if (m_reader.failed()) {
            m_protocolFailed = true;
            m_reader = runtime::FrameReader();
        }
    }
    if (processFrames(generation)) {
        QTimer::singleShot(0, this, [this, generation] { drainStopped(generation); });
        return;
    }
    finishStop(generation);
}

void AiRuntimeClient::finishStop(int stoppedGeneration)
{
    m_reader = runtime::FrameReader();
    m_outbox.clear();
    m_helloValid = false;
    m_loadedModel.clear();

    const auto requestIds = m_requests.keys();
    for (const quint64 id : requestIds) {
        auto it = m_requests.find(id);
        if (it == m_requests.end() || it->generation > stoppedGeneration)
            continue;
        const RequestState state = it.value();
        m_requests.erase(it);
        if (state.kind == RequestKind::Hello) {
            if (state.helloEpoch != m_helloEpoch)
                continue;
            emit helloFinished(id, false, {});
        } else if (state.kind == RequestKind::Probe) {
            emit probeFinished(id, false, {});
        } else {
            m_loadModels.remove(id);
            emit loadFinished(id, false, QStringLiteral("runtime_crashed"));
        }
    }

    const auto jobIds = m_jobs.keys();
    for (const quint64 id : jobIds) {
        auto it = m_jobs.find(id);
        if (it == m_jobs.end() || it->generation > stoppedGeneration)
            continue;
        ErrorCode error = it->killReason;
        if (error == ErrorCode::None)
            error = it->cancelled ? ErrorCode::Cancelled : ErrorCode::RuntimeCrashed;
        JobResult result;
        result.jobId = id;
        result.capability = it->request.capability;
        result.source = it->request.source;
        result.error = error;
        m_jobs.erase(it);
        m_progressFrames.remove(id);
        emit jobFinished(result);
    }

    if (m_stderrBytes > 0)
        qCInfo(lightningAi) << "runtime stderr bytes" << m_stderrBytes;

    if (!m_deferredFrames.isEmpty())
        dispatchDeferred();

    m_inStopHandler = false;
    emit exited();
}

ProcessRuntimeFactory::ProcessRuntimeFactory(QObject *parent)
    : QObject(parent)
    , m_owner(parent)
{
}

ProcessRuntimeFactory::~ProcessRuntimeFactory()
{
    const auto current = m_runtimes.values();
    for (AiRuntimeClient *runtime : current)
        delete runtime;
    m_runtimes.clear();

    const auto retired = m_retired.values();
    for (AiRuntimeClient *runtime : retired)
        delete runtime;
    m_retired.clear();
}

void ProcessRuntimeFactory::retire(AiRuntimeClient *runtime)
{
    if (!runtime)
        return;
    if (!runtime->isRunning()) {
        delete runtime;
        return;
    }
    m_retired.insert(runtime);
    connect(runtime, &AiRuntime::exited, this, [this, runtime] {
        if (!m_retired.contains(runtime) || runtime->isRunning())
            return;
        m_retired.remove(runtime);
        runtime->deleteLater();
    });
}

void ProcessRuntimeFactory::shutdownAll()
{
    const auto runtimes = m_runtimes.values();
    for (AiRuntimeClient *runtime : runtimes)
        runtime->shutdown();
    const auto retired = m_retired.values();
    for (AiRuntimeClient *runtime : retired)
        runtime->shutdown();
}

void ProcessRuntimeFactory::shutdownEngine(const QString &engineId)
{
    const auto it = m_runtimes.constFind(engineId);
    if (it != m_runtimes.constEnd())
        it.value()->shutdown();
}

AiRuntime *ProcessRuntimeFactory::runtimeFor(const QString &engineId,
                                             const QString &executablePath)
{
    auto existing = m_runtimes.find(engineId);
    if (existing != m_runtimes.end() && m_paths.value(engineId) == executablePath)
        return existing.value();

    if (existing != m_runtimes.end()) {
        AiRuntimeClient *previous = existing.value();
        m_runtimes.erase(existing);
        m_paths.remove(engineId);
        retire(previous);
    }

    auto *runtime = new AiRuntimeClient(executablePath, m_owner);
    m_runtimes.insert(engineId, runtime);
    m_paths.insert(engineId, executablePath);
    return runtime;
}

} // namespace lightning::ai
