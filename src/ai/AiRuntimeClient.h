#pragma once

#include "ai/AiTypes.h"
#include "ai/runtime/AiFrame.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTimer>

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

    virtual void hello() = 0;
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

signals:
    void helloFinished(bool ok, const QJsonObject &hello);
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

    void hello() override;
    quint64 probe(const QString &modelPath, Capability capability) override;
    quint64 load(const QString &modelPath, Capability capability, int threads) override;
    quint64 loadModels(const QStringList &modelPaths, Capability capability,
                       int threads) override;
    void run(quint64 jobId, const JobRequest &request) override;
    void cancel(quint64 jobId) override;
    void shutdown() override;
    void shutdownNow();

    int spawnCount() const override;
    qint64 stderrBytes() const { return m_stderrBytes; }

    void setIdleTimeoutForTest(int milliseconds);
    void setWatchdogTimeoutForTest(int milliseconds);
    void setExtraEnvironment(const QHash<QString, QString> &values);

private:
    enum class RequestKind { Hello, Probe, Load };

    struct ActiveJob {
        JobRequest request;
        ErrorCode killReason = ErrorCode::None;
    };

    void startIfNeeded();
    void sendFrame(const QJsonObject &header, const QByteArray &payload = {});
    void flushOutbox();
    void onReadyRead();
    void onStandardError();
    void handleFrame(const runtime::Frame &frame);
    void onProcessStopped();
    void finishJob(quint64 jobId, JobResult result);
    void touchIdle();
    void onIdleTimeout();
    void failPendingRequests();
    int watchdogMs(Capability capability) const;
    QProcessEnvironment minimalEnvironment() const;

    QString m_executablePath;
    QProcess m_process;
    runtime::FrameReader m_reader;
    QByteArray m_outbox;
    QTimer m_idleTimer;

    QHash<quint64, RequestKind> m_requests;
    QHash<quint64, ActiveJob> m_jobs;
    QHash<QString, QString> m_extraEnvironment;

    QJsonObject m_hello;
    bool m_helloValid = false;
    bool m_stopHandled = true;
    bool m_shuttingDown = false;
    int m_spawnCount = 0;
    int m_idleMs = 120'000;
    int m_watchdogOverrideMs = 0;
    quint64 m_nextRequestId = 1;
    qint64 m_stderrBytes = 0;
};

class ProcessRuntimeFactory final : public AiRuntimeFactory
{
public:
    explicit ProcessRuntimeFactory(QObject *parent = nullptr);
    ~ProcessRuntimeFactory() override;
    AiRuntime *runtimeFor(const QString &engineId, const QString &executablePath) override;
    void shutdownAll();
    void shutdownEngine(const QString &engineId) override;

private:
    QObject *m_owner = nullptr;
    QHash<QString, AiRuntimeClient *> m_runtimes;
    QHash<QString, QString> m_paths;
};

} // namespace lightning::ai
