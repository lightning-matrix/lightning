
#include "matrix/MockMatrixClient.h"
#include "models/MentionSuggestionModel.h"

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <memory>

namespace {

// A mock whose member requests are fully test-driven: the test controls the
// op id, the delivered snapshot, and the membership-change / logout signals.
class MemberMock : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 requestRoomMembers(const QString &roomId) override
    {
        ++m_requestCount;
        m_lastRoomId = roomId;
        return ++m_op;
    }

    quint64 requestRoomRoster(const QString &) override
    {
        ++m_rosterRequests;
        return m_rosterOp = ++m_op;
    }

    void deliver(quint64 op, const QString &roomId,
                 const QVariantList &members, bool ok = true, bool cut = false)
    {
        QVariantMap snapshot;
        snapshot.insert(QStringLiteral("cut"), cut);
        snapshot.insert(QStringLiteral("ok"), ok);
        snapshot.insert(QStringLiteral("members"), members);
        Q_EMIT roomMembersReceived(op, roomId, snapshot);
    }
    void deliverWithPermission(quint64 op, const QString &roomId,
                               bool canNotifyRoom)
    {
        QVariantMap snapshot;
        snapshot.insert(QStringLiteral("ok"), true);
        snapshot.insert(QStringLiteral("members"), QVariantList{});
        snapshot.insert(QStringLiteral("canNotifyRoom"), canNotifyRoom);
        Q_EMIT roomMembersReceived(op, roomId, snapshot);
    }
    void emitMembersChanged(const QString &roomId)
    {
        Q_EMIT roomMemberEventSeen(roomId);
    }
    void emitLoggedOut() { Q_EMIT loggedOut(); }

    quint64 m_op = 0;
    quint64 m_rosterOp = 0;
    int m_rosterRequests = 0;
    int m_requestCount = 0;
    QString m_lastRoomId;
};

QVariantMap member(const QString &userId, const QString &name,
                   bool isOwn = false, bool ambiguous = false,
                   const QString &membership = QStringLiteral("join"))
{
    QVariantMap m;
    m.insert(QStringLiteral("userId"), userId);
    m.insert(QStringLiteral("displayName"), name);
    m.insert(QStringLiteral("avatarUrl"), QString());
    m.insert(QStringLiteral("membership"), membership);
    m.insert(QStringLiteral("ambiguous"), ambiguous);
    m.insert(QStringLiteral("isOwn"), isOwn);
    return m;
}

}

class MentionSuggestionModelTest : public QObject
{
    Q_OBJECT

private slots:
    void matchScorePolicy()
    {
        QVERIFY(MentionSuggestionModel::matchScore(
                    QString(), QStringLiteral("Alice"), QStringLiteral("@a:hs"))
                >= 0);
        QVERIFY(MentionSuggestionModel::matchScore(
                    QStringLiteral("zzz"), QStringLiteral("Alice"),
                    QStringLiteral("@a:hs"))
                < 0);
        QVERIFY(MentionSuggestionModel::matchScore(
                    QStringLiteral("al"), QStringLiteral("Alice"),
                    QStringLiteral("@alice:hs"))
                > MentionSuggestionModel::matchScore(
                    QStringLiteral("ice"), QStringLiteral("Alice"),
                    QStringLiteral("@alice:hs")));
        QVERIFY(MentionSuggestionModel::matchScore(
                    QStringLiteral("alice"), QStringLiteral("Zoe"),
                    QStringLiteral("@alice:hs"))
                >= 0);
    }

    void requestsOnActivationAndFiltersRanks()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);

        model.setRoomId(QStringLiteral("!r:hs"));
        model.setRoomMentionAllowed(false);
        QCOMPARE(mock.m_requestCount, 1);
        QCOMPARE(mock.m_lastRoomId, QStringLiteral("!r:hs"));

        mock.deliver(mock.m_op, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@alice:hs"),
                              QStringLiteral("Alice")),
                       member(QStringLiteral("@bob:hs"), QStringLiteral("Bob")),
                       member(QStringLiteral("@carol:hs"),
                              QStringLiteral("Carol Bobson")) });
        QCOMPARE(model.count(), 3);

        model.setQuery(QStringLiteral("bob"));
        QCOMPARE(model.count(), 2);
        QCOMPARE(model.get(0).value(QStringLiteral("userId")).toString(),
                 QStringLiteral("@bob:hs"));
    }

    void excludesOwnUser()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);
        model.setRoomId(QStringLiteral("!r:hs"));
        model.setRoomMentionAllowed(false);
        mock.deliver(mock.m_op, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@me:hs"), QStringLiteral("Me"),
true),
                       member(QStringLiteral("@bob:hs"),
                              QStringLiteral("Bob")) });
        QCOMPARE(model.count(), 1);
        QCOMPARE(model.get(0).value(QStringLiteral("userId")).toString(),
                 QStringLiteral("@bob:hs"));
    }

    // The snapshot carries banned members and the filter is an allow-list:
    // only joined/invited (either spelling) are suggestable; banned and
    // unknown labels fail closed.
    void excludesBannedAndUnknownMemberships()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);
        model.setRoomId(QStringLiteral("!r:hs"));
        model.setRoomMentionAllowed(false);
        mock.deliver(mock.m_op, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@bob:hs"),
                              QStringLiteral("Bob")),
                       member(QStringLiteral("@inv:hs"),
                              QStringLiteral("Invitee"),
false,false,
                              QStringLiteral("invited")),
                       member(QStringLiteral("@troll:hs"),
                              QStringLiteral("Troll"),
false,false,
                              QStringLiteral("banned")),
                       member(QStringLiteral("@odd:hs"),
                              QStringLiteral("Odd"),
false,false,
                              QStringLiteral("knock")) });
        QCOMPARE(model.count(), 2);
        QStringList ids;
        for (int i = 0; i < model.count(); ++i)
            ids.append(model.get(i).value(QStringLiteral("userId")).toString());
        std::sort(ids.begin(), ids.end());
        QCOMPARE(ids, (QStringList{ QStringLiteral("@bob:hs"),
                                    QStringLiteral("@inv:hs") }));
    }

    void dedupsByMxid()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);
        model.setRoomId(QStringLiteral("!r:hs"));
        model.setRoomMentionAllowed(false);
        mock.deliver(mock.m_op, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@bob:hs"), QStringLiteral("Bob")),
                       member(QStringLiteral("@bob:hs"),
                              QStringLiteral("Bob")) });
        QCOMPARE(model.count(), 1);
    }

    void rejectsStaleOpId()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);

        model.setRoomId(QStringLiteral("!r1:hs"));
        model.setRoomMentionAllowed(false);
        const quint64 op1 = mock.m_op;
        model.setRoomId(QStringLiteral("!r2:hs"));
        // Re-asserted after every switch: a room change puts the @room
        // permission back to UNKNOWN (offered) on purpose, so that one room's
        // "no" cannot follow the user into the next.
        model.setRoomMentionAllowed(false);
        const quint64 op2 = mock.m_op;

        mock.deliver(op1, QStringLiteral("!r1:hs"),
                     { member(QStringLiteral("@x:hs"), QStringLiteral("X")) });
        QCOMPARE(model.count(), 0);

        mock.deliver(op2, QStringLiteral("!r2:hs"),
                     { member(QStringLiteral("@y:hs"), QStringLiteral("Y")) });
        QCOMPARE(model.count(), 1);
    }

    void clearsOnRoomSwitchAndLogout()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);

        model.setRoomId(QStringLiteral("!r:hs"));
        model.setRoomMentionAllowed(false);
        mock.deliver(mock.m_op, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@a:hs"), QStringLiteral("A")) });
        QCOMPARE(model.count(), 1);

        model.setRoomId(QStringLiteral("!other:hs"));
        model.setRoomMentionAllowed(false);
        QCOMPARE(model.count(), 0);

        mock.deliver(mock.m_op, QStringLiteral("!other:hs"),
                     { member(QStringLiteral("@b:hs"), QStringLiteral("B")) });
        QCOMPARE(model.count(), 1);

        mock.emitLoggedOut();
        QCOMPARE(model.count(), 0);
        QVERIFY(model.roomId().isEmpty());
    }

    void reRequestsOnMembersChanged()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);

        model.setRoomId(QStringLiteral("!r:hs"));
        model.setRoomMentionAllowed(false);
        mock.deliver(mock.m_op, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@a:hs"), QStringLiteral("A")) });
        const int before = mock.m_requestCount;

        mock.emitMembersChanged(QStringLiteral("!r:hs"));
        QCOMPARE(mock.m_requestCount, before + 1);

        mock.emitMembersChanged(QStringLiteral("!elsewhere:hs"));
        QCOMPARE(mock.m_requestCount, before + 1);
    }

    void aMembershipPokeDuringARequestIsRequestedAfterIt()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);
        model.setRoomId(QStringLiteral("!r:hs"));
        model.setRoomMentionAllowed(false);
        QCOMPARE(mock.m_requestCount, 1);
        const quint64 inFlight = mock.m_op;

        mock.emitMembersChanged(QStringLiteral("!r:hs"));
        QCOMPARE(mock.m_requestCount, 1);

        mock.deliver(inFlight, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@gone:hs"), QStringLiteral("Gone")) });
        QTRY_COMPARE(mock.m_requestCount, 2);

        model.setQuery(QStringLiteral("Gone"));
        mock.deliver(mock.m_op, QStringLiteral("!r:hs"),
                     { member(QStringLiteral("@gone:hs"), QStringLiteral("Gone"),
                              false, false, QStringLiteral("other")) });
        QCOMPARE(model.rowCount(QModelIndex()), 0);
        QCoreApplication::processEvents();
        QCOMPARE(mock.m_requestCount, 2);
    }

    void theRosterSnapshotDecidesWhetherRoomIsOffered()
    {
        MemberMock client;
        MentionSuggestionModel model;
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!r:example.org"));
        model.setQuery(QStringLiteral("room"));

        // Silence: offered. This is the mock/non-Rust case and the load
        // window, and it must not read as a refusal.
        client.deliver(client.m_op, QStringLiteral("!r:example.org"), {});
        QVERIFY(model.roomMentionAllowed());
        QCOMPARE(model.rowCount(QModelIndex()), 1);

        model.setRoomId(QStringLiteral("!s:example.org"));
        model.setQuery(QStringLiteral("room"));
        client.deliverWithPermission(client.m_op,
                                     QStringLiteral("!s:example.org"), false);
        QVERIFY(!model.roomMentionAllowed());
        QCOMPARE(model.rowCount(QModelIndex()), 0);

        model.setRoomId(QStringLiteral("!t:example.org"));
        model.setQuery(QStringLiteral("room"));
        QVERIFY(model.roomMentionAllowed());

        client.deliverWithPermission(client.m_op,
                                     QStringLiteral("!t:example.org"), true);
        QVERIFY(model.roomMentionAllowed());
        QCOMPARE(model.rowCount(QModelIndex()), 1);
    }

    void bigRoomQueriesStayCheapAndSkipUnchangedReset()
    {
        MemberMock mock;
        MentionSuggestionModel model;
        model.setClient(&mock);
        model.setRoomId(QStringLiteral("!big:hs"));
        model.setRoomMentionAllowed(false);

        QVariantList members;
        members.reserve(12000);
        for (int i = 0; i < 12000; ++i) {
            members.append(member(
                QStringLiteral("@user%1:hs").arg(i),
                QStringLiteral("User Number %1").arg(i)));
        }
        members.append(member(QStringLiteral("@alice:hs"),
                              QStringLiteral("Alice Example")));
        mock.deliver(mock.m_op, QStringLiteral("!big:hs"), members);
        QVERIFY(model.membersLoaded());

        QElapsedTimer timer;
        timer.start();
        const QStringList queries = {
            QStringLiteral("a"), QStringLiteral("al"),
            QStringLiteral("ali"), QStringLiteral("alic"),
            QStringLiteral("alice"), QStringLiteral("user1"),
            QStringLiteral("user12"), QStringLiteral("zzz"),
        };
        for (const QString &query : queries) {
            model.setQuery(query);
            QCoreApplication::processEvents();
        }
        const qint64 elapsed = timer.elapsed();
        qInfo() << "mention big-room queries ms=" << elapsed
                << "members=12000";
        QVERIFY2(elapsed < 2000,
                 qPrintable(QStringLiteral("%1 ms for 8 queries over "
                                           "12000 members")
                                .arg(elapsed)));
        model.setQuery(QStringLiteral("alice"));
        QCOMPARE(model.count(), 1);
        QCOMPARE(model.get(0).value(QStringLiteral("userId")).toString(),
                 QStringLiteral("@alice:hs"));
        QSignalSpy resets(&model,
                          &QAbstractItemModel::modelAboutToBeReset);
        // Same trimmed query, same results: no reset, so the popup list
        // keeps its delegates instead of tearing them down per keystroke.
        model.setQuery(QStringLiteral("alice "));
        QCOMPARE(resets.count(), 0);
        model.setQuery(QStringLiteral("user1"));
        QCOMPARE(resets.count(), 1);
        QVERIFY(model.count() > 1);
    }

    void aLargeRoomIsSearchedInFull()
    {
        const QString room = QStringLiteral("!large:hs");
        MemberMock client;
        MentionSuggestionModel model;
        model.setClient(&client);
        model.setPersonalNames([](const QString &id) {
            return id == QLatin1String("@u40001:hs") ? QStringLiteral("Grandma") : QString();
        });
        model.setRoomId(room);
        client.deliver(client.m_op, room,
                       { member(QStringLiteral("@near:hs"), QStringLiteral("Near")) },
                       true, true);
        QCOMPARE(client.m_rosterRequests, 0);

        model.setQuery(QStringLiteral("quite far"));
        QCOMPARE(client.m_rosterRequests, 1);
        QCOMPARE(model.count(), 0);

        auto roster = std::make_shared<matrix::MemberRoster>();
        for (int i = 0; i < 50000; ++i) {
            matrix::RosterMember row;
            row.userId = QStringLiteral("@u%1:hs").arg(i);
            row.displayName = i == 49999 ? QStringLiteral("Quite Far")
                                         : QStringLiteral("Person %1").arg(i);
            row.state = i == 7 ? matrix::RosterMember::Banned : matrix::RosterMember::Joined;
            row.powerLevel = i == 49999 ? 50 : 0;
            row.powerKnown = true;
            row.own = i == 9;
            roster->members.append(row);
        }
        matrix::sortRoster(roster->members);
        Q_EMIT client.roomRosterReceived(client.m_rosterOp, QStringLiteral("!other:hs"), roster);
        Q_EMIT client.roomRosterReceived(client.m_rosterOp, room, roster);
        QTRY_COMPARE(model.count(), 1);
        QCOMPARE(model.get(0).value(QStringLiteral("userId")).toString(),
                 QStringLiteral("@u49999:hs"));
        QCOMPARE(model.get(0).value(QStringLiteral("role")).toString(),
                 QStringLiteral("moderator"));

        // Somebody joining refreshes the first members; the match stays put.
        client.emitMembersChanged(room);
        QTRY_VERIFY(client.m_op > client.m_rosterOp);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        client.deliver(client.m_op, room,
                       { member(QStringLiteral("@near:hs"), QStringLiteral("Near")),
                         member(QStringLiteral("@new:hs"), QStringLiteral("Newcomer")) },
                       true, true);
        QCOMPARE(resets.count(), 0);
        QCOMPARE(model.count(), 1);

        // Only a few best matches come back, however many there are.
        model.setQuery(QStringLiteral("person"));
        QTRY_COMPARE(model.count(), 8);
        // A personal name finds the person; the inserted name stays public.
        model.setQuery(QStringLiteral("grandma"));
        QTRY_COMPARE(model.count(), 1);
        QCOMPARE(model.get(0).value(QStringLiteral("displayName")).toString(),
                 QStringLiteral("Person 40001"));
        // Banned people and the own account are never offered.
        model.setQuery(QStringLiteral("@u9:hs"));
        QTest::qWait(300);
        QCOMPARE(model.count(), 0);
        model.setQuery(QStringLiteral("@u7:hs"));
        QTest::qWait(300);
        QCOMPARE(model.count(), 0);

        // The next room starts without the last one's people.
        const int asked = client.m_rosterRequests;
        model.setRoomId(QStringLiteral("!next:hs"));
        QCOMPARE(model.count(), 0);
        QCOMPARE(client.m_rosterRequests, asked);
    }
};

QTEST_MAIN(MentionSuggestionModelTest)
#include "MentionSuggestionModelTest.moc"
