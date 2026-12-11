#include <QtTest/QtTest>

#include "matrix/MatrixClient.h"
#include "matrix/Permalink.h"
#include "models/RoomListModel.h"

namespace {

class RosterClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;
    QHash<QString, RoomInfo> roomInfos;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override {}
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override
    { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    RoomInfo roomInfo(const QString &roomId) const override
    { return roomInfos.value(roomId); }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &) const override
    { return {}; }
    QString avatarMxcFor(const QString &, const QString &) const override
    { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    { return {}; }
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
};

}

class RoomPermalinkTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aliasPreferredOverRoomId()
    {
        RoomListModel model;
        const QString link = model.roomPermalink(
            QStringLiteral("!abc123:example.org"),
            QStringLiteral("#general:example.org"));
        QCOMPARE(link, QStringLiteral(
            "https://matrix.to/#/%23general:example.org"));
    }

    void fallsBackToRoomIdWhenAliasEmpty()
    {
        RoomListModel model;
        const QString link = model.roomPermalink(
            QStringLiteral("!abc123:example.org"), QString());
        QCOMPARE(link, QStringLiteral(
            "https://matrix.to/#/!abc123:example.org?via=example.org"));
    }

    void fallsBackToRoomIdWhenAliasOmitted()
    {
        RoomListModel model;
        const QString link =
            model.roomPermalink(QStringLiteral("!abc123:example.org"));
        QCOMPARE(link, QStringLiteral(
            "https://matrix.to/#/!abc123:example.org?via=example.org"));
    }

    void emptyRoomIdAndAliasProducesEmptyLink()
    {
        RoomListModel model;
        QVERIFY(model.roomPermalink(QString(), QString()).isEmpty());
    }

    void emptyRoomIdWithAliasStillUsesAlias()
    {
        RoomListModel model;
        const QString link = model.roomPermalink(
            QString(), QStringLiteral("#help:example.org"));
        QCOMPARE(link, QStringLiteral(
            "https://matrix.to/#/%23help:example.org"));
    }

    void roomPermalinkNamesTheRosterServers()
    {
        RosterClient client;
        RoomInfo room;
        room.id = QStringLiteral("!abc123:example.org");
        room.viaServers = { QStringLiteral("example.org"),
                            QStringLiteral("chat.example"),
                            QStringLiteral("other.example") };
        room.viaServersKnown = true;
        client.roomInfos.insert(room.id, room);
        RoomListModel model;
        model.setClient(&client);
        QCOMPARE(model.roomPermalink(QStringLiteral("!abc123:example.org")),
                 QStringLiteral("https://matrix.to/#/!abc123:example.org"
                                "?via=example.org&via=chat.example"
                                "&via=other.example"));
    }

    void orderedViaServersAreCappedAtThree()
    {
        RoomInfo room;
        room.id = QStringLiteral("!abc123:example.org");
        room.viaServers = { QStringLiteral("example.org"),
                            QStringLiteral("chat.example"),
                            QStringLiteral("other.example"),
                            QStringLiteral("fourth.example") };
        room.viaServersKnown = true;
        const QStringList via =
            matrix::permalink::serversFor(room, room.id);
        QCOMPARE(via, (QStringList{ QStringLiteral("example.org"),
                                    QStringLiteral("chat.example"),
                                    QStringLiteral("other.example") }));
        QCOMPARE(matrix::permalink::roomLink(room.id, via),
                 QStringLiteral("https://matrix.to/#/!abc123:example.org"
                                "?via=example.org&via=chat.example"
                                "&via=other.example"));
    }
};

QTEST_GUILESS_MAIN(RoomPermalinkTest)
#include "RoomPermalinkTest.moc"
