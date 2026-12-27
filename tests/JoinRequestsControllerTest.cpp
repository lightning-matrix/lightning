#include "app/JoinRequestsController.h"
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
    bool refuseWork = false;
    QStringList invited;
    QStringList refused;
    quint64 lastOp = 0;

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

    quint64 acceptJoinRequest(const QString &roomId, const QString &userId,
                              const QString &eventId) override
    {
        if (refuseWork)
            return 0;
        invited.append(roomId + QLatin1Char(' ') + userId + QLatin1Char(' ') + eventId);
        return lastOp = nextOp++;
    }
    quint64 refuseJoinRequest(const QString &roomId, const QString &userId,
                              const QString &eventId) override
    {
        refused.append(roomId + QLatin1Char(' ') + userId + QLatin1Char(' ') + eventId);
        return lastOp = nextOp++;
    }
};

const QString kRoom = QStringLiteral("!room:hs");
const QString kAnn = QStringLiteral("@ann:hs");
const QString kBen = QStringLiteral("@ben:hs");
const QString kAnnRequest = QStringLiteral("$a");

QVariantMap knock(const QString &userId, const QString &eventId,
                  const QString &reason = {}, qlonglong level = 0)
{
    return { { QStringLiteral("userId"), userId },
             { QStringLiteral("displayName"), userId.mid(1, 3) },
             { QStringLiteral("eventId"), eventId },
             { QStringLiteral("reason"), reason },
             { QStringLiteral("powerLevel"), level } };
}

QVariantMap snapshot(const QVariantList &knocks, bool canInvite = true, bool canKick = true)
{
    return { { QStringLiteral("ok"), true },
             { QStringLiteral("canInvite"), canInvite },
             { QStringLiteral("canKick"), canKick },
             { QStringLiteral("ownPowerLevel"), 50 },
             { QStringLiteral("knockCount"), int(knocks.size()) },
             { QStringLiteral("knocks"), knocks } };
}

struct Fixture {
    FakeClient client;
    JoinRequestsController requests;

    Fixture() { requests.setClient(&client); }
    void roster(const QVariantMap &snap, const QString &roomId = kRoom)
    {
        Q_EMIT client.roomMembersReceived(77, roomId, snap);
    }
    QVariantMap row(int index) const { return requests.rowsFor(kRoom).value(index).toMap(); }
    QString error(int index) const { return row(index).value(QStringLiteral("error")).toString(); }
    bool busy(int index) const { return row(index).value(QStringLiteral("busy")).toBool(); }
};

}

class JoinRequestsControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void listsRequestsWithTheReasonForTheirRoomOnly()
    {
        Fixture f;
        QSignalSpy changed(&f.requests, &JoinRequestsController::changed);
        f.roster(snapshot({}));
        QCOMPARE(changed.count(), 0);
        f.roster(snapshot({ knock(kAnn, QStringLiteral("$a"),
                                  QStringLiteral(" hi\u202e ")),
                            knock(kBen, QStringLiteral("$b"), {}, 50) }));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(f.requests.countFor(kRoom), 2);
        QCOMPARE(f.requests.countFor(QStringLiteral("!other:hs")), 0);
        QCOMPARE(f.row(0).value(QStringLiteral("reason")).toString(), QStringLiteral("hi"));
        QVERIFY(f.row(0).value(QStringLiteral("canRefuse")).toBool());
        // Nobody can remove a person of their own level.
        QVERIFY(!f.row(1).value(QStringLiteral("canRefuse")).toBool());
        QVERIFY(f.row(1).value(QStringLiteral("canAccept")).toBool());

        f.roster(snapshot({ knock(kAnn, QStringLiteral("$a")) }, false, false));
        QVERIFY(!f.row(0).value(QStringLiteral("canAccept")).toBool());
        f.requests.accept(kRoom, kAnn, kAnnRequest);
        f.requests.refuse(kRoom, kAnn, kAnnRequest);
        QVERIFY(f.client.invited.isEmpty() && f.client.refused.isEmpty());
    }

    void acceptInvitesAndTheRequestStaysGone()
    {
        Fixture f;
        const QVariantMap both = snapshot({ knock(kAnn, QStringLiteral("$a")),
                                            knock(kBen, QStringLiteral("$b")) });
        f.roster(both);
        f.requests.accept(kRoom, kAnn, kAnnRequest);
        f.requests.accept(kRoom, kAnn, kAnnRequest);
        QCOMPARE(f.client.invited, QStringList{ QStringLiteral("!room:hs @ann:hs $a") });
        QVERIFY(f.busy(0) && !f.busy(1));
        Q_EMIT f.client.moderationFinished(f.client.lastOp, kRoom, kBen,
                                           QStringLiteral("invite"), true, {});
        QVERIFY(f.busy(0));
        Q_EMIT f.client.moderationFinished(f.client.lastOp, kRoom, kAnn,
                                           QStringLiteral("invite"), true, {});
        QCOMPARE(f.requests.countFor(kRoom), 1);
        // A snapshot from before the answer must not bring it back.
        f.roster(both);
        QCOMPARE(f.requests.countFor(kRoom), 1);
        QCOMPARE(f.row(0).value(QStringLiteral("userId")).toString(), kBen);
        // Asking again is a new request.
        f.roster(snapshot({ knock(kBen, QStringLiteral("$b")) }));
        f.roster(snapshot({ knock(kAnn, QStringLiteral("$a2")),
                            knock(kBen, QStringLiteral("$b")) }));
        QCOMPARE(f.requests.countFor(kRoom), 2);
        Q_EMIT f.client.roomMembersReceived(76, kRoom, both);
        QCOMPARE(f.row(0).value(QStringLiteral("eventId")).toString(), QStringLiteral("$a2"));
        f.requests.accept(kRoom, kAnn, kAnnRequest);
        f.requests.refuse(kRoom, kAnn, kAnnRequest);
        f.requests.accept(kRoom, kBen, QStringLiteral("$a2"));
        QCOMPARE(f.client.invited.size(), 1);
        QVERIFY(f.client.refused.isEmpty());
    }

    void refuseNamesTheRequestItAnswers()
    {
        Fixture f;
        f.roster(snapshot({ knock(kAnn, QStringLiteral("$a")) }));
        f.requests.refuse(kRoom, kAnn, kAnnRequest);
        QCOMPARE(f.client.refused, QStringList{ QStringLiteral("!room:hs @ann:hs $a") });
        Q_EMIT f.client.moderationFinished(f.client.lastOp, kRoom, kAnn,
                                           QStringLiteral("kick"), false,
                                           QStringLiteral("forbidden"));
        QCOMPARE(f.requests.countFor(kRoom), 1);
        QVERIFY(!f.busy(0) && !f.error(0).isEmpty());

        f.requests.refuse(kRoom, kAnn, kAnnRequest);
        QVERIFY(f.error(0).isEmpty());
        // Somebody else was faster.
        Q_EMIT f.client.moderationFinished(f.client.lastOp, kRoom, kAnn,
                                           QStringLiteral("kick"), false,
                                           QStringLiteral("not_invited"));
        QCOMPARE(f.requests.countFor(kRoom), 0);
    }

    void aLostAnswerIsNotCalledFailedAndALateOneCounts()
    {
        Fixture f;
        f.requests.setAnswerMsForTest(10);
        f.roster(snapshot({ knock(kAnn, QStringLiteral("$a")) }));
        f.requests.refuse(kRoom, kAnn, kAnnRequest);
        QVERIFY(f.busy(0));
        QTRY_VERIFY(!f.busy(0));
        QVERIFY(!f.error(0).isEmpty());
        Q_EMIT f.client.moderationFinished(f.client.lastOp, kRoom, kAnn,
                                           QStringLiteral("kick"), true, {});
        QCOMPARE(f.requests.countFor(kRoom), 0);
    }

    void aRefusedCommandSaysSo()
    {
        Fixture f;
        f.client.refuseWork = true;
        f.roster(snapshot({ knock(kAnn, QStringLiteral("$a")) }));
        f.requests.accept(kRoom, kAnn, kAnnRequest);
        QVERIFY(!f.busy(0) && !f.error(0).isEmpty());
    }

    void nothingSurvivesTheAccount()
    {
        Fixture f;
        f.roster(snapshot({ knock(kAnn, QStringLiteral("$a")) }));
        f.requests.accept(kRoom, kAnn, kAnnRequest);
        const quint64 op = f.client.lastOp;
        f.client.logout();
        QCOMPARE(f.requests.countFor(kRoom), 0);
        FakeClient next;
        f.requests.setClient(&next);
        Q_EMIT next.roomMembersReceived(1, kRoom,
                                        snapshot({ knock(kAnn, QStringLiteral("$a")) }));
        Q_EMIT f.client.moderationFinished(op, kRoom, kAnn, QStringLiteral("invite"), true, {});
        QCOMPARE(f.requests.countFor(kRoom), 1);
        // Leaving the room ends its list.
        Q_EMIT next.roomMembersReceived(2, kRoom, {
            { QStringLiteral("ok"), false },
            { QStringLiteral("ownMembership"), QStringLiteral("left") } });
        QCOMPARE(f.requests.countFor(kRoom), 0);
        f.requests.setClient(nullptr);
    }
};

QTEST_GUILESS_MAIN(JoinRequestsControllerTest)
#include "JoinRequestsControllerTest.moc"
