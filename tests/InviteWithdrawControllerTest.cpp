#include "app/InviteWithdrawController.h"
#include "app/RoomInfoController.h"
#include "matrix/MatrixClient.h"

#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    int memberCalls = 0;
    quint64 memberOp = 0;
    struct Run { quint64 op; QString room; QStringList users; };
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
    quint64 withdrawInvites(const QString &room, const QStringList &users) override
    {
        if (refuse)
            return 0;
        runs.append({ nextOp, room, users });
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
                   const char *by = "mod")
{
    return { { QStringLiteral("userId"), id(name) },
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

    void aRefusedStartFailsEveryOneOfThem()
    {
        Fixture f;
        f.roster(snapshot({ invite("a"), invite("b") }));
        f.client.refuse = true;
        f.withdraw.selectAll({}, true);
        f.withdraw.withdrawSelected();
        QVERIFY(!f.withdraw.running());
        QCOMPARE(f.withdraw.failedCount(), 2);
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
        f.roster(snapshot({ invite("a") }));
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
