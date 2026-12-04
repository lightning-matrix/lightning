#pragma once

#include "ai/AiTypes.h"
#include "ai/runtime/AiFrame.h"

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>

#include <functional>
#include <memory>

namespace lightning::ai {

class AiRuntime : public QObject
{
    Q_OBJECT

public:
    explicit AiRuntime(QObject *parent = nullptr)
        : QObject(parent)
    {
    }
    ~AiRuntime() override = default;

    virtual quint64 hello() = 0;
    virtual quint64 probe(const QString &modelPath, Capability capability) = 0;
    virtual quint64 load(const QString &modelPath, Capability capability, int threads) = 0;
    // Loads a complete set; the default keeps single-model runtimes working.
    virtual quint64 loadModels(const QStringList &modelPaths, Capability capability,
                               int threads)
    {
        return load(modelPaths.value(0), capability, threads);
    }
    virtual void run(quint64 jobId, const JobRequest &request) = 0;
    virtual void cancel(quint64 jobId) = 0;
    virtual void shutdown() = 0;
    virtual int spawnCount() const { return 0; }
    virtual QString loadedModel() const { return {}; }
    virtual QStringList loadedModels() const { return loadedModel().isEmpty() ? QStringList() : QStringList{loadedModel()}; }
    virtual bool isRunning() const { return false; }
    virtual void restart() {}

signals:
    void helloFinished(quint64 requestId, bool ok, const QJsonObject &hello);
    void probeFinished(quint64 requestId, bool ok, const QJsonObject &result);
    void loadFinished(quint64 requestId, bool ok, const QString &errorId);
    void jobProgress(quint64 jobId, double fraction);
    void jobPartial(quint64 jobId, const QString &text);
    void jobFinished(const lightning::ai::JobResult &result);
    void exited();
};

class AiRuntimeFactory
{
public:
    virtual ~AiRuntimeFactory() = default;
    virtual AiRuntime *runtimeFor(const QString &engineId,
                                  const QString &executablePath) = 0;
    virtual void shutdownEngine(const QString &engineId) { Q_UNUSED(engineId) }
};

class AiRuntimeClient final : public AiRuntime
{
    Q_OBJECT

public:
    explicit AiRuntimeClient(QString executablePath, QObject *parent = nullptr);
    ~AiRuntimeClient() override;

    quint64 hello() override;
    quint64 probe(const QString &modelPath, Capability capability) override;
    quint64 load(const QString &modelPath, Capability capability, int threads) override;
    quint64 loadModels(const QStringList &modelPaths, Capability capability,
                       int threads) override;
    void run(quint64 jobId, const JobRequest &request) override;
    void cancel(quint64 jobId) override;
    void shutdown() override;
    void shutdownNow();
    void restart() override;

    int spawnCount() const override;
    QString loadedModel() const override { return shouldDefer() ? QString() : m_loadedModels.value(0); }
    QStringList loadedModels() const override { return shouldDefer() ? QStringList() : m_loadedModels; }
    bool isRunning() const override { return m_process.state() != QProcess::NotRunning; }
    qint64 stderrBytes() const { return m_stderrBytes; }
    QString runtimeTempPathForTest() const;
    bool isShuttingDownForTest() const { return m_shuttingDown; }

    void setIdleTimeoutForTest(int milliseconds);
    void setWatchdogTimeoutForTest(int milliseconds);
    void setExtraEnvironment(const QHash<QString, QString> &values);
    void setClockForTest(std::function<qint64()> clock);
    void runDueTimersForTest();
    void setLaunchFailureForTest(bool fail);

private:
    enum class RequestKind { Hello, Probe, Load };

    struct RequestState {
        RequestKind kind = RequestKind::Hello;
        Capability capability = Capability::Transcription;
        int generation = 0;
        quint64 helloEpoch = 0;
    };

    struct ActiveJob {
        JobRequest request;
        ErrorCode killReason = ErrorCode::None;
        int generation = 0;
        bool cancelled = false;
    };

    struct DeferredFrame {
        QByteArray bytes;
        quint64 runJobId = 0;
        quint64 loadWatchId = 0;
    };

    struct OutboxFrame {
        QByteArray bytes;
        quint64 runJobId = 0;
        quint64 loadWatchId = 0;
    };

    bool startIfNeeded();
    int generationForRequest(bool defer) const;
    void queueLaunchFailure();
    void sendFrame(const QJsonObject &header, const QByteArray &payload = {});
    bool shouldDefer() const;
    void queueFrame(const QByteArray &frame, quint64 runJobId = 0,
                    quint64 loadWatchId = 0);
    void dispatchDeferred();
    void flushOutbox();
    void onReadyRead();
    void onStandardError();
    void readFrames(int generation);
    bool processFrames(int generation);
    void drainStopped(int generation);
    void finishStop(int generation);
    void handleFrame(const runtime::Frame &frame, int generation,
                     QHash<quint64, double> &pendingProgress);
    void onProcessStopped();
    void finishJob(quint64 jobId, JobResult result);
    void startWatchdog(quint64 jobId, int generation);
    void startLoadWatchdog(quint64 requestId, int generation);
    void touchIdle();
    void stopIdle();
    void armIdle();
    void onIdleTimeout();
    int scheduleDeadline(int milliseconds, std::function<void()> action);
    void cancelDeadline(int id);
    void fireDeadline(int id);
    qint64 clockNow() const;
    int watchdogMs(Capability capability) const;
    QProcessEnvironment minimalEnvironment() const;

    QString m_executablePath;
    QProcess m_process;
    runtime::FrameReader m_reader;
    QList<OutboxFrame> m_outbox;
    struct Deadline {
        int id = 0;
        qint64 at = 0;
        std::function<void()> action;
    };
    QList<Deadline> m_deadlines;
    std::function<qint64()> m_testClock;
    QElapsedTimer m_clock;
    int m_nextDeadlineId = 0;
    int m_idleDeadline = 0;

    QHash<quint64, RequestState> m_requests;
    QHash<quint64, QStringList> m_loadModels;
    std::unique_ptr<QTemporaryDir> m_runtimeTempDir;
    QHash<quint64, ActiveJob> m_jobs;
    QHash<quint64, int> m_progressFrames;
    QList<DeferredFrame> m_deferredFrames;
    QHash<QString, QString> m_extraEnvironment;

    QJsonObject m_hello;
    QStringList m_loadedModels;
    bool m_helloValid = false;
    bool m_stopHandled = true;
    bool m_inStopHandler = false;
    bool m_shuttingDown = false;
    bool m_protocolFailed = false;
    bool m_launchFailureForTest = false;
    int m_generation = 0;
    int m_spawnCount = 0;
    int m_idleMs = 120'000;
    int m_watchdogOverrideMs = 0;
    quint64 m_nextRequestId = 1;
    quint64 m_helloEpoch = 0;
    qint64 m_stderrBytes = 0;
};

class ProcessRuntimeFactory final : public QObject, public AiRuntimeFactory
{
public:
    explicit ProcessRuntimeFactory(QObject *parent = nullptr);
    ~ProcessRuntimeFactory() override;
    AiRuntime *runtimeFor(const QString &engineId, const QString &executablePath) override;
    void shutdownAll();
    void shutdownEngine(const QString &engineId) override;

private:
    void retire(AiRuntimeClient *runtime);

    QObject *m_owner = nullptr;
    QHash<QString, AiRuntimeClient *> m_runtimes;
    QHash<QString, QString> m_paths;
    QSet<AiRuntimeClient *> m_retired;
};

} // namespace lightning::ai
