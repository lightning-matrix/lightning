#pragma once

#include "ai/AiTypes.h"

#include <QHash>
#include "app/WorkPermits.h"

#include <QObject>
#include <QString>
#include <QtGlobal>

#include <memory>

class QTimer;

namespace lightning {

enum class AiAdmissionState {
    Hold,
    Admit,
    Busy,
};

enum class AiAdmissionReason {
    None,
    FeatureDisabled,
    InvalidOrigin,
    InvalidSource,
    InvalidRequest,
    CallActive,
    InteractionActive,
    SlotBusy,
    InteractiveActive,
    PreparedByteBudget,
    LowResource,
    CancellingLowerPriority,
    Interrupted,
    StopUnconfirmed,
};

QString aiAdmissionStateId(AiAdmissionState state);
QString aiAdmissionReasonId(AiAdmissionReason reason);

struct AiWorkRequest {
    ai::WorkOrigin origin = ai::WorkOrigin::DeferrableWork;
    QString accountId;
    quint64 sessionGeneration = 0;
    quint64 jobId = 0;
    qint64 preparedBytes = 0;
    bool explicitRetry = false;
};

struct AiAdmission {
    AiAdmissionState state = AiAdmissionState::Hold;
    AiAdmissionReason reason = AiAdmissionReason::None;
    quint64 cancelJobId = 0;
    quint64 terminateJobId = 0;
    bool requiresRetry = false;

    bool operator==(const AiAdmission &other) const
    {
        return state == other.state && reason == other.reason
            && cancelJobId == other.cancelJobId
            && terminateJobId == other.terminateJobId
            && requiresRetry == other.requiresRetry;
    }
};

// Admission limits for optional background work. Consumers keep their own
// queues; protocol traffic, audio, send acknowledgements and cancellation do
// not pass through here.
class ResourcePolicy : public QObject
{
    Q_OBJECT

public:
    enum HoldReason : quint32 {
        HoldCall = 1u << 0,
        HoldInteraction = 1u << 1,
        HoldLowResource = 1u << 2,
    };

    static constexpr int kIdleMediaMaxConcurrent = 8;
    static constexpr int kIdleMediaMaxHeavyConcurrent = 6;
    static constexpr int kIdleOptionalPrepPermits = 1;
    // MatrixClient::IndexAllHoldCall / IndexAllHoldScroll.
    static constexpr quint32 kIndexHoldCall = 1u;
    static constexpr quint32 kIndexHoldScroll = 2u;
    static constexpr int kDefaultCoalesceMs = 40;
    static constexpr int kAiHeavyInferenceSlots = 1;
    static constexpr qint64 kAiPreparedByteBudget = 128 * 1024 * 1024;
    static constexpr quint64 kAiStopGraceMs = 1500;

    explicit ResourcePolicy(QObject *parent = nullptr);
    ~ResourcePolicy() override;

    void setWindowActive(bool active);
    void setWindowHidden(bool hidden);
    void setCallActive(bool active);
    void setInteracting(bool interacting);
    void setLowResourceMode(bool low);
    void setExplicitUserWork(bool active);
    void setCoalesceDelayMs(int ms);
    void setAiEnabled(bool enabled);

    bool windowActive() const { return m_windowActive; }
    bool windowHidden() const { return m_windowHidden; }
    bool callActive() const { return m_callActive; }
    bool interacting() const { return m_interacting; }
    bool lowResourceMode() const { return m_lowResourceMode; }
    bool explicitUserWork() const { return m_explicitUserWork; }
    bool aiEnabled() const { return m_aiEnabled; }

    AiAdmission requestAiWork(const AiWorkRequest &request, quint64 monotonicMs);
    bool releaseAiWork(quint64 jobId, const QString &accountId,
                       quint64 sessionGeneration, quint64 monotonicMs);
    // Explicit retirement for abandoned jobs; releaseAiWork keeps the
    // interruption outcome so a still-running job may retry.
    bool retireAiWork(quint64 jobId, const QString &accountId,
                      quint64 sessionGeneration);
    void retireAiSession(const QString &accountId, quint64 sessionGeneration);
    quint64 aiHeavyJobId() const { return m_aiHeavyJobId; }
    bool aiHeavySlotBusy() const { return m_aiHeavyJobId != 0; }
    qint64 aiPreparedBytesUsed() const { return m_aiPreparedBytes; }

    quint32 holds() const { return holdBits(); }
    int mediaMaxConcurrent() const { return m_current.mediaMaxConcurrent; }
    int mediaMaxHeavyConcurrent() const { return m_current.mediaMaxHeavyConcurrent; }
    bool prefetchAllowed() const { return m_current.prefetchAllowed; }
    quint32 indexHoldBits() const { return m_current.indexHoldBits; }
    int optionalPrepPermits() const { return m_current.optionalPrepPermits; }

    // Shared admission tokens; callers reserve before dispatching optional
    // preparation. Interactive work uses request(true, ..) and never queues.
    std::shared_ptr<WorkPermits> workPermits() const { return m_workPermits; }

Q_SIGNALS:
    void changed();

private:
    struct Limits {
        int mediaMaxConcurrent = kIdleMediaMaxConcurrent;
        int mediaMaxHeavyConcurrent = kIdleMediaMaxHeavyConcurrent;
        bool prefetchAllowed = true;
        quint32 indexHoldBits = 0;
        int optionalPrepPermits = kIdleOptionalPrepPermits;

        bool operator==(const Limits &other) const
        {
            return mediaMaxConcurrent == other.mediaMaxConcurrent
                && mediaMaxHeavyConcurrent == other.mediaMaxHeavyConcurrent
                && prefetchAllowed == other.prefetchAllowed
                && indexHoldBits == other.indexHoldBits
                && optionalPrepPermits == other.optionalPrepPermits;
        }
    };

    struct AiGrant {
        ai::WorkOrigin origin = ai::WorkOrigin::DeferrableWork;
        QString accountId;
        quint64 sessionGeneration = 0;
        qint64 preparedBytes = 0;
    };

    struct AiPreemption {
        quint64 targetJobId = 0;
        quint64 startedMs = 0;
        quint64 releasedMs = 0;
        AiWorkRequest requester;
    };

    struct AiRetry {
        AiWorkRequest requester;
        quint64 targetJobId = 0;
    };

    static bool sameAiRequester(const AiWorkRequest &a,
                                const AiWorkRequest &b);
    static bool sameAiRequest(const AiWorkRequest &a,
                              const AiWorkRequest &b);
    AiAdmission grantAiWork(const AiWorkRequest &request);
    AiAdmission aiRetryDecision(const AiRetry &retry) const;
    int findAiRetry(const AiWorkRequest &request) const;
    void requireAiRetry(const AiWorkRequest &requester, quint64 targetJobId);
    void clearAiRetryTarget(quint64 jobId);
    void removeAiRetry(const AiWorkRequest &request);
    int findAiInterruption(const AiWorkRequest &request) const;
    void noteAiInterruption(const AiWorkRequest &interrupted);
    AiAdmission aiInterruptionDecision() const;
    void noteAiTermination(quint64 jobId);
    bool aiTerminationPending(quint64 jobId, const AiGrant &grant) const;
    AiAdmission aiTerminationDecision(const AiWorkRequest &request);
    quint32 holdBits() const;
    Limits compute() const;
    void refresh();

    bool m_windowActive = true;
    bool m_windowHidden = false;
    bool m_callActive = false;
    bool m_interacting = false;
    bool m_lowResourceMode = false;
    bool m_explicitUserWork = false;
    std::shared_ptr<WorkPermits> m_workPermits =
        std::make_shared<WorkPermits>();
    Limits m_current;
    Limits m_emitted;
    QTimer *m_coalesce = nullptr;
    int m_coalesceMs = kDefaultCoalesceMs;
    bool m_pending = false;

    bool m_aiEnabled = false;
    QHash<quint64, AiGrant> m_aiGrants;
    quint64 m_aiHeavyJobId = 0;
    qint64 m_aiPreparedBytes = 0;
    AiPreemption m_aiPreemption;
    bool m_aiPreemptionActive = false;
    AiWorkRequest m_aiTermination;
    bool m_aiTerminationActive = false;
    QList<AiRetry> m_aiRetries;
    QList<AiWorkRequest> m_aiInterruptions;
};

}
