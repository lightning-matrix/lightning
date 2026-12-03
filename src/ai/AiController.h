#pragma once

#include "ai/AiEngineRegistry.h"
#include "ai/AiModelManager.h"
#include "ai/AiResultStore.h"
#include "ai/AiTypes.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QSet>

#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

class QTimer;

namespace lightning {
class ResourcePolicy;
}

namespace lightning::ai {

class AiJobManager;
struct DeferredAiInput;
class AiRuntimeFactory;
class AiSettings;
class ProcessRuntimeFactory;

class SourcePreparer
{
public:
    virtual ~SourcePreparer() = default;
    virtual bool accepts(const QString &roomId, const QString &eventId) const = 0;
    virtual void prepare(const QString &roomId, const QString &eventId,
                         const QVariantMap &params,
                         std::function<void(std::optional<JobRequest>, ErrorCode)> done) = 0;
    // Upper bound on the payload prepare() can produce; the controller reserves
    // it before dispatch and rejects a larger result.
    virtual qint64 preparedReservationBytes(const QVariantMap &params) const;
    // Re-reads the source before a successful result is retained.
    virtual bool sourceCurrent(const JobSource &source) const
    {
        Q_UNUSED(source);
        return true;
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
                          AiRuntimeFactory *runtimeFactory = nullptr,
                          lightning::ResourcePolicy *policy = nullptr);
    ~AiController() override;

    bool enabled() const;
    void setEnabled(bool enabled);
    void setAccount(const QString &accountId);
    QString accountId() const { return m_accountId; }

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
    Q_INVOKABLE quint64 runForEvent(const QString &capability, const QString &roomId,
                                    const QString &eventId,
                                    const QVariantMap &params = {});
    // Live caption producers call this typed C++ path; it is not exposed to QML.
    quint64 runForCallCaptions(const QString &roomId, const QString &eventId,
                               const QVariantMap &params = {});
    Q_INVOKABLE QVariantMap result(const QString &eventId,
                                   const QString &capability) const;
    Q_INVOKABLE void cancel(quint64 jobId);
    Q_INVOKABLE void cancelEvent(const QString &eventId, const QString &capability);
    Q_INVOKABLE void discard(const QString &eventId, const QString &capability);
    Q_INVOKABLE void retry(const QString &eventId, const QString &capability);
    Q_INVOKABLE void setLabsVisible(bool visible);
    Q_INVOKABLE void downloadModel(const QString &modelId);
    Q_INVOKABLE void cancelModelDownload(const QString &modelId);
    Q_INVOKABLE void removeModel(const QString &modelId);
    Q_INVOKABLE void importModel(const QUrl &localPath, const QString &capability);
    Q_INVOKABLE double modelProgress(const QString &modelId) const;
    Q_INVOKABLE QString modelAdmissionState(const QString &modelId) const;

    quint64 submit(JobRequest request);
    // The generation predicate and bounded PCM producer must not reenter AI or
    // process events, and must capture source identity, not prepared PCM.
    // current checks the captured call/request generation. Cancel the returned
    // id on retirement; query isSubmissionAdmitted after submit returns.
    quint64 submitCallCaptions(JobRequest metadata, qint64 maxBytes,
                              std::function<ErrorCode(QByteArray &)> fill,
                              std::function<bool()> current);
    bool isSubmissionAdmitted(quint64 publicId) const;
    using SourceValidator = std::function<bool(const JobSource &)>;
    void setSourceValidator(SourceValidator validator);
    bool validateSource(const JobSource &source, Capability capability) const;
    void setDirectResultLimitsForTest(int maxEntries, qint64 maxTextBytes);
    qint64 preparedBytesHeldForTest() const { return preparedHeldBytes(); }
    int pendingPreparationCountForTest() const { return int(m_descriptors.size()); }
    std::optional<JobResult> submitResult(quint64 jobId) const;
    Q_INVOKABLE QVariantMap submittedResult(quint64 jobId) const;
    void registerPreparer(Capability capability,
                          std::unique_ptr<SourcePreparer> preparer);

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
    void revisionChanged();
    void resultReady(quint64 jobId);
    void submissionAdmitted(quint64 publicId);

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
        quint64 attempt = 0;
        WorkOrigin origin = WorkOrigin::UserMessage;
    };

    struct JobIdentity
    {
        QString key;
        quint64 attempt = 0;
        quint64 generation = 0;
    };

    struct ModelAdmission
    {
        quint64 jobId = 0;
        quint64 generation = 0;
        QString accountId;
        QString state;
        QString reason;
        bool requiresRetry = false;
        bool granted = false;
    };

    struct PreparedCharge
    {
        qint64 bytes = 0;
        quint64 generation = 0;
    };

    struct PrepareDescriptor
    {
        QString key;
        QString accountId;
        QString capability;
        QString roomId;
        QString eventId;
        QVariantMap params;
        quint64 attempt = 0;
        quint64 generation = 0;
        WorkOrigin origin = WorkOrigin::UserMessage;
        quint64 admissionId = 0;
        qint64 reservedBytes = 0;
        bool granted = false;
        bool canceled = false;
    };

    struct DirectJob
    {
        Capability capability = Capability::Transcription;
        JobSource source;
        QString engineId;
        QStringList modelIds;
        quint64 generation = 0;
        quint64 internalJobId = 0;
        std::function<bool()> current;
    };

    static QString resultKey(const QString &eventId, const QString &capability);
    quint64 runForEventInternal(const QString &capability, const QString &roomId,
                                const QString &eventId, const QVariantMap &params,
                                WorkOrigin origin);
    quint64 submitInternal(JobRequest request, std::shared_ptr<DeferredAiInput> deferred);
    void shutdownUnusedEngines();
    void ensureEngineVerified(const QString &engineId, Capability capability,
                              std::function<void(std::optional<EngineInfo>)> done);
    bool modelInUse(const QString &modelId) const;
    void removeDirectJobsFor(Capability capability, bool cancel);
    void removeDirectResultsFor(Capability capability);
    void removeDirectJobsForSource(const QString &roomId, const QString &eventId);
    void removeDirectResultsForSource(const QString &roomId, const QString &eventId);
    void insertDirectResult(quint64 jobId, const JobResult &result);
    void eraseDirectResult(quint64 jobId);
    void trimDirectResults();
    void refreshRegistry();
    void bump();
    std::optional<ModelInfo> selectedInfo(Capability capability) const;
    std::optional<std::pair<EngineInfo, QString>> resolveSelection(Capability capability) const;
    bool hasEngineFor(Capability capability) const;
    QList<ModelInfo> installedFor(Capability capability) const;
    bool resolveModels(const JobRequest &request, EngineInfo *engine,
                       QStringList *paths, QStringList *ids,
                       ErrorCode *error) const;
    bool modelsCompatible(const QStringList &ids, Capability capability,
                          const QString &engineId, ErrorCode *error) const;
    void submitRequest(const QString &key, JobRequest request, quint64 attempt,
                       quint64 generation, quint64 chargeId);
    void startPreparation(const PrepareDescriptor &descriptor);
    void drainDescriptors();
    void releaseDescriptorReservation(const PrepareDescriptor &descriptor);
    bool descriptorCurrent(const PrepareDescriptor &descriptor) const;
    quint64 retainPreparedCharge(qint64 bytes, quint64 generation);
    void resizePreparedCharge(quint64 chargeId, qint64 bytes);
    void releasePreparedCharge(quint64 chargeId);
    qint64 preparedHeldBytes() const;
    bool preparedBudgetBlocked(qint64 reservationBytes) const;
    void drainModelAdmissions();
    void pauseModelDownload(const QString &modelId);
    void releaseModelAdmission(const QString &modelId);
    void requestModelDownload(const QString &modelId);
    quint64 nowMs() const;
    void onJobFinished(const JobResult &result);
    bool attemptCurrent(const QString &key, quint64 attempt,
                        quint64 generation) const;
    void finishWithError(const QString &key, ErrorCode error);
    QString availabilityFor(Capability capability) const;

    std::unique_ptr<ProcessRuntimeFactory> m_ownedRuntimes;
    AiRuntimeFactory *m_runtimes = nullptr;
    AiSettings *m_settings = nullptr;
    AiEngineRegistry *m_registry = nullptr;
    AiModelManager *m_models = nullptr;
    AiJobManager *m_jobs = nullptr;
    mutable AiResultStore m_results;
    QHash<Capability, std::shared_ptr<SourcePreparer>> m_preparers;
    QHash<QString, PendingResult> m_pending;
    QHash<quint64, JobIdentity> m_jobKeys;
    QHash<quint64, DirectJob> m_directJobs;
    QHash<quint64, quint64> m_directInternal;
    QHash<quint64, JobResult> m_submitResults;
    QHash<Capability, std::pair<EngineInfo, QString>> m_resolveOverride;
    QHash<QString, double> m_modelProgress;
    QHash<QString, ModelAdmission> m_modelAdmissions;
    QList<PrepareDescriptor> m_descriptors;
    SourceValidator m_sourceValidator;
    QHash<quint64, quint64> m_directUsed;
    qint64 m_directBytes = 0;
    quint64 m_directClock = 0;
    int m_maxDirectEntries = 200;
    qint64 m_maxDirectBytes = 4 * 1024 * 1024;
    lightning::ResourcePolicy *m_policy = nullptr;
    QString m_accountId;
    quint64 m_generation = 1;
    quint64 m_nextAttempt = 0;
    quint64 m_nextDirectId = 1ULL << 63;
    quint64 m_nextDescriptorId = 1ULL << 62;
    quint64 m_nextModelJobId = 1ULL << 61;
    quint64 m_preparingAdmissionId = 0;
    QHash<quint64, PreparedCharge> m_preparedCharges;
    quint64 m_nextPreparedChargeId = 0;
    QTimer *m_descriptorTimer = nullptr;
    int m_revision = 0;
    bool m_labsVisible = false;
    mutable bool m_registryScanned = false;
    bool m_jobRequested = false;
    bool m_retiring = false;
};

} // namespace lightning::ai
