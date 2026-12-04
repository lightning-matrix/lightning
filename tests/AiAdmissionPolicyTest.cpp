#include "app/ResourcePolicy.h"

#include <QtTest>

using lightning::AiAdmission;
using lightning::AiAdmissionReason;
using lightning::AiAdmissionState;
using lightning::AiWorkRequest;
using lightning::ResourcePolicy;

namespace {

constexpr qint64 kMiB = 1024 * 1024;

AiWorkRequest work(lightning::ai::WorkOrigin origin, quint64 jobId,
                   const QString &account = QStringLiteral("@a:example.org"),
                   quint64 generation = 1, qint64 preparedBytes = 0)
{
    AiWorkRequest request;
    request.origin = origin;
    request.jobId = jobId;
    request.accountId = account;
    request.sessionGeneration = generation;
    request.preparedBytes = preparedBytes;
    return request;
}

AiWorkRequest retried(AiWorkRequest request)
{
    request.explicitRetry = true;
    return request;
}

void expect(const AiAdmission &decision, AiAdmissionState state,
            AiAdmissionReason reason)
{
    QVERIFY2(decision.state == state,
             qPrintable(QStringLiteral("state %1")
                            .arg(lightning::aiAdmissionStateId(decision.state))));
    QVERIFY2(decision.reason == reason,
             qPrintable(QStringLiteral("reason %1")
                            .arg(lightning::aiAdmissionReasonId(decision.reason))));
}

} // namespace

class AiAdmissionPolicyTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void disabledPolicyStartsNothing();
    void invalidOriginAndSourceAreRejected();
    void foregroundAndBackgroundShareOneHeavySlot();
    void captionsPreemptOnlyAfterConfirmedStop();
    void userInferenceIsInterruptedByCaptions();
    void handoffReservesSlotForRequester();
    void graceExpiryClearsHandoffForExplicitRetry();
    void canceledPendingRequesterReleasesReservation();
    void stalePendingRequestIdentityIsCleanedUp();
    void dictationExistingGrantRefusesDuringCall();
    void releaseBeyondGraceRequiresRetry();
    void abandonedReleasedReservationExpires();
    void twoExpiredRequestersKeepIndependentRetries();
    void interruptedHolderRequiresExplicitRetry();
    void interruptionMarkerClearedWhenAiDisabled();
    void interactionHoldsOptionalWorkButAdmitsCaptions();
    void interactionHoldRequiresVisibleActiveWindow();
    void captionPreemptsOverBudgetInterruptibleHolder();
    void overBudgetCaptionWithoutRoomAfterReleaseKeepsHolder();
    void abandonedInterruptionIdentityCanBeRetired();
    void invalidatedSessionRetiresItsInterruptionState();
    void explicitRetryObservationCannotRestartGrace();
    void captionTakesOverPendingUserHandoff();
    void captionClaimsReleasedUserHandoff();
    void captionByteChangeKeepsOriginalDeadline();
    void oversizedCaptionLeavesUserReservationIntact();
    void stopGraceUsesInjectedMonotonicClock();
    void dictationRefusesDuringCallButCaptionsAreInteractive();
    void backgroundHeldByCallAndLowResource();
    void preparedByteBudgetIsSharedAcrossAccounts();
    void modelTransferHeldWhileCaptionsRun();
    void staleReleaseCannotFreeReplacementSlot();
    void idempotentRequestDoesNotDoubleReserve();
    void reasonsAreStable();
};

void AiAdmissionPolicyTest::disabledPolicyStartsNothing()
{
    ResourcePolicy policy;
    QVERIFY(!policy.aiEnabled());

    const AiAdmission disabled = policy.requestAiWork(
        work(lightning::ai::WorkOrigin::CallCaptions, 1), 1000);
    expect(disabled, AiAdmissionState::Busy,
           AiAdmissionReason::FeatureDisabled);
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    policy.setAiEnabled(true);
    QVERIFY(policy.aiEnabled());
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 1), 1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.aiHeavySlotBusy());
    QVERIFY(policy.releaseAiWork(1, QStringLiteral("@a:example.org"), 1, 0));
    QVERIFY(!policy.aiHeavySlotBusy());
}

void AiAdmissionPolicyTest::invalidOriginAndSourceAreRejected()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);

    QVERIFY(!lightning::ai::isValidWorkOrigin(
        static_cast<lightning::ai::WorkOrigin>(250)));
    expect(policy.requestAiWork(
               work(static_cast<lightning::ai::WorkOrigin>(250), 2), 0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidOrigin);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 2,
                    QString(), 1),
               0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidSource);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 2,
                    QStringLiteral("@a:example.org"), 0),
               0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidSource);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 0), 0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidSource);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 2,
                    QStringLiteral("@a:example.org"), 1, -1),
               0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidRequest);

    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));
}

void AiAdmissionPolicyTest::foregroundAndBackgroundShareOneHeavySlot()
{
    QCOMPARE(ResourcePolicy::kAiHeavyInferenceSlots, 1);

    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString accountA = QStringLiteral("@a:example.org");
    const QString accountB = QStringLiteral("@b:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 10,
                    accountA),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(10));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 11,
                    accountB, 2),
               1000),
           AiAdmissionState::Hold, AiAdmissionReason::SlotBusy);

    const AiAdmission preempt = policy.requestAiWork(
        work(lightning::ai::WorkOrigin::UserMessage, 12, accountA), 1000);
    expect(preempt, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(preempt.cancelJobId, quint64(10));
    QCOMPARE(preempt.terminateJobId, quint64(0));
    QVERIFY(!preempt.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(10));

    QVERIFY(!policy.releaseAiWork(10, accountB, 1, 0));
    QVERIFY(!policy.releaseAiWork(10, accountA, 2, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(10));

    QVERIFY(policy.releaseAiWork(10, accountA, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 12, accountA),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(12));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 11,
                    accountB, 2),
               1000),
           AiAdmissionState::Hold, AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(12));

    QVERIFY(policy.releaseAiWork(12, accountA, 1, 0));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 11,
                    accountB, 2),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(11));
}

void AiAdmissionPolicyTest::captionsPreemptOnlyAfterConfirmedStop()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 20, account),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 21, account);

    const AiAdmission started = policy.requestAiWork(captions, 1000);
    expect(started, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(started.cancelJobId, quint64(20));

    const AiAdmission beforeGrace = policy.requestAiWork(captions, 2499);
    expect(beforeGrace, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(beforeGrace.terminateJobId, quint64(0));

    const AiAdmission atGrace = policy.requestAiWork(captions, 2500);
    expect(atGrace, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(atGrace.cancelJobId, quint64(20));
    QCOMPARE(atGrace.terminateJobId, quint64(20));
    QVERIFY(atGrace.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(20));

    // A passive poll stays blocked, and an explicit Retry cannot restart the
    // deadline of the still-live target; it sees the same termination.
    expect(policy.requestAiWork(captions, 2501), AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    const AiAdmission retryObserved =
        policy.requestAiWork(retried(captions), 2501);
    expect(retryObserved, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(retryObserved.cancelJobId, quint64(20));
    QCOMPARE(retryObserved.terminateJobId, quint64(20));
    QVERIFY(retryObserved.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(20));

    expect(policy.requestAiWork(retried(captions), 4002),
           AiAdmissionState::Busy, AiAdmissionReason::StopUnconfirmed);
    expect(policy.requestAiWork(captions, 4003), AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(policy.aiHeavyJobId(), quint64(20));

    QVERIFY(!policy.releaseAiWork(20, account, 2, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(20));

    QVERIFY(policy.releaseAiWork(20, account, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));
    const AiAdmission stillBlocked = policy.requestAiWork(captions, 5000);
    expect(stillBlocked, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(stillBlocked.cancelJobId, quint64(0));
    QCOMPARE(stillBlocked.terminateJobId, quint64(0));
    expect(policy.requestAiWork(retried(captions), 5001),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(21));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 20, account),
               5000),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);
    QCOMPARE(policy.aiHeavyJobId(), quint64(21));

    QVERIFY(policy.releaseAiWork(21, account, 1, 0));
}

void AiAdmissionPolicyTest::userInferenceIsInterruptedByCaptions()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 25, account),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(25));

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 26, account);
    const AiAdmission started = policy.requestAiWork(captions, 1000);
    expect(started, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(started.cancelJobId, quint64(25));
    QCOMPARE(policy.aiHeavyJobId(), quint64(25));

    const AiAdmission beforeGrace = policy.requestAiWork(captions, 2499);
    expect(beforeGrace, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(beforeGrace.terminateJobId, quint64(0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(25));

    const AiAdmission atGrace = policy.requestAiWork(captions, 2500);
    expect(atGrace, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(atGrace.terminateJobId, quint64(25));
    QVERIFY(atGrace.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(25));

    QVERIFY(policy.releaseAiWork(25, account, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));
    const AiAdmission passive = policy.requestAiWork(captions, 3000);
    expect(passive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(passive.cancelJobId, quint64(0));
    QCOMPARE(passive.terminateJobId, quint64(0));
    expect(policy.requestAiWork(retried(captions), 3001),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(26));
    QVERIFY(policy.releaseAiWork(26, account, 1, 0));
}

void AiAdmissionPolicyTest::handoffReservesSlotForRequester()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 30, account), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(30));

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 31, account);

    expect(policy.requestAiWork(captions, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    expect(policy.requestAiWork(captions, 1499), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    QVERIFY(policy.releaseAiWork(30, account, 1, 1499));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    // The released slot stays reserved for the captions request that caused
    // the interruption; an unrelated request cannot take it.
    const AiAdmission competing = policy.requestAiWork(
        work(lightning::ai::WorkOrigin::UserMessage, 32, account), 1499);
    expect(competing, AiAdmissionState::Busy, AiAdmissionReason::SlotBusy);
    QVERIFY(competing.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    expect(policy.requestAiWork(captions, 1500), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(31));

    expect(policy.requestAiWork(captions, 1500), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(31));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 32, account),
               1501),
           AiAdmissionState::Busy, AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(31));

    QVERIFY(policy.releaseAiWork(31, account, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 32, account),
               1501),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(32));
    QVERIFY(policy.releaseAiWork(32, account, 1, 0));
}

void AiAdmissionPolicyTest::graceExpiryClearsHandoffForExplicitRetry()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 40, account),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 41, account);
    expect(policy.requestAiWork(captions, 1000), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    expect(policy.requestAiWork(captions, 2499), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    const AiAdmission atGrace = policy.requestAiWork(captions, 2500);
    expect(atGrace, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QVERIFY(atGrace.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(40));

    QVERIFY(policy.releaseAiWork(40, account, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    // The expired handoff is gone; an unrelated request is not blocked by it.
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 42, account),
               2601),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(42));

    const AiAdmission passive = policy.requestAiWork(captions, 2601);
    expect(passive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(passive.cancelJobId, quint64(0));
    QCOMPARE(passive.terminateJobId, quint64(0));

    const AiAdmission retry =
        policy.requestAiWork(retried(captions), 2601);
    expect(retry, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(retry.cancelJobId, quint64(42));

    QVERIFY(policy.releaseAiWork(42, account, 1, 0));
    expect(policy.requestAiWork(retried(captions), 2602),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(41));
    QVERIFY(policy.releaseAiWork(41, account, 1, 0));
}

void AiAdmissionPolicyTest::canceledPendingRequesterReleasesReservation()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 50, account), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 51, account);
    expect(policy.requestAiWork(captions, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    QVERIFY(policy.releaseAiWork(50, account, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    QVERIFY(!policy.releaseAiWork(51, account, 2, 0));
    QVERIFY(policy.releaseAiWork(51, account, 1, 0));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 52, account), 1),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(52));

    const AiAdmission afterCancel = policy.requestAiWork(captions, 1);
    expect(afterCancel, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(afterCancel.cancelJobId, quint64(52));
    QVERIFY(policy.releaseAiWork(52, account, 1, 0));

    expect(policy.requestAiWork(captions, 2), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(51));
    QVERIFY(policy.releaseAiWork(51, account, 1, 0));
}

void AiAdmissionPolicyTest::stalePendingRequestIdentityIsCleanedUp()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 60, account), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 61, account), 0),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    // Same job id with a changed origin is a stale pending request: its
    // reservation is dropped rather than kept against the new request.
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 61, account), 1),
           AiAdmissionState::Busy, AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(60));

    QVERIFY(policy.releaseAiWork(60, account, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 62, account), 2),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(62));
    QVERIFY(policy.releaseAiWork(62, account, 1, 0));
}

void AiAdmissionPolicyTest::dictationExistingGrantRefusesDuringCall()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    const AiWorkRequest dictation =
        work(lightning::ai::WorkOrigin::Dictation, 120, account, 1,
             2 * kMiB);

    expect(policy.requestAiWork(dictation, 0), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(120));
    QCOMPARE(policy.aiPreparedBytesUsed(), 2 * kMiB);

    policy.setCallActive(true);
    expect(policy.requestAiWork(dictation, 0), AiAdmissionState::Busy,
           AiAdmissionReason::CallActive);
    QCOMPARE(policy.aiHeavyJobId(), quint64(120));
    QCOMPARE(policy.aiPreparedBytesUsed(), 2 * kMiB);

    policy.setCallActive(false);
    expect(policy.requestAiWork(dictation, 0), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(120));
    QCOMPARE(policy.aiPreparedBytesUsed(), 2 * kMiB);

    QVERIFY(policy.releaseAiWork(120, account, 1, 0));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));
}

void AiAdmissionPolicyTest::releaseBeyondGraceRequiresRetry()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 130, account),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 131, account);
    expect(policy.requestAiWork(captions, 1000), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    // The stop is confirmed just beyond the bound, before the requester polls.
    QVERIFY(policy.releaseAiWork(130, account, 1, 2501));
    QVERIFY(!policy.aiHeavySlotBusy());

    // The missed bound does not leave the released slot reserved.
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 132, account),
               2501),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(132));

    const AiAdmission retry = policy.requestAiWork(captions, 2501);
    expect(retry, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(retry.cancelJobId, quint64(0));
    QCOMPARE(retry.terminateJobId, quint64(0));
    QVERIFY(retry.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(132));

    // The explicit retry starts a fresh bounded handoff.
    const AiAdmission restarted =
        policy.requestAiWork(retried(captions), 2502);
    expect(restarted, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(restarted.cancelJobId, quint64(132));

    QVERIFY(policy.releaseAiWork(132, account, 1, 2502));
    expect(policy.requestAiWork(retried(captions), 2503),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(131));
    QVERIFY(policy.releaseAiWork(131, account, 1, 2503));
}

void AiAdmissionPolicyTest::abandonedReleasedReservationExpires()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 140, account), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 141, account);
    expect(policy.requestAiWork(captions, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    // The release is in the grace window, so the requester gets a reservation.
    QVERIFY(policy.releaseAiWork(140, account, 1, 1000));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 142, account),
               2499),
           AiAdmissionState::Busy, AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    // The abandoned reservation expires 1500 ms after the confirmed release.
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 142, account),
               2500),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(142));

    const AiAdmission retry = policy.requestAiWork(captions, 2500);
    expect(retry, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    // The old worker already exited, so there is no process to terminate.
    QCOMPARE(retry.cancelJobId, quint64(0));
    QCOMPARE(retry.terminateJobId, quint64(0));
    QVERIFY(retry.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(142));

    QVERIFY(policy.releaseAiWork(142, account, 1, 2500));
    const AiAdmission passive = policy.requestAiWork(captions, 2501);
    expect(passive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(passive.cancelJobId, quint64(0));
    QCOMPARE(passive.terminateJobId, quint64(0));
    expect(policy.requestAiWork(retried(captions), 2501),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(141));
    QVERIFY(policy.releaseAiWork(141, account, 1, 2501));
}

void AiAdmissionPolicyTest::twoExpiredRequestersKeepIndependentRetries()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString accountA = QStringLiteral("@a:example.org");
    const QString accountB = QStringLiteral("@b:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 200, accountA),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest captionsA =
        work(lightning::ai::WorkOrigin::CallCaptions, 201, accountA);
    expect(policy.requestAiWork(captionsA, 1000), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    // A second requester observes the first handoff expiry: it gets the
    // existing deadline's termination decision, not a new grace window.
    const AiWorkRequest captionsB =
        work(lightning::ai::WorkOrigin::CallCaptions, 202, accountB, 2);
    const AiAdmission secondObserved =
        policy.requestAiWork(captionsB, 2500);
    expect(secondObserved, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(secondObserved.cancelJobId, quint64(200));
    QCOMPARE(secondObserved.terminateJobId, quint64(200));
    QVERIFY(secondObserved.requiresRetry);

    // The second observer's retry still sees the first target's deadline.
    const AiAdmission secondExpired =
        policy.requestAiWork(captionsB, 4000);
    expect(secondExpired, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(secondExpired.cancelJobId, quint64(200));
    QCOMPARE(secondExpired.terminateJobId, quint64(200));
    QVERIFY(secondExpired.requiresRetry);

    const AiAdmission firstPoll = policy.requestAiWork(captionsA, 4001);
    expect(firstPoll, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(firstPoll.cancelJobId, quint64(200));
    QCOMPARE(firstPoll.terminateJobId, quint64(200));
    QVERIFY(firstPoll.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(200));

    QVERIFY(policy.releaseAiWork(200, accountA, 1, 4001));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));

    const AiAdmission firstPassive =
        policy.requestAiWork(captionsA, 4002);
    expect(firstPassive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(firstPassive.cancelJobId, quint64(0));
    QCOMPARE(firstPassive.terminateJobId, quint64(0));
    QVERIFY(firstPassive.requiresRetry);

    const AiAdmission secondPassive =
        policy.requestAiWork(captionsB, 4002);
    expect(secondPassive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(secondPassive.cancelJobId, quint64(0));
    QCOMPARE(secondPassive.terminateJobId, quint64(0));
    QVERIFY(secondPassive.requiresRetry);

    expect(policy.requestAiWork(retried(captionsA), 4003),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(201));

    expect(policy.requestAiWork(retried(captionsB), 4003),
           AiAdmissionState::Busy, AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(201));

    QVERIFY(policy.releaseAiWork(201, accountA, 1, 4003));
    expect(policy.requestAiWork(retried(captionsB), 4004),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(202));
    QVERIFY(policy.releaseAiWork(202, accountB, 2, 4004));
}

void AiAdmissionPolicyTest::interruptedHolderRequiresExplicitRetry()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString accountA = QStringLiteral("@a:example.org");
    const QString accountB = QStringLiteral("@b:example.org");

    const AiWorkRequest holder =
        work(lightning::ai::WorkOrigin::DeferrableWork, 300, accountA, 1,
             4 * kMiB);
    expect(policy.requestAiWork(holder, 0), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(300));
    QCOMPARE(policy.aiPreparedBytesUsed(), 4 * kMiB);

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 301, accountA, 1,
             2 * kMiB);
    expect(policy.requestAiWork(captions, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    // The interrupted job keeps its grant and byte charge until its exit is
    // confirmed.
    QCOMPARE(policy.aiHeavyJobId(), quint64(300));
    QCOMPARE(policy.aiPreparedBytesUsed(), 4 * kMiB);
    expect(policy.requestAiWork(holder, 1), AiAdmissionState::Admit,
           AiAdmissionReason::None);

    QVERIFY(policy.releaseAiWork(300, accountA, 1, 1000));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    expect(policy.requestAiWork(captions, 1001), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(301));
    QCOMPARE(policy.aiPreparedBytesUsed(), 2 * kMiB);

    QVERIFY(policy.releaseAiWork(301, accountA, 1, 1002));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    // A passive poll cannot revive the canceled source work...
    const AiAdmission passive = policy.requestAiWork(holder, 1003);
    expect(passive, AiAdmissionState::Busy, AiAdmissionReason::Interrupted);
    QVERIFY(passive.requiresRetry);
    QCOMPARE(passive.cancelJobId, quint64(0));
    QCOMPARE(passive.terminateJobId, quint64(0));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    // ...and the marker is scoped to the interrupted account and generation.
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 300, accountB,
                    1, 4 * kMiB),
               1003),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(300, accountB, 1, 1003));
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    expect(policy.requestAiWork(retried(holder), 1004),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(300));
    QCOMPARE(policy.aiPreparedBytesUsed(), 4 * kMiB);
    QVERIFY(policy.releaseAiWork(300, accountA, 1, 1004));
}

void AiAdmissionPolicyTest::interruptionMarkerClearedWhenAiDisabled()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 310, account), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 311, account), 0),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QVERIFY(policy.releaseAiWork(310, account, 1, 0));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 311, account), 1),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(311, account, 1, 2));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 310, account), 3),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);

    policy.setAiEnabled(false);
    policy.setAiEnabled(true);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 310, account), 4),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(310, account, 1, 4));
}

void AiAdmissionPolicyTest::interactionHoldsOptionalWorkButAdmitsCaptions()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    policy.setInteracting(true);
    QVERIFY(policy.holds() & ResourcePolicy::HoldInteraction);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 320, account),
               0),
           AiAdmissionState::Hold, AiAdmissionReason::InteractionActive);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 321, account, 1,
                    kMiB),
               0),
           AiAdmissionState::Hold, AiAdmissionReason::InteractionActive);
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 322, account), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(322));
    QVERIFY(policy.releaseAiWork(322, account, 1, 0));

    policy.setInteracting(false);
    QVERIFY(!(policy.holds() & ResourcePolicy::HoldInteraction));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 320, account),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(320, account, 1, 0));
}

void AiAdmissionPolicyTest::interactionHoldRequiresVisibleActiveWindow()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    policy.setInteracting(true);

    policy.setWindowHidden(true);
    QVERIFY(!(policy.holds() & ResourcePolicy::HoldInteraction));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 330, account),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(330, account, 1, 0));

    policy.setWindowHidden(false);
    policy.setWindowActive(false);
    QVERIFY(!(policy.holds() & ResourcePolicy::HoldInteraction));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 331, account), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(331, account, 1, 0));

    policy.setWindowActive(true);
    QVERIFY(policy.holds() & ResourcePolicy::HoldInteraction);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 332, account),
               0),
           AiAdmissionState::Hold, AiAdmissionReason::InteractionActive);
}

void AiAdmissionPolicyTest::captionPreemptsOverBudgetInterruptibleHolder()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    const qint64 holderBytes = 127 * kMiB;
    const qint64 captionBytes = 2 * kMiB;

    const AiWorkRequest holder =
        work(lightning::ai::WorkOrigin::DeferrableWork, 360, account, 1,
             holderBytes);
    expect(policy.requestAiWork(holder, 0), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(360));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 361, account, 1,
             captionBytes);
    const AiAdmission started = policy.requestAiWork(captions, 0);
    expect(started, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(started.cancelJobId, quint64(360));
    QVERIFY(!started.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(360));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    expect(policy.requestAiWork(captions, 1499), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(policy.aiHeavyJobId(), quint64(360));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    const AiAdmission expired = policy.requestAiWork(captions, 1500);
    expect(expired, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(expired.cancelJobId, quint64(360));
    QCOMPARE(expired.terminateJobId, quint64(360));
    QVERIFY(expired.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(360));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    expect(policy.requestAiWork(captions, 1501), AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(policy.aiHeavyJobId(), quint64(360));

    QVERIFY(policy.releaseAiWork(360, account, 1, 1600));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    const AiAdmission passive = policy.requestAiWork(captions, 1601);
    expect(passive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(passive.terminateJobId, quint64(0));

    expect(policy.requestAiWork(retried(captions), 1602),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(361));
    QCOMPARE(policy.aiPreparedBytesUsed(), captionBytes);
    QVERIFY(policy.releaseAiWork(361, account, 1, 1602));
}

void AiAdmissionPolicyTest::overBudgetCaptionWithoutRoomAfterReleaseKeepsHolder()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 370, account, 1,
                    60 * kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 371, account, 1,
                    64 * kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(371));
    QCOMPARE(policy.aiPreparedBytesUsed(), 124 * kMiB);

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 372, account, 1,
             70 * kMiB);
    const AiAdmission blocked = policy.requestAiWork(captions, 0);
    expect(blocked, AiAdmissionState::Hold,
           AiAdmissionReason::PreparedByteBudget);
    QCOMPARE(blocked.cancelJobId, quint64(0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(371));
    QCOMPARE(policy.aiPreparedBytesUsed(), 124 * kMiB);

    // Releasing the holder would still leave the request over the budget.
    QVERIFY(policy.releaseAiWork(371, account, 1, 10));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), 60 * kMiB);
    const AiAdmission stillBlocked = policy.requestAiWork(captions, 11);
    expect(stillBlocked, AiAdmissionState::Hold,
           AiAdmissionReason::PreparedByteBudget);
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), 60 * kMiB);

    QVERIFY(policy.releaseAiWork(370, account, 1, 12));
}

void AiAdmissionPolicyTest::abandonedInterruptionIdentityCanBeRetired()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString accountA = QStringLiteral("@a:example.org");
    const QString accountB = QStringLiteral("@b:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 380, accountA), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 381, accountA), 0),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QVERIFY(policy.releaseAiWork(380, accountA, 1, 0));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 381, accountA), 1),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(381, accountA, 1, 2));

    // The normal worker release above kept the interruption state.
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 380, accountA), 3),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);
    QVERIFY(!policy.retireAiWork(380, accountB, 1));
    QVERIFY(!policy.retireAiWork(380, accountA, 2));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 380, accountA), 4),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);

    QVERIFY(policy.retireAiWork(380, accountA, 1));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 380, accountA), 5),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(380, accountA, 1, 5));
}

void AiAdmissionPolicyTest::invalidatedSessionRetiresItsInterruptionState()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 390, account, 1),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 391, account, 1), 0),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QVERIFY(policy.releaseAiWork(390, account, 1, 10));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 391, account, 1),
               11),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(391, account, 1, 12));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 392, account, 2),
               13),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 393, account, 2),
               13),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QVERIFY(policy.releaseAiWork(392, account, 2, 20));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 393, account, 2),
               21),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(393, account, 2, 22));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 390, account, 1),
               23),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 392, account, 2),
               23),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);

    policy.retireAiSession(account, 2);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 392, account, 2),
               24),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(392, account, 2, 24));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 390, account, 1),
               24),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);

    policy.retireAiSession(account, 1);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 390, account, 1),
               25),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(390, account, 1, 25));
}

void AiAdmissionPolicyTest::explicitRetryObservationCannotRestartGrace()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 430, account, 1,
                    4 * kMiB),
               1000),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 431, account);
    expect(policy.requestAiWork(captions, 1000), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    expect(policy.requestAiWork(captions, 2499), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    const AiAdmission firstExpiry =
        policy.requestAiWork(retried(captions), 2500);
    expect(firstExpiry, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(firstExpiry.cancelJobId, quint64(430));
    QCOMPARE(firstExpiry.terminateJobId, quint64(430));
    QVERIFY(firstExpiry.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(430));
    QCOMPARE(policy.aiPreparedBytesUsed(), 4 * kMiB);

    // A later explicit Retry must not open a fresh grace window.
    const AiAdmission laterRetry =
        policy.requestAiWork(retried(captions), 4000);
    expect(laterRetry, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(laterRetry.cancelJobId, quint64(430));
    QCOMPARE(laterRetry.terminateJobId, quint64(430));
    QVERIFY(laterRetry.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(430));
    QCOMPARE(policy.aiPreparedBytesUsed(), 4 * kMiB);

    QVERIFY(policy.releaseAiWork(430, account, 1, 4001));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    const AiAdmission passive = policy.requestAiWork(captions, 4002);
    expect(passive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(passive.terminateJobId, quint64(0));
    expect(policy.requestAiWork(retried(captions), 4003),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(431));
    QVERIFY(policy.releaseAiWork(431, account, 1, 4003));
}

void AiAdmissionPolicyTest::captionTakesOverPendingUserHandoff()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    const qint64 holderBytes = 10 * kMiB;
    const qint64 captionBytes = 2 * kMiB;

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 500, account, 1,
                    holderBytes),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest user =
        work(lightning::ai::WorkOrigin::UserMessage, 501, account);
    expect(policy.requestAiWork(user, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(policy.aiHeavyJobId(), quint64(500));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 502, account, 1,
             captionBytes);
    const AiAdmission takeover = policy.requestAiWork(captions, 1000);
    expect(takeover, AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(takeover.cancelJobId, quint64(500));
    QCOMPARE(policy.aiHeavyJobId(), quint64(500));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    // The displaced user request cannot win the reservation back.
    const AiAdmission displaced = policy.requestAiWork(user, 1000);
    expect(displaced, AiAdmissionState::Busy, AiAdmissionReason::SlotBusy);
    QVERIFY(displaced.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(500));

    // The original deadline (1500) is preserved, not restarted at 1000.
    const AiAdmission expired = policy.requestAiWork(captions, 1600);
    expect(expired, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(expired.cancelJobId, quint64(500));
    QCOMPARE(expired.terminateJobId, quint64(500));
    QVERIFY(expired.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(500));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    QVERIFY(policy.releaseAiWork(500, account, 1, 1700));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    const AiAdmission passive = policy.requestAiWork(captions, 1701);
    expect(passive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(passive.terminateJobId, quint64(0));
    expect(policy.requestAiWork(retried(captions), 1702),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(502));
    QCOMPARE(policy.aiPreparedBytesUsed(), captionBytes);

    // The interrupted holder is not revived, and the user does not claim the
    // slot ahead of the running captions.
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 500, account, 1,
                    holderBytes),
               1702),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);
    expect(policy.requestAiWork(user, 1702), AiAdmissionState::Busy,
           AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(502));
    QVERIFY(policy.releaseAiWork(502, account, 1, 1702));
}

void AiAdmissionPolicyTest::captionClaimsReleasedUserHandoff()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    const qint64 holderBytes = 10 * kMiB;
    const qint64 captionBytes = 2 * kMiB;

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 510, account, 1,
                    holderBytes),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest user =
        work(lightning::ai::WorkOrigin::UserMessage, 511, account);
    expect(policy.requestAiWork(user, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QVERIFY(policy.releaseAiWork(510, account, 1, 500));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 512, account, 1,
             captionBytes);
    expect(policy.requestAiWork(captions, 501), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(512));
    QCOMPARE(policy.aiPreparedBytesUsed(), captionBytes);

    expect(policy.requestAiWork(user, 501), AiAdmissionState::Busy,
           AiAdmissionReason::SlotBusy);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 510, account, 1,
                    holderBytes),
               501),
           AiAdmissionState::Busy, AiAdmissionReason::Interrupted);
    QCOMPARE(policy.aiHeavyJobId(), quint64(512));
    QCOMPARE(policy.aiPreparedBytesUsed(), captionBytes);

    QVERIFY(policy.releaseAiWork(512, account, 1, 501));
}

void AiAdmissionPolicyTest::captionByteChangeKeepsOriginalDeadline()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    const qint64 holderBytes = 10 * kMiB;

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 600, account, 1,
                    holderBytes),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 601, account, 1,
             2 * kMiB);
    expect(policy.requestAiWork(captions, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    // A changed estimate on the same request neither restarts nor skips the
    // target's original deadline.
    const AiWorkRequest enlarged =
        work(lightning::ai::WorkOrigin::CallCaptions, 601, account, 1,
             3 * kMiB);
    expect(policy.requestAiWork(enlarged, 1499), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(policy.aiHeavyJobId(), quint64(600));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    const AiAdmission expired = policy.requestAiWork(enlarged, 1500);
    expect(expired, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(expired.cancelJobId, quint64(600));
    QCOMPARE(expired.terminateJobId, quint64(600));
    QVERIFY(expired.requiresRetry);
    QCOMPARE(policy.aiHeavyJobId(), quint64(600));
    QCOMPARE(policy.aiPreparedBytesUsed(), holderBytes);

    expect(policy.requestAiWork(enlarged, 1501), AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(policy.aiHeavyJobId(), quint64(600));

    QVERIFY(policy.releaseAiWork(600, account, 1, 2000));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    const AiAdmission passive = policy.requestAiWork(enlarged, 2001);
    expect(passive, AiAdmissionState::Busy,
           AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(passive.terminateJobId, quint64(0));
    expect(policy.requestAiWork(retried(enlarged), 2002),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(601));
    QCOMPARE(policy.aiPreparedBytesUsed(), 3 * kMiB);
    QVERIFY(policy.releaseAiWork(601, account, 1, 2002));
}

void AiAdmissionPolicyTest::oversizedCaptionLeavesUserReservationIntact()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 610, account, 1,
                    60 * kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 611, account, 1,
                    60 * kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(611));
    QCOMPARE(policy.aiPreparedBytesUsed(), 120 * kMiB);

    const AiWorkRequest user =
        work(lightning::ai::WorkOrigin::UserMessage, 612, account, 1,
             2 * kMiB);
    expect(policy.requestAiWork(user, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QCOMPARE(policy.aiHeavyJobId(), quint64(611));
    QCOMPARE(policy.aiPreparedBytesUsed(), 120 * kMiB);

    // After the holder exits this caption still would not fit, so it must not
    // take the user's reservation.
    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 613, account, 1,
             70 * kMiB);
    expect(policy.requestAiWork(captions, 500), AiAdmissionState::Busy,
           AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(611));
    QCOMPARE(policy.aiPreparedBytesUsed(), 120 * kMiB);

    QVERIFY(policy.releaseAiWork(611, account, 1, 1000));
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), 60 * kMiB);

    expect(policy.requestAiWork(captions, 1000), AiAdmissionState::Busy,
           AiAdmissionReason::SlotBusy);
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), 60 * kMiB);

    expect(policy.requestAiWork(user, 1000), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(612));
    QCOMPARE(policy.aiPreparedBytesUsed(), 62 * kMiB);

    expect(policy.requestAiWork(captions, 1001), AiAdmissionState::Hold,
           AiAdmissionReason::PreparedByteBudget);
    QCOMPARE(policy.aiHeavyJobId(), quint64(612));
    QCOMPARE(policy.aiPreparedBytesUsed(), 62 * kMiB);

    QVERIFY(policy.releaseAiWork(612, account, 1, 1001));
    QVERIFY(policy.releaseAiWork(610, account, 1, 1001));
}

void AiAdmissionPolicyTest::stopGraceUsesInjectedMonotonicClock()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");
    const quint64 started = 1000000;

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 30, account),
               started),
           AiAdmissionState::Admit, AiAdmissionReason::None);

    const AiWorkRequest captions =
        work(lightning::ai::WorkOrigin::CallCaptions, 31, account);

    expect(policy.requestAiWork(captions, started), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    expect(policy.requestAiWork(captions, started + 1499),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    // A backwards or wall-clock-derived value must not expire the grace.
    expect(policy.requestAiWork(captions, started - 500000),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    expect(policy.requestAiWork(captions, 0), AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);

    expect(policy.requestAiWork(captions, started + 1500),
           AiAdmissionState::Busy, AiAdmissionReason::StopUnconfirmed);
    QCOMPARE(policy.aiHeavyJobId(), quint64(30));
}

void AiAdmissionPolicyTest::dictationRefusesDuringCallButCaptionsAreInteractive()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    policy.setCallActive(true);

    const quint32 callHolds = policy.holds();
    const int media = policy.mediaMaxConcurrent();
    const int heavy = policy.mediaMaxHeavyConcurrent();
    QVERIFY(callHolds & ResourcePolicy::HoldCall);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::Dictation, 40), 0),
           AiAdmissionState::Busy, AiAdmissionReason::CallActive);
    QVERIFY(!policy.aiHeavySlotBusy());

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 41), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.holds(), callHolds);
    QCOMPARE(policy.mediaMaxConcurrent(), media);
    QCOMPARE(policy.mediaMaxHeavyConcurrent(), heavy);
    QVERIFY(policy.releaseAiWork(41, QStringLiteral("@a:example.org"), 1, 0));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 42), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.holds(), callHolds);
    QVERIFY(policy.releaseAiWork(42, QStringLiteral("@a:example.org"), 1, 0));

    policy.setCallActive(false);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::Dictation, 43), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(43, QStringLiteral("@a:example.org"), 1, 0));
}

void AiAdmissionPolicyTest::backgroundHeldByCallAndLowResource()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    policy.setCallActive(true);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 50), 0),
           AiAdmissionState::Hold, AiAdmissionReason::CallActive);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 51), 0),
           AiAdmissionState::Hold, AiAdmissionReason::CallActive);
    QVERIFY(!policy.aiHeavySlotBusy());
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 52), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(52, QStringLiteral("@a:example.org"), 1, 0));

    policy.setCallActive(false);
    policy.setLowResourceMode(true);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 53), 0),
           AiAdmissionState::Hold, AiAdmissionReason::LowResource);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 54), 0),
           AiAdmissionState::Hold, AiAdmissionReason::LowResource);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 55), 0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(55, QStringLiteral("@a:example.org"), 1, 0));
}

void AiAdmissionPolicyTest::preparedByteBudgetIsSharedAcrossAccounts()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString accountA = QStringLiteral("@a:example.org");
    const QString accountB = QStringLiteral("@b:example.org");
    const QString accountC = QStringLiteral("@c:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 60,
                    accountA, 1, 100 * kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiPreparedBytesUsed(), 100 * kMiB);
    QVERIFY(!policy.aiHeavySlotBusy());

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 61,
                    accountB, 2, 40 * kMiB),
               0),
           AiAdmissionState::Hold, AiAdmissionReason::PreparedByteBudget);
    QCOMPARE(policy.aiPreparedBytesUsed(), 100 * kMiB);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 62,
                    accountB, 1, 28 * kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiPreparedBytesUsed(),
             ResourcePolicy::kAiPreparedByteBudget);
    QCOMPARE(policy.aiHeavyJobId(), quint64(62));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 63,
                    accountC, 1, 1),
               0),
           AiAdmissionState::Hold, AiAdmissionReason::PreparedByteBudget);

    QVERIFY(!policy.releaseAiWork(60, accountA, 2, 0));
    QCOMPARE(policy.aiPreparedBytesUsed(),
             ResourcePolicy::kAiPreparedByteBudget);

    QVERIFY(policy.releaseAiWork(60, accountA, 1, 0));
    QCOMPARE(policy.aiPreparedBytesUsed(), 28 * kMiB);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 64,
                    accountC, 1, 100 * kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiPreparedBytesUsed(),
             ResourcePolicy::kAiPreparedByteBudget);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 65,
                    accountC, 1, ResourcePolicy::kAiPreparedByteBudget + 1),
               0),
           AiAdmissionState::Hold, AiAdmissionReason::PreparedByteBudget);

    QVERIFY(policy.releaseAiWork(62, accountB, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(0));
    QCOMPARE(policy.aiPreparedBytesUsed(), 100 * kMiB);
    QVERIFY(policy.releaseAiWork(64, accountC, 1, 0));
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));
}

void AiAdmissionPolicyTest::modelTransferHeldWhileCaptionsRun()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 70, account),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 71, account,
                    1, kMiB),
               0),
           AiAdmissionState::Hold, AiAdmissionReason::InteractiveActive);
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));

    QVERIFY(policy.releaseAiWork(70, account, 1, 0));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::ModelDownload, 71, account,
                    1, kMiB),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiPreparedBytesUsed(), kMiB);
    QVERIFY(policy.releaseAiWork(71, account, 1, 0));
}

void AiAdmissionPolicyTest::staleReleaseCannotFreeReplacementSlot()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 80, account),
               0),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 81, account), 0),
           AiAdmissionState::Hold,
           AiAdmissionReason::CancellingLowerPriority);
    QVERIFY(policy.releaseAiWork(80, account, 1, 0));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 81, account), 1),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QCOMPARE(policy.aiHeavyJobId(), quint64(81));

    QVERIFY(!policy.releaseAiWork(80, account, 1, 0));
    QCOMPARE(policy.aiHeavyJobId(), quint64(81));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 82, account), 1),
           AiAdmissionState::Busy, AiAdmissionReason::SlotBusy);
    QCOMPARE(policy.aiHeavyJobId(), quint64(81));

    QVERIFY(policy.releaseAiWork(81, account, 1, 0));
    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::UserMessage, 82, account), 1),
           AiAdmissionState::Admit, AiAdmissionReason::None);
    QVERIFY(policy.releaseAiWork(82, account, 1, 0));
}

void AiAdmissionPolicyTest::idempotentRequestDoesNotDoubleReserve()
{
    ResourcePolicy policy;
    policy.setAiEnabled(true);
    const QString account = QStringLiteral("@a:example.org");

    const AiWorkRequest request =
        work(lightning::ai::WorkOrigin::DeferrableWork, 90, account, 1,
             10 * kMiB);
    expect(policy.requestAiWork(request, 0), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    expect(policy.requestAiWork(request, 0), AiAdmissionState::Admit,
           AiAdmissionReason::None);
    QCOMPARE(policy.aiPreparedBytesUsed(), 10 * kMiB);
    QCOMPARE(policy.aiHeavyJobId(), quint64(90));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 90, account,
                    1, 11 * kMiB),
               0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidRequest);
    QCOMPARE(policy.aiPreparedBytesUsed(), 10 * kMiB);

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::CallCaptions, 90, account),
               0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidRequest);
    QCOMPARE(policy.aiPreparedBytesUsed(), 10 * kMiB);
    QCOMPARE(policy.aiHeavyJobId(), quint64(90));

    expect(policy.requestAiWork(
               work(lightning::ai::WorkOrigin::DeferrableWork, 90,
                    QStringLiteral("@b:example.org"), 1, 10 * kMiB),
               0),
           AiAdmissionState::Busy, AiAdmissionReason::InvalidRequest);
    QCOMPARE(policy.aiPreparedBytesUsed(), 10 * kMiB);

    QVERIFY(policy.releaseAiWork(90, account, 1, 0));
    QCOMPARE(policy.aiPreparedBytesUsed(), qint64(0));
}

void AiAdmissionPolicyTest::reasonsAreStable()
{
    QCOMPARE(lightning::aiAdmissionStateId(AiAdmissionState::Hold),
             QStringLiteral("hold"));
    QCOMPARE(lightning::aiAdmissionStateId(AiAdmissionState::Admit),
             QStringLiteral("admit"));
    QCOMPARE(lightning::aiAdmissionStateId(AiAdmissionState::Busy),
             QStringLiteral("busy"));

    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::None),
             QStringLiteral("none"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::FeatureDisabled),
             QStringLiteral("feature_disabled"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::InvalidOrigin),
             QStringLiteral("invalid_origin"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::InvalidSource),
             QStringLiteral("invalid_source"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::InvalidRequest),
             QStringLiteral("invalid_request"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::CallActive),
             QStringLiteral("call_active"));
    QCOMPARE(lightning::aiAdmissionReasonId(
                 AiAdmissionReason::InteractionActive),
             QStringLiteral("interaction_active"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::SlotBusy),
             QStringLiteral("slot_busy"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::InteractiveActive),
             QStringLiteral("interactive_active"));
    QCOMPARE(lightning::aiAdmissionReasonId(
                 AiAdmissionReason::PreparedByteBudget),
             QStringLiteral("prepared_byte_budget"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::LowResource),
             QStringLiteral("low_resource"));
    QCOMPARE(lightning::aiAdmissionReasonId(
                 AiAdmissionReason::CancellingLowerPriority),
             QStringLiteral("cancelling_lower_priority"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::Interrupted),
             QStringLiteral("interrupted"));
    QCOMPARE(lightning::aiAdmissionReasonId(AiAdmissionReason::StopUnconfirmed),
             QStringLiteral("stop_unconfirmed"));
}

QTEST_GUILESS_MAIN(AiAdmissionPolicyTest)
#include "AiAdmissionPolicyTest.moc"
