#include "models/MemberListModel.h"

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <memory>

using matrix::MemberRoster;
using matrix::MemberRosterPtr;
using matrix::RosterMember;

namespace {

RosterMember person(const QString &name, qlonglong level = 0,
                    RosterMember::State state = RosterMember::Joined, qint64 joined = 0)
{
    RosterMember member;
    member.userId = QStringLiteral("@%1:hs").arg(name);
    member.displayName = name;
    member.powerLevel = level;
    member.powerKnown = true;
    member.state = state;
    member.joinedAtMs = joined;
    return member;
}

MemberRosterPtr roster(QList<RosterMember> members)
{
    auto out = std::make_shared<MemberRoster>();
    matrix::sortRoster(members);
    out->members = std::move(members);
    return out;
}

MemberRosterPtr crowd(int count, int leaveOut = -1)
{
    QList<RosterMember> members;
    members.reserve(count);
    for (int i = 0; i < count; ++i) {
        if (i != leaveOut)
            members.append(person(QStringLiteral("user%1").arg(i, 6, 10, QLatin1Char('0')),
                                  i == 0 ? 100 : 0));
    }
    return roster(std::move(members));
}

QStringList names(const MemberListModel &model)
{
    QStringList out;
    for (int row = 0; row < model.rowCount(); ++row) {
        const QVariantMap entry =
            model.data(model.index(row), MemberListModel::EntryRole).toMap();
        out.append(entry.value(QStringLiteral("kind")).toString() == QLatin1String("header")
                       ? QStringLiteral("#%1x%2").arg(entry.value(QStringLiteral("level")).toString(),
                                                      entry.value(QStringLiteral("count")).toString())
                       : entry.value(QStringLiteral("displayName")).toString());
    }
    return out;
}

}

class MemberListModelTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void groupsByRoleAndSortsWithin()
    {
        MemberListModel model(true);
        model.setRoster(roster({ person(QStringLiteral("zoe")), person(QStringLiteral("Adam")),
                                 person(QStringLiteral("mod"), 50),
                                 person(QStringLiteral("guest"), 0, RosterMember::Invited),
                                 person(QStringLiteral("spam"), 0, RosterMember::Banned) }),
                        {}, 0);
        QCOMPARE(names(model), (QStringList{ "#50x1", "mod", "#0x2", "Adam", "zoe" }));
        model.setMembership(QStringLiteral("banned"));
        QCOMPARE(names(model), (QStringList{ "#0x1", "spam" }));
        model.setMembership(QString());
        QCOMPARE(names(model),
                 (QStringList{ "#50x1", "mod", "#0x4", "Adam", "zoe", "guest", "spam" }));
        model.setOrder(QStringLiteral("name"));
        QCOMPARE(names(model),
                 (QStringList{ "#50x1", "mod", "#0x4", "Adam", "guest", "spam", "zoe" }));
    }

    void ordersByJoinDateWithUnknownDatesLast()
    {
        MemberListModel model(true);
        model.setRoster(roster({ person(QStringLiteral("b"), 0, RosterMember::Joined, 2),
                                 person(QStringLiteral("z")),
                                 person(QStringLiteral("c"), 0, RosterMember::Joined, 3),
                                 person(QStringLiteral("a"), 0, RosterMember::Joined, 2) }),
                        {}, 0);
        model.setOrder(QStringLiteral("newest"));
        QCOMPARE(names(model), (QStringList{ "c", "a", "b", "z" }));
        model.setOrder(QStringLiteral("oldest"));
        QCOMPARE(names(model), (QStringList{ "a", "b", "c", "z" }));
    }

    void findsByNamePersonalNameAndId()
    {
        MemberListModel model(false);
        model.setRoster(roster({ person(QStringLiteral("Carol")), person(QStringLiteral("dave")) }),
                        { { QStringLiteral("@dave:hs"), QStringLiteral("Uncle") } }, 0);
        model.setNeedle(QStringLiteral(" CAR "));
        QCOMPARE(names(model), QStringList{ "Carol" });
        model.setNeedle(QStringLiteral("uncle"));
        // Found by the reader's own name; the row keeps the public one.
        QCOMPARE(names(model), QStringList{ "dave" });
        model.setNeedle(QStringLiteral("@dave:"));
        QCOMPARE(names(model), QStringList{ "dave" });
        model.setNeedle(QStringLiteral("nobody"));
        QCOMPARE(model.count(), 0);
        model.setNeedle(QString());
        QCOMPARE(names(model), (QStringList{ "Carol", "dave" }));
    }

    void aMemberWithoutALevelHasTheRoomsDefault()
    {
        RosterMember plain = person(QStringLiteral("plain"));
        plain.powerKnown = false;
        MemberListModel model(true);
        const MemberRosterPtr people = roster({ plain });
        model.setRoster(people, {}, 25);
        QCOMPARE(names(model), (QStringList{ "#25x1", "plain" }));
        model.setRoster(people, {}, 0);
        QCOMPARE(names(model), (QStringList{ "#0x1", "plain" }));
    }

    void aLargeRosterDoesNotBlockTheCaller()
    {
        MemberListModel model(true);
        const MemberRosterPtr everyone = crowd(50000);
        QSignalSpy changed(&model, &MemberListModel::countChanged);
        QElapsedTimer timer;
        timer.start();
        model.setRoster(everyone, {}, 0);
        model.setNeedle(QStringLiteral("user0499"));
        model.setNeedle(QStringLiteral("user04999"));
        QVERIFY2(timer.elapsed() < 100, qPrintable(QString::number(timer.elapsed())));
        QVERIFY(model.searching());
        QTRY_VERIFY(!model.searching());
        QCOMPARE(model.count(), 11);
        QCOMPARE(changed.count(), 1);
        model.setNeedle(QString());
        QTRY_COMPARE(model.count(), 50002);
        // The model holds row numbers, not a second copy of the people.
        QTRY_COMPARE(everyone.use_count(), 3L);
    }

    void aChangeKeepsTheOtherRows()
    {
        MemberListModel model(true);
        model.setRoster(crowd(50000), {}, 0);
        QTRY_COMPARE(model.count(), 50002);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        model.setRoster(crowd(50000, 30000), {}, 0);
        QTRY_COMPARE(model.count(), 50001);
        QCOMPARE(resets.count(), 0);
        QCOMPARE(removed.count(), 1);
        QCOMPARE(removed.first().at(1).toInt(), 30002);
        QCOMPARE(removed.first().at(2).toInt(), 30002);
        QCOMPARE(model.data(model.index(2), MemberListModel::EntryRole).toMap()
                     .value(QStringLiteral("count")).toInt(), 49998);

        model.setNeedle(QStringLiteral("user00000"));
        QTRY_COMPARE(model.count(), 12);
        QCOMPARE(resets.count(), 1);
    }

    void anotherRoomClearsAtOnceAndDropsALateResult()
    {
        MemberListModel model(true);
        model.setRoster(crowd(50000), {}, 0);
        QTRY_COMPARE(model.count(), 50002);
        model.setNeedle(QStringLiteral("user"));
        model.setRoster(nullptr, {}, 0);
        QCOMPARE(model.count(), 0);
        model.setRoster(roster({ person(QStringLiteral("userx")) }), {}, 0);
        QTRY_VERIFY(!model.searching());
        QCOMPARE(names(model), (QStringList{ "#0x1", "userx" }));
    }

    void anInactiveModelCatchesUpWhenShown()
    {
        MemberListModel model(false);
        model.setActive(false);
        model.setRoster(roster({ person(QStringLiteral("a")) }), {}, 0);
        QCOMPARE(model.count(), 0);
        model.setActive(true);
        QCOMPARE(names(model), QStringList{ "a" });
    }

    void readsTheParkedRows()
    {
        const QByteArray lines =
            "[\"@b:hs\",\" Bee\u202e \",\"mxc://hs/b\",\"joined\",9007199254740992,1700000000000,true,true,\"\"]\n"
            "not json\n"
            "[\"@a:hs\",\"\",\"\",\"invited\",0,null,false,false,\"$i\"]\n";
        const MemberRosterPtr people =
            matrix::rosterFromLines(lines, QStringLiteral("@b:hs"), false);
        QCOMPARE(people->members.size(), 2);
        QVERIFY(!people->complete);
        QCOMPARE(people->indexOf(QStringLiteral("@a:hs")), 0);
        QCOMPARE(people->indexOf(QStringLiteral("@b:hs")), 1);
        QCOMPARE(people->indexOf(QStringLiteral("@c:hs")), -1);
        const RosterMember &bee = people->members.at(1);
        QVERIFY(bee.displayName.startsWith(QStringLiteral("Bee")));
        QVERIFY(!bee.displayName.contains(QChar(0x202e)));
        QCOMPARE(bee.powerLevel, qlonglong(1) << 53);
        QCOMPARE(bee.joinedAtMs, 1700000000000LL);
        QVERIFY(bee.own && bee.joinedExact && bee.ambiguous);
        const QVariantMap invited = matrix::rosterRow(people->members.at(0));
        QCOMPARE(invited.value(QStringLiteral("membership")).toString(),
                 QStringLiteral("invited"));
        QCOMPARE(invited.value(QStringLiteral("inviteEventId")).toString(),
                 QStringLiteral("$i"));
    }
};

QTEST_GUILESS_MAIN(MemberListModelTest)
#include "MemberListModelTest.moc"
