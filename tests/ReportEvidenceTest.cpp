#include "app/ReportEvidence.h"
#include "matrix/MatrixClient.h"
#include "models/TimelineModel.h"
#include "profile/UserProfileResolver.h"

#include <QtTest/QtTest>

namespace {

const QString kRoom = QStringLiteral("!room:example.org");

TimelineEvent makeEvent(const QString &eventId)
{
    TimelineEvent e;
    e.eventId = eventId;
    e.itemId = QStringLiteral("uid-") + eventId;
    e.roomId = kRoom;
    e.sender = QStringLiteral("@alice:example.org");
    e.body = QStringLiteral("body ") + eventId;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);
    e.status = TimelineEvent::Sent;
    return e;
}

}

class FakeClient : public MatrixClient
{
    Q_OBJECT
public:
    explicit FakeClient(QObject *parent = nullptr) : MatrixClient(parent) {}

    QList<TimelineEvent> mirror;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override
    {
        return QStringLiteral("@me:example.org");
    }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &roomId) const override
    {
        return roomId == kRoom ? mirror : QList<TimelineEvent>{};
    }
    QString displayNameFor(const QString &, const QString &userId) const override
    {
        return userId;
    }
    QString avatarMxcFor(const QString &, const QString &) const override
    {
        return {};
    }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    {
        return {};
    }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    quint64 fetchUserProfile(const QString &userId) override
    {
        profileFetches.append(userId);
        return static_cast<quint64>(profileFetches.size());
    }
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
    void retryFailedSend(const QString &, const QString &) override {}
    bool supportsCancelSend() const override { return false; }
    void cancelSend(const QString &, const QString &) override {}

    QStringList profileFetches;
};

class ReportEvidenceTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rowsAroundTheEventAreEvidence()
    {
        FakeClient client;
        TimelineModel model;
        model.setClient(&client);
        for (int i = 0; i < 30; ++i)
            client.mirror.append(makeEvent(QStringLiteral("$e%1").arg(i)));
        model.setRoomId(kRoom);
        QCOMPARE(model.rowCount(), 30);

        const QList<ReportEvidenceItem> items =
            reportEvidenceFrom(model, QStringLiteral("$e15"));
        QCOMPARE(items.size(), 21);
        QCOMPARE(items.first().eventId, QStringLiteral("$e5"));
        QCOMPARE(items.last().eventId, QStringLiteral("$e25"));
        const ReportEvidenceItem &reported = items.at(10);
        QCOMPARE(reported.eventId, QStringLiteral("$e15"));
        QCOMPARE(reported.sender, QStringLiteral("@alice:example.org"));
        QVERIFY(reported.permalink.contains(QStringLiteral("$e15")));
        QVERIFY(reported.text.contains(QStringLiteral("body $e15")));
        QVERIFY(reported.includable);
        QVERIFY(reported.reason.isEmpty());
    }

    void excludedRowsCarryTheirReason()
    {
        FakeClient client;
        TimelineModel model;
        model.setClient(&client);

        TimelineEvent redacted = makeEvent(QStringLiteral("$gone"));
        redacted.redacted = true;
        TimelineEvent crypt = makeEvent(QStringLiteral("$crypt"));
        crypt.isEncrypted = true;
        crypt.undecryptable = true;
        TimelineEvent local = makeEvent(QStringLiteral("$local"));
        local.isLocalEcho = true;
        TimelineEvent state = makeEvent(QStringLiteral("$state"));
        state.type = TimelineEvent::StateChange;
        TimelineEvent image = makeEvent(QStringLiteral("$image"));
        image.type = TimelineEvent::Image;
        image.body.clear();
        image.mediaFilename = QStringLiteral("picture.jpg");
        client.mirror = { makeEvent(QStringLiteral("$reported")),
                          redacted, crypt, local, state, image };
        model.setRoomId(kRoom);
        QCOMPARE(model.rowCount(), 6);

        const QList<ReportEvidenceItem> items =
            reportEvidenceFrom(model, QStringLiteral("$reported"));
        QCOMPARE(items.size(), 6);
        QCOMPARE(items.at(1).reason, QStringLiteral("removed"));
        QVERIFY(!items.at(1).includable);
        QCOMPARE(items.at(2).reason, QStringLiteral("not_decrypted"));
        QVERIFY(!items.at(2).includable);
        QCOMPARE(items.at(3).reason, QStringLiteral("not_sent"));
        QVERIFY(!items.at(3).includable);
        QCOMPARE(items.at(4).reason, QStringLiteral("state"));
        QVERIFY(!items.at(4).includable);
        QCOMPARE(items.at(5).text, QStringLiteral("[image]"));
        QVERIFY(items.at(5).includable);
    }

    void anEventOnlyInAnotherModelIsNotFoundHere()
    {
        FakeClient client;
        TimelineModel main;
        main.setClient(&client);
        client.mirror = { makeEvent(QStringLiteral("$main")) };
        main.setRoomId(kRoom);

        FakeClient threadClient;
        TimelineModel thread;
        thread.setClient(&threadClient);
        threadClient.mirror = { makeEvent(QStringLiteral("$thread")) };
        thread.setRoomId(kRoom);

        QVERIFY(reportEvidenceFrom(main, QStringLiteral("$thread")).isEmpty());
        const QList<ReportEvidenceItem> found =
            reportEvidenceFrom(thread, QStringLiteral("$thread"));
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().eventId, QStringLiteral("$thread"));
    }
};

QTEST_MAIN(ReportEvidenceTest)
#include "ReportEvidenceTest.moc"
