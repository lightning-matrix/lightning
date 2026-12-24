#include "crypto/IdentityChangeModel.h"
#include "matrix/MockMatrixClient.h"

#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

const QString kRoom = QStringLiteral("!general:mock.local");
const QString kOtherRoom = QStringLiteral("!devs:mock.local");

class IdentityMock : public MockMatrixClient
{
    Q_OBJECT
public:
    void openView(const QString &roomId, quint64 lifecycle = 1,
                  quint64 generation = 1)
    {
        Q_EMIT roomViewOpened(roomId, lifecycle, generation);
    }
    void closeView(const QString &roomId) { Q_EMIT roomViewClosed(roomId); }
    void deliver(const QVariantMap &event)
    {
        Q_EMIT identityWarningsChanged(event);
    }
    QList<RoomInfo> rooms() const override
    {
        return fixedRooms.isEmpty() ? MockMatrixClient::rooms() : fixedRooms;
    }
    QList<RoomInfo> fixedRooms;
};

QVariantMap warning(const QString &userId, const QString &kind)
{
    QVariantMap entry;
    entry.insert(QStringLiteral("user_id"), userId);
    entry.insert(QStringLiteral("kind"), kind);
    return entry;
}

QVariantMap change(const QString &roomId, quint64 generation, quint64 lifecycle,
                   quint64 revision, const QString &state,
                   const QVariantList &warnings, const QStringList &removed = {},
                   const QString &category = {})
{
    QVariantMap event;
    event.insert(QStringLiteral("room_id"), roomId);
    event.insert(QStringLiteral("view_generation"), generation);
    event.insert(QStringLiteral("lifecycle"), lifecycle);
    event.insert(QStringLiteral("revision"), revision);
    event.insert(QStringLiteral("state"), state);
    event.insert(QStringLiteral("complete"), state == QLatin1String("ready"));
    event.insert(QStringLiteral("warnings"), warnings);
    event.insert(QStringLiteral("added"), QVariantList{});
    event.insert(QStringLiteral("removed"), removed);
    if (!category.isEmpty())
        event.insert(QStringLiteral("category"), category);
    return event;
}

}

class IdentityChangeModelTest : public QObject
{
    Q_OBJECT

private slots:
    void emptyReadyIsDistinctFromLoading();
    void updateBeforeTheInitialSnapshotIsIgnored();
    void failedIsDistinctAndCarriesOnlyACategory();
    void orderedRevisionsApplyAndDuplicatesAreIgnored();
    void staleViewGenerationAndLifecycleAreIgnored();
    void removalStatesNeverBecomeTrustedWarnings();
    void duplicateVisibleViewsShareTheRoomRecord();
    void sameRoomReopenRejectsTheOldSnapshotBeforeTheNewOne();
    void lifecycleRolloverNotifiesEveryLoadedRoom();
    void retiringOneViewLeavesTheRetainedRoomAlone();
    void accountResetDropsOldWarningsUntilTheRoomReopens();
    void warningsCarryOnlySafeDisplayFieldsForThatRoom();
    void pendingActionClearsOnFailureOutcome();
    void aLargeRoomAnnouncesOnlyVerifiedPeopleAndContacts();

private:
    static int state(const IdentityChangeModel &model, const QString &roomId)
    {
        return model.loadState(roomId);
    }
};

void IdentityChangeModelTest::emptyReadyIsDistinctFromLoading()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);

    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Idle));
    model.roomViewOpened(kRoom, 1, 1);
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Loading));
    QCOMPARE(model.warningCount(kRoom), 0);

    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"), {}));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 0);
    QVERIFY(model.warnings(kRoom).isEmpty());
}

void IdentityChangeModelTest::updateBeforeTheInitialSnapshotIsIgnored()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 1, 1);

    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("update"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Loading));
    QCOMPARE(model.warningCount(kRoom), 0);

    client.deliver(change(kRoom, 1, 1, 2, QStringLiteral("ready"), {}));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 0);
}

void IdentityChangeModelTest::failedIsDistinctAndCarriesOnlyACategory()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 1, 1);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);

    client.deliver(change(kRoom, 1, 1, 2, QStringLiteral("failed"), {},
                          {}, QStringLiteral("subscribe_failed")));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Failed));
    QCOMPARE(model.warningCount(kRoom), 0);
    QCOMPARE(model.failureCategory(kRoom), QStringLiteral("subscribe_failed"));

    client.deliver(change(kRoom, 1, 1, 3, QStringLiteral("failed"), {},
                          {}, QStringLiteral("raw SDK text must not surface")));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Failed));
    QVERIFY(model.failureCategory(kRoom).isEmpty());
}

void IdentityChangeModelTest::orderedRevisionsApplyAndDuplicatesAreIgnored()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 1, 2);
    client.deliver(change(kRoom, 2, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));

    QSignalSpy spy(&model, &IdentityChangeModel::warningsChanged);
    client.deliver(change(kRoom, 2, 1, 2, QStringLiteral("update"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation")),
                           warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("verification_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 2);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@carol:mock.local")),
             QStringLiteral("verification_violation"));
    QCOMPARE(spy.count(), 1);

    client.deliver(change(kRoom, 2, 1, 2, QStringLiteral("update"),
                          {warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    client.deliver(change(kRoom, 2, 1, 1, QStringLiteral("update"), {}));
    QCOMPARE(model.warningCount(kRoom), 2);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@bob:mock.local")),
             QStringLiteral("pin_violation"));
    QCOMPARE(spy.count(), 1);
}

void IdentityChangeModelTest::staleViewGenerationAndLifecycleAreIgnored()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 4, 5);
    client.deliver(change(kRoom, 5, 4, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));

    client.deliver(change(kRoom, 4, 4, 2, QStringLiteral("update"),
                          {warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@bob:mock.local")),
             QStringLiteral("pin_violation"));

    client.deliver(change(kRoom, 5, 3, 2, QStringLiteral("update"),
                          {warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@carol:mock.local")),
             QString());

    model.roomViewOpened(kRoom, 4, 6);
    client.deliver(change(kRoom, 6, 4, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("verification_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@bob:mock.local")),
             QString());
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@carol:mock.local")),
             QStringLiteral("verification_violation"));
}

void IdentityChangeModelTest::removalStatesNeverBecomeTrustedWarnings()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 1, 1);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);

    client.deliver(change(kRoom, 1, 1, 2, QStringLiteral("update"), {},
                          {QStringLiteral("@bob:mock.local")}));
    QCOMPARE(model.warningCount(kRoom), 0);
    QVERIFY(model.warningKind(kRoom, QStringLiteral("@bob:mock.local")).isEmpty());
    QVERIFY(model.warnings(kRoom).isEmpty());

    client.deliver(change(kRoom, 1, 1, 3, QStringLiteral("update"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pinned"))}));
    client.deliver(change(kRoom, 1, 1, 4, QStringLiteral("update"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("verified"))}));
    QCOMPARE(model.warningCount(kRoom), 0);
    QVERIFY(model.warnings(kRoom).isEmpty());
}

void IdentityChangeModelTest::duplicateVisibleViewsShareTheRoomRecord()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);

    QSignalSpy ready(&client, &MatrixClient::identityWarningsChanged);
    QVERIFY(client.openRoomView(kRoom));
    QCOMPARE(ready.count(), 1);
    const quint64 generation = static_cast<quint64>(
        ready.first().first().toMap()
            .value(QStringLiteral("view_generation"))
            .toDouble());
    QVERIFY(generation > 0);

    QVERIFY(client.openRoomView(kRoom));
    QCOMPARE(ready.count(), 1);
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));

    client.deliver(change(kRoom, generation, 1, 2, QStringLiteral("update"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);

    client.closeRoomView(kRoom);
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 1);

    client.closeRoomView(kRoom);
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Idle));
    QCOMPARE(model.warningCount(kRoom), 0);

    QVERIFY(client.openRoomView(kRoom));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 0);
}

void IdentityChangeModelTest::sameRoomReopenRejectsTheOldSnapshotBeforeTheNewOne()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);

    client.openView(kRoom, 1, 4);
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Loading));
    QCOMPARE(model.warningCount(kRoom), 0);

    client.closeView(kRoom);
    client.openView(kRoom, 1, 5);
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Loading));

    client.deliver(change(kRoom, 4, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    client.deliver(change(kRoom, 4, 1, 2, QStringLiteral("update"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    client.deliver(change(kRoom, 4, 1, 3, QStringLiteral("failed"), {},
                          {}, QStringLiteral("subscribe_failed")));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Loading));
    QCOMPARE(model.warningCount(kRoom), 0);
    QVERIFY(model.failureCategory(kRoom).isEmpty());

    client.deliver(change(kRoom, 5, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("verification_violation"))}));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@carol:mock.local")),
             QStringLiteral("verification_violation"));
}

void IdentityChangeModelTest::lifecycleRolloverNotifiesEveryLoadedRoom()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    client.openView(kRoom, 1, 1);
    client.openView(kOtherRoom, 1, 2);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    client.deliver(change(kOtherRoom, 2, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("verification_violation"))}));

    QSignalSpy spy(&model, &IdentityChangeModel::warningsChanged);
    client.openView(kRoom, 2, 3);

    QStringList changed;
    for (const QList<QVariant> &args : spy) {
        changed.append(args.first().toString());
    }
    QVERIFY(changed.contains(kRoom));
    QVERIFY(changed.contains(kOtherRoom));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Loading));
    QCOMPARE(model.warningCount(kRoom), 0);
    QCOMPARE(state(model, kOtherRoom), int(IdentityChangeModel::Idle));
    QCOMPARE(model.warningCount(kOtherRoom), 0);

    client.deliver(change(kRoom, 3, 2, 1, QStringLiteral("ready"), {}));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 0);
}

void IdentityChangeModelTest::retiringOneViewLeavesTheRetainedRoomAlone()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    client.openView(kRoom, 1, 1);
    client.openView(kOtherRoom, 1, 2);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    client.deliver(change(kOtherRoom, 2, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("verification_violation"))}));

    client.closeView(kOtherRoom);
    QCOMPARE(state(model, kOtherRoom), int(IdentityChangeModel::Idle));
    QCOMPARE(model.warningCount(kOtherRoom), 0);
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@bob:mock.local")),
             QStringLiteral("pin_violation"));
}

void IdentityChangeModelTest::accountResetDropsOldWarningsUntilTheRoomReopens()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 1, 1);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);

    model.resetForAccount();
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Idle));
    QCOMPARE(model.warningCount(kRoom), 0);

    client.deliver(change(kRoom, 9, 9, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Idle));
    QCOMPARE(model.warningCount(kRoom), 0);

    model.roomViewOpened(kRoom, 1, 1);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@carol:mock.local"),
                                   QStringLiteral("verification_violation"))}));
    QCOMPARE(state(model, kRoom), int(IdentityChangeModel::Ready));
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@carol:mock.local")),
             QStringLiteral("verification_violation"));
}

void IdentityChangeModelTest::warningsCarryOnlySafeDisplayFieldsForThatRoom()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 1, 1);
    model.roomViewOpened(kOtherRoom, 1, 2);

    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("pin_violation"))}));
    client.deliver(change(kOtherRoom, 2, 1, 1, QStringLiteral("ready"),
                          {warning(QStringLiteral("@bob:mock.local"),
                                   QStringLiteral("verification_violation"))}));
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warningCount(kOtherRoom), 1);
    QCOMPARE(model.warningKind(kRoom, QStringLiteral("@bob:mock.local")),
             QStringLiteral("pin_violation"));
    QCOMPARE(model.warningKind(kOtherRoom, QStringLiteral("@bob:mock.local")),
             QStringLiteral("verification_violation"));

    const QVariantList warnings = model.warnings(kRoom);
    QCOMPARE(warnings.size(), 1);
    const QVariantMap entry = warnings.first().toMap();
    QCOMPARE(entry.value(QStringLiteral("userId")).toString(),
             QStringLiteral("@bob:mock.local"));
    QCOMPARE(entry.value(QStringLiteral("displayName")).toString(),
             QStringLiteral("Bob"));
    QCOMPARE(entry.value(QStringLiteral("kind")).toString(),
             QStringLiteral("pin_violation"));
    QVERIFY(entry.contains(QStringLiteral("avatarUrl")));
    QVERIFY(!entry.contains(QStringLiteral("trusted")));
    QVERIFY(!entry.contains(QStringLiteral("verified")));
}

void IdentityChangeModelTest::aLargeRoomAnnouncesOnlyVerifiedPeopleAndContacts()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    RoomInfo room;
    room.id = kRoom;
    room.joinedMemberCount = 12000;
    RoomInfo chat;
    chat.id = QStringLiteral("!dm:mock.local");
    chat.isDirect = true;
    chat.directUserId = QStringLiteral("@friend:mock.local");
    client.fixedRooms = { room, chat };
    model.roomViewOpened(kRoom, 1, 1);
    const QString pin = QStringLiteral("pin_violation");
    const auto stranger = warning(QStringLiteral("@stranger:mock.local"), pin);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"), { stranger }));
    QCOMPARE(model.bannerCount(kRoom), 0);
    QCOMPARE(model.warningCount(kRoom), 1);
    QCOMPARE(model.warnings(kRoom).size(), 1);

    client.deliver(change(
        kRoom, 1, 1, 2, QStringLiteral("ready"),
        { stranger, warning(QStringLiteral("@friend:mock.local"), pin),
          warning(QStringLiteral("@verified:mock.local"),
                  QStringLiteral("verification_violation")) }));
    QCOMPARE(model.bannerCount(kRoom), 2);

    // The banner reads the count again only when told to.
    QSignalSpy banner(&model, &IdentityChangeModel::bannerRevisionChanged);
    Q_EMIT client.roomsChanged();
    QCOMPARE(banner.count(), 0);
    client.fixedRooms[0].joinedMemberCount = 50;
    Q_EMIT client.roomsChanged();
    QCOMPARE(banner.count(), 1);
    client.fixedRooms[0].joinedMemberCount = 51;
    Q_EMIT client.roomsChanged();
    QCOMPARE(banner.count(), 2);
    client.fixedRooms[1].directUserId = QStringLiteral("@stranger:mock.local");
    client.fixedRooms[1].directUserIds = { QStringLiteral("@friend:mock.local") };
    Q_EMIT client.roomsChanged();
    QCOMPARE(banner.count(), 3);
    client.fixedRooms[1].isDirect = false;
    Q_EMIT client.roomsChanged();
    QCOMPARE(banner.count(), 4);
    client.fixedRooms[1].isDirect = true;
    client.fixedRooms[1].directUserId = QStringLiteral("@friend:mock.local");

    client.fixedRooms[0].joinedMemberCount = 50;
    QCOMPARE(model.bannerCount(kRoom), 3);
    client.fixedRooms[0].joinedMemberCount = 0;
    QCOMPARE(model.bannerCount(kRoom), 3);
    client.fixedRooms = { chat };
    QCOMPARE(model.bannerCount(kRoom), 3);
}

void IdentityChangeModelTest::pendingActionClearsOnFailureOutcome()
{
    IdentityMock client;
    IdentityChangeModel model;
    model.setClient(&client);
    model.roomViewOpened(kRoom, 1, 1);
    QVariantList warnings;
    QVariantMap entry = warning(QStringLiteral("@bob:mock.local"),
                                QStringLiteral("pin_violation"));
    entry.insert(QStringLiteral("fingerprint"), QStringLiteral("FP-BOB"));
    warnings.append(entry);
    client.deliver(change(kRoom, 1, 1, 1, QStringLiteral("ready"), warnings));
    client.setIdentityActionsCompleteForTest(false);

    QSignalSpy finished(&model, &IdentityChangeModel::identityActionFinished);
    QVERIFY(model.acknowledgePin(kRoom, QStringLiteral("@bob:mock.local"),
                                 QStringLiteral("FP-BOB"), 1));
    QVERIFY(model.isActionPending(kRoom, QStringLiteral("@bob:mock.local")));

    client.completeIdentityActionForTest(false, QStringLiteral("network"));
    QVERIFY(!model.isActionPending(kRoom, QStringLiteral("@bob:mock.local")));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(3).toBool(), false);
    QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("network"));
}

QTEST_MAIN(IdentityChangeModelTest)
#include "IdentityChangeModelTest.moc"
