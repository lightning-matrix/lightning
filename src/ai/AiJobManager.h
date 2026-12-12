#pragma once

#include "ai/AiEngineRegistry.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"
#include "app/ResourcePolicy.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>

#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace lightning::ai {

struct DeferredAiInput
{
    qint64 maxBytes = 0;
    std::function<bool()> current;
    std::function<bool()> budgetAvailable;
    std::function<ErrorCode(QByteArray &)> fill;
};

class AiJobManager : public QObject
{
    Q_OBJECT

public:
    using SelectionResolver =
        std::function<std::optional<std::pair<EngineInfo, QString>>(Capability)>;

    AiJobManager(AiRuntimeFactory *runtimes, SelectionResolver resolver,
                 lightning::ResourcePolicy *policy = nullptr,
                 QObject *parent = nullptr);
    ~AiJobManager() override;

    quint64 submit(JobRequest request,
                   std::shared_ptr<DeferredAiInput> deferred = {});
    void cancel(quint64 jobId);
    void cancelAll();
    void invalidateEvent(const QString &roomId, const QString &eventId);
    void setCapabilityEnabled(Capability capability, bool enabled);
    static constexpr int kMaxQueuedPerCapability = 4;
    int queuedCount(Capability capability) const;
    bool isRunning(quint64 jobId) const;
    bool isAdmitted(quint64 jobId) const;
    lightning::AiAdmission admissionForJob(quint64 jobId) const;
    qint64 queuedPreparedBytes() const;
    void terminate(quint64 jobId);
    void forgetLoadedModels();

    // Re-evaluates holds and preemption deadlines; the production timer calls
    // this, and tests advance an injected clock then call it directly.
    void recheckAdmissions();
    void setClockForTest(std::function<quint64()> clock);

signals:
    void jobProgress(quint64 jobId, double fraction);
    void jobPartial(quint64 jobId, const QString &text);
    void jobStarted(quint64 jobId);
    void jobDispatched(quint64 jobId);
    void cancelExternalAdmission(quint64 admissionId);
    void jobFinished(const lightning::ai::JobResult &result);

private:
    struct Job {
        quint64 id = 0;
        JobRequest request;
        std::shared_ptr<DeferredAiInput> deferred;
        EngineInfo engine;
        QString modelPath;
        QStringList modelPaths;
        AiRuntime *runtime = nullptr;
        lightning::AiAdmission admission;
        bool granted = false;
        bool started = false;
        bool dispatched = false;
        bool cancelRequested = false;
        bool terminateSent = false;
        bool resultSent = false;
    };

    struct LoadState
    {
        quint64 jobId = 0;
        quint64 requestId = 0;
        quint64 generation = 0;
        Capability capability = Capability::Transcription;
        QStringList paths;
        QHash<quint64, QPair<bool, QString>> earlyReplies;
    };


    void refuse(quint64 jobId, const JobRequest &request, ErrorCode error,
                const QString &admissionReason = QString());
    void startJob(quint64 jobId);
    void runJob(AiRuntime *runtime, quint64 jobId);
    void schedule();
    void scheduleOnce();
    void connectRuntime(AiRuntime *runtime);
    void onRuntimeFinished(AiRuntime *runtime, const JobResult &result,
                           bool processExited = false);
    void onRuntimeExited(AiRuntime *runtime);
    void onRuntimeDestroyed(AiRuntime *runtime);
    void onLoadFinished(AiRuntime *runtime, quint64 requestId, bool ok,
                        const QString &errorId);
    void cancelRunning(AiRuntime *runtime, quint64 jobId);
    void dropQueued(quint64 jobId);
    bool authorize(Job &job);
    void cancelTarget(quint64 jobId);
    void terminateTarget(quint64 jobId);
    void release(Job &job);
    void armAdmissionTimer();
    void deferScheduling(AiRuntime *runtime);
    quint64 nowMs() const;
    static bool matchesEvent(const Job &job, const QString &roomId,
                             const QString &eventId);

    AiRuntimeFactory *m_runtimes = nullptr;
    SelectionResolver m_resolver;
    lightning::ResourcePolicy *m_policy = nullptr;
    QHash<quint64, Job> m_jobs;
    QList<quint64> m_queue;
    QHash<AiRuntime *, quint64> m_running;
    QHash<AiRuntime *, LoadState> m_loads;
    QHash<AiRuntime *, QPair<Capability, QStringList>> m_loaded;
    QHash<AiRuntime *, quint64> m_processGeneration;
    QSet<AiRuntime *> m_connected;
    QSet<AiRuntime *> m_crashed;
    QSet<Capability> m_enabled;
    quint64 m_nextJobId = 0;
    std::function<quint64()> m_clock;
    QTimer *m_admissionTimer = nullptr;
    bool m_scheduling = false;
    bool m_scheduleAgain = false;
    bool m_scheduleDeferred = false;
};

} // namespace lightning::ai
