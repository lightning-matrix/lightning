#include "models/RoomPickerModel.h"

#include <QAbstractListModel>
#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

struct Room {
    QString id;
    QString name;
    bool isSpace = false;
    QString membership = QStringLiteral("joined");
    QString directUserId = {};
    bool isDirect = false;
};

class RoomSource final : public QAbstractListModel
{
public:
    enum Role {
        RoomIdRole = Qt::UserRole + 1,
        NameRole,
        IsSpaceRole,
        MembershipRole,
        DirectUserIdRole,
        IsDirectRole,
    };

    QList<Room> rooms;

    int rowCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : int(rooms.size());
    }

    QVariant data(const QModelIndex &index, int role) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= rooms.size())
            return {};
        const Room &room = rooms.at(index.row());
        switch (role) {
        case RoomIdRole:
            return room.id;
        case NameRole:
            return room.name;
        case IsSpaceRole:
            return room.isSpace;
        case MembershipRole:
            return room.membership;
        case DirectUserIdRole:
            return room.directUserId;
        case IsDirectRole:
            return room.isDirect;
        }
        return {};
    }

    QHash<int, QByteArray> roleNames() const override
    {
        return {
            { RoomIdRole, "roomId" },
            { NameRole, "name" },
            { IsSpaceRole, "isSpace" },
            { MembershipRole, "membership" },
            { DirectUserIdRole, "directUserId" },
            { IsDirectRole, "isDirect" },
        };
    }

    void setMembership(int row, const QString &membership)
    {
        rooms[row].membership = membership;
        Q_EMIT dataChanged(index(row), index(row), { MembershipRole });
    }

    void setName(int row, const QString &name)
    {
        rooms[row].name = name;
        Q_EMIT dataChanged(index(row), index(row), { NameRole });
    }
};

QStringList ids(const RoomPickerModel &model)
{
    QStringList out;
    for (int row = 0; row < model.rowCount(); ++row)
        out << model.index(row, 0).data(RoomSource::RoomIdRole).toString();
    return out;
}

}

class RoomPickerModelTest : public QObject
{
    Q_OBJECT

private slots:
    void offersJoinedRoomsOnly()
    {
        RoomSource source;
        source.rooms = {
            { QStringLiteral("!joined:x"), QStringLiteral("Joined") },
            { QStringLiteral("!invited:x"), QStringLiteral("Invited"), false,
              QStringLiteral("invited") },
            { QStringLiteral("!space:x"), QStringLiteral("Space"), true },
            { QStringLiteral("!left:x"), QStringLiteral("Left"), false,
              QStringLiteral("leave") },
        };
        RoomPickerModel model;
        model.setSourceModel(&source);

        QCOMPARE(ids(model), QStringList { QStringLiteral("!joined:x") });
    }

    void queryFiltersOnNameCaseInsensitively()
    {
        RoomSource source;
        source.rooms = {
            { QStringLiteral("!a:x"), QStringLiteral("Photography Club") },
            { QStringLiteral("!b:x"), QStringLiteral("Backend Guild") },
        };
        RoomPickerModel model;
        model.setSourceModel(&source);

        model.setQuery(QStringLiteral("  PHOTO  "));
        QCOMPARE(ids(model), QStringList { QStringLiteral("!a:x") });

        model.setQuery(QStringLiteral("guild"));
        QCOMPARE(ids(model), QStringList { QStringLiteral("!b:x") });

        model.setQuery(QString());
        QCOMPARE(model.rowCount(), 2);
    }

    void searchMatchesFoldedTermsInAnyOrder()
    {
        RoomSource source;
        source.rooms = {
            {QStringLiteral("!a:x"), QStringLiteral("Café Readers")},
            {QStringLiteral("!b:x"), QStringLiteral("Café Owners")},
        };
        RoomPickerModel model;
        model.setSourceModel(&source);
        model.setQuery(QStringLiteral("read cafe"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.roomIdAt(0), QStringLiteral("!a:x"));
        QVERIFY(model.roomIdAt(1).isEmpty());
        QVERIFY(model.canForwardTo(QStringLiteral("!b:x")));
        source.setMembership(0, QStringLiteral("leave"));
        QVERIFY(!model.canForwardTo(QStringLiteral("!a:x")));
        QVERIFY(model.roomIdAt(0).isEmpty());
    }

    void onlyAQueryWrittenAsARoomIdMatchesOne()
    {
        RoomSource source;
        source.rooms = {
            { QStringLiteral("!Nameless:x"), QString() },
            { QStringLiteral("!named:x"), QStringLiteral("Other") },
            { QStringLiteral("!b:x"), QStringLiteral("!Name tags") },
        };
        RoomPickerModel model;
        model.setSourceModel(&source);

        model.setQuery(QStringLiteral("nameless"));
        QCOMPARE(model.rowCount(), 0);
        model.setQuery(QStringLiteral(" !nameless"));
        QCOMPARE(ids(model), QStringList { QStringLiteral("!Nameless:x") });
        model.setQuery(QStringLiteral("!name"));
        QCOMPARE(model.rowCount(), 3);
        model.setQuery(QStringLiteral("!"));
        QCOMPARE(ids(model), QStringList { QStringLiteral("!b:x") });
    }

    void aDirectChatIsFoundByThePersonItShows()
    {
        RoomSource source;
        source.rooms = {
            { QStringLiteral("!a:x"), QStringLiteral("Bob"), false,
              QStringLiteral("joined"), QStringLiteral("@robert:example"), true },
            { QStringLiteral("!b:x"), QStringLiteral("Team"), false,
              QStringLiteral("joined"), QStringLiteral("@robert:example"), false },
        };
        RoomPickerModel model;
        model.setSourceModel(&source);
        model.setQuery(QStringLiteral("@robert"));
        QCOMPARE(ids(model), QStringList { QStringLiteral("!a:x") });
        model.setQuery(QStringLiteral("bob robert"));
        QCOMPARE(ids(model), QStringList { QStringLiteral("!a:x") });
    }

    void changedRowsAreRemovedAndReinserted()
    {
        RoomSource source;
        source.rooms = {
            { QStringLiteral("!a:x"), QStringLiteral("Alpha") },
            { QStringLiteral("!b:x"), QStringLiteral("Beta") },
        };
        RoomPickerModel model;
        model.setSourceModel(&source);
        QCOMPARE(model.rowCount(), 2);

        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);

        source.setMembership(0, QStringLiteral("invited"));
        QCOMPARE(removed.count(), 1);
        QCOMPARE(ids(model), QStringList { QStringLiteral("!b:x") });

        source.setMembership(0, QStringLiteral("joined"));
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(ids(model), QStringList({ QStringLiteral("!a:x"),
                                           QStringLiteral("!b:x") }));

        // A dataChanged on a name decides query membership the same way.
        model.setQuery(QStringLiteral("gam"));
        QCOMPARE(model.rowCount(), 0);
        source.setName(1, QStringLiteral("Gamma"));
        QCOMPARE(inserted.count(), 2);
        QCOMPARE(ids(model), QStringList { QStringLiteral("!b:x") });
    }

    void namesakesAreJoinedRoomsAndFollowARename()
    {
        RoomSource source;
        source.rooms = {
            { QStringLiteral("!a:x"), QStringLiteral("Café") },
            { QStringLiteral("!b:x"), QStringLiteral(" cafe ") },
            { QStringLiteral("!c:x"), QStringLiteral("Cafe"), false,
              QStringLiteral("invited") },
            { QStringLiteral("!d:x"), QStringLiteral("Other") },
        };
        RoomPickerModel model;
        model.setSourceModel(&source);
        model.setQuery(QStringLiteral("other"));

        QCOMPARE(model.roomsNamedLike(QStringLiteral("!a:x")),
                 QStringList { QStringLiteral("!b:x") });
        QVERIFY(model.roomsNamedLike(QStringLiteral("!c:x")).isEmpty());
        QVERIFY(model.roomsNamedLike(QStringLiteral("!d:x")).isEmpty());
        QTRY_COMPARE(model.revision(), 1);

        source.setName(1, QStringLiteral("Bistro"));
        source.setName(3, QStringLiteral("cafe"));
        QCOMPARE(model.roomsNamedLike(QStringLiteral("!a:x")),
                 QStringList { QStringLiteral("!d:x") });
        QTRY_COMPARE(model.revision(), 2);
    }

    void aRoomIsDescribedWhileTheQueryHidesIt()
    {
        RoomSource source;
        source.rooms = {
            { QStringLiteral("!a:x"), QStringLiteral("Alpha") },
            { QStringLiteral("!b:x"), QStringLiteral("Beta") },
        };
        RoomPickerModel model;
        model.setSourceModel(&source);
        model.setQuery(QStringLiteral("beta"));

        const QVariantMap room = model.room(QStringLiteral("!a:x"));
        QCOMPARE(room.value(QStringLiteral("roomId")).toString(), QStringLiteral("!a:x"));
        QCOMPARE(room.value(QStringLiteral("name")).toString(), QStringLiteral("Alpha"));
        source.setMembership(0, QStringLiteral("left"));
        QVERIFY(model.room(QStringLiteral("!a:x")).isEmpty());
    }

    void forwardsTheSourceRoleNames()
    {
        RoomSource source;
        RoomPickerModel model;
        model.setSourceModel(&source);

        const QHash<int, QByteArray> roles = model.roleNames();
        QCOMPARE(roles.value(RoomSource::RoomIdRole), QByteArray("roomId"));
        QCOMPARE(roles.value(RoomSource::NameRole), QByteArray("name"));
        QCOMPARE(roles.value(RoomSource::IsSpaceRole), QByteArray("isSpace"));
        QCOMPARE(roles.value(RoomSource::MembershipRole), QByteArray("membership"));
    }
};

QTEST_GUILESS_MAIN(RoomPickerModelTest)
#include "RoomPickerModelTest.moc"
