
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
    bool moderationSupported = true;
    int memberCalls = 0;
    int kickCalls = 0;
    int banCalls = 0;
    int unbanCalls = 0;
    QString lastModRoom;
    QString lastModUser;
    QString lastModReason;
    quint64 lastOpId = 0;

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
        lastOpId = nextOp++;
        return lastOpId;
    }
    quint64 kickUser(const QString &roomId, const QString &userId,
                     const QString &reason) override
    {
        if (!moderationSupported)
            return 0;
        ++kickCalls;
        lastModRoom = roomId;
        lastModUser = userId;
        lastModReason = reason;
        lastOpId = nextOp++;
        return lastOpId;
    }
    quint64 withdrawInvite(const QString &roomId, const QString &userId,
                           const QString &, const QString &eventId) override
    {
        withdrawn.append(QStringList{ roomId, userId, eventId });
        lastOpId = nextOp++;
        return lastOpId;
    }
    void stopWithdrawingInvites(quint64 opId) override { stops.append(opId); }
    QList<QStringList> withdrawn;
    QList<quint64> stops;
    quint64 banUser(const QString &roomId, const QString &userId,
                    const QString &reason) override
    {
        if (!moderationSupported)
            return 0;
        ++banCalls;
        lastModRoom = roomId;
        lastModUser = userId;
        lastModReason = reason;
        lastOpId = nextOp++;
        return lastOpId;
    }
    quint64 unbanUser(const QString &roomId, const QString &userId,
                      const QString &reason) override
    {
        if (!moderationSupported)
            return 0;
        ++unbanCalls;
        lastModRoom = roomId;
        lastModUser = userId;
        lastModReason = reason;
        lastOpId = nextOp++;
        return lastOpId;
    }
    bool supportsRoomProfiles() const override { return true; }
    quint64 setRoomDisplayName(const QString &roomId,
                               const QString &name) override
    {
        ++profileNameCalls;
        lastProfileRoom = roomId;
        lastProfileValue = name;
        return profileResultOp();
    }
    quint64 setRoomMemberAvatar(const QString &roomId,
                                const QString &mxc) override
    {
        ++profileAvatarCalls;
        lastProfileRoom = roomId;
        lastProfileValue = mxc;
        return profileResultOp();
    }
    quint64 profileResultOp()
    {
        if (profileRefused)
            return 0;
        lastProfileOp = nextOp++;
        lastOpId = lastProfileOp;
        return lastProfileOp;
    }
    int profileNameCalls = 0;
    int profileAvatarCalls = 0;
    bool profileRefused = false;
    quint64 lastProfileOp = 0;
    QString lastProfileRoom;
    QString lastProfileValue;

    quint64 inviteUsers(const QString &roomId,
                        const QStringList &userIds) override
    {
        ++inviteCalls;
        lastInviteRoom = roomId;
        lastInvitees = userIds;
        lastInviteOpId = nextOp++;
        lastOpId = lastInviteOpId;
        return lastInviteOpId;
    }
    int inviteCalls = 0;
    QString lastInviteRoom;
    QStringList lastInvitees;
    quint64 lastInviteOpId = 0;

    quint64 leaveRoom(const QString &roomId) override
    {
        ++leaveCalls;
        lastLeaveRoom = roomId;
        return leaveRefused ? 0 : nextOp++;
    }
    bool leaveRefused = false;

    quint64 fetchMutualRooms(const QString &userId) override
    {
        mutualCalls << userId;
        lastOpId = nextOp++;
        mutualOpFor.insert(userId, lastOpId);
        if (replyInline)
            Q_EMIT mutualRoomsReceived(lastOpId, userId, {}, true);
        return lastOpId;
    }
    bool replyInline = false;
    QStringList mutualCalls;
    QHash<QString, quint64> mutualOpFor;
    int leaveCalls = 0;
    QString lastLeaveRoom;
};

QVariantMap memberRow(const QString &userId, qlonglong powerLevel,
                      bool isOwn = false,
                      const QString &membership = QStringLiteral("joined"))
{
    QVariantMap member;
    member.insert(QStringLiteral("userId"), userId);
    member.insert(QStringLiteral("displayName"),
                  userId.mid(1, userId.indexOf(QLatin1Char(':')) - 1));
    member.insert(QStringLiteral("membership"), membership);
    member.insert(QStringLiteral("role"), QStringLiteral("user"));
    member.insert(QStringLiteral("powerLevel"), powerLevel);
    member.insert(QStringLiteral("isOwn"), isOwn);
    return member;
}

QVariantMap snapshotWithMembers(bool canKick, bool canBan, qlonglong ownPl,
                                const QVariantList &members,
                                bool canUnban)
{
    QVariantMap snapshot;
    snapshot.insert(QStringLiteral("ok"), true);
    snapshot.insert(QStringLiteral("joinedCount"), members.size());
    snapshot.insert(QStringLiteral("invitedCount"), 0);
    snapshot.insert(QStringLiteral("truncated"), false);
    snapshot.insert(QStringLiteral("canInvite"), false);
    snapshot.insert(QStringLiteral("canEditName"), false);
    snapshot.insert(QStringLiteral("canEditTopic"), false);
    snapshot.insert(QStringLiteral("canEditAvatar"), false);
    snapshot.insert(QStringLiteral("canKick"), canKick);
    snapshot.insert(QStringLiteral("canBan"), canBan);
    snapshot.insert(QStringLiteral("canUnban"), canUnban);
    snapshot.insert(QStringLiteral("ownPowerLevel"), ownPl);
    snapshot.insert(QStringLiteral("members"), members);
    return snapshot;
}

QVariantMap snapshotWithMembers(bool canKick, bool canBan, qlonglong ownPl,
                                const QVariantList &members)
{
    return snapshotWithMembers(canKick, canBan, ownPl, members,
                               canKick && canBan);
}

QVariantMap snapshotWith(bool canKick, bool canBan, qlonglong ownPl)
{
    return snapshotWithMembers(
        canKick, canBan, ownPl,
        QVariantList{ memberRow(QStringLiteral("@bob:example.org"), 0) });
}

}

const QString kRoom = QStringLiteral("!room:example.org");
const QString kOtherRoom = QStringLiteral("!other:example.org");
const QString kBob = QStringLiteral("@bob:example.org");
const QString kKick = QStringLiteral("kick");

QVariantMap rosterWithBob(const QString &membership, const QString &event = {})
{
    QVariantMap bob = memberRow(kBob, 0, false, membership);
    bob.insert(QStringLiteral("inviteEventId"), event);
    return snapshotWithMembers(true, true, 100, { bob });
}

// What the profile card and the member menu keep from the moment they open.
QVariantMap target(const RoomInfoController &controller, bool joined,
                   const QString &event = {})
{
    return { { QStringLiteral("userId"), kBob },
             { QStringLiteral("roomId"), controller.roomId() },
             { QStringLiteral("generation"), controller.moderationGeneration() },
             { QStringLiteral("joined"), joined },
             { QStringLiteral("inviteEventId"), event } };
}

class RoomInfoModerationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:

    void anInviteActionNeverBecomesAKick()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(kRoom);
        const QString event = QStringLiteral("$invite");
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, kRoom, rosterWithBob(QStringLiteral("invited"), event));
        const QVariantMap card = target(controller, false, event);

        QVERIFY(controller.moderateCaptured(card, kKick, {}, false));
        const QStringList sent{ kRoom, kBob, event };
        QCOMPARE(client.withdrawn.value(0), sent);
        QCOMPARE(client.kickCalls, 0);
        QVERIFY(!controller.moderateCaptured(card, kKick, {}, false));
        QCOMPARE(client.withdrawn.size(), 1);
        Q_EMIT client.moderationFinished(client.lastOpId, kRoom, kBob, kKick, false,
                                         QStringLiteral("network"));

        // The second press is the same checked action.
        QVERIFY(controller.moderateCaptured(card, kKick, {}, false));
        QCOMPARE(client.withdrawn.size(), 2);
        QCOMPARE(client.kickCalls, 0);
        Q_EMIT client.moderationFinished(client.lastOpId, kRoom, kBob, kKick, false,
                                         QStringLiteral("network"));

        controller.refreshMembers();
        Q_EMIT client.roomMembersReceived(client.lastOpId, kRoom,
                                          rosterWithBob(QStringLiteral("joined")));
        QVERIFY(!controller.moderateCaptured(card, kKick, {}, false));
        QCOMPARE(client.withdrawn.size(), 2);
        QCOMPARE(client.kickCalls, 0);

        // Only a card that was opened on a joined person kicks one.
        QVERIFY(controller.moderateCaptured(target(controller, true), kKick, {}, false));
        QCOMPARE(client.kickCalls, 1);
    }

    void aReplacedInviteIsNotWithdrawnByAnOldCard()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(kRoom);
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, kRoom,
            rosterWithBob(QStringLiteral("invited"), QStringLiteral("$second")));
        QVERIFY(!controller.moderateCaptured(
            target(controller, false, QStringLiteral("$first")), kKick, {}, false));
        QVERIFY(!controller.moderateCaptured(target(controller, false), kKick, {}, false));
        QVERIFY(!controller.moderateCaptured(target(controller, true), kKick, {}, false));
        controller.kickMember(kBob, {});
        QVERIFY(client.withdrawn.isEmpty());
        QCOMPARE(client.kickCalls, 0);
    }

    void anOpenCardCannotActInAnotherRoom_data()
    {
        QTest::addColumn<bool>("joined");
        QTest::newRow("invited") << false;
        QTest::newRow("joined") << true;
    }
    void anOpenCardCannotActInAnotherRoom()
    {
        QFETCH(bool, joined);
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(kRoom);
        const QString event = joined ? QString() : QStringLiteral("$invite");
        const QVariantMap roster = rosterWithBob(
            joined ? QStringLiteral("joined") : QStringLiteral("invited"), event);
        Q_EMIT client.roomMembersReceived(client.lastOpId, kRoom, roster);
        const QVariantMap card = target(controller, joined, event);

        // The same person, with the same standing, in the next room.
        controller.setRoomId(kOtherRoom);
        Q_EMIT client.roomMembersReceived(client.lastOpId, kOtherRoom, roster);
        QVERIFY(controller.canModerate(kBob, kKick));
        for (const QString &op : { kKick, QStringLiteral("ban") })
            QVERIFY(!controller.moderateCaptured(card, op, {}, false));

        // Coming back does not revive it.
        controller.setRoomId(kRoom);
        Q_EMIT client.roomMembersReceived(client.lastOpId, kRoom, roster);
        for (const QString &op : { kKick, QStringLiteral("ban") })
            QVERIFY(!controller.moderateCaptured(card, op, {}, false));
        QVERIFY(client.withdrawn.isEmpty());
        QCOMPARE(client.kickCalls, 0);
        QCOMPARE(client.banCalls, 0);
    }

    void aCheckedRemovalStopsWithItsContext_data()
    {
        QTest::addColumn<int>("how");
        QTest::newRow("room") << 0;
        QTest::newRow("sign-out pending") << 1;
        QTest::newRow("signed out") << 2;
        QTest::newRow("client") << 3;
        QTest::newRow("deadline") << 4;
    }
    void aCheckedRemovalStopsWithItsContext()
    {
        QFETCH(int, how);
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        qint64 now = 0;
        controller.setPendingClockForTest([&now] { return now; });
        controller.setRoomId(kRoom);
        const QString event = QStringLiteral("$invite");
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, kRoom, rosterWithBob(QStringLiteral("invited"), event));
        QVERIFY(controller.moderateCaptured(target(controller, false, event), kKick, {}, false));
        const quint64 op = client.lastOpId;
        QVERIFY(!controller.canStartWithdrawal());
        if (how == 0)
            controller.setRoomId(kOtherRoom);
        else if (how == 1)
            controller.setLogoutPending(true);
        else if (how == 2)
            client.logout();
        else if (how == 3)
            controller.setClient(nullptr);
        else {
            now = 30000;
            controller.expirePendingForTest();
        }
        QCOMPARE(client.stops, QList<quint64>({ op }));
        QVERIFY(!controller.moderationPending());
    }

    void aLostAnswerIsReportedAsNotSure()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(kRoom);
        const QString event = QStringLiteral("$invite");
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, kRoom, rosterWithBob(QStringLiteral("invited"), event));
        QSignalSpy done(&controller, &RoomInfoController::moderationActionFinished);
        QVERIFY(controller.moderateCaptured(target(controller, false, event), kKick, {}, false));
        Q_EMIT client.moderationFinished(client.lastOpId, kRoom, kBob, kKick, false,
                                         QStringLiteral("uncertain"));
        QCOMPARE(done.count(), 1);
        QVERIFY(done.first().at(4).toString().startsWith(QStringLiteral("Not sure")));
    }

    void snapshotCarriesModerationPermissions()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        QCOMPARE(client.memberCalls, 1);
        QVERIFY(!controller.canKick());
        QVERIFY(!controller.canBan());

        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(true, true, 100));
        QVERIFY(controller.canKick());
        QVERIFY(controller.canBan());
        QCOMPARE(controller.ownPowerLevel(), qlonglong(100));
        const QVariantMap row = controller.members().value(0).toMap();
        QCOMPARE(row.value(QStringLiteral("powerLevel")).toLongLong(),
                 qlonglong(0));
    }

    void canModerateEnforcesPowerLevelPolicy()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        const QVariantList members = {
            memberRow(QStringLiteral("@me:example.org"), 100,true),
            memberRow(QStringLiteral("@below:example.org"), 50),
            memberRow(QStringLiteral("@equal:example.org"), 100),
            memberRow(QStringLiteral("@above:example.org"), 200),
            memberRow(QStringLiteral("@restricted:example.org"), -1),
        };
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, QStringLiteral("!room:example.org"),
            snapshotWithMembers(true, true, 100, members));

        QVERIFY(controller.canModerate(QStringLiteral("@below:example.org"),
                                       QStringLiteral("kick")));
        QVERIFY(controller.canModerate(
            QStringLiteral("@restricted:example.org"), QStringLiteral("ban")));
        QVERIFY(!controller.canModerate(QStringLiteral("@equal:example.org"),
                                        QStringLiteral("kick")));
        QVERIFY(!controller.canModerate(QStringLiteral("@above:example.org"),
                                        QStringLiteral("ban")));
        QVERIFY(!controller.canModerate(QStringLiteral("@me:example.org"),
                                        QStringLiteral("kick")));
        QVERIFY(!controller.canModerate(
            QStringLiteral("@stranger:example.org"), QStringLiteral("kick")));
        QVERIFY(!controller.canModerate(QStringLiteral("@below:example.org"),
                                        QStringLiteral("smite")));

        controller.kickMember(QStringLiteral("@equal:example.org"), {});
        QCOMPARE(client.kickCalls, 0);
        QVERIFY(!controller.moderationPending());
    }

    void unbanIsOfferedOnlyForBannedMembers()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        const QVariantList members = {
            memberRow(QStringLiteral("@me:example.org"), 100,true),
            memberRow(QStringLiteral("@joined:example.org"), 0),
            memberRow(QStringLiteral("@banned:example.org"), 0,
false, QStringLiteral("banned")),
            memberRow(QStringLiteral("@bannedadmin:example.org"), 100,
false, QStringLiteral("banned")),
        };
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, QStringLiteral("!room:example.org"),
            snapshotWithMembers(true, true, 100, members));

        QVERIFY(controller.canModerate(QStringLiteral("@banned:example.org"),
                                       QStringLiteral("unban")));
        QVERIFY(!controller.canModerate(QStringLiteral("@banned:example.org"),
                                        QStringLiteral("kick")));
        QVERIFY(!controller.canModerate(QStringLiteral("@banned:example.org"),
                                        QStringLiteral("ban")));
        QVERIFY(!controller.canModerate(QStringLiteral("@joined:example.org"),
                                        QStringLiteral("unban")));
        QVERIFY(!controller.canModerate(
            QStringLiteral("@bannedadmin:example.org"),
            QStringLiteral("unban")));

        controller.unbanMember(QStringLiteral("@banned:example.org"),
                               QStringLiteral("appeal accepted"));
        QCOMPARE(client.unbanCalls, 1);
        QCOMPARE(client.kickCalls, 0);
        QCOMPARE(client.banCalls, 0);
        QCOMPARE(client.lastModUser, QStringLiteral("@banned:example.org"));
        QCOMPARE(client.lastModReason, QStringLiteral("appeal accepted"));
        QVERIFY(controller.moderationPending());
    }

    void unbanHasItsOwnPermissionFlag()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        const QVariantList members = {
            memberRow(QStringLiteral("@banned:example.org"), 0,
false, QStringLiteral("banned")),
        };
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, QStringLiteral("!room:example.org"),
            snapshotWithMembers(false, true, 100, members,
false));
        QVERIFY(!controller.canModerate(QStringLiteral("@banned:example.org"),
                                        QStringLiteral("unban")));
        controller.unbanMember(QStringLiteral("@banned:example.org"), {});
        QCOMPARE(client.unbanCalls, 0);
        QVERIFY(!controller.moderationPending());
    }

    void unbanInviteBackFollowsSuccessOnly()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        const QVariantList members = {
            memberRow(QStringLiteral("@banned:example.org"), 0,
false, QStringLiteral("banned")),
        };
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, QStringLiteral("!room:example.org"),
            snapshotWithMembers(true, true, 100, members));

        controller.unbanMember(QStringLiteral("@banned:example.org"), {},
true);
        QCOMPARE(client.unbanCalls, 1);
        Q_EMIT client.moderationFinished(client.lastOpId,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@banned:example.org"),
                                         QStringLiteral("unban"), false,
                                         QStringLiteral("forbidden"));
        QCOMPARE(client.inviteCalls, 0);

        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWithMembers(true, true, 100,
                                                              members));
        controller.unbanMember(QStringLiteral("@banned:example.org"), {},
true);
        const quint64 unbanOp = client.lastOpId;
        QSignalSpy done(&controller,
                        &RoomInfoController::moderationActionFinished);
        Q_EMIT client.moderationFinished(unbanOp,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@banned:example.org"),
                                         QStringLiteral("unban"), true, {});
        QCOMPARE(client.inviteCalls, 1);
        QCOMPARE(client.lastInvitees,
                 QStringList{ QStringLiteral("@banned:example.org") });
        Q_EMIT client.inviteUserFinished(client.lastInviteOpId,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@banned:example.org"),
                                         true, {});
        bool sawInviteBack = false;
        for (const auto &args : done) {
            if (args.at(2).toString() == QLatin1String("invite_back")) {
                sawInviteBack = true;
                QCOMPARE(args.at(3).toBool(), true);
            }
        }
        QVERIFY(sawInviteBack);

        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWithMembers(true, true, 100,
                                                              members));
        controller.unbanMember(QStringLiteral("@banned:example.org"), {},
false);
        Q_EMIT client.moderationFinished(client.lastOpId,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@banned:example.org"),
                                         QStringLiteral("unban"), true, {});
        QCOMPARE(client.inviteCalls, 1);
    }

    void inviteBackWithoutATypedResultIsReportedOnce()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        const QVariantList members = {
            memberRow(QStringLiteral("@banned:example.org"), 0,
false, QStringLiteral("banned")),
        };
        Q_EMIT client.roomMembersReceived(
            client.lastOpId, QStringLiteral("!room:example.org"),
            snapshotWithMembers(true, true, 100, members));

        controller.unbanMember(QStringLiteral("@banned:example.org"), {},
true);
        QSignalSpy done(&controller,
                        &RoomInfoController::moderationActionFinished);
        Q_EMIT client.moderationFinished(client.lastOpId,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@banned:example.org"),
                                         QStringLiteral("unban"), true, {});
        QCOMPARE(client.inviteCalls, 1);
        const quint64 inviteOp = client.lastInviteOpId;

        Q_EMIT client.inviteBatchFinished(
            inviteOp, QStringLiteral("!room:example.org"), -1, -1);
        int inviteBackResults = 0;
        for (const auto &args : done) {
            if (args.at(2).toString() != QLatin1String("invite_back"))
                continue;
            ++inviteBackResults;
            QCOMPARE(args.at(1).toString(),
                     QStringLiteral("@banned:example.org"));
            QCOMPARE(args.at(3).toBool(), false);
            QVERIFY(!args.at(4).toString().isEmpty());
        }
        QCOMPARE(inviteBackResults, 1);
        QCOMPARE(client.inviteCalls, 1);

        Q_EMIT client.inviteBatchFinished(
            inviteOp, QStringLiteral("!room:example.org"), -1, -1);
        inviteBackResults = 0;
        for (const auto &args : done) {
            if (args.at(2).toString() == QLatin1String("invite_back"))
                ++inviteBackResults;
        }
        QCOMPARE(inviteBackResults, 1);
    }

    void successfulActionRefreshesRoster()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(true, true, 100));
        QCOMPARE(client.memberCalls, 1);

        controller.kickMember(QStringLiteral("@bob:example.org"), {});
        const quint64 kickOp = client.lastOpId;
        Q_EMIT client.moderationFinished(kickOp,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@bob:example.org"),
                                         QStringLiteral("kick"), true, {});
        QCOMPARE(client.memberCalls, 2);

        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(true, true, 100));
        controller.banMember(QStringLiteral("@bob:example.org"), {});
        Q_EMIT client.moderationFinished(client.lastOpId,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@bob:example.org"),
                                         QStringLiteral("ban"), false,
                                         QStringLiteral("forbidden"));
        QCOMPARE(client.memberCalls, 2);
    }

    void synchronousRejectionReportsFailure()
    {
        FakeClient client;
        client.moderationSupported = false;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(true, true, 100));
        QSignalSpy done(&controller,
                        &RoomInfoController::moderationActionFinished);
        controller.kickMember(QStringLiteral("@bob:example.org"), {});
        QCOMPARE(done.count(), 1);
        QCOMPARE(done.first().at(3).toBool(), false);
        QVERIFY(!done.first().at(4).toString().isEmpty());
        QVERIFY(!controller.moderationPending());
    }

    void kickIsGatedOnSnapshotFlag()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(false, false, 0));
        controller.kickMember(QStringLiteral("@bob:example.org"), {});
        controller.banMember(QStringLiteral("@bob:example.org"), {});
        QCOMPARE(client.kickCalls, 0);
        QCOMPARE(client.banCalls, 0);
        QVERIFY(!controller.moderationPending());
    }

    void kickSendsAndReportsSuccess()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(true, true, 100));

        QSignalSpy done(&controller,
                        &RoomInfoController::moderationActionFinished);
        controller.kickMember(QStringLiteral("@bob:example.org"),
                              QStringLiteral("spam"));
        QCOMPARE(client.kickCalls, 1);
        QCOMPARE(client.lastModRoom, QStringLiteral("!room:example.org"));
        QCOMPARE(client.lastModUser, QStringLiteral("@bob:example.org"));
        QCOMPARE(client.lastModReason, QStringLiteral("spam"));
        QVERIFY(controller.moderationPending());

        controller.banMember(QStringLiteral("@bob:example.org"), {});
        QCOMPARE(client.banCalls, 0);

        Q_EMIT client.moderationFinished(client.lastOpId,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@bob:example.org"),
                                         QStringLiteral("kick"), true, {});
        QVERIFY(!controller.moderationPending());
        QCOMPARE(done.count(), 1);
        QCOMPARE(done.first().at(3).toBool(), true);
        QVERIFY(done.first().at(4).toString().isEmpty());
    }

    void forbiddenFailureMapsToPermissionMessage()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(true, true, 100));

        QSignalSpy done(&controller,
                        &RoomInfoController::moderationActionFinished);
        controller.banMember(QStringLiteral("@bob:example.org"), {});
        QCOMPARE(client.banCalls, 1);
        Q_EMIT client.moderationFinished(client.lastOpId,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@bob:example.org"),
                                         QStringLiteral("ban"), false,
                                         QStringLiteral("forbidden"));
        QCOMPARE(done.count(), 1);
        QCOMPARE(done.first().at(3).toBool(), false);
        QVERIFY(done.first().at(4).toString().contains(
            QStringLiteral("permission")));
    }

    void aRefusedLeaveIsReportedNotSwallowed()
    {
        FakeClient client;
        client.leaveRefused = true;
        RoomInfoController controller;
        controller.setClient(&client);

        QSignalSpy failed(&controller, &RoomInfoController::roomLeaveFailed);
        QSignalSpy left(&controller, &RoomInfoController::roomLeft);
        controller.leaveRoom(QStringLiteral("!invite:example.org"));
        QCOMPARE(client.leaveCalls, 1);
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toString(),
                 QStringLiteral("!invite:example.org"));
        QVERIFY(!failed.at(0).at(1).toString().isEmpty());
        QCOMPARE(left.count(), 0);

        controller.setRoomId(QStringLiteral("!room:example.org"));
        controller.leaveRoom();
        QCOMPARE(client.leaveCalls, 2);
        QVERIFY(!controller.leavePending());
        QVERIFY(!controller.leaveError().isEmpty());
    }

    void anAcceptedLeaveWaitsForItsResult()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);

        QSignalSpy failed(&controller, &RoomInfoController::roomLeaveFailed);
        QSignalSpy left(&controller, &RoomInfoController::roomLeft);
        const quint64 op = client.nextOp;
        controller.leaveRoom(QStringLiteral("!invite:example.org"));
        QCOMPARE(client.leaveCalls, 1);
        QCOMPARE(failed.count(), 0);
        Q_EMIT client.roomLeaveFinished(op, QStringLiteral("!invite:example.org"),
                                        true, QString());
        QCOMPARE(left.count(), 1);
        QCOMPARE(failed.count(), 0);
    }

    void roomSwitchDropsLateResult()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!room:example.org"),
                                          snapshotWith(true, true, 100));
        controller.kickMember(QStringLiteral("@bob:example.org"), {});
        const quint64 modOp = client.lastOpId;
        QVERIFY(controller.moderationPending());

        controller.setRoomId(QStringLiteral("!other:example.org"));
        QVERIFY(!controller.moderationPending());

        QSignalSpy done(&controller,
                        &RoomInfoController::moderationActionFinished);
        Q_EMIT client.moderationFinished(modOp,
                                         QStringLiteral("!room:example.org"),
                                         QStringLiteral("@bob:example.org"),
                                         QStringLiteral("kick"), true, {});
        QCOMPARE(done.count(), 0);
    }

    void aMembershipPokeDuringAFetchIsFetchedAfterIt()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);
        QCOMPARE(client.memberCalls, 1);
        const quint64 inFlight = client.lastOpId;

        Q_EMIT client.roomMemberEventSeen(room);
        QCOMPARE(client.memberCalls, 1);

        QVariantMap partial = snapshotWith(true, true, 100);
        partial.insert(QStringLiteral("partial"), true);
        Q_EMIT client.roomMembersReceived(inFlight, room, partial);
        QCoreApplication::processEvents();
        QCOMPARE(client.memberCalls, 1);

        Q_EMIT client.roomMembersReceived(inFlight, room,
                                          snapshotWith(true, true, 100));
        QTRY_COMPARE(client.memberCalls, 2);
        QVERIFY(controller.loading());

        Q_EMIT client.roomMembersReceived(client.lastOpId, room,
                                          snapshotWith(true, true, 100));
        QCoreApplication::processEvents();
        QCOMPARE(client.memberCalls, 2);
        QVERIFY(!controller.loading());
    }

    void anOwedFetchDoesNotFollowARoomSwitch()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!a:example.org"));
        Q_EMIT client.roomMemberEventSeen(QStringLiteral("!a:example.org"));
        controller.setRoomId(QStringLiteral("!b:example.org"));
        QCOMPARE(client.memberCalls, 2);
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!b:example.org"),
                                          snapshotWith(true, true, 100));
        QCoreApplication::processEvents();
        QCOMPARE(client.memberCalls, 2);
    }

    void sendAndRedactPermissionsComeFromTheSnapshot()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);
        QVERIFY(controller.canSendMessages());
        QVERIFY(controller.sendBlockedReason().isEmpty());
        QVERIFY(!controller.canRedactOthers());
        QVERIFY(controller.ownMembership().isEmpty());

        QVariantMap muted = snapshotWith(false, false, 0);
        muted.insert(QStringLiteral("canSendMessages"), false);
        muted.insert(QStringLiteral("canRedactOthers"), false);
        muted.insert(QStringLiteral("ownMembership"), QStringLiteral("joined"));
        Q_EMIT client.roomMembersReceived(client.lastOpId, room, muted);
        QVERIFY(!controller.canSendMessages());
        QCOMPARE(controller.sendBlockedReason(),
                 RoomInfoController::tr(
                     "You do not have permission to post in this room."));
        QCOMPARE(controller.ownMembership(), QStringLiteral("joined"));

        controller.refreshMembers();
        QVariantMap moderator = snapshotWith(true, true, 50);
        moderator.insert(QStringLiteral("canSendMessages"), true);
        moderator.insert(QStringLiteral("canRedactOthers"), true);
        moderator.insert(QStringLiteral("ownMembership"),
                         QStringLiteral("joined"));
        Q_EMIT client.roomMembersReceived(client.lastOpId, room, moderator);
        QVERIFY(controller.canSendMessages());
        QVERIFY(controller.sendBlockedReason().isEmpty());
        QVERIFY(controller.canRedactOthers());

        controller.refreshMembers();
        Q_EMIT client.roomMembersReceived(client.lastOpId, room,
                                          snapshotWith(true, true, 50));
        QVERIFY(controller.canSendMessages());
        QVERIFY(!controller.canRedactOthers());
        QVERIFY(controller.ownMembership().isEmpty());
    }

    void aNotJoinedAnswerBlocksSendingAndWithdrawsModeration()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);
        QVariantMap joined = snapshotWith(true, true, 100);
        joined.insert(QStringLiteral("canRedactOthers"), true);
        joined.insert(QStringLiteral("ownMembership"), QStringLiteral("joined"));
        joined.insert(QStringLiteral("canChangeHistoryVisibility"), true);
        joined.insert(QStringLiteral("canChangeGuestAccess"), true);
        joined.insert(QStringLiteral("canPublishCallMembership"), true);
        Q_EMIT client.roomMembersReceived(client.lastOpId, room, joined);
        QVERIFY(controller.canKick());
        QVERIFY(controller.canRedactOthers());
        QVERIFY(controller.canChangeHistoryVisibility());
        QVERIFY(controller.canChangeGuestAccess());
        QVERIFY(controller.canPublishCallMembership());

        Q_EMIT client.roomMemberEventSeen(room);
        QCOMPARE(client.memberCalls, 2);
        QVariantMap removed;
        removed.insert(QStringLiteral("ok"), false);
        removed.insert(QStringLiteral("category"), QStringLiteral("not_joined"));
        removed.insert(QStringLiteral("ownMembership"), QStringLiteral("left"));
        Q_EMIT client.roomMembersReceived(client.lastOpId, room, removed);

        QCOMPARE(controller.ownMembership(), QStringLiteral("left"));
        QVERIFY(!controller.canSendMessages());
        QCOMPARE(controller.sendBlockedReason(),
                 RoomInfoController::tr("You are not in this room."));
        QVERIFY(!controller.canKick());
        QVERIFY(!controller.canBan());
        QVERIFY(!controller.canRedactOthers());
        QVERIFY(!controller.canModerate(QStringLiteral("@bob:example.org"),
                                        QStringLiteral("kick")));
        QVERIFY(!controller.canChangeHistoryVisibility());
        QVERIFY(!controller.canChangeGuestAccess());
        QVERIFY(!controller.canPublishCallMembership());

        controller.setRoomId(QStringLiteral("!other:example.org"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!other:example.org"),
                                          joined);
        controller.refreshMembers();
        QVariantMap offline;
        offline.insert(QStringLiteral("ok"), false);
        offline.insert(QStringLiteral("category"), QStringLiteral("network"));
        Q_EMIT client.roomMembersReceived(client.lastOpId,
                                          QStringLiteral("!other:example.org"),
                                          offline);
        QVERIFY(controller.canSendMessages());
        QVERIFY(controller.canKick());
        QCOMPARE(controller.ownMembership(), QStringLiteral("joined"));
    }

    void anInvitersRoomsInCommonAreCountedOnceAndHonestly()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString inviter = QStringLiteral("@stranger:evil.example");
        QSignalSpy changed(&controller,
                           &RoomInfoController::mutualSummariesChanged);

        QCOMPARE(controller.mutualRoomHint(inviter), QString());
        QCOMPARE(controller.mutualRoomHint(inviter), QString());
        QCOMPARE(client.mutualCalls, QStringList{inviter});
        const quint64 op = client.lastOpId;

        const QVariantList two{
            QVariantMap{{QStringLiteral("roomId"), QStringLiteral("!a:x")}},
            QVariantMap{{QStringLiteral("roomId"), QStringLiteral("!b:x")}}};
        Q_EMIT client.mutualRoomsReceived(op + 100, inviter, two, true);
        QCOMPARE(controller.mutualRoomHint(inviter), QString());
        Q_EMIT client.mutualRoomsReceived(op, inviter, two, true);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.mutualRoomHint(inviter),
                 QStringLiteral("2 room(s) in common"));
        QCOMPARE(client.mutualCalls.size(), 1);

        const QString other = QStringLiteral("@nobody:evil.example");
        QCOMPARE(controller.mutualRoomHint(other), QString());
        Q_EMIT client.mutualRoomsReceived(client.lastOpId, other, {}, false);
        QCOMPARE(controller.mutualRoomHint(other),
                 QStringLiteral("No known rooms in common"));
        Q_EMIT client.roomMemberEventSeen(QStringLiteral("!a:x"));
        QTRY_COMPARE_WITH_TIMEOUT(client.mutualCalls.size(), 4, 5000);
        Q_EMIT client.mutualRoomsReceived(client.mutualOpFor.value(inviter),
                                          inviter, {}, true);
        Q_EMIT client.mutualRoomsReceived(client.mutualOpFor.value(other),
                                          other, {}, true);
        QCOMPARE(controller.mutualRoomHint(inviter),
                 QStringLiteral("No rooms in common"));
        QCOMPARE(controller.mutualRoomHint(other),
                 QStringLiteral("No rooms in common"));

        Q_EMIT client.loggedOut();
        QCOMPARE(controller.mutualRoomHint(inviter), QString());
    }

    void aHintAnsweredInsideTheCallIsKept()
    {
        FakeClient client;
        client.replyInline = true;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString inviter = QStringLiteral("@stranger:evil.example");
        controller.mutualRoomHint(inviter);
        QCOMPARE(controller.mutualRoomHint(inviter),
                 QStringLiteral("No rooms in common"));
        QCOMPARE(client.mutualCalls.size(), 1);
    }

    void theProfileCardsOwnListDoesNotFillTheHintCache()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString member = QStringLiteral("@member:example.org");
        controller.requestMutualRooms(member);
        Q_EMIT client.mutualRoomsReceived(client.lastOpId, member, {}, true);
        QCOMPARE(controller.mutualRooms().size(), 0);
        Q_EMIT client.roomMemberEventSeen(QStringLiteral("!a:x"));
        QTest::qWait(2300);
        QCOMPARE(client.mutualCalls, QStringList{member});
        QCOMPARE(controller.mutualRoomHint(member), QString());
        QCOMPARE(client.mutualCalls.size(), 2);
    }

    void aHintStillOnScreenFollowsMemberDataHoweverLongItHasBeenShown()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString inviter = QStringLiteral("@stranger:evil.example");
        const QVariantList one{
            QVariantMap{{QStringLiteral("roomId"), QStringLiteral("!a:x")}}};
        // Stands in for the invite row's binding on mutualSummaryRevision.
        QString shown;
        const auto show = [&] { shown = controller.mutualRoomHint(inviter); };
        connect(&controller, &RoomInfoController::mutualSummariesChanged,
                &controller, show);
        show();
        Q_EMIT client.mutualRoomsReceived(client.lastOpId, inviter, {}, false);
        QCOMPARE(shown, QStringLiteral("No known rooms in common"));

        client.mutualCalls.clear();
        Q_EMIT client.roomMembersReceived(0, QStringLiteral("!a:x"), {});
        QTRY_COMPARE_WITH_TIMEOUT(client.mutualCalls, QStringList{inviter}, 5000);
        Q_EMIT client.mutualRoomsReceived(client.mutualOpFor.value(inviter),
                                          inviter, one, false);
        QCOMPARE(shown, QStringLiteral("At least 1 room(s) in common"));

        controller.setMutualHintWindowMs(300);
        QTest::qWait(500);
        client.mutualCalls.clear();
        Q_EMIT client.roomMemberEventSeen(QStringLiteral("!a:x"));
        QTRY_COMPARE_WITH_TIMEOUT(client.mutualCalls, QStringList{inviter}, 5000);
        QCOMPARE(shown, QStringLiteral("At least 1 room(s) in common"));
        Q_EMIT client.mutualRoomsReceived(client.mutualOpFor.value(inviter),
                                          inviter, {}, true);
        QCOMPARE(shown, QStringLiteral("No rooms in common"));
    }

    void onlyRecentlyShownHintsAreRescannedAndTheRestDropped()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setMutualHintWindowMs(3000);
        const QString old = QStringLiteral("@old:evil.example");
        const QString fresh = QStringLiteral("@fresh:evil.example");
        controller.mutualRoomHint(old);
        Q_EMIT client.mutualRoomsReceived(client.lastOpId, old, {}, true);
        QTest::qWait(3500);
        controller.mutualRoomHint(fresh);
        Q_EMIT client.mutualRoomsReceived(client.lastOpId, fresh, {}, true);
        client.mutualCalls.clear();
        Q_EMIT client.roomMemberEventSeen(QStringLiteral("!a:x"));
        QTRY_COMPARE_WITH_TIMEOUT(client.mutualCalls, QStringList{fresh}, 5000);
        QTest::qWait(300);
        QCOMPARE(client.mutualCalls, QStringList{fresh});
        QCOMPARE(controller.mutualRoomHint(old), QString());
        QCOMPARE(client.mutualCalls, (QStringList{fresh, old}));
    }

    void aRefusedProfileStartLeavesNoPending()
    {
        FakeClient client;
        client.profileRefused = true;
        RoomInfoController controller;
        controller.setClient(&client);
        controller.setRoomId(QStringLiteral("!room:example.org"));

        controller.setMyRoomDisplayName(QStringLiteral("new name"));
        controller.setMyRoomAvatar(
            QUrl::fromLocalFile(QStringLiteral("/tmp/avatar.png")));
        controller.clearMyRoomAvatar();

        QCOMPARE(client.profileNameCalls, 1);
        QCOMPARE(client.profileAvatarCalls, 2);
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QVERIFY(!controller.roomProfilePending());
    }

    void aProfileTimeoutSaysUnknownAndALateSuccessIsNotRepeated()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        qint64 now = 0;
        controller.setPendingClockForTest([&now] { return now; });
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);

        controller.setMyRoomDisplayName(QStringLiteral("new name"));
        const quint64 op = client.lastProfileOp;
        QVERIFY(controller.roomProfilePending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 1);

        now = 30000;
        controller.expirePendingForTest();
        QVERIFY(!controller.roomProfilePending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 1);
        QVERIFY(controller.roomProfileError().contains(
            QStringLiteral("may or may not")));

        const int memberCalls = client.memberCalls;
        Q_EMIT client.roomProfileResult(op, room, QStringLiteral("displayname"),
                                        true, {});
        QCOMPARE(client.profileNameCalls, 1);
        QVERIFY(controller.roomProfileError().isEmpty());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QVERIFY(client.memberCalls > memberCalls);
    }

    void queuedOldClientProfileAndLogoutDoNotRetireANewProfile()
    {
        FakeClient oldClient;
        FakeClient newClient;
        RoomInfoController controller;
        const QString room = QStringLiteral("!room:example.org");
        controller.setClient(&oldClient);
        controller.setRoomId(room);
        Q_EMIT oldClient.roomMembersReceived(oldClient.lastOpId, room,
                                             snapshotWith(true, true, 100));
        controller.setMyRoomDisplayName(QStringLiteral("old name"));
        const quint64 oldOp = oldClient.lastProfileOp;
        std::thread([&] {
            Q_EMIT oldClient.roomProfileResult(oldOp, room,
                                               QStringLiteral("displayname"), true, {});
            Q_EMIT oldClient.loggedOut();
        }).join();

        controller.setClient(&newClient);
        controller.setRoomId(room);
        controller.setMyRoomDisplayName(QStringLiteral("new name"));
        QCOMPARE(newClient.lastProfileOp, oldOp);
        QCoreApplication::sendPostedEvents(&controller, QEvent::MetaCall);

        QCOMPARE(controller.roomId(), room);
        QVERIFY(controller.roomProfilePending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 1);
        QVERIFY(controller.roomProfileError().isEmpty());
        Q_EMIT newClient.roomProfileResult(oldOp, room,
                                           QStringLiteral("displayname"), true, {});
        QVERIFY(!controller.roomProfilePending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QCOMPARE(newClient.profileNameCalls, 1);
    }

    void queuedOldClientModerationDoesNotCompleteANewAction()
    {
        FakeClient oldClient;
        FakeClient newClient;
        RoomInfoController controller;
        const QString room = QStringLiteral("!room:example.org");
        const QString user = QStringLiteral("@bob:example.org");
        controller.setClient(&oldClient);
        controller.setRoomId(room);
        Q_EMIT oldClient.roomMembersReceived(oldClient.lastOpId, room,
                                             snapshotWith(true, true, 100));
        controller.kickMember(user, {});
        const quint64 oldOp = oldClient.lastOpId;
        std::thread([&] {
            Q_EMIT oldClient.moderationFinished(oldOp, room, user,
                                                QStringLiteral("kick"), true, {});
        }).join();

        controller.setClient(&newClient);
        controller.setRoomId(room);
        Q_EMIT newClient.roomMembersReceived(newClient.lastOpId, room,
                                             snapshotWith(true, true, 100));
        controller.kickMember(user, {});
        QCOMPARE(newClient.lastOpId, oldOp);
        QSignalSpy done(&controller, &RoomInfoController::moderationActionFinished);
        QCoreApplication::sendPostedEvents(&controller, QEvent::MetaCall);

        QVERIFY(controller.moderationPending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 1);
        QCOMPARE(done.count(), 0);
        Q_EMIT newClient.moderationFinished(oldOp, room, user,
                                            QStringLiteral("kick"), true, {});
        QVERIFY(!controller.moderationPending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QCOMPARE(done.count(), 1);
        QCOMPARE(newClient.kickCalls, 1);
    }

    void aLateProfileSuccessKeepsAnotherUnknownOutcome()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        qint64 now = 0;
        controller.setPendingClockForTest([&now] { return now; });
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);
        controller.setMyRoomDisplayName(QStringLiteral("new name"));
        const quint64 nameOp = client.lastProfileOp;
        controller.clearMyRoomAvatar();
        const quint64 avatarOp = client.lastProfileOp;

        now = 30000;
        controller.expirePendingForTest();
        const QString unknown = controller.roomProfileError();
        QVERIFY(!unknown.isEmpty());
        Q_EMIT client.roomProfileResult(nameOp, room,
                                        QStringLiteral("displayname"), true, {});
        QCOMPARE(controller.roomProfileError(), unknown);
        QCOMPARE(controller.pendingRoomOpsForTest(), 1);
        Q_EMIT client.roomProfileResult(avatarOp, room,
                                        QStringLiteral("avatar_url"), true, {});
        QVERIFY(controller.roomProfileError().isEmpty());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QCOMPARE(client.profileNameCalls, 1);
        QCOMPARE(client.profileAvatarCalls, 1);
    }

    void aLateProfileSuccessKeepsANewerFailure()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        qint64 now = 0;
        controller.setPendingClockForTest([&now] { return now; });
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);
        controller.setMyRoomDisplayName(QStringLiteral("new name"));
        const quint64 nameOp = client.lastProfileOp;
        now = 30000;
        controller.expirePendingForTest();
        controller.clearMyRoomAvatar();
        Q_EMIT client.roomProfileResult(client.lastProfileOp, room,
                                        QStringLiteral("avatar_url"), false,
                                        QStringLiteral("avatar refused"));

        Q_EMIT client.roomProfileResult(nameOp, room,
                                        QStringLiteral("displayname"), true, {});
        QCOMPARE(controller.roomProfileError(), QStringLiteral("avatar refused"));
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QCOMPARE(client.profileNameCalls, 1);
        QCOMPARE(client.profileAvatarCalls, 1);
    }

    void retiringATimedOutProfileNotifiesItsErrorWasCleared_data()
    {
        QTest::addColumn<QString>("retirement");
        QTest::newRow("room") << QStringLiteral("room");
        QTest::newRow("logout") << QStringLiteral("logout");
        QTest::newRow("client") << QStringLiteral("client");
    }

    void retiringATimedOutProfileNotifiesItsErrorWasCleared()
    {
        QFETCH(QString, retirement);
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        qint64 now = 0;
        controller.setPendingClockForTest([&now] { return now; });
        controller.setRoomId(QStringLiteral("!room:example.org"));
        controller.setMyRoomDisplayName(QStringLiteral("new name"));
        now = 30000;
        controller.expirePendingForTest();
        QVERIFY(!controller.roomProfilePending());
        QVERIFY(!controller.roomProfileError().isEmpty());
        QSignalSpy changed(&controller, &RoomInfoController::roomProfileChanged);

        if (retirement == QLatin1String("room"))
            controller.setRoomId(QStringLiteral("!other:example.org"));
        else if (retirement == QLatin1String("logout"))
            client.logout();
        else
            controller.setClient(nullptr);

        QVERIFY(controller.roomProfileError().isEmpty());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QVERIFY(!changed.isEmpty());
    }

    void detachingTheClientNotifiesModerationRetirement()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);
        Q_EMIT client.roomMembersReceived(client.lastOpId, room,
                                          snapshotWith(true, true, 100));
        controller.kickMember(QStringLiteral("@bob:example.org"), {});
        QVERIFY(controller.moderationPending());
        QSignalSpy changed(&controller,
                            &RoomInfoController::moderationStateChanged);

        controller.setClient(nullptr);

        QVERIFY(!controller.moderationPending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(client.kickCalls, 1);
    }

    void aRoomSwitchRetiresAProfileOpAndDropsItsLateResult()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        qint64 now = 0;
        controller.setPendingClockForTest([&now] { return now; });
        controller.setRoomId(QStringLiteral("!a:example.org"));
        controller.setMyRoomDisplayName(QStringLiteral("new name"));
        const quint64 op = client.lastProfileOp;
        QVERIFY(controller.roomProfilePending());

        controller.setRoomId(QStringLiteral("!b:example.org"));
        QVERIFY(!controller.roomProfilePending());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
        QVERIFY(controller.roomProfileError().isEmpty());

        Q_EMIT client.roomProfileResult(op, QStringLiteral("!a:example.org"),
                                        QStringLiteral("displayname"), false,
                                        QStringLiteral("network"));
        QVERIFY(controller.roomProfileError().isEmpty());
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
    }

    void aModerationTimeoutSaysUnknownAndDoesNotResubmit()
    {
        FakeClient client;
        RoomInfoController controller;
        controller.setClient(&client);
        qint64 now = 0;
        controller.setPendingClockForTest([&now] { return now; });
        const QString room = QStringLiteral("!room:example.org");
        controller.setRoomId(room);
        Q_EMIT client.roomMembersReceived(client.lastOpId, room,
                                          snapshotWith(true, true, 100));

        QSignalSpy done(&controller,
                        &RoomInfoController::moderationActionFinished);
        controller.kickMember(QStringLiteral("@bob:example.org"),
                              QStringLiteral("spam"));
        const quint64 kickOp = client.lastOpId;
        QCOMPARE(client.kickCalls, 1);
        QVERIFY(controller.moderationPending());

        now = 30000;
        controller.expirePendingForTest();
        QVERIFY(!controller.moderationPending());
        QCOMPARE(done.count(), 1);
        QCOMPARE(done.at(0).at(3).toBool(), false);
        QVERIFY(done.at(0).at(4).toString().contains(
            QStringLiteral("may or may not")));
        QCOMPARE(client.kickCalls, 1);
        QCOMPARE(client.banCalls, 0);
        QCOMPARE(client.unbanCalls, 0);

        const int memberCalls = client.memberCalls;
        Q_EMIT client.moderationFinished(kickOp, room,
                                         QStringLiteral("@bob:example.org"),
                                         QStringLiteral("kick"), true, {});
        QCOMPARE(done.count(), 1);
        QVERIFY(client.memberCalls > memberCalls);
        QCOMPARE(controller.pendingRoomOpsForTest(), 0);
    }
};

QTEST_GUILESS_MAIN(RoomInfoModerationTest)
#include "RoomInfoModerationTest.moc"
