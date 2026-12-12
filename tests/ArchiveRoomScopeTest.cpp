#include "backup/ArchiveRoomScope.h"

#include <QtTest/QtTest>

namespace {

RoomInfo makeRoom(const QString &id, const QString &name, RoomInfo::Membership membership,
                  bool isSpace)
{
    RoomInfo info;
    info.id = id;
    info.name = name;
    info.membership = membership;
    info.isSpace = isSpace;
    return info;
}

QList<RoomInfo> sampleRooms()
{
    return { makeRoom(QStringLiteral("!room1:test"), QStringLiteral("Room One"),
                      RoomInfo::Joined, false),
             makeRoom(QStringLiteral("!space1:test"), QStringLiteral("Space One"),
                      RoomInfo::Joined, true),
             makeRoom(QStringLiteral("!invited1:test"), QStringLiteral("Invited One"),
                      RoomInfo::Invited, false) };
}

} // namespace

class ArchiveRoomScopeTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void allRoomsExcludesSpacesAndInvited()
    {
        QList<QPair<QString, QString>> out;
        QVERIFY(archivebackup::selectArchiveRooms(sampleRooms(), true, {}, &out));
        QCOMPARE(out.size(), 1);
        QCOMPARE(out.first().first, QStringLiteral("!room1:test"));
        QCOMPARE(out.first().second, QStringLiteral("Room One"));
    }

    void selectedSpaceIsRejected()
    {
        QList<QPair<QString, QString>> out;
        QVERIFY(!archivebackup::selectArchiveRooms(
            sampleRooms(), false, { QStringLiteral("!space1:test") }, &out));
    }

    void selectedInvitedIsRejected()
    {
        QList<QPair<QString, QString>> out;
        QVERIFY(!archivebackup::selectArchiveRooms(
            sampleRooms(), false, { QStringLiteral("!invited1:test") }, &out));
    }

    void selectedUnknownIsRejected()
    {
        QList<QPair<QString, QString>> out;
        QVERIFY(!archivebackup::selectArchiveRooms(
            sampleRooms(), false, { QStringLiteral("!gone:test") }, &out));
    }

    void selectedJoinedRoomIsAccepted()
    {
        QList<QPair<QString, QString>> out;
        QVERIFY(archivebackup::selectArchiveRooms(
            sampleRooms(), false, { QStringLiteral("!room1:test") }, &out));
        QCOMPARE(out.size(), 1);
        QCOMPARE(out.first().first, QStringLiteral("!room1:test"));
        QCOMPARE(out.first().second, QStringLiteral("Room One"));
    }

    void allRoomsWithNoEligibleRoomIsEmpty()
    {
        const QList<RoomInfo> rooms = { makeRoom(QStringLiteral("!space1:test"),
                                                 QStringLiteral("Space One"),
                                                 RoomInfo::Joined, true) };
        QList<QPair<QString, QString>> out;
        QVERIFY(archivebackup::selectArchiveRooms(rooms, true, {}, &out));
        QVERIFY(out.isEmpty());
    }
};

QTEST_MAIN(ArchiveRoomScopeTest)
#include "ArchiveRoomScopeTest.moc"
