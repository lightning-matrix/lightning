#include "ai/AiRuntimeClient.h"

#include "ai/AiLog.h"

#include <QCoreApplication>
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

} // namespace

AiRuntimeClient::AiRuntimeClient(QString executablePath, QObject *parent)
    : AiRuntime(parent)
    , m_executablePath(std::move(executablePath))
{
    m_idleTimer.setSingleShot(true);
    connect(&m_idleTimer, &QTimer::timeout, this, &AiRuntimeClient::onIdleTimeout);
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
                    onProcessStopped();
            });
}

AiRuntimeClient::~AiRuntimeClient()
{
    m_idleTimer.stop();
    disconnect(&m_process, nullptr, this, nullptr);
    if (m_process.state() != QProcess::NotRunning) {
        m_process.kill();
        m_process.waitForFinished(kQuitKillMs);
    }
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

int AiRuntimeClient::spawnCount() const
{
    return m_spawnCount;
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
#endif
    for (auto it = m_extraEnvironment.constBegin(); it != m_extraEnvironment.constEnd();
         ++it) {
        environment.insert(it.key(), it.value());
    }
    return environment;
}

void AiRuntimeClient::startIfNeeded()
{
    if (m_process.state() != QProcess::NotRunning || m_executablePath.isEmpty())
        return;

    m_reader = runtime::FrameReader();
    m_outbox.clear();
    m_stderrBytes = 0;
    m_stopHandled = false;
    m_shuttingDown = false;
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
    m_process.start();
    if (m_idleMs > 0)
        m_idleTimer.start(m_idleMs);
}

void AiRuntimeClient::sendFrame(const QJsonObject &header, const QByteArray &payload)
{
    const QByteArray frame = runtime::encodeFrame(header, payload);
    if (frame.isEmpty())
        return;
    m_outbox.append(frame);
    if (m_process.state() == QProcess::Running)
        flushOutbox();
}

void AiRuntimeClient::flushOutbox()
{
    if (m_outbox.isEmpty())
        return;
    if (m_process.state() != QProcess::Running)
        return;
    m_process.write(m_outbox);
    m_outbox.clear();
}

void AiRuntimeClient::hello()
{
    if (m_executablePath.isEmpty()) {
        emit helloFinished(false, {});
        return;
    }
    if (m_helloValid) {
        emit helloFinished(true, m_hello);
        touchIdle();
        return;
    }
    startIfNeeded();
    const quint64 id = m_nextRequestId++;
    m_requests.insert(id, RequestKind::Hello);
    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("hello"));
    header.insert(QStringLiteral("protocol"), 1);
    header.insert(QStringLiteral("re"), QJsonValue(double(id)));
    sendFrame(header);
}

quint64 AiRuntimeClient::probe(const QString &modelPath, Capability capability)
{
    const quint64 id = m_nextRequestId++;
    if (m_executablePath.isEmpty()) {
        emit probeFinished(id, false, {});
        return id;
    }
    startIfNeeded();
    m_requests.insert(id, RequestKind::Probe);
    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("probe"));
    header.insert(QStringLiteral("re"), QJsonValue(double(id)));
    header.insert(QStringLiteral("modelPath"), modelPath);
    header.insert(QStringLiteral("capability"), capabilityId(capability));
    sendFrame(header);
    return id;
}

quint64 AiRuntimeClient::load(const QString &modelPath, Capability capability, int threads)
{
    return loadModels({ modelPath }, capability, threads);
}

quint64 AiRuntimeClient::loadModels(const QStringList &modelPaths,
                                    Capability capability, int threads)
{
    const quint64 id = m_nextRequestId++;
    if (m_executablePath.isEmpty()) {
        emit loadFinished(id, false, QStringLiteral("runtime_missing"));
        return id;
    }
    startIfNeeded();
    m_requests.insert(id, RequestKind::Load);
    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("load"));
    header.insert(QStringLiteral("re"), QJsonValue(double(id)));
    header.insert(QStringLiteral("modelPath"), modelPaths.value(0));
    header.insert(QStringLiteral("models"), QJsonArray::fromStringList(modelPaths));
    header.insert(QStringLiteral("capability"), capabilityId(capability));
    header.insert(QStringLiteral("threads"), threads);
    sendFrame(header);
    return id;
}

void AiRuntimeClient::run(quint64 jobId, const JobRequest &request)
{
    if (m_jobs.contains(jobId))
        return;

    ActiveJob job;
    job.request = request;
    m_jobs.insert(jobId, job);

    if (m_executablePath.isEmpty()) {
        JobResult result;
        result.error = ErrorCode::RuntimeMissing;
        result.capability = request.capability;
        result.source = request.source;
        finishJob(jobId, result);
        return;
    }

    startIfNeeded();
    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("run"));
    header.insert(QStringLiteral("job"), QJsonValue(double(jobId)));
    header.insert(QStringLiteral("capability"), capabilityId(request.capability));
    header.insert(QStringLiteral("params"), request.params);
    header.insert(QStringLiteral("payloadInfo"), request.payloadInfo);
    sendFrame(header, request.payload);
    m_idleTimer.stop();

    QTimer::singleShot(watchdogMs(request.capability), this, [this, jobId] {
        auto it = m_jobs.find(jobId);
        if (it == m_jobs.end() || it->killReason != ErrorCode::None)
            return;
        it->killReason = ErrorCode::Timeout;
        m_process.kill();
    });
}

void AiRuntimeClient::cancel(quint64 jobId)
{
    if (!m_jobs.contains(jobId))
        return;

    QJsonObject header;
    header.insert(QStringLiteral("op"), QStringLiteral("cancel"));
    header.insert(QStringLiteral("job"), QJsonValue(double(jobId)));
    sendFrame(header);

    QTimer::singleShot(kCancelKillMs, this, [this, jobId] {
        auto it = m_jobs.find(jobId);
        if (it == m_jobs.end() || it->killReason != ErrorCode::None)
            return;
        it->killReason = ErrorCode::Cancelled;
        m_process.kill();
    });
}

void AiRuntimeClient::shutdown()
{
    if (m_process.state() == QProcess::NotRunning)
        return;
    m_shuttingDown = true;
    sendFrame(QJsonObject{{QStringLiteral("op"), QStringLiteral("shutdown")}});
    QTimer::singleShot(kIdleKillMs, this, [this] {
        if (m_process.state() != QProcess::NotRunning)
            m_process.kill();
    });
}

void AiRuntimeClient::shutdownNow()
{
    if (m_process.state() == QProcess::NotRunning)
        return;
    m_shuttingDown = true;
    sendFrame(QJsonObject{{QStringLiteral("op"), QStringLiteral("shutdown")}});
    QTimer::singleShot(kQuitKillMs, this, [this] {
        if (m_process.state() != QProcess::NotRunning)
            m_process.kill();
    });
}

void AiRuntimeClient::touchIdle()
{
    if (m_idleMs > 0 && m_process.state() != QProcess::NotRunning)
        m_idleTimer.start(m_idleMs);
}

void AiRuntimeClient::onIdleTimeout()
{
    if (!m_jobs.isEmpty() || !m_requests.isEmpty())
        return;
    if (m_process.state() == QProcess::NotRunning)
        return;
    m_shuttingDown = true;
    sendFrame(QJsonObject{{QStringLiteral("op"), QStringLiteral("shutdown")}});
    QTimer::singleShot(kIdleKillMs, this, [this] {
        if (m_process.state() != QProcess::NotRunning)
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
    m_reader.feed(m_process.readAllStandardOutput());
    if (m_reader.failed()) {
        m_process.kill();
        return;
    }
    while (auto frame = m_reader.next())
        handleFrame(*frame);
}

void AiRuntimeClient::handleFrame(const runtime::Frame &frame)
{
    const QJsonObject header = frame.header;

    if (header.contains(QStringLiteral("re"))) {
        const quint64 id = quint64(header.value(QStringLiteral("re")).toInteger());
        auto request = m_requests.find(id);
        if (request == m_requests.end())
            return;
        const RequestKind kind = request.value();
        m_requests.erase(request);
        if (kind == RequestKind::Hello) {
            const bool ok = header.value(QStringLiteral("protocol")).toInt() == 1;
            if (ok) {
                m_hello = header;
                m_helloValid = true;
            }
            emit helloFinished(ok, header);
        } else if (kind == RequestKind::Probe) {
            emit probeFinished(id, header.value(QStringLiteral("ok")).toBool(), header);
        } else {
            emit loadFinished(id, header.value(QStringLiteral("ok")).toBool(),
                              header.value(QStringLiteral("error")).toString());
        }
        touchIdle();
        return;
    }

    if (!header.contains(QStringLiteral("job")))
        return;

    const quint64 jobId = quint64(header.value(QStringLiteral("job")).toInteger());
    if (header.contains(QStringLiteral("fraction"))) {
        emit jobProgress(jobId, header.value(QStringLiteral("fraction")).toDouble());
        return;
    }
    if (!header.contains(QStringLiteral("ok"))) {
        if (header.contains(QStringLiteral("text")))
            emit jobPartial(jobId, header.value(QStringLiteral("text")).toString());
        return;
    }

    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end())
        return;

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
    m_jobs.erase(it);
    result.jobId = jobId;
    emit jobFinished(result);
    touchIdle();
}

void AiRuntimeClient::onProcessStopped()
{
    if (m_stopHandled)
        return;
    m_stopHandled = true;
    onStandardError();
    m_shuttingDown = false;
    m_idleTimer.stop();
    m_reader = runtime::FrameReader();
    m_outbox.clear();
    m_helloValid = false;

    const auto requestIds = m_requests.keys();
    for (const quint64 id : requestIds) {
        const RequestKind kind = m_requests.take(id);
        if (kind == RequestKind::Hello)
            emit helloFinished(false, {});
        else if (kind == RequestKind::Probe)
            emit probeFinished(id, false, {});
        else
            emit loadFinished(id, false, QStringLiteral("runtime_crashed"));
    }

    const auto jobIds = m_jobs.keys();
    for (const quint64 id : jobIds) {
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            continue;
        ErrorCode error = it->killReason;
        if (error == ErrorCode::None)
            error = ErrorCode::RuntimeCrashed;
        JobResult result;
        result.jobId = id;
        result.capability = it->request.capability;
        result.source = it->request.source;
        result.error = error;
        m_jobs.erase(it);
        emit jobFinished(result);
    }

    if (m_stderrBytes > 0)
        qCInfo(lightningAi) << "runtime stderr bytes" << m_stderrBytes;
    emit exited();
}

ProcessRuntimeFactory::ProcessRuntimeFactory(QObject *parent)
    : m_owner(parent)
{
}

ProcessRuntimeFactory::~ProcessRuntimeFactory()
{
    for (auto it = m_runtimes.begin(); it != m_runtimes.end(); ++it)
        delete it.value();
    m_runtimes.clear();
}

void ProcessRuntimeFactory::shutdownAll()
{
    for (AiRuntimeClient *runtime : std::as_const(m_runtimes))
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
        delete existing.value();
        m_runtimes.erase(existing);
    }

    auto *runtime = new AiRuntimeClient(executablePath, m_owner);
    m_runtimes.insert(engineId, runtime);
    m_paths.insert(engineId, executablePath);
    return runtime;
}

} // namespace lightning::ai
