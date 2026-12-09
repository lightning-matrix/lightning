#pragma once

#include "ai/AiEngineRegistry.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>

#include <functional>
#include <optional>
#include <utility>

namespace lightning::ai {

class AiJobManager : public QObject
{
    Q_OBJECT

public:
    using SelectionResolver =
        std::function<std::optional<std::pair<EngineInfo, QString>>(Capability)>;

    AiJobManager(AiRuntimeFactory *runtimes, SelectionResolver resolver,
                 QObject *parent = nullptr);
    ~AiJobManager() override;

    quint64 submit(JobRequest request);
    void cancel(quint64 jobId);
    void cancelAll();
    void invalidateEvent(const QString &roomId, const QString &eventId);
    void setCapabilityEnabled(Capability capability, bool enabled);
    void forgetLoadedModels() { m_loaded.clear(); }
    int queuedCount(Capability capability) const;
    bool isRunning(quint64 jobId) const;

signals:
    void jobProgress(quint64 jobId, double fraction);
    void jobPartial(quint64 jobId, const QString &text);
    void jobFinished(const lightning::ai::JobResult &result);

private:
    struct Job {
        quint64 id = 0;
        JobRequest request;
        EngineInfo engine;
        QString modelPath;
        QStringList modelPaths;
        AiRuntime *runtime = nullptr;
        bool cancelled = false;
    };

    struct LoadState
    {
        quint64 jobId = 0;
        Capability capability = Capability::Transcription;
        QStringList paths;
        quint64 requestId = 0;
    };

    static constexpr int kMaxQueuedPerCapability = 4;

    void refuse(quint64 jobId, const JobRequest &request, ErrorCode error);
    void startJob(quint64 jobId);
    void schedule();
    void connectRuntime(AiRuntime *runtime);
    void onLoadFinished(AiRuntime *runtime, quint64 requestId, bool ok,
                        const QString &errorId);
    void onRuntimeFinished(AiRuntime *runtime, const JobResult &result);
    void onRuntimeExited(AiRuntime *runtime);
    void onRuntimeDestroyed(AiRuntime *runtime);
    void cancelRunning(AiRuntime *runtime, quint64 jobId);
    void dropQueued(quint64 jobId);
    static bool matchesEvent(const Job &job, const QString &roomId,
                             const QString &eventId);

    AiRuntimeFactory *m_runtimes = nullptr;
    SelectionResolver m_resolver;
    QHash<quint64, Job> m_jobs;
    QList<quint64> m_queue;
    QHash<AiRuntime *, quint64> m_running;
    QHash<AiRuntime *, LoadState> m_loads;
    QHash<AiRuntime *, QPair<Capability, QStringList>> m_loaded;
    QSet<AiRuntime *> m_connected;
    QSet<Capability> m_enabled;
    quint64 m_nextJobId = 0;
};

} // namespace lightning::ai
