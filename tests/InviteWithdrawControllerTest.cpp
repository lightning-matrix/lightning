#include "app/InviteWithdrawController.h"
#include "app/RoomInfoController.h"
#include "matrix/MatrixClient.h"

#include <QEvent>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <thread>

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    int memberCalls = 0;
    quint64 memberOp = 0;
    struct Run { quint64 op; QString room; QStringList users; QStringList events; };
    QList<Run> runs;
    QList<quint64> stops;
    bool refuse = false;
    struct Order { quint64 op; bool newest; };
    QList<Order> orders;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }

    bool supportsRoomManagement() const override { return true; }
    quint64 requestRoomMembers(const QString &) override
    {
        ++memberCalls;
        return memberOp = nextOp++;
    }
    quint64 withdrawInvites(const QString &room, const QVariantList &targets) override
    {
        if (refuse)
            return 0;
        Run run{ nextOp, room, {}, {} };
        for (const QVariant &target : targets) {
            run.users.append(target.toMap().value(QStringLiteral("user_id")).toString());
            run.events.append(target.toMap().value(QStringLiteral("event_id")).toString());
        }
        runs.append(run);
        return nextOp++;
    }
    void stopWithdrawingInvites(quint64 op) override { stops.append(op); }
    quint64 requestRoomMembersByJoin(const QString &, bool newest) override
    {
        orders.append({ nextOp, newest });
        return nextOp++;
    }
};

const QString kRoom = QStringLiteral("!room:example.org");
const QString kOther = QStringLiteral("!other:example.org");

QString id(const char *name)
{
    return QStringLiteral("@%1:example.org").arg(QLatin1String(name));
}

QVariantMap invite(const char *name, qlonglong level = 0,
                   const char *by = "mod", const QString &event = {})
{
    return { { QStringLiteral("userId"), id(name) },
             { QStringLiteral("inviteEventId"),
               event.isEmpty() ? QStringLiteral("$") + QLatin1String(name) : event },
             { QStringLiteral("displayName"), QLatin1String(name) },
             { QStringLiteral("powerLevel"), level },
             { QStringLiteral("invitedBy"), id(by) },
             { QStringLiteral("invitedByName"), QLatin1String(by) },
             { QStringLiteral("invitedAtMs"), 1000.0 } };
}

QVariantMap snapshot(const QVariantList &invites, bool canKick = true)
{
    return { { QStringLiteral("ok"), true },
             { QStringLiteral("canKick"), canKick },
             { QStringLiteral("ownPowerLevel"), 50 },
             { QStringLiteral("ownMembership"), QStringLiteral("joined") },
             { QStringLiteral("invitedCount"), int(invites.size()) },
             { QStringLiteral("invites"), invites } };
}

QVariantMap answer(const QStringList &withdrawn, const QStringList &skipped = {},
                   const QStringList &failed = {}, bool stopped = false)
{
    return { { QStringLiteral("withdrawn"), withdrawn },
             { QStringLiteral("skipped"), skipped },
             { QStringLiteral("failed"), failed },
             { QStringLiteral("stopped"), stopped } };
}

QStringList userIds(const QVariantList &rows)
{
    QStringList out;
    for (const QVariant &row : rows)
        out.append(row.toMap().value(QStringLiteral("userId")).toString());
    return out;
}

struct Fixture {
    FakeClient client;
    RoomInfoController info;
    InviteWithdrawController withdraw{ &info };

    Fixture()
    {
        info.setClient(&client);
        withdraw.setClient(&client);
        info.setRoomId(kRoom);
    }
    void roster(const QVariantMap &snap)
    {
        Q_EMIT client.roomMembersReceived(client.memberOp, info.roomId(), snap);
    }
};

}

class InviteWithdrawControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void onlyInvitesTheViewerMayKickAreSelectable()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("peer", 50), invite("b", 49) }));
        QVERIFY(f.withdraw.available());
        const QVariantList rows = f.withdraw.rows({});
        QCOMPARE(userIds(rows), QStringList({ id("a"), id("peer"), id("b") }));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("membership")).toString(),
                 QStringLiteral("invited"));
        QVERIFY(!rows.at(1).toMap().value(QStringLiteral("canWithdraw")).toBool());
        QVERIFY(f.info.canModerate(id("a"), QStringLiteral("kick")));
        QVERIFY(!f.info.canModerate(id("peer"), QStringLiteral("kick")));
        f.withdraw.toggle(id("peer"));
        QCOMPARE(f.withdraw.selectedCount(), 0);
        f.withdraw.selectAll({}, true);
        QCOMPARE(f.withdraw.selectedCount(), 2);
        QVERIFY(f.withdraw.allSelected({}));
        QVERIFY(!f.withdraw.allSelected(QStringLiteral("peer")));

        f.info.refreshMembers();
        f.roster(snapshot({ invite("a") }, false));
        QVERIFY(!f.withdraw.available());
        QCOMPARE(f.withdraw.selectedCount(), 0);
    }

    void selectAllFollowsTheSearch()
    {
        Fixture f;
        f.roster(snapshot({ invite("anna", 0, "zoe"), invite("bert"), invite("berta") }));
        f.withdraw.selectAll(QStringLiteral("BERT"), true);
        QCOMPARE(f.withdraw.selectedCount(), 2);
        QVERIFY(f.withdraw.allSelected(QStringLiteral("bert")));
        QVERIFY(!f.withdraw.allSelected({}));
        QVERIFY(!f.withdraw.allSelected(QStringLiteral("nobody")));
        QCOMPARE(userIds(f.withdraw.rows(QStringLiteral("zoe"))),
                 QStringList({ id("anna") }));
        f.withdraw.selectAll(QStringLiteral("berta"), false);
        QVERIFY(f.withdraw.isSelected(id("bert")));
        QVERIFY(!f.withdraw.isSelected(id("berta")));
    }

    void somebodyNoLongerInvitedLeavesTheSelection()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b") }));
        f.withdraw.selectAll({}, true);
        f.info.refreshMembers();
        QVariantMap partial = snapshot({});
        partial.remove(QStringLiteral("invites"));
        partial.insert(QStringLiteral("partial"), true);
        f.roster(partial);
        QCOMPARE(f.withdraw.selectedCount(), 2);
        f.roster(snapshot({ invite("b") }));
        QCOMPARE(f.withdraw.selectedCount(), 1);
        f.withdraw.withdrawSelected();
        QCOMPARE(f.client.runs.constLast().users, QStringList({ id("b") }));
    }

    void aRunReportsWhatFailedAndRetriesOnlyThat()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b"), invite("c") }));
        f.withdraw.withdrawSelected();
        QVERIFY(f.client.runs.isEmpty());

        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        QCOMPARE(f.client.runs.size(), 1);
        QCOMPARE(f.client.runs.constFirst().room, kRoom);
        QCOMPARE(f.client.runs.constFirst().users,
                 QStringList({ id("a"), id("b"), id("c") }));
        QCOMPARE(f.client.runs.constFirst().events,
                 QStringList({ QStringLiteral("$a"), QStringLiteral("$b"),
                               QStringLiteral("$c") }));
        QVERIFY(f.withdraw.running());

        f.withdraw.withdrawSelected();
        f.withdraw.toggle(id("a"));
        QCOMPARE(f.client.runs.size(), 1);
        QCOMPARE(f.withdraw.selectedCount(), 3);

        const quint64 op = f.client.runs.constFirst().op;
        Q_EMIT f.client.inviteWithdrawProgress(op + 100, kRoom, 3, 3);
        QCOMPARE(f.withdraw.done(), 0);
        Q_EMIT f.client.inviteWithdrawProgress(op, kRoom, 2, 3);
        QCOMPARE(f.withdraw.done(), 2);

        Q_EMIT f.client.inviteWithdrawFinished(
            op, kRoom, answer({ id("a") }, { id("b") }, { id("c") }));
        QVERIFY(!f.withdraw.running());
        QCOMPARE(f.withdraw.outcome(), QStringLiteral("done"));
        QCOMPARE(f.withdraw.withdrawnCount(), 1);
        QCOMPARE(f.withdraw.skippedCount(), 1);
        QCOMPARE(f.withdraw.failedCount(), 1);
        QCOMPARE(userIds(f.withdraw.rows({})), QStringList({ id("c") }));

        f.withdraw.retryFailed();
        QCOMPARE(f.client.runs.size(), 2);
        QCOMPARE(f.client.runs.constLast().users, QStringList({ id("c") }));
        QCOMPARE(f.withdraw.failedCount(), 0);
    }

    void aRefusedStartTriedNobody()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b") }));
        f.client.refuse = true;
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        QVERIFY(!f.withdraw.running());
        QCOMPARE(f.withdraw.untriedCount(), 2);
        QCOMPARE(f.withdraw.failedCount(), 0);
        QCOMPARE(f.withdraw.retryCount(), 2);
    }

    void aReplacedInviteNeedsANewSelectionAndIsNotRetried()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b") }));
        f.withdraw.selectAll({}, true);
        f.info.refreshMembers();
        f.roster(snapshot({ invite("a", 0, "mod", QStringLiteral("$again")), invite("b") }));
        QVERIFY(!f.withdraw.isSelected(id("a")));
        QCOMPARE(f.withdraw.selectedCount(), 1);

        f.withdraw.withdrawSelected();
        QCOMPARE(f.client.runs.constLast().events, QStringList({ QStringLiteral("$b") }));
        Q_EMIT f.client.inviteWithdrawFinished(f.client.runs.constLast().op, kRoom,
                                               answer({}, {}, { id("b") }));
        QCOMPARE(f.withdraw.retryCount(), 1);
        f.roster(snapshot({ invite("b", 0, "mod", QStringLiteral("$again-b")) }));
        QCOMPARE(f.withdraw.retryCount(), 0);
        f.withdraw.retryFailed();
        QCOMPARE(f.client.runs.size(), 1);
    }

    void anInviteWithoutItsEventCannotBeWithdrawn()
    {
        Fixture f;
        QVariantMap row = invite("a");
        row.remove(QStringLiteral("inviteEventId"));
        f.roster(snapshot({ row }));
        f.withdraw.selectAll({}, true);
        QCOMPARE(f.withdraw.selectedCount(), 0);
        QCOMPARE(f.withdraw.rows({}).size(), 1);
    }

    void aLostAnswerIsNotCalledAFailure()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b"), invite("c") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        QVariantMap result = answer({ id("a") });
        result.insert(QStringLiteral("uncertain"), QStringList{ id("b") });
        result.insert(QStringLiteral("untried"), QStringList{ id("c") });
        Q_EMIT f.client.inviteWithdrawFinished(f.client.runs.constLast().op, kRoom, result);
        QCOMPARE(f.withdraw.failedCount(), 0);
        QCOMPARE(f.withdraw.uncertainCount(), 1);
        QCOMPARE(f.withdraw.untriedCount(), 1);
        QCOMPARE(f.withdraw.done(), 2);

        // It had got through: only the one never reached is left to retry.
        f.roster(snapshot({ invite("c") }));
        QCOMPARE(f.withdraw.retryCount(), 1);
        f.withdraw.retryFailed();
        QCOMPARE(f.client.runs.constLast().events, QStringList({ QStringLiteral("$c") }));
    }

    void nothingStartsWhileSignOutIsPending()
    {
        Fixture f;
        f.roster(snapshot({ invite("a") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        const quint64 op = f.client.runs.constLast().op;
        f.info.setLogoutPending(true);
        QCOMPARE(f.client.stops, QList<quint64>({ op }));
        QVERIFY(!f.withdraw.running());
        QVERIFY(f.info.roomId().isEmpty());
        f.info.setRoomId(kRoom);
        QVERIFY(f.info.roomId().isEmpty());
        QVERIFY(!f.info.canStartWithdrawal());
        f.info.setLogoutPending(false);
        QVERIFY(f.info.canStartWithdrawal());
    }

    void queuedResultsOfAReplacedClientAreDropped()
    {
        Fixture f;
        FakeClient next;
        f.roster(snapshot({ invite("a") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        f.info.setJoinOrder(QStringLiteral("newest"));
        const quint64 op = f.client.runs.constLast().op;
        const quint64 order = f.client.orders.constLast().op;
        std::thread([&] {
            Q_EMIT f.client.inviteWithdrawProgress(op, kRoom, 1, 1);
            Q_EMIT f.client.inviteWithdrawFinished(op, kRoom, answer({ id("a") }));
            Q_EMIT f.client.roomMembersReceived(1, kRoom, snapshot({ invite("old") }));
            Q_EMIT f.client.roomMembersByJoinReceived(
                order, kRoom, { { QStringLiteral("ok"), true },
                                { QStringLiteral("members"), QVariantList{ invite("old") } } });
            Q_EMIT f.client.loggedOut();
        }).join();

        f.info.setClient(&next);
        f.withdraw.setClient(&next);
        QVERIFY(f.withdraw.rows({}).isEmpty());
        f.info.setRoomId(kRoom);
        QCOMPARE(next.memberOp, quint64(1));
        QCoreApplication::sendPostedEvents(&f.info, QEvent::MetaCall);
        QVERIFY(f.info.loading());
        QVERIFY(f.info.invites().isEmpty());

        Q_EMIT next.roomMembersReceived(next.memberOp, kRoom, snapshot({ invite("a") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        QCOMPARE(next.runs.constLast().op, op);
        f.info.setJoinOrder(QStringLiteral("newest"));
        QCOMPARE(next.orders.constLast().op, order);
        QCoreApplication::sendPostedEvents(&f.withdraw, QEvent::MetaCall);
        QCoreApplication::sendPostedEvents(&f.info, QEvent::MetaCall);
        QVERIFY(f.withdraw.running());
        QCOMPARE(f.withdraw.done(), 0);
        QVERIFY(next.stops.isEmpty());
        QVERIFY(f.info.joinOrderLoading());
        QCOMPARE(f.info.roomId(), kRoom);
        f.withdraw.setClient(nullptr);
        f.info.setClient(nullptr);
    }

    void theRosterIsReadOnceAfterARunAndNotDuringIt()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        const int before = f.client.memberCalls;
        for (int i = 0; i < 5; ++i)
            Q_EMIT f.client.roomMemberEventSeen(kRoom);
        QCOMPARE(f.client.memberCalls, before);
        Q_EMIT f.client.inviteWithdrawFinished(f.client.runs.constLast().op, kRoom,
                                               answer({ id("a"), id("b") }));
        QCOMPARE(f.client.memberCalls, before + 1);
        // Invited again meanwhile: the new roster decides.
        f.roster(snapshot({ invite("a", 0, "mod", QStringLiteral("$a2")) }));
        QCOMPARE(userIds(f.withdraw.rows({})), QStringList({ id("a") }));
        Q_EMIT f.client.roomMemberEventSeen(kRoom);
        QCOMPARE(f.client.memberCalls, before + 2);
    }

    void aStaleSnapshotDoesNotRestoreTheSameWithdrawnInvite()
    {
        Fixture f;
        QVariantMap row = invite("a");
        row.insert(QStringLiteral("inviteEventId"), QStringLiteral("$old"));
        f.roster(snapshot({row}));
        f.withdraw.toggle(id("a"));
        f.withdraw.withdrawSelected();
        Q_EMIT f.client.inviteWithdrawFinished(f.client.runs.constLast().op, kRoom, answer({id("a")}));
        f.roster(snapshot({row}));
        QVERIFY(f.withdraw.rows({}).isEmpty());

        f.info.refreshMembers();
        row.insert(QStringLiteral("inviteEventId"), QStringLiteral("$new"));
        f.roster(snapshot({row}));
        QCOMPARE(userIds(f.withdraw.rows({})), QStringList{id("a")});
        QCOMPARE(f.withdraw.selectedCount(), 0);
    }

    void stopKeepsTheRestSelected()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        const quint64 op = f.client.runs.constLast().op;
        f.withdraw.stop();
        f.withdraw.stop();
        QCOMPARE(f.client.stops, QList<quint64>({ op }));
        QVERIFY(f.withdraw.running() && f.withdraw.stopping());
        Q_EMIT f.client.inviteWithdrawFinished(op, kRoom,
                                               answer({ id("a") }, {}, {}, true));
        QCOMPARE(f.withdraw.outcome(), QStringLiteral("stopped"));
        QVERIFY(!f.withdraw.isSelected(id("a")));
        QVERIFY(f.withdraw.isSelected(id("b")));
    }

    void leavingTheRoomOrTheAccountStopsTheRun_data()
    {
        QTest::addColumn<int>("how");
        QTest::newRow("room") << 0;
        QTest::newRow("sign-out") << 1;
        QTest::newRow("account") << 2;
        QTest::newRow("client") << 3;
    }
    void leavingTheRoomOrTheAccountStopsTheRun()
    {
        QFETCH(int, how);
        Fixture f;
        FakeClient next;
        f.roster(snapshot({ invite("a") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        const quint64 op = f.client.runs.constLast().op;
        if (how == 0)
            f.info.setRoomId(kOther);
        else if (how == 1)
            f.client.logout();
        else if (how == 2)
            f.withdraw.resetForAccountChange();
        else
            f.withdraw.setClient(&next);
        QCOMPARE(f.client.stops, QList<quint64>({ op }));
        QVERIFY(!f.withdraw.running());
        QCOMPARE(f.withdraw.selectedCount(), 0);
        Q_EMIT f.client.inviteWithdrawFinished(op, kRoom, answer({}, {}, { id("a") }));
        QCOMPARE(f.withdraw.failedCount(), 0);
        QCOMPARE(f.withdraw.outcome(), QString());
        if (how == 0) {
            f.roster(snapshot({ invite("x") }));
            const int before = f.client.memberCalls;
            Q_EMIT f.client.roomMemberEventSeen(kOther);
            QCOMPARE(f.client.memberCalls, before + 1);
        }
    }

    void anUnknownEndIsNotCalledDone()
    {
        Fixture f;
        f.roster(snapshot({ invite("a") }));
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        Q_EMIT f.client.inviteWithdrawFinished(
            f.client.runs.constLast().op, kRoom,
            { { QStringLiteral("unknown"), true } });
        QVERIFY(!f.withdraw.running());
        QCOMPARE(f.withdraw.outcome(), QStringLiteral("unknown"));
    }

    void theJoinOrderIsAskedForAndKeptFresh()
    {
        Fixture f;
        f.info.setJoinOrder(QStringLiteral("newest"));
        QVERIFY(f.client.orders.isEmpty());
        f.roster(snapshot({}));
        QCOMPARE(f.client.orders.size(), 1);
        QVERIFY(f.client.orders.constLast().newest);
        QVERIFY(f.info.joinOrderLoading());

        const auto rows = [](const QStringList &users) {
            QVariantList out;
            for (const QString &user : users) {
                out.append(QVariantMap{ { QStringLiteral("userId"), user },
                                        { QStringLiteral("displayName"), user.mid(1, 1) },
                                        { QStringLiteral("powerLevel"), 100 } });
            }
            return QVariantMap{ { QStringLiteral("ok"), true },
                                { QStringLiteral("complete"), true },
                                { QStringLiteral("total"), 10000 },
                                { QStringLiteral("members"), out } };
        };
        // A roster that lands while the order is being read asks once more.
        f.info.refreshMembers();
        f.roster(snapshot({}));
        QCOMPARE(f.client.orders.size(), 1);
        Q_EMIT f.client.roomMembersByJoinReceived(f.client.orders.constLast().op, kRoom,
                                                  rows({ id("b"), id("a") }));
        QCOMPARE(f.client.orders.size(), 2);
        QCOMPARE(userIds(f.info.joinOrderRows({})), QStringList({ id("b"), id("a") }));
        QCOMPARE(userIds(f.info.joinOrderRows(QStringLiteral("@A"))),
                 QStringList({ id("a") }));
        QCOMPARE(f.info.joinOrderTotal(), 10000);
        QVERIFY(f.info.joinOrderComplete());
        QCOMPARE(f.info.powerLevelFor(id("b")), qlonglong(100));
        QCOMPARE(f.info.memberFor(id("nobody")).value(QStringLiteral("membership")),
                 QVariant());
        const QVariantMap first = f.info.joinOrderRows({}).constFirst().toMap();
        QCOMPARE(first.value(QStringLiteral("kind")).toString(), QStringLiteral("member"));
        QVERIFY(!first.value(QStringLiteral("roleLabel")).toString().isEmpty());

        const quint64 stale = f.client.orders.constLast().op;
        f.info.setJoinOrder(QStringLiteral("oldest"));
        QVERIFY(!f.client.orders.constLast().newest);
        Q_EMIT f.client.roomMembersByJoinReceived(stale, kRoom, rows({ id("z") }));
        QVERIFY(f.info.joinOrderRows({}).isEmpty());
        Q_EMIT f.client.roomMembersByJoinReceived(
            f.client.orders.constLast().op, kRoom, { { QStringLiteral("ok"), false } });
        QVERIFY(f.info.joinOrderFailed() && !f.info.joinOrderLoading());
    }

    void anOrderOverAFailedRosterIsNotCalledComplete()
    {
        Fixture f;
        f.info.setJoinOrder(QStringLiteral("newest"));
        f.roster({ { QStringLiteral("ok"), false } });
        QCOMPARE(f.client.orders.size(), 1);
        const QVariantMap rows{ { QStringLiteral("ok"), true },
                                { QStringLiteral("complete"), true },
                                { QStringLiteral("total"), 1 },
                                { QStringLiteral("members"), QVariantList{ invite("a") } } };
        Q_EMIT f.client.roomMembersByJoinReceived(f.client.orders.constLast().op, kRoom, rows);
        QCOMPARE(f.info.joinOrderShown(), 1);
        QVERIFY(!f.info.joinOrderComplete());

        f.info.refreshMembers();
        f.roster(snapshot({}));
        QVariantMap partly = rows;
        partly.insert(QStringLiteral("complete"), false);
        Q_EMIT f.client.roomMembersByJoinReceived(f.client.orders.constLast().op, kRoom, partly);
        QVERIFY(!f.info.joinOrderComplete());
        f.info.refreshMembers();
        f.roster(snapshot({}));
        Q_EMIT f.client.roomMembersByJoinReceived(f.client.orders.constLast().op, kRoom, rows);
        QVERIFY(f.info.joinOrderComplete());
    }

    void theJoinOrderEndsWithTheRoom()
    {
        Fixture f;
        f.roster(snapshot({}));
        f.info.setJoinOrder(QStringLiteral("oldest"));
        const quint64 op = f.client.orders.constLast().op;
        f.info.setRoomId(kOther);
        QCOMPARE(f.info.joinOrder(), QString());
        Q_EMIT f.client.roomMembersByJoinReceived(
            op, kRoom, { { QStringLiteral("ok"), true },
                         { QStringLiteral("members"), QVariantList{ invite("a") } } });
        QVERIFY(f.info.joinOrderRows({}).isEmpty());
        f.roster(snapshot({}));
        QCOMPARE(f.client.orders.size(), 1);
        f.info.setJoinOrder(QStringLiteral("sideways"));
        QCOMPARE(f.info.joinOrder(), QString());
        QCOMPARE(f.client.orders.size(), 1);
    }
};

QTEST_GUILESS_MAIN(InviteWithdrawControllerTest)
#include "InviteWithdrawControllerTest.moc"
