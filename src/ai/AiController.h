#pragma once

#include "ai/AiEngineRegistry.h"
#include "ai/AiModelManager.h"
#include "ai/AiResultStore.h"
#include "ai/AiTypes.h"

#include <QHash>
#include <QObject>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QSet>

#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace lightning::ai {

class AiJobManager;
class AiRuntimeFactory;
class AiSettings;
class ProcessRuntimeFactory;

#define LIGHTNING_AI_SOURCE_SCOPED_PREPARERS 1
#define LIGHTNING_AI_ADMISSION_GATE 1

class SourcePreparer
{
public:
    virtual ~SourcePreparer() = default;
    virtual bool accepts(const QString &roomId, const QString &eventId) const = 0;
    // Pane-scoped requests only run preparers that consume the captured source.
    virtual bool acceptsCapturedSource() const { return false; }
    virtual bool acceptsSource(const SourceScope &source, const QString &eventId) const
    {
        return acceptsCapturedSource() && accepts(source.roomId, eventId);
    }
    virtual void prepare(const QString &roomId, const QString &eventId,
                         const QVariantMap &params,
                         std::function<void(std::optional<JobRequest>, ErrorCode)> done) = 0;
    // Preparers that need the captured pane/thread override this instead.
    virtual void prepareForSource(
        const SourceScope &source, const QString &roomId, const QString &eventId,
        const QVariantMap &params,
        std::function<void(std::optional<JobRequest>, ErrorCode)> done)
    {
        Q_UNUSED(source);
        prepare(roomId, eventId, params, std::move(done));
    }
};

class AiController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY settingsChanged)
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)
    Q_PROPERTY(QObject *modelManager READ modelManager CONSTANT)

public:
    explicit AiController(QObject *parent = nullptr,
                          AiRuntimeFactory *runtimeFactory = nullptr);
    ~AiController() override;

    bool enabled() const;
    void setEnabled(bool enabled);

    Q_INVOKABLE bool capabilityEnabled(const QString &capability) const;
    Q_INVOKABLE void setCapabilityEnabled(const QString &capability, bool enabled);

    Q_INVOKABLE QString availability(const QString &capability) const;
    Q_INVOKABLE QString availabilityText(const QString &capability) const;
    Q_INVOKABLE QVariantList engines(const QString &capability) const;
    Q_INVOKABLE void selectEngine(const QString &capability, const QString &id);
    Q_INVOKABLE QVariantList models(const QString &capability) const;
    Q_INVOKABLE void selectModel(const QString &capability, const QString &id);
    Q_INVOKABLE QString selectedModel(const QString &capability) const;
    Q_INVOKABLE int maxSelectedModels(const QString &capability) const;
    Q_INVOKABLE QStringList selectedModels(const QString &capability) const;
    Q_INVOKABLE bool setModelSelected(const QString &capability, const QString &id,
                                      bool selected);
    Q_INVOKABLE bool canRun(const QString &capability, const QString &roomId,
                            const QString &eventId) const;
    Q_INVOKABLE bool canRunInView(const QString &capability, const QString &roomId,
                                  const QString &eventId,
                                  const QString &viewRootId) const;
    Q_INVOKABLE quint64 runForEvent(const QString &capability, const QString &roomId,
                                    const QString &eventId,
                                    const QVariantMap &params = {});
    Q_INVOKABLE quint64 runForEventInPane(
        const QString &paneId, const QString &capability, const QString &roomId,
        const QString &eventId, const QVariantMap &params = {});
    Q_INVOKABLE quint64 runForEventInView(
        const QString &paneId, const QString &viewRootId,
        const QString &capability, const QString &roomId,
        const QString &eventId, const QVariantMap &params = {});
    Q_INVOKABLE QVariantMap result(const QString &eventId,
                                   const QString &capability) const;
    Q_INVOKABLE QVariantMap resultForView(const QString &eventId,
                                          const QString &capability,
                                          const QString &viewRootId) const;
    Q_INVOKABLE QVariantMap resultForPane(const QString &paneId,
                                          const QString &eventId,
                                          const QString &capability,
                                          const QString &viewRootId) const;
    Q_INVOKABLE void cancel(quint64 jobId);
    Q_INVOKABLE void cancelEvent(const QString &eventId, const QString &capability);
    Q_INVOKABLE void discard(const QString &eventId, const QString &capability);
    Q_INVOKABLE void discardForView(const QString &eventId,
                                    const QString &capability,
                                    const QString &viewRootId);
    Q_INVOKABLE void discardForPane(const QString &paneId,
                                    const QString &eventId,
                                    const QString &capability,
                                    const QString &viewRootId);
    Q_INVOKABLE void retry(const QString &eventId, const QString &capability);
    Q_INVOKABLE void retryForView(const QString &eventId,
                                  const QString &capability,
                                  const QString &viewRootId);
    Q_INVOKABLE void retryForPane(const QString &paneId,
                                  const QString &eventId,
                                  const QString &capability,
                                  const QString &viewRootId);
    Q_INVOKABLE void setLabsVisible(bool visible);
    Q_INVOKABLE void downloadModel(const QString &modelId);
    Q_INVOKABLE void cancelModelDownload(const QString &modelId);
    Q_INVOKABLE void removeModel(const QString &modelId);
    Q_INVOKABLE void importModel(const QUrl &localPath, const QString &capability);
    Q_INVOKABLE double modelProgress(const QString &modelId) const;

    quint64 submit(JobRequest request);
    std::optional<JobResult> submitResult(quint64 jobId) const;
    Q_INVOKABLE QVariantMap submittedResult(quint64 jobId) const;
    void registerPreparer(Capability capability,
                          std::unique_ptr<SourcePreparer> preparer);
    bool canRunForEventInView(const QString &paneId, const QString &viewRootId,
                              const QString &capability, const QString &roomId,
                              const QString &eventId) const;

    using SourceCapture = std::function<SourceScope(
        const QString &paneId, const QString &viewRootId,
        const QString &roomId, const QString &eventId)>;
    using SourceIsCurrent = std::function<bool(const SourceScope &)>;
    void setSourceResolver(SourceCapture capture, SourceIsCurrent isCurrent);
    // Locks and account switches stop admission until the transition ends.
    void setAdmissionBlocked(bool blocked);
    bool admissionBlocked() const { return m_admissionBlocked; }
    // Cancels requests whose originating pane is no longer the captured one.
    void revalidateSources();
    void invalidateRoom(const QString &roomId);

    AiEngineRegistry *engineRegistry() const { return m_registry; }
    AiModelManager *modelManager() const { return m_models; }
    AiSettings *settings() const { return m_settings; }
    int revision() const { return m_revision; }
    int spawnCountForTest() const;

    // Lifecycle: account change, logout, app lock and source invalidation.
    void clearAll();
    void accountChanged();
    void invalidateSource(const QString &roomId, const QString &eventId,
                          bool redacted);

signals:
    void settingsChanged();
    void operationStarted(const SourceScope &scope, const QString &eventId);
    void operationDiscarded(const QString &paneId, const QString &viewRootId,
                            const QString &roomId, const QString &eventId);
    void revisionChanged();
    void resultReady(quint64 jobId);

private:
    struct PendingResult
    {
        QString state;
        quint64 jobId = 0;
        QString roomId;
        QString eventId;
        QString accountId;
        QStringList modelIds;
        double progress = 0;
        ErrorCode error = ErrorCode::None;
        QVariantMap params;
        QString capability;
        SourceScope scope;
        quint64 pendingId = 0;
    };

    static QString resultKey(const QString &eventId, const QString &capability,
                             const QString &roomId, const SourceScope &scope);
    QString pendingKeyFor(const QString &eventId, const QString &capability,
                          const QString &viewRootId,
                          const QString &paneId = {}) const;
    void shutdownUnusedEngines();
    void refreshRegistry();
    void bump();
    std::optional<ModelInfo> selectedInfo(Capability capability) const;
    std::optional<std::pair<EngineInfo, QString>> resolveSelection(Capability capability) const;
    bool hasEngineFor(Capability capability) const;
    QList<ModelInfo> installedFor(Capability capability) const;
    bool resolveModels(const JobRequest &request, EngineInfo *engine,
                       QStringList *paths, QStringList *ids,
                       ErrorCode *error) const;
    quint64 startForEvent(const QString &paneId, const QString &viewRootId,
                          const QString &capability, const QString &roomId,
                          const QString &eventId, const QVariantMap &params,
                          const SourceScope *preset = nullptr);
    bool pendingMatches(const QString &key, quint64 pendingId) const;
    bool pendingQueued(const QString &key, quint64 pendingId) const;
    void submitRequest(const QString &key, quint64 pendingId, JobRequest request);
    void onJobFinished(const JobResult &result);
    void finishWithError(const QString &key, ErrorCode error);
    void removeStoredResult(const PendingResult &pending);
    QString availabilityFor(Capability capability) const;
    bool sourceStale(const SourceScope &scope) const;

    std::unique_ptr<ProcessRuntimeFactory> m_ownedRuntimes;
    AiRuntimeFactory *m_runtimes = nullptr;
    AiSettings *m_settings = nullptr;
    AiEngineRegistry *m_registry = nullptr;
    AiModelManager *m_models = nullptr;
    AiJobManager *m_jobs = nullptr;
    SourceCapture m_captureSource;
    SourceIsCurrent m_sourceIsCurrent;
    bool m_admissionBlocked = false;
    mutable AiResultStore m_results;
    QHash<Capability, std::shared_ptr<SourcePreparer>> m_preparers;
    struct JobSlot
    {
        QString key;
        quint64 pendingId = 0;
    };
    QHash<QString, PendingResult> m_pending;
    QHash<quint64, JobSlot> m_jobSlots;
    QHash<quint64, quint64> m_submitJobs;
    QHash<quint64, JobResult> m_submitResults;
    QHash<quint64, JobResult> m_earlyResults;
    QHash<Capability, std::pair<EngineInfo, QString>> m_resolveOverride;
    QHash<QString, double> m_modelProgress;
    quint64 m_generation = 0;
    quint64 m_nextPendingId = 0;
    quint64 m_nextRefusedId = 1ULL << 63;
    int m_revision = 0;
    bool m_labsVisible = false;
    mutable bool m_registryScanned = false;
    bool m_jobRequested = false;
};

} // namespace lightning::ai

