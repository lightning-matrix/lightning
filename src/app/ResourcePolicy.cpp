#include "app/ResourcePolicy.h"
#include "app/ResourceTrace.h"

#include <QTimer>

#include <algorithm>

namespace lightning {

ResourcePolicy::ResourcePolicy(QObject *parent)
    : QObject(parent)
    , m_coalesce(new QTimer(this))
{
    m_coalesce->setSingleShot(true);
    connect(m_coalesce, &QTimer::timeout, this, [this] {
        if (!m_pending)
            return;
        m_pending = false;
        m_emitted = m_current;
        Q_EMIT changed();
    });
    m_current = compute();
    m_emitted = m_current;
    m_workPermits->setOptionalLimit(m_current.optionalPrepPermits);
    if (resourcetrace::enabled()) {
        auto *traceTimer = new QTimer(this);
        traceTimer->setInterval(10000);
        connect(traceTimer, &QTimer::timeout, this, [this] {
            resourcetrace::logSummary(
                "periodic", m_workPermits->optionalActive(),
                m_workPermits->optionalQueued());
        });
        traceTimer->start();
    }
}

ResourcePolicy::~ResourcePolicy()
{
    resourcetrace::logSummary("policy-shutdown", m_workPermits->optionalActive(),
                              m_workPermits->optionalQueued());
    m_workPermits->shutdown();
}

void ResourcePolicy::setWindowActive(bool active)
{
    if (m_windowActive == active)
        return;
    m_windowActive = active;
    refresh();
}

void ResourcePolicy::setWindowHidden(bool hidden)
{
    if (m_windowHidden == hidden)
        return;
    m_windowHidden = hidden;
    refresh();
}

void ResourcePolicy::setCallActive(bool active)
{
    if (m_callActive == active)
        return;
    m_callActive = active;
    refresh();
}

void ResourcePolicy::setInteracting(bool interacting)
{
    if (m_interacting == interacting)
        return;
    m_interacting = interacting;
    refresh();
}

void ResourcePolicy::setLowResourceMode(bool low)
{
    if (m_lowResourceMode == low)
        return;
    m_lowResourceMode = low;
    refresh();
}

void ResourcePolicy::setExplicitUserWork(bool active)
{
    if (m_explicitUserWork == active)
        return;
    m_explicitUserWork = active;
    refresh();
}

void ResourcePolicy::setCoalesceDelayMs(int ms)
{
    m_coalesceMs = std::max(0, ms);
    if (m_pending)
        m_coalesce->start(m_coalesceMs);
}

quint32 ResourcePolicy::holdBits() const
{
    quint32 bits = 0;
    if (m_callActive)
        bits |= HoldCall;
    if (m_interacting && m_windowActive && !m_windowHidden)
        bits |= HoldInteraction;
    if (m_lowResourceMode)
        bits |= HoldLowResource;
    return bits;
}

ResourcePolicy::Limits ResourcePolicy::compute() const
{
    const quint32 holds = holdBits();
    Limits limits;
    if (!m_explicitUserWork) {
        if (holds & HoldCall) {
            limits.mediaMaxConcurrent =
                std::min(limits.mediaMaxConcurrent, 6);
            limits.mediaMaxHeavyConcurrent =
                std::min(limits.mediaMaxHeavyConcurrent, 4);
            limits.optionalPrepPermits = 0;
        }
        if (holds & HoldInteraction) {
            limits.mediaMaxConcurrent =
                std::min(limits.mediaMaxConcurrent, 7);
            limits.mediaMaxHeavyConcurrent =
                std::min(limits.mediaMaxHeavyConcurrent, 5);
            limits.optionalPrepPermits = 0;
        }
        if (holds & HoldLowResource) {
            limits.mediaMaxConcurrent =
                std::min(limits.mediaMaxConcurrent, 4);
            limits.mediaMaxHeavyConcurrent =
                std::min(limits.mediaMaxHeavyConcurrent, 2);
            limits.optionalPrepPermits = 0;
        }
    }
    limits.indexHoldBits = (holds & HoldCall ? kIndexHoldCall : 0u)
        | (holds & HoldInteraction ? kIndexHoldScroll : 0u);
    limits.prefetchAllowed = !m_windowHidden
        && !(holds & (HoldCall | HoldInteraction | HoldLowResource));
    return limits;
}

void ResourcePolicy::refresh()
{
    const Limits next = compute();
    if (next == m_current)
        return;
    m_current = next;
    m_workPermits->setOptionalLimit(m_current.optionalPrepPermits);
    if (next == m_emitted) {
        m_pending = false;
        m_coalesce->stop();
        return;
    }
    m_pending = true;
    m_coalesce->start(m_coalesceMs);
}

}
