#include "app/ResourcePolicy.h"
#include "matrix/MatrixClient.h"
#include "media/MediaBridge.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>

#include <memory>
#include <thread>

using lightning::ResourcePolicy;

class ResourcePolicyTest : public QObject
{
    Q_OBJECT

private slots:
    void idleDefaultsMatchMediaBridgeCeilings()
    {
        ResourcePolicy policy;
        QCOMPARE(policy.mediaMaxConcurrent(), MediaBridge::maxConcurrent());
        QCOMPARE(policy.mediaMaxHeavyConcurrent(),
                 MediaBridge::maxHeavyConcurrent());
        QCOMPARE(MediaBridge::maxConcurrent(),
                 ResourcePolicy::kIdleMediaMaxConcurrent);
        QCOMPARE(MediaBridge::maxHeavyConcurrent(),
                 ResourcePolicy::kIdleMediaMaxHeavyConcurrent);
        QVERIFY(policy.prefetchAllowed());
        QCOMPARE(policy.indexHoldBits(), 0u);
        QCOMPARE(policy.holds(), 0u);
        QVERIFY(!policy.lowResourceMode());
        QCOMPARE(policy.optionalPrepPermits(),
                 ResourcePolicy::kIdleOptionalPrepPermits);
    }

    void enteringAndLeavingACallRestoresIdleLimits()
    {
        ResourcePolicy policy;
        const int media = policy.mediaMaxConcurrent();
        const int heavy = policy.mediaMaxHeavyConcurrent();
        const int permits = policy.optionalPrepPermits();

        policy.setCallActive(true);
        QVERIFY(policy.holds() & ResourcePolicy::HoldCall);
        QVERIFY(policy.mediaMaxConcurrent() <= media);
        QVERIFY(policy.mediaMaxHeavyConcurrent() < heavy);
        QVERIFY(!policy.prefetchAllowed());
        QCOMPARE(policy.optionalPrepPermits(), 0);
        QCOMPARE(policy.indexHoldBits(),
                 quint32(ResourcePolicy::kIndexHoldCall));

        policy.setCallActive(false);
        QCOMPARE(policy.holds(), 0u);
        QCOMPARE(policy.mediaMaxConcurrent(), media);
        QCOMPARE(policy.mediaMaxHeavyConcurrent(), heavy);
        QVERIFY(policy.prefetchAllowed());
        QCOMPARE(policy.optionalPrepPermits(), permits);
        QCOMPARE(policy.indexHoldBits(), 0u);
    }

    void endingInteractionLeavesTheCallHoldsInPlace()
    {
        ResourcePolicy policy;
        policy.setCallActive(true);
        policy.setInteracting(true);
        QCOMPARE(policy.holds(),
                 quint32(ResourcePolicy::HoldCall
                         | ResourcePolicy::HoldInteraction));
        QCOMPARE(policy.indexHoldBits(),
                 quint32(ResourcePolicy::kIndexHoldCall
                         | ResourcePolicy::kIndexHoldScroll));

        policy.setInteracting(false);
        QVERIFY(policy.holds() & ResourcePolicy::HoldCall);
        QVERIFY(!(policy.holds() & ResourcePolicy::HoldInteraction));
        QCOMPARE(policy.indexHoldBits(),
                 quint32(ResourcePolicy::kIndexHoldCall));
        QVERIFY(!policy.prefetchAllowed());
        QCOMPARE(policy.optionalPrepPermits(), 0);
    }

    void rapidTogglesCoalesceToOneChange()
    {
        ResourcePolicy policy;
        policy.setCoalesceDelayMs(20);
        QSignalSpy changed(&policy, &ResourcePolicy::changed);

        policy.setCallActive(true);
        policy.setCallActive(false);
        policy.setCallActive(true);
        QTRY_COMPARE(changed.count(), 1);
        QTest::qWait(60);
        QCOMPARE(changed.count(), 1);
        QVERIFY(policy.callActive());
        QCOMPARE(policy.indexHoldBits(),
                 quint32(ResourcePolicy::kIndexHoldCall));
    }

    void togglingBackBeforeTheDelayEmitsNothing()
    {
        ResourcePolicy policy;
        policy.setCoalesceDelayMs(20);
        QSignalSpy changed(&policy, &ResourcePolicy::changed);

        policy.setCallActive(true);
        policy.setCallActive(false);
        QTest::qWait(60);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(policy.mediaMaxConcurrent(), MediaBridge::maxConcurrent());
    }

    void explicitUserWorkIsNeverReduced()
    {
        ResourcePolicy policy;
        policy.setCallActive(true);
        policy.setInteracting(true);
        policy.setLowResourceMode(true);
        QVERIFY(policy.mediaMaxConcurrent()
                < ResourcePolicy::kIdleMediaMaxConcurrent);
        QCOMPARE(policy.optionalPrepPermits(), 0);

        policy.setExplicitUserWork(true);
        QCOMPARE(policy.mediaMaxConcurrent(), MediaBridge::maxConcurrent());
        QCOMPARE(policy.mediaMaxHeavyConcurrent(),
                 MediaBridge::maxHeavyConcurrent());
        QCOMPARE(policy.optionalPrepPermits(),
                 ResourcePolicy::kIdleOptionalPrepPermits);
        // Speculative fetches are not the user's request.
        QVERIFY(!policy.prefetchAllowed());

        policy.setExplicitUserWork(false);
        QVERIFY(policy.mediaMaxConcurrent()
                < ResourcePolicy::kIdleMediaMaxConcurrent);
        QCOMPARE(policy.optionalPrepPermits(), 0);
    }


    void optionalPermitsQueueAndCancelDoNotBlockTheEventLoop()
    {
        ResourcePolicy policy;
        policy.setCallActive(true);
        const auto permits = policy.workPermits();
        QVERIFY(permits);
        QCOMPARE(permits->optionalLimit(), 0);
        QCOMPARE(policy.optionalPrepPermits(), 0);

        QList<int> started;
        std::unique_ptr<lightning::WorkPermits::Permit> first;
        std::unique_ptr<lightning::WorkPermits::Permit> second;
        QElapsedTimer timer;
        timer.start();
        const quint64 firstId = permits->request(
            false, [&](lightning::WorkPermits::Permit permit) {
                started.append(1);
                first = std::make_unique<lightning::WorkPermits::Permit>(
                    std::move(permit));
            });
        const quint64 secondId = permits->request(
            false, [&](lightning::WorkPermits::Permit permit) {
                started.append(2);
                second = std::make_unique<lightning::WorkPermits::Permit>(
                    std::move(permit));
            });
        QVERIFY(firstId != 0);
        QVERIFY(secondId != 0);
        QVERIFY2(timer.elapsed() < 100,
                 "saturated admission blocked the calling thread");
        QCOMPARE(permits->optionalQueued(), 2);

        bool ticked = false;
        QTimer::singleShot(0, [&] { ticked = true; });
        QCoreApplication::processEvents();
        QVERIFY(ticked);

        permits->cancel(firstId);
        policy.setCallActive(false);
        QCOMPARE(permits->optionalLimit(), 1);
        QCOMPARE(started.size(), 1);
        QCOMPARE(started.at(0), 2);
        QCOMPARE(permits->optionalQueued(), 0);
        QCOMPARE(permits->optionalActive(), 1);

        second.reset();
        QCOMPARE(permits->optionalActive(), 0);
    }

    void aFailedPreparationReleasesItsPermit()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(1);
        std::unique_ptr<lightning::WorkPermits::Permit> first;
        std::unique_ptr<lightning::WorkPermits::Permit> second;
        int secondStarted = 0;

        const quint64 firstId = permits->request(
            false, [&](lightning::WorkPermits::Permit permit) {
                first = std::make_unique<lightning::WorkPermits::Permit>(
                    std::move(permit));
            });
        QVERIFY(firstId != 0);
        QCOMPARE(permits->optionalActive(), 1);

        const quint64 secondId = permits->request(
            false, [&](lightning::WorkPermits::Permit permit) {
                ++secondStarted;
                second = std::make_unique<lightning::WorkPermits::Permit>(
                    std::move(permit));
            });
        QVERIFY(secondId != 0);
        QCOMPARE(permits->optionalQueued(), 1);

        first.reset();
        QCOMPARE(secondStarted, 1);
        QCOMPARE(permits->optionalQueued(), 0);
        QCOMPARE(permits->optionalActive(), 1);
        QCOMPARE(permits->optionalLimit(), 1);

        second.reset();
        QCOMPARE(permits->optionalActive(), 0);
    }

    void userInitiatedPreparationBypassesTheOptionalQueue()
    {
        ResourcePolicy policy;
        policy.setCallActive(true);
        const auto permits = policy.workPermits();
        QCOMPARE(permits->optionalLimit(), 0);

        bool optionalRan = false;
        const quint64 optionalId = permits->request(
            false, [&](lightning::WorkPermits::Permit) { optionalRan = true; });
        QCOMPARE(permits->optionalQueued(), 1);

        bool interactiveRan = false;
        std::unique_ptr<lightning::WorkPermits::Permit> interactive;
        const quint64 interactiveId = permits->request(
            true, [&](lightning::WorkPermits::Permit permit) {
                interactiveRan = true;
                interactive = std::make_unique<lightning::WorkPermits::Permit>(
                    std::move(permit));
            });
        QVERIFY(interactiveId != 0);
        QVERIFY(interactiveRan);
        QCOMPARE(permits->interactiveActive(), 1);
        QCOMPARE(permits->optionalActive(), 0);
        QVERIFY(!optionalRan);

        permits->cancel(optionalId);
        interactive.reset();
        QCOMPARE(permits->interactiveActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);
    }

    void cancelledOptionalRequestIsNeverGranted()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(0);
        bool ran = false;
        const quint64 id = permits->request(
            false, [&](lightning::WorkPermits::Permit) { ran = true; });
        QVERIFY(id != 0);
        QCOMPARE(permits->optionalQueued(), 1);

        permits->cancel(id);
        QCOMPARE(permits->optionalQueued(), 0);
        permits->setOptionalLimit(1);
        QCoreApplication::processEvents();
        QVERIFY2(!ran, "a cancelled optional request was granted");
        QCOMPARE(permits->optionalActive(), 0);
    }

    void cancellingWhileAPumpIsPendingNeverRunsTheRequest()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(1);
        std::unique_ptr<lightning::WorkPermits::Permit> held;
        permits->request(false, [&](lightning::WorkPermits::Permit permit) {
            held = std::make_unique<lightning::WorkPermits::Permit>(
                std::move(permit));
        });
        QVERIFY(held);
        bool ran = false;
        const quint64 queued = permits->request(
            false, [&](lightning::WorkPermits::Permit) { ran = true; });
        QVERIFY(queued != 0);
        QCOMPARE(permits->optionalQueued(), 1);

        std::thread releaser([&] { held.reset(); });
        releaser.join();
        permits->cancel(queued);
        QCoreApplication::processEvents();
        QCoreApplication::processEvents();

        QVERIFY2(!ran, "a cancelled request ran from a pending pump");
        QCOMPARE(permits->optionalQueued(), 0);
        QCOMPARE(permits->optionalActive(), 0);
    }

    void cancelledRequestsDoNotConsumeLaterAdmission()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(1);
        std::unique_ptr<lightning::WorkPermits::Permit> held;
        permits->request(false, [&](lightning::WorkPermits::Permit permit) {
            held = std::make_unique<lightning::WorkPermits::Permit>(
                std::move(permit));
        });
        QVERIFY(held);

        QList<quint64> cancelled;
        for (int i = 0; i < 64; ++i) {
            cancelled.append(permits->request(
                false, [](lightning::WorkPermits::Permit) {}));
        }
        QCOMPARE(permits->optionalQueued(), 64);
        for (const quint64 id : std::as_const(cancelled))
            permits->cancel(id);
        QCOMPARE(permits->optionalQueued(), 0);

        permits->setOptionalLimit(2);
        QCoreApplication::processEvents();
        QCOMPARE(permits->optionalQueued(), 0);
        QCOMPARE(permits->optionalActive(), 1);

        bool ran = false;
        permits->request(false, [&](lightning::WorkPermits::Permit permit) {
            ran = true;
            permit.release();
        });
        QVERIFY(ran);
        QCOMPARE(permits->optionalActive(), 1);
        held.reset();
        QCOMPARE(permits->optionalActive(), 0);
    }

    void indexHoldBitsMatchMatrixClient()
    {
        QCOMPARE(ResourcePolicy::kIndexHoldCall,
                 quint32(MatrixClient::IndexAllHoldCall));
        QCOMPARE(ResourcePolicy::kIndexHoldScroll,
                 quint32(MatrixClient::IndexAllHoldScroll));
    }

    void hiddenWindowStopsSpeculativeFetchesOnly()
    {
        ResourcePolicy policy;
        QVERIFY(policy.prefetchAllowed());
        policy.setWindowHidden(true);
        QVERIFY(!policy.prefetchAllowed());
        QCOMPARE(policy.mediaMaxConcurrent(), MediaBridge::maxConcurrent());
        QCOMPARE(policy.mediaMaxHeavyConcurrent(),
                 MediaBridge::maxHeavyConcurrent());
        QCOMPARE(policy.indexHoldBits(), 0u);
        policy.setWindowHidden(false);
        QVERIFY(policy.prefetchAllowed());
    }

    void interactionOnlyCountsInAnActiveVisibleWindow()
    {
        ResourcePolicy policy;
        policy.setWindowActive(false);
        policy.setInteracting(true);
        QCOMPARE(policy.holds(), 0u);
        QCOMPARE(policy.indexHoldBits(), 0u);

        policy.setWindowActive(true);
        QVERIFY(policy.holds() & ResourcePolicy::HoldInteraction);
        QCOMPARE(policy.indexHoldBits(),
                 quint32(ResourcePolicy::kIndexHoldScroll));

        policy.setWindowHidden(true);
        QVERIFY(!(policy.holds() & ResourcePolicy::HoldInteraction));
    }

    void lowResourceModeDefaultsOffAndReducesDeferrableWork()
    {
        ResourcePolicy policy;
        QVERIFY(!policy.lowResourceMode());
        policy.setLowResourceMode(true);
        QVERIFY(policy.mediaMaxHeavyConcurrent()
                < MediaBridge::maxHeavyConcurrent());
        QVERIFY(!policy.prefetchAllowed());
        QCOMPARE(policy.optionalPrepPermits(), 0);
        QCOMPARE(policy.indexHoldBits(), 0u);
    }
};

QTEST_GUILESS_MAIN(ResourcePolicyTest)
#include "ResourcePolicyTest.moc"
