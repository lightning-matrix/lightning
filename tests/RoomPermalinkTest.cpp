#include <QtTest/QtTest>

#include "matrix/Permalink.h"
#include "models/RoomListModel.h"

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
