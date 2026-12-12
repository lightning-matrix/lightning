#include "app/ResourcePolicy.h"
#include "app/ResourceTrace.h"

#include <QTimer>

#include <algorithm>

namespace lightning {

QString aiAdmissionStateId(AiAdmissionState state)
{
    switch (state) {
    case AiAdmissionState::Hold:
        return QStringLiteral("hold");
    case AiAdmissionState::Admit:
        return QStringLiteral("admit");
    case AiAdmissionState::Busy:
        return QStringLiteral("busy");
    }
    return QStringLiteral("busy");
}

QString aiAdmissionReasonId(AiAdmissionReason reason)
{
    switch (reason) {
    case AiAdmissionReason::None:
        return QStringLiteral("none");
    case AiAdmissionReason::FeatureDisabled:
        return QStringLiteral("feature_disabled");
    case AiAdmissionReason::InvalidOrigin:
        return QStringLiteral("invalid_origin");
    case AiAdmissionReason::InvalidSource:
        return QStringLiteral("invalid_source");
    case AiAdmissionReason::InvalidRequest:
        return QStringLiteral("invalid_request");
    case AiAdmissionReason::CallActive:
        return QStringLiteral("call_active");
    case AiAdmissionReason::InteractionActive:
        return QStringLiteral("interaction_active");
    case AiAdmissionReason::SlotBusy:
        return QStringLiteral("slot_busy");
    case AiAdmissionReason::InteractiveActive:
        return QStringLiteral("interactive_active");
    case AiAdmissionReason::PreparedByteBudget:
        return QStringLiteral("prepared_byte_budget");
    case AiAdmissionReason::LowResource:
        return QStringLiteral("low_resource");
    case AiAdmissionReason::CancellingLowerPriority:
        return QStringLiteral("cancelling_lower_priority");
    case AiAdmissionReason::Interrupted:
        return QStringLiteral("interrupted");
    case AiAdmissionReason::StopUnconfirmed:
        return QStringLiteral("stop_unconfirmed");
    }
    return QStringLiteral("invalid_request");
}

namespace {

AiAdmission admission(AiAdmissionState state, AiAdmissionReason reason,
                     bool requiresRetry = false)
{
    AiAdmission decision;
    decision.state = state;
    decision.reason = reason;
    decision.requiresRetry = requiresRetry;
    return decision;
}

} // namespace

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

void ResourcePolicy::setAiEnabled(bool enabled)
{
    if (m_aiEnabled == enabled)
        return;
    m_aiEnabled = enabled;
    if (!enabled) {
        m_aiPreemptionActive = false;
        m_aiTerminationActive = false;
        m_aiRetries.clear();
        m_aiInterruptions.clear();
    }
}

bool ResourcePolicy::sameAiRequester(const AiWorkRequest &a,
                                    const AiWorkRequest &b)
{
    return a.jobId == b.jobId && a.accountId == b.accountId
        && a.sessionGeneration == b.sessionGeneration;
}

bool ResourcePolicy::sameAiRequest(const AiWorkRequest &a,
                                   const AiWorkRequest &b)
{
    return sameAiRequester(a, b) && a.origin == b.origin
        && a.preparedBytes == b.preparedBytes;
}

int ResourcePolicy::findAiRetry(const AiWorkRequest &request) const
{
    for (int i = 0; i < m_aiRetries.size(); ++i) {
        if (sameAiRequester(request, m_aiRetries.at(i).requester))
            return i;
    }
    return -1;
}

void ResourcePolicy::requireAiRetry(const AiWorkRequest &requester,
                                    quint64 targetJobId)
{
    const int index = findAiRetry(requester);
    if (index >= 0) {
        m_aiRetries[index].requester = requester;
        m_aiRetries[index].targetJobId = targetJobId;
        return;
    }
    AiRetry retry;
    retry.requester = requester;
    retry.targetJobId = targetJobId;
    m_aiRetries.append(retry);
}

void ResourcePolicy::clearAiRetryTarget(quint64 jobId)
{
    if (jobId == 0)
        return;
    for (AiRetry &retry : m_aiRetries) {
        if (retry.targetJobId == jobId)
            retry.targetJobId = 0;
    }
}

void ResourcePolicy::removeAiRetry(const AiWorkRequest &request)
{
    const int index = findAiRetry(request);
    if (index >= 0)
        m_aiRetries.removeAt(index);
}

int ResourcePolicy::findAiInterruption(const AiWorkRequest &request) const
{
    for (int i = 0; i < m_aiInterruptions.size(); ++i) {
        if (sameAiRequester(request, m_aiInterruptions.at(i)))
            return i;
    }
    return -1;
}

void ResourcePolicy::noteAiInterruption(const AiWorkRequest &interrupted)
{
    const int index = findAiInterruption(interrupted);
    if (index >= 0) {
        m_aiInterruptions[index] = interrupted;
        return;
    }
    m_aiInterruptions.append(interrupted);
}

void ResourcePolicy::retireAiSession(const QString &accountId,
                                     quint64 sessionGeneration)
{
    for (int i = m_aiInterruptions.size() - 1; i >= 0; --i) {
        const AiWorkRequest &interrupted = m_aiInterruptions.at(i);
        if (interrupted.accountId == accountId
            && interrupted.sessionGeneration == sessionGeneration) {
            m_aiInterruptions.removeAt(i);
        }
    }
}

bool ResourcePolicy::retireAiWork(quint64 jobId, const QString &accountId,
                                  quint64 sessionGeneration)
{
    AiWorkRequest identity;
    identity.jobId = jobId;
    identity.accountId = accountId;
    identity.sessionGeneration = sessionGeneration;
    const int index = findAiInterruption(identity);
    if (index < 0)
        return false;
    m_aiInterruptions.removeAt(index);
    return true;
}

AiAdmission ResourcePolicy::aiInterruptionDecision() const
{
    return admission(AiAdmissionState::Busy, AiAdmissionReason::Interrupted,
                     true);
}

void ResourcePolicy::noteAiTermination(quint64 jobId)
{
    const AiGrant grant = m_aiGrants.value(jobId);
    m_aiTermination = AiWorkRequest{};
    m_aiTermination.jobId = jobId;
    m_aiTermination.accountId = grant.accountId;
    m_aiTermination.sessionGeneration = grant.sessionGeneration;
    m_aiTermination.origin = grant.origin;
    m_aiTermination.preparedBytes = grant.preparedBytes;
    m_aiTerminationActive = true;
}

bool ResourcePolicy::aiTerminationPending(quint64 jobId,
                                          const AiGrant &grant) const
{
    return m_aiTerminationActive && m_aiTermination.jobId == jobId
        && m_aiTermination.accountId == grant.accountId
        && m_aiTermination.sessionGeneration == grant.sessionGeneration;
}

AiAdmission ResourcePolicy::aiTerminationDecision(const AiWorkRequest &request)
{
    requireAiRetry(request, m_aiTermination.jobId);
    const int index = findAiRetry(request);
    return index >= 0
        ? aiRetryDecision(m_aiRetries.at(index))
        : admission(AiAdmissionState::Busy,
                    AiAdmissionReason::StopUnconfirmed, true);
}

AiAdmission ResourcePolicy::aiRetryDecision(const AiRetry &retry) const
{
    AiAdmission decision = admission(
        AiAdmissionState::Busy, AiAdmissionReason::StopUnconfirmed, true);
    decision.cancelJobId = retry.targetJobId;
    decision.terminateJobId = retry.targetJobId;
    return decision;
}

AiAdmission ResourcePolicy::grantAiWork(const AiWorkRequest &request)
{
    AiGrant grant;
    grant.origin = request.origin;
    grant.accountId = request.accountId;
    grant.sessionGeneration = request.sessionGeneration;
    grant.preparedBytes = request.preparedBytes;
    m_aiGrants.insert(request.jobId, grant);
    m_aiPreparedBytes += request.preparedBytes;
    if (ai::workOriginUsesHeavySlot(request.origin)) {
        m_aiHeavyJobId = request.jobId;
        m_aiPreemptionActive = false;
    }
    return admission(AiAdmissionState::Admit, AiAdmissionReason::None);
}

AiAdmission ResourcePolicy::requestAiWork(const AiWorkRequest &request,
                                          quint64 monotonicMs)
{
    if (!m_aiEnabled)
        return admission(AiAdmissionState::Busy,
                         AiAdmissionReason::FeatureDisabled);
    if (!ai::isValidWorkOrigin(request.origin))
        return admission(AiAdmissionState::Busy,
                         AiAdmissionReason::InvalidOrigin);
    if (request.accountId.isEmpty() || request.sessionGeneration == 0
        || request.jobId == 0) {
        return admission(AiAdmissionState::Busy,
                         AiAdmissionReason::InvalidSource);
    }
    if (request.preparedBytes < 0)
        return admission(AiAdmissionState::Busy,
                         AiAdmissionReason::InvalidRequest);

    if (request.origin == ai::WorkOrigin::Dictation && m_callActive) {
        if (m_aiPreemptionActive
            && sameAiRequester(request, m_aiPreemption.requester)) {
            m_aiPreemptionActive = false;
        }
        return admission(AiAdmissionState::Busy, AiAdmissionReason::CallActive);
    }

    const int retryIndex = findAiRetry(request);
    if (retryIndex >= 0) {
        const quint64 retryTarget = m_aiRetries.at(retryIndex).targetJobId;
        if (!request.explicitRetry || retryTarget != 0)
            return aiRetryDecision(m_aiRetries.at(retryIndex));
        m_aiRetries.removeAt(retryIndex);
    }

    const auto existing = m_aiGrants.constFind(request.jobId);
    if (existing != m_aiGrants.constEnd()) {
        const bool sameOwner = existing->accountId == request.accountId
            && existing->sessionGeneration == request.sessionGeneration;
        const bool sameRequest = existing->origin == request.origin
            && existing->preparedBytes == request.preparedBytes;
        return sameOwner && sameRequest
            ? admission(AiAdmissionState::Admit, AiAdmissionReason::None)
            : admission(AiAdmissionState::Busy,
                        AiAdmissionReason::InvalidRequest);
    }

    const int interruptionIndex = findAiInterruption(request);
    if (interruptionIndex >= 0) {
        if (!request.explicitRetry)
            return aiInterruptionDecision();
        m_aiInterruptions.removeAt(interruptionIndex);
    }

    const bool interactive = ai::workOriginIsInteractive(request.origin);

    if (m_aiPreemptionActive) {
        AiWorkRequest pending = m_aiPreemption.requester;
        const bool sameRequester = sameAiRequester(request, pending);
        const bool sameRequest = sameAiRequest(request, pending);
        const bool onlyBytesChanged = sameRequester && !sameRequest
            && request.origin == pending.origin;
        const quint64 targetJobId = m_aiPreemption.targetJobId;
        const bool targetReleased = targetJobId == 0;

        if (sameRequester && !sameRequest && !onlyBytesChanged) {
            // A pending request whose identity changed is stale; drop the
            // reservation instead of blocking the new request behind it.
            m_aiPreemptionActive = false;
        } else {
            if (onlyBytesChanged) {
                // Revalidate the estimate without moving the target's deadline.
                m_aiPreemption.requester = request;
                pending = request;
            }
            const quint64 boundStart = targetReleased
                ? m_aiPreemption.releasedMs : m_aiPreemption.startedMs;
            const quint64 elapsed = monotonicMs >= boundStart
                ? monotonicMs - boundStart : 0;
            const qint64 holderBytes = targetReleased
                ? 0 : m_aiGrants.value(targetJobId).preparedBytes;
            const qint64 availableAfterRelease =
                kAiPreparedByteBudget - (m_aiPreparedBytes - holderBytes);
            const bool captionFits = request.preparedBytes <= availableAfterRelease;
            const bool captionTakesOver = !sameRequester
                && request.origin == ai::WorkOrigin::CallCaptions
                && pending.origin != ai::WorkOrigin::CallCaptions
                && captionFits
                && (targetReleased
                    || ai::workOriginCanPreempt(
                           request.origin,
                           m_aiGrants.value(targetJobId).origin));

            if (elapsed >= kAiStopGraceMs && !targetReleased) {
                // The first observer of an unreleased target's deadline
                // surfaces it for termination; no observer restarts grace.
                noteAiTermination(targetJobId);
                requireAiRetry(pending, targetJobId);
                m_aiPreemptionActive = false;
                return aiTerminationDecision(request);
            }

            if (elapsed >= kAiStopGraceMs) {
                requireAiRetry(pending, 0);
                m_aiPreemptionActive = false;
                if (sameRequester) {
                    if (!request.explicitRetry) {
                        const int index = findAiRetry(request);
                        return index >= 0
                            ? aiRetryDecision(m_aiRetries.at(index))
                            : admission(AiAdmissionState::Busy,
                                        AiAdmissionReason::StopUnconfirmed,
                                        true);
                    }
                    removeAiRetry(request);
                }
                // Any observer expires a released reservation; unrelated
                // requests then proceed normally while the requester gets Retry.
            } else if (captionTakesOver) {
                // Captions outrank a pending user/dictation reservation and
                // inherit its deadline, target and byte charge unchanged.
                m_aiPreemption.requester = request;
                if (!targetReleased) {
                    AiAdmission decision = admission(
                        AiAdmissionState::Hold,
                        AiAdmissionReason::CancellingLowerPriority);
                    decision.cancelJobId = targetJobId;
                    return decision;
                }
                m_aiPreemptionActive = false;
                if (m_aiHeavyJobId != 0) {
                    return admission(AiAdmissionState::Busy,
                                     AiAdmissionReason::SlotBusy, true);
                }
                if (request.preparedBytes > kAiPreparedByteBudget
                    || m_aiPreparedBytes + request.preparedBytes
                        > kAiPreparedByteBudget) {
                    return admission(AiAdmissionState::Hold,
                                     AiAdmissionReason::PreparedByteBudget);
                }
                return grantAiWork(request);
            } else if (!sameRequester) {
                return interactive
                    ? admission(AiAdmissionState::Busy,
                                AiAdmissionReason::SlotBusy, true)
                    : admission(AiAdmissionState::Hold,
                                AiAdmissionReason::SlotBusy);
            } else if (targetReleased) {
                m_aiPreemptionActive = false;
                if (m_aiHeavyJobId != 0) {
                    return admission(AiAdmissionState::Busy,
                                     AiAdmissionReason::SlotBusy, true);
                }
                if (request.preparedBytes > kAiPreparedByteBudget
                    || m_aiPreparedBytes + request.preparedBytes
                        > kAiPreparedByteBudget) {
                    return admission(AiAdmissionState::Hold,
                                     AiAdmissionReason::PreparedByteBudget);
                }
                return grantAiWork(request);
            } else {
                AiAdmission decision = admission(
                    AiAdmissionState::Hold,
                    AiAdmissionReason::CancellingLowerPriority);
                decision.cancelJobId = targetJobId;
                return decision;
            }
        }
    }

    if (!interactive) {
        if (m_callActive)
            return admission(AiAdmissionState::Hold,
                             AiAdmissionReason::CallActive);
        if ((holdBits() & HoldInteraction) != 0)
            return admission(AiAdmissionState::Hold,
                             AiAdmissionReason::InteractionActive);
        if (m_lowResourceMode)
            return admission(AiAdmissionState::Hold,
                             AiAdmissionReason::LowResource);
    }

    const bool usesHeavySlot = ai::workOriginUsesHeavySlot(request.origin);
    const bool heavyHeld = m_aiHeavyJobId != 0;
    AiGrant holder;
    bool canPreemptHolder = false;
    if (heavyHeld) {
        holder = m_aiGrants.value(m_aiHeavyJobId);
        canPreemptHolder = interactive
            && ai::workOriginCanPreempt(request.origin, holder.origin);
    }

    const bool overBudget = request.preparedBytes > kAiPreparedByteBudget
        || m_aiPreparedBytes + request.preparedBytes > kAiPreparedByteBudget;
    // The holder's release frees its bytes, so a caption over budget only now
    // may still justify cancelling that holder.
    const bool fitsAfterRelease = usesHeavySlot && canPreemptHolder
        && request.preparedBytes <= kAiPreparedByteBudget
        && m_aiPreparedBytes - holder.preparedBytes + request.preparedBytes
            <= kAiPreparedByteBudget;
    if (overBudget && !fitsAfterRelease) {
        return admission(AiAdmissionState::Hold,
                         AiAdmissionReason::PreparedByteBudget);
    }

    if (request.origin == ai::WorkOrigin::ModelDownload && heavyHeld
        && ai::workOriginIsInteractive(holder.origin)) {
        return admission(AiAdmissionState::Hold,
                         AiAdmissionReason::InteractiveActive);
    }

    if (usesHeavySlot && heavyHeld) {
        if (!interactive)
            return admission(AiAdmissionState::Hold,
                             AiAdmissionReason::SlotBusy);
        if (!canPreemptHolder) {
            return admission(AiAdmissionState::Busy,
                             AiAdmissionReason::SlotBusy, true);
        }
        if (aiTerminationPending(m_aiHeavyJobId, holder))
            return aiTerminationDecision(request);

        m_aiPreemptionActive = true;
        m_aiPreemption.targetJobId = m_aiHeavyJobId;
        m_aiPreemption.startedMs = monotonicMs;
        m_aiPreemption.releasedMs = 0;
        m_aiPreemption.requester = request;
        AiWorkRequest interrupted;
        interrupted.jobId = m_aiHeavyJobId;
        interrupted.accountId = holder.accountId;
        interrupted.sessionGeneration = holder.sessionGeneration;
        interrupted.origin = holder.origin;
        interrupted.preparedBytes = holder.preparedBytes;
        noteAiInterruption(interrupted);
        AiAdmission decision = admission(
            AiAdmissionState::Hold,
            AiAdmissionReason::CancellingLowerPriority);
        decision.cancelJobId = m_aiHeavyJobId;
        return decision;
    }

    return grantAiWork(request);
}

bool ResourcePolicy::releaseAiWork(quint64 jobId, const QString &accountId,
                                   quint64 sessionGeneration, quint64 monotonicMs)
{
    auto it = m_aiGrants.find(jobId);
    if (it != m_aiGrants.end()) {
        if (it->accountId != accountId
            || it->sessionGeneration != sessionGeneration) {
            return false;
        }

        if (m_aiTerminationActive && m_aiTermination.jobId == jobId
            && m_aiTermination.accountId == accountId
            && m_aiTermination.sessionGeneration == sessionGeneration) {
            m_aiTerminationActive = false;
        }

        const bool wasPreemptTarget = m_aiPreemptionActive
            && m_aiPreemption.targetJobId == jobId;
        const AiWorkRequest pending = m_aiPreemption.requester;
        const quint64 startedMs = m_aiPreemption.startedMs;
        m_aiPreparedBytes -= it->preparedBytes;
        if (m_aiHeavyJobId == jobId)
            m_aiHeavyJobId = 0;
        m_aiGrants.erase(it);
        clearAiRetryTarget(jobId);

        if (wasPreemptTarget) {
            const quint64 releasedAt =
                monotonicMs >= startedMs ? monotonicMs : startedMs;
            if (releasedAt - startedMs >= kAiStopGraceMs) {
                requireAiRetry(pending, 0);
                m_aiPreemptionActive = false;
            } else {
                m_aiPreemption.targetJobId = 0;
                m_aiPreemption.releasedMs = releasedAt;
            }
        }
        return true;
    }

    AiWorkRequest identity;
    identity.jobId = jobId;
    identity.accountId = accountId;
    identity.sessionGeneration = sessionGeneration;

    bool handled = false;
    if (m_aiPreemptionActive
        && sameAiRequester(identity, m_aiPreemption.requester)) {
        m_aiPreemptionActive = false;
        handled = true;
    }
    const int retryIndex = findAiRetry(identity);
    if (retryIndex >= 0) {
        m_aiRetries.removeAt(retryIndex);
        handled = true;
    }
    return handled;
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
