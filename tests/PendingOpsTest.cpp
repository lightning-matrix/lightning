#include "matrix/PendingOps.h"

#include <QtTest>

namespace pending = matrix::pending;
namespace operations = matrix::operations;

class PendingOpsTest : public QObject
{
    Q_OBJECT

    qint64 m_now = 0;

    pending::PendingTracker makeTracker(int capacity = 16)
    {
        pending::PendingTracker tracker(capacity);
        tracker.setClock([this] { return m_now; });
        return tracker;
    }

    static operations::Context context(const QString &kind,
                                       const QString &room = {})
    {
        return operations::Context{ kind, room };
    }

    static pending::Timing longJob(qint64 inactivityMs)
    {
        return pending::Timing{ pending::Timing::Mode::LongJob,
                                inactivityMs };
    }

private Q_SLOTS:
    void init() { m_now = 0; }

    void settledBeforeDeadlineNeverTimesOut()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(1, 1, pending::Timing{}, context(QStringLiteral("search"))),
                 pending::Admission::Accepted);
        QVERIFY(tracker.accept(1));

        m_now = 29999;
        QCOMPARE(tracker.settle(tracker.bridge(), 1, 1, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Won);
        m_now = 30000;
        QVERIFY(tracker.expire().isEmpty());
        QCOMPARE(tracker.stateOf(1), pending::State::Succeeded);
    }

    void deadlineBoundaryExpiresToIndeterminate()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(2, 1, pending::Timing{},
                               context(QStringLiteral("search"))),
                 pending::Admission::Accepted);
        QVERIFY(tracker.accept(2));

        m_now = 29999;
        QVERIFY(tracker.expire().isEmpty());
        QCOMPARE(tracker.stateOf(2), pending::State::Pending);

        m_now = 30000;
        const QList<pending::Expired> expired = tracker.expire();
        QCOMPARE(expired.size(), 1);
        QCOMPARE(expired.first().opId, quint64(2));
        QCOMPARE(expired.first().lifecycle, quint64(1));
        QCOMPARE(expired.first().context.kind, QStringLiteral("search"));
        QCOMPARE(tracker.stateOf(2), pending::State::Indeterminate);
        QVERIFY(tracker.expire().isEmpty());
    }

    void lateSuccessAfterTimeoutUpdatesSameOperation()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(3, 4, pending::Timing{},
                               context(QStringLiteral("link_preview"),
                                       QStringLiteral("!room:test"))),
                 pending::Admission::Accepted);
        QVERIFY(tracker.accept(3));

        m_now = 30000;
        QCOMPARE(tracker.expire().size(), 1);

        const pending::Settled late =
            tracker.settle(tracker.bridge(), 3, 4, operations::Outcome::Succeeded);
        QCOMPARE(late.verdict, pending::Settlement::Late);
        QCOMPARE(late.state, pending::State::Succeeded);
        QCOMPARE(late.context.kind, QStringLiteral("link_preview"));
        QCOMPARE(late.context.roomId, QStringLiteral("!room:test"));
        QCOMPARE(tracker.stateOf(3), pending::State::Succeeded);

        const pending::Settled duplicate =
            tracker.settle(tracker.bridge(), 3, 4, operations::Outcome::Succeeded);
        QCOMPARE(duplicate.verdict, pending::Settlement::Duplicate);
        QCOMPARE(tracker.stateOf(3), pending::State::Succeeded);
        QVERIFY(tracker.expire().isEmpty());
    }

    void progressPolicyFollowsReadAndLongJobRules()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(4, 1, longJob(5000)), pending::Admission::Accepted);
        QVERIFY(tracker.accept(4));

        m_now = 4999;
        QVERIFY(tracker.progress(tracker.bridge(), 4, 1));
        m_now = 9998;
        QVERIFY(tracker.expire().isEmpty());
        m_now = 9999;
        QCOMPARE(tracker.expire().size(), 1);

        QCOMPARE(tracker.begin(5, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(5));
        m_now = 20000;
        QVERIFY(tracker.progress(tracker.bridge(), 5, 1));
        m_now = 39998;
        QVERIFY(tracker.expire().isEmpty());
        m_now = 39999;
        QCOMPARE(tracker.expire().size(), 1);

        QCOMPARE(tracker.begin(6, 1, longJob(0)), pending::Admission::Invalid);
    }

    void progressAfterTimeoutDoesNotReviveTheOperation()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(7, 1, longJob(5000)), pending::Admission::Accepted);
        QVERIFY(tracker.accept(7));
        m_now = 5000;
        QCOMPARE(tracker.expire().size(), 1);
        QCOMPARE(tracker.stateOf(7), pending::State::Indeterminate);

        QVERIFY(!tracker.progress(tracker.bridge(), 7, 1));
        QCOMPARE(tracker.stateOf(7), pending::State::Indeterminate);
        m_now = 20000;
        QVERIFY(tracker.expire().isEmpty());
    }

    void cancelRequestTimeoutAndConfirmedCancellationAreDistinct()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(8, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(8));
        QVERIFY(tracker.requestCancel(8));
        QCOMPARE(tracker.stateOf(8), pending::State::CancelRequested);

        m_now = 120000;
        QVERIFY(tracker.expire().isEmpty());
        QCOMPARE(tracker.stateOf(8), pending::State::CancelRequested);
        QVERIFY(tracker.confirmCancelled(tracker.bridge(), 8, 1));
        QCOMPARE(tracker.stateOf(8), pending::State::Cancelled);
        QVERIFY(!tracker.requestCancel(8));

        QCOMPARE(tracker.begin(9, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(9));
        m_now = 150000;
        QCOMPARE(tracker.expire().size(), 1);
        QCOMPARE(tracker.stateOf(9), pending::State::Indeterminate);
        QVERIFY(tracker.requestCancel(9));
        QCOMPARE(tracker.stateOf(9), pending::State::CancelRequested);
        QVERIFY(tracker.confirmCancelled(tracker.bridge(), 9, 1));
        QCOMPARE(tracker.stateOf(9), pending::State::Cancelled);

        QCOMPARE(tracker.begin(10, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(10));
        QVERIFY(!tracker.confirmCancelled(tracker.bridge(), 10, 1));
        QCOMPARE(tracker.stateOf(10), pending::State::Pending);
        QVERIFY(tracker.requestCancel(10));
        const pending::Settled won =
            tracker.settle(tracker.bridge(), 10, 1, operations::Outcome::Succeeded);
        QCOMPARE(won.verdict, pending::Settlement::Won);
        QCOMPARE(won.state, pending::State::Succeeded);
        QCOMPARE(tracker.stateOf(10), pending::State::Succeeded);
    }

    void readRetrySupersedesOldInterestAndRejectsLateResult()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(11, 2, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(11));
        m_now = 30000;
        QCOMPARE(tracker.expire().size(), 1);

        QVERIFY(tracker.supersedeRead(11));
        QCOMPARE(tracker.stateOf(11), pending::State::Superseded);
        const pending::Settled late =
            tracker.settle(tracker.bridge(), 11, 2, operations::Outcome::Succeeded);
        QCOMPARE(late.verdict, pending::Settlement::Superseded);
        QCOMPARE(tracker.stateOf(11), pending::State::Superseded);

        QCOMPARE(tracker.begin(12, 2, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(12));
        QCOMPARE(tracker.settle(tracker.bridge(), 12, 2, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Won);
        QCOMPARE(tracker.stateOf(12), pending::State::Succeeded);

        QCOMPARE(tracker.begin(13, 2, longJob(5000)), pending::Admission::Accepted);
        QVERIFY(tracker.accept(13));
        QVERIFY(!tracker.supersedeRead(13));
        QCOMPARE(tracker.settle(tracker.bridge(), 13, 2, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Won);
        QCOMPARE(tracker.begin(14, 2, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(!tracker.supersedeRead(14));

        const pending::Timing mutation{ pending::Timing::Mode::Mutation, 30000 };
        QCOMPARE(tracker.begin(15, 2, mutation), pending::Admission::Accepted);
        QVERIFY(tracker.accept(15));
        QVERIFY(!tracker.supersedeRead(15));
        m_now = 60000;
        QCOMPARE(tracker.expire().size(), 1);
        QCOMPARE(tracker.stateOf(15), pending::State::Indeterminate);
        QCOMPARE(tracker.settle(tracker.bridge(), 15, 2, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Late);
    }

    void lifecycleRetirementDetachesAndRejectsLateTerminals()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(15, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(15));
        QCOMPARE(tracker.begin(16, 2, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(16));

        QCOMPARE(tracker.retireLifecycle(1), 1);
        QCOMPARE(tracker.stateOf(15), pending::State::Unknown);
        QCOMPARE(tracker.pending(), 1);
        QCOMPARE(tracker.settle(tracker.bridge(), 15, 1, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Stale);
        QCOMPARE(tracker.begin(17, 1, pending::Timing{}),
                 pending::Admission::Retired);
        QCOMPARE(tracker.settle(tracker.bridge(), 16, 2, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Won);

        tracker.retireBridge();
        QCOMPARE(tracker.pending(), 0);
        QCOMPARE(tracker.tombstones(), 0);
        QCOMPARE(tracker.stateOf(16), pending::State::Unknown);
        QCOMPARE(tracker.settle(tracker.bridge(), 16, 2, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Unknown);
        QCOMPARE(tracker.begin(18, 3, pending::Timing{}),
                 pending::Admission::Accepted);
    }

    void retiredBridgeCannotUpdateReusedOperationIds()
    {
        pending::PendingTracker tracker = makeTracker();
        const quint64 retiredBridge = tracker.bridge();
        QCOMPARE(tracker.begin(23, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(23));
        QVERIFY(tracker.requestCancel(23));
        QCOMPARE(tracker.begin(24, 1, longJob(5000)), pending::Admission::Accepted);
        QVERIFY(tracker.accept(24));

        tracker.setBridge(retiredBridge + 1);
        QCOMPARE(tracker.begin(23, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(23));
        QVERIFY(tracker.requestCancel(23));
        QCOMPARE(tracker.begin(24, 1, longJob(5000),
                               context(QStringLiteral("current"))),
                 pending::Admission::Accepted);
        QVERIFY(tracker.accept(24));

        m_now = 4000;
        QVERIFY(!tracker.progress(retiredBridge, 24, 1));
        QVERIFY(!tracker.confirmCancelled(retiredBridge, 23, 1));
        const pending::Settled stale =
            tracker.settle(retiredBridge, 24, 1, operations::Outcome::Succeeded);
        QCOMPARE(stale.verdict, pending::Settlement::Stale);
        QVERIFY(stale.context.kind.isEmpty());
        QCOMPARE(tracker.stateOf(23), pending::State::CancelRequested);
        QCOMPARE(tracker.stateOf(24), pending::State::Pending);
        m_now = 5000;
        const auto expired = tracker.expire();
        QCOMPARE(expired.size(), 1);
        QCOMPARE(expired.first().opId, quint64(24));
        QVERIFY(tracker.confirmCancelled(tracker.bridge(), 23, 1));
        const pending::Settled current = tracker.settle(
            tracker.bridge(), 24, 1, operations::Outcome::Succeeded);
        QCOMPARE(current.verdict, pending::Settlement::Late);
        QCOMPARE(current.context.kind, QStringLiteral("current"));
    }

    void retiredLifecycleCannotUpdateReusedOperationIds()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(25, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(25));
        QVERIFY(tracker.requestCancel(25));
        QCOMPARE(tracker.begin(26, 1, longJob(5000)), pending::Admission::Accepted);
        QVERIFY(tracker.accept(26));
        QCOMPARE(tracker.retireLifecycle(1), 2);
        QCOMPARE(tracker.begin(25, 2, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(25));
        QVERIFY(tracker.requestCancel(25));
        QCOMPARE(tracker.begin(26, 2, longJob(5000)), pending::Admission::Accepted);
        QVERIFY(tracker.accept(26));

        m_now = 4000;
        QVERIFY(!tracker.progress(tracker.bridge(), 26, 1));
        QVERIFY(!tracker.confirmCancelled(tracker.bridge(), 25, 1));
        QCOMPARE(tracker.stateOf(25), pending::State::CancelRequested);
        m_now = 5000;
        QCOMPARE(tracker.expire().size(), 1);
        QCOMPARE(tracker.stateOf(26), pending::State::Indeterminate);
        QVERIFY(tracker.confirmCancelled(tracker.bridge(), 25, 2));
        QCOMPARE(tracker.settle(tracker.bridge(), 26, 2,
                                operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Late);
        QCOMPARE(tracker.settle(tracker.bridge(), 26, 3,
                                operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Stale);
    }

    void capacityCountsIndeterminateReservations()
    {
        pending::PendingTracker tracker = makeTracker(2);
        QCOMPARE(tracker.begin(19, 1, pending::Timing{}), pending::Admission::Accepted);
        QVERIFY(tracker.accept(19));
        m_now = 30000;
        QCOMPARE(tracker.expire().size(), 1);

        QCOMPARE(tracker.begin(20, 1, pending::Timing{}), pending::Admission::Accepted);
        QCOMPARE(tracker.begin(21, 1, pending::Timing{}), pending::Admission::Busy);
        QCOMPARE(tracker.begin(19, 1, pending::Timing{}),
                 pending::Admission::Duplicate);

        QCOMPARE(tracker.settle(tracker.bridge(), 19, 1, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Late);
        QCOMPARE(tracker.begin(21, 1, pending::Timing{}), pending::Admission::Accepted);
    }

    void tentativeRefusalLeavesNoTimerAndRejectsLateTerminal()
    {
        pending::PendingTracker tracker = makeTracker();
        QCOMPARE(tracker.begin(22, 1, pending::Timing{}), pending::Admission::Accepted);
        QCOMPARE(tracker.settle(tracker.bridge(), 22, 1, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Tentative);
        QVERIFY(tracker.refuse(22));
        QCOMPARE(tracker.stateOf(22), pending::State::Rejected);
        m_now = 40000;
        QVERIFY(tracker.expire().isEmpty());
        QCOMPARE(tracker.settle(tracker.bridge(), 22, 1, operations::Outcome::Succeeded).verdict,
                 pending::Settlement::Duplicate);
        QVERIFY(!tracker.accept(22));
    }
};

QTEST_APPLESS_MAIN(PendingOpsTest)
#include "PendingOpsTest.moc"
