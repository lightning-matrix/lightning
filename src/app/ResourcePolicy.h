#pragma once

#include "app/WorkPermits.h"

#include <QObject>
#include <QtGlobal>

#include <memory>

class QTimer;

namespace lightning {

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

    explicit ResourcePolicy(QObject *parent = nullptr);
    ~ResourcePolicy() override;

    void setWindowActive(bool active);
    void setWindowHidden(bool hidden);
    void setCallActive(bool active);
    void setInteracting(bool interacting);
    void setLowResourceMode(bool low);
    void setExplicitUserWork(bool active);
    void setCoalesceDelayMs(int ms);

    bool windowActive() const { return m_windowActive; }
    bool windowHidden() const { return m_windowHidden; }
    bool callActive() const { return m_callActive; }
    bool interacting() const { return m_interacting; }
    bool lowResourceMode() const { return m_lowResourceMode; }
    bool explicitUserWork() const { return m_explicitUserWork; }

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
};

}
