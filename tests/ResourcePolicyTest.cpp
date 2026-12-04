#include "app/ResourcePolicy.h"
#include "matrix/MatrixClient.h"
#include "media/MediaBridge.h"

#include <QSignalSpy>
#include <QTest>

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
