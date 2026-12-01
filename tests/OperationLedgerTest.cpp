#include "app/SettingsManager.h"
#include "matrix/OperationLedger.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#endif

namespace {

QJsonObject typedResult(const QString &type, quint64 opId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"), type },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject typedRoomResult(const QString &type, quint64 opId, bool ok,
                            const QString &roomId = QString(),
                            const QString &userId = QString())
{
    QJsonObject event = typedResult(type, opId, ok);
    if (!roomId.isEmpty())
        event.insert(QStringLiteral("room_id"), roomId);
    if (!userId.isEmpty())
        event.insert(QStringLiteral("user_id"), userId);
    return event;
}

QJsonObject genericOutcome(quint64 opId, const QString &family,
                           const QString &outcome,
                           const QString &category = QString())
{
    QJsonObject event{
        { QStringLiteral("type"), QStringLiteral("op_outcome") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("family"), family },
        { QStringLiteral("outcome"), outcome },
    };
    if (!category.isEmpty())
        event.insert(QStringLiteral("category"), category);
    return event;
}

} // namespace

class OperationLedgerTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_DATA_HOME", m_home.path().toUtf8() + "/data");
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8() + "/config");
        qputenv("HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("operation-ledger-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void tombstonesStayBoundedAndSuppressOnlyTrackedIds()
    {
        matrix::operations::OperationLedger ledger(2);
        for (quint64 op = 1; op <= 4; ++op) {
            QCOMPARE(ledger.begin(op, 1, matrix::operations::Family::Generic),
                     matrix::operations::Admission::Accepted);
            QVERIFY(ledger.accept(op));
            QCOMPARE(ledger.settle(op, 1, matrix::operations::Family::Generic,
                                   matrix::operations::Outcome::Succeeded)
                         .verdict,
                     matrix::operations::Settlement::Won);
        }
        QVERIFY2(ledger.tombstones() <= ledger.capacity(),
                 "the tombstone set must stay within its bound");
        QCOMPARE(ledger.settle(4, 1, matrix::operations::Family::Generic,
                               matrix::operations::Outcome::Succeeded)
                     .verdict,
                 matrix::operations::Settlement::Duplicate);
        QCOMPARE(ledger.settle(1, 1, matrix::operations::Family::Generic,
                               matrix::operations::Outcome::Succeeded)
                     .verdict,
                 matrix::operations::Settlement::Unknown);
    }

#ifdef ENABLE_RUST_SDK_BACKEND
private:
    void deliver(RustSdkMatrixClient &client, const QJsonObject &event)
    {
        const QByteArray raw =
            QJsonDocument(event).toJson(QJsonDocument::Compact);
        client.drainEventsForTest({ raw });
    }

private Q_SLOTS:
    void synchronousRefusalIsQueuedAfterReturnAndLateTerminalIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);

        client.setOwnDisplayName(QStringLiteral("New name"), 41);
        QCOMPARE(changed.count(), 0);
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 41ull);
        QCOMPARE(changed.at(0).at(1).toBool(), false);

        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    41, true));
        QTest::qWait(10);
        QCOMPARE(changed.count(), 1);
    }

    void tentativeTerminalIsRejectedUntilTheCallerOwnsTheOperation()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.beginOperationTentativeForTest(
                     42, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 42ull);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    42, true));
        QCOMPARE(changed.count(), 0);

        client.acceptOperationForTest(42);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    42, true));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 42ull);
        QCOMPARE(changed.at(0).at(1).toBool(), true);
    }

    void queuedTerminalDeliversOneFamilyCompletion()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     43, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 43ull);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    43, true));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 43ull);
        QCOMPARE(changed.at(0).at(1).toBool(), true);
    }

    void duplicateTypedAndGenericEventsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);

        QCOMPARE(client.admitOperationForTest(
                     44, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 44ull);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    44, true));
        QCOMPARE(changed.count(), 1);
        deliver(client, genericOutcome(44, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     45, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 45ull);
        deliver(client, genericOutcome(45, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(changed.count(), 2);
        QCOMPARE(changed.at(1).at(0).toULongLong(), 45ull);
        QCOMPARE(changed.at(1).at(1).toBool(), false);
        QCOMPARE(changed.at(1).at(2).toString(), QStringLiteral("timeout"));
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    45, true));
        QCOMPARE(changed.count(), 2);
    }

    void lateSuccessAfterIndeterminateSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     46, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 46ull);
        QVERIFY(client.markOperationIndeterminateForTest(46));
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    46, true));
        QCOMPARE(changed.count(), 1);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    46, false));
        QCOMPARE(changed.count(), 1);
    }

    void retirementDropsPendingOwnershipAndRejectsLaterTerminals()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     47, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 47ull);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        client.retireOperationsForTest();
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    47, true));
        QCOMPARE(changed.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
        QCOMPARE(client.admitOperationForTest(
                     48, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 0ull);
    }

    void roomLeaveSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!leave:example.org");
        QCOMPARE(client.admitOperationForTest(
                     61, matrix::operations::Family::Rooms,
                     QStringLiteral("room_leave"), room),
                 61ull);
        QSignalSpy left(&client, &MatrixClient::roomLeaveFinished);
        deliver(client, typedRoomResult(QStringLiteral("room_leave_result"),
                                        61, true, room));
        QCOMPARE(left.count(), 1);
        QCOMPARE(left.at(0).at(0).toULongLong(), 61ull);
        QCOMPARE(left.at(0).at(1).toString(), room);
        QCOMPARE(left.at(0).at(2).toBool(), true);

        deliver(client, typedRoomResult(QStringLiteral("room_leave_result"),
                                        61, true, room));
        QCOMPARE(left.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void roomJoinSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!joined:example.org");
        QCOMPARE(client.admitOperationForTest(
                     65, matrix::operations::Family::Rooms,
                     QStringLiteral("room_join"), room),
                 65ull);
        QSignalSpy joined(&client, &MatrixClient::roomJoinFinished);
        deliver(client, typedRoomResult(QStringLiteral("room_join_result"),
                                        65, true, room));
        QCOMPARE(joined.count(), 1);
        QCOMPARE(joined.at(0).at(0).toULongLong(), 65ull);
        QCOMPARE(joined.at(0).at(1).toBool(), true);
        QCOMPARE(joined.at(0).at(2).toString(), room);

        deliver(client, typedRoomResult(QStringLiteral("room_join_result"),
                                        65, true, room));
        QCOMPARE(joined.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void roomKnockSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!knocked:example.org");
        QCOMPARE(client.admitOperationForTest(
                     66, matrix::operations::Family::Rooms,
                     QStringLiteral("room_knock"), room),
                 66ull);
        QSignalSpy knocked(&client, &MatrixClient::roomKnockFinished);
        deliver(client, typedRoomResult(QStringLiteral("room_knock_result"),
                                        66, true, room));
        QCOMPARE(knocked.count(), 1);
        QCOMPARE(knocked.at(0).at(0).toULongLong(), 66ull);
        QCOMPARE(knocked.at(0).at(1).toBool(), true);
        QCOMPARE(knocked.at(0).at(2).toString(), room);

        deliver(client, typedRoomResult(QStringLiteral("room_knock_result"),
                                        66, true, room));
        QCOMPARE(knocked.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void knockCancelSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!cancelled:example.org");
        QCOMPARE(client.admitOperationForTest(
                     67, matrix::operations::Family::Rooms,
                     QStringLiteral("knock_cancel"), room),
                 67ull);
        QSignalSpy cancelled(&client, &MatrixClient::knockCancelFinished);
        deliver(client, typedRoomResult(QStringLiteral("knock_cancel_result"),
                                        67, true, room));
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(cancelled.at(0).at(0).toULongLong(), 67ull);
        QCOMPARE(cancelled.at(0).at(1).toBool(), true);
        QCOMPARE(cancelled.at(0).at(2).toString(), room);

        deliver(client, typedRoomResult(QStringLiteral("knock_cancel_result"),
                                        67, true, room));
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void genericKnockFailuresReachTheirFamilyConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     68, matrix::operations::Family::Rooms,
                     QStringLiteral("room_knock")),
                 68ull);
        QCOMPARE(client.admitOperationForTest(
                     69, matrix::operations::Family::Rooms,
                     QStringLiteral("knock_cancel"),
                     QStringLiteral("!knocked:example.org")),
                 69ull);
        QSignalSpy knocked(&client, &MatrixClient::roomKnockFinished);
        QSignalSpy cancelled(&client, &MatrixClient::knockCancelFinished);
        deliver(client, genericOutcome(68, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("forbidden")));
        QCOMPARE(knocked.count(), 1);
        QCOMPARE(knocked.at(0).at(0).toULongLong(), 68ull);
        QCOMPARE(knocked.at(0).at(1).toBool(), false);
        QCOMPARE(knocked.at(0).at(3).toString(), QStringLiteral("forbidden"));

        deliver(client, genericOutcome(69, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(cancelled.at(0).at(0).toULongLong(), 69ull);
        QCOMPARE(cancelled.at(0).at(1).toBool(), false);
        QCOMPARE(cancelled.at(0).at(2).toString(),
                 QStringLiteral("!knocked:example.org"));
        QCOMPARE(cancelled.at(0).at(3).toString(), QStringLiteral("network"));
    }

    void lateRoomKnockTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     70, matrix::operations::Family::Rooms,
                     QStringLiteral("room_knock"),
                     QStringLiteral("!knocked:example.org")),
                 70ull);
        QSignalSpy knocked(&client, &MatrixClient::roomKnockFinished);
        client.retireOperationsForTest();
        deliver(client, typedRoomResult(QStringLiteral("room_knock_result"),
                                        70, true,
                                        QStringLiteral("!knocked:example.org")));
        QCOMPARE(knocked.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void lateRoomJoinTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     62, matrix::operations::Family::Rooms,
                     QStringLiteral("room_join"),
                     QStringLiteral("!joined:example.org")),
                 62ull);
        QSignalSpy joined(&client, &MatrixClient::roomJoinFinished);
        client.retireOperationsForTest();
        deliver(client, typedRoomResult(QStringLiteral("room_join_result"),
                                        62, true,
                                        QStringLiteral("!joined:example.org")));
        QCOMPARE(joined.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void inviteProgressDoesNotCompleteTheBatchAndDoneSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!invite:example.org");
        QCOMPARE(client.admitOperationForTest(
                     63, matrix::operations::Family::Rooms,
                     QStringLiteral("invite"), room),
                 63ull);
        QSignalSpy one(&client, &MatrixClient::inviteUserFinished);
        QSignalSpy batch(&client, &MatrixClient::inviteBatchFinished);

        deliver(client, typedRoomResult(QStringLiteral("room_invite_result"),
                                        63, true, room,
                                        QStringLiteral("@bob:example.org")));
        QCOMPARE(one.count(), 1);
        QCOMPARE(batch.count(), 0);

        QJsonObject done = typedRoomResult(QStringLiteral("room_invite_done"),
                                           63, true, room);
        done.insert(QStringLiteral("ok_count"), 1);
        done.insert(QStringLiteral("fail_count"), 0);
        deliver(client, done);
        QCOMPARE(batch.count(), 1);
        QCOMPARE(batch.at(0).at(0).toULongLong(), 63ull);
        QCOMPARE(batch.at(0).at(2).toInt(), 1);
        QCOMPARE(batch.at(0).at(3).toInt(), 0);
        deliver(client, done);
        QCOMPARE(batch.count(), 1);
    }

    void genericRoomFailureReachesTheFamilyConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     64, matrix::operations::Family::Rooms,
                     QStringLiteral("dm_create")),
                 64ull);
        QSignalSpy created(&client, &MatrixClient::dmCreateFinished);
        deliver(client, genericOutcome(64, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(created.count(), 1);
        QCOMPARE(created.at(0).at(0).toULongLong(), 64ull);
        QCOMPARE(created.at(0).at(1).toBool(), false);
        QCOMPARE(created.at(0).at(3).toString(), QStringLiteral("network"));

        deliver(client, typedRoomResult(QStringLiteral("dm_create_result"),
                                        64, true,
                                        QStringLiteral("!dm:example.org")));
        QCOMPARE(created.count(), 1);
    }

    void roomMutationsRefuseWithoutAHandle()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.createDirectChat(QStringLiteral("@bob:example.org")),
                 0ull);
        QCOMPARE(client.createRoom(QVariantMap{}), 0ull);
        QCOMPARE(client.inviteUsers(QStringLiteral("!room:example.org"),
                                    { QStringLiteral("@bob:example.org") }),
                 0ull);
        QCOMPARE(client.leaveRoom(QStringLiteral("!room:example.org")), 0ull);
        QCOMPARE(client.joinRoomByIdOrAlias(QStringLiteral("!room:example.org"),
                                            {}),
                 0ull);
        QCOMPARE(client.knockRoom(QStringLiteral("!room:example.org"), {},
                                  QString()),
                 0ull);
        QCOMPARE(client.cancelKnock(QStringLiteral("!room:example.org")),
                 0ull);
    }

    void opIdReusedInANewBridgeIsAcceptedAgain()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        QCOMPARE(client.admitOperationForTest(
                     49, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 49ull);
        deliver(client, genericOutcome(49, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 1);

        client.retireOperationsBridgeForTest();
        QCOMPARE(client.admitOperationForTest(
                     49, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 49ull);
        deliver(client, genericOutcome(49, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 2);
    }

    void profileDirectoryTypedTerminalsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy search(&client, &MatrixClient::userSearchFinished);
        QCOMPARE(client.admitOperationForTest(
                     50, matrix::operations::Family::Search,
                     QStringLiteral("user_search")),
                 50ull);
        QJsonObject searchEvent = typedResult(
            QStringLiteral("user_search_result"), 50, true);
        searchEvent.insert(QStringLiteral("limited"), false);
        searchEvent.insert(
            QStringLiteral("results"),
            QJsonArray{ QJsonObject{
                { QStringLiteral("user_id"), QStringLiteral("@test:example.me") },
                { QStringLiteral("display_name"), QStringLiteral("Test") },
                { QStringLiteral("avatar_url"), QString() },
            } });
        deliver(client, searchEvent);
        QCOMPARE(search.count(), 1);
        QCOMPARE(search.at(0).at(0).toULongLong(), 50ull);
        QCOMPARE(search.at(0).at(1).toBool(), true);
        QCOMPARE(search.at(0).at(2).toList().size(), 1);
        deliver(client, searchEvent);
        QCOMPARE(search.count(), 1);

        QSignalSpy profile(&client, &MatrixClient::userProfileFinished);
        QCOMPARE(client.admitOperationForTest(
                     51, matrix::operations::Family::Rooms,
                     QStringLiteral("user_profile"),
                     QStringLiteral("@bob:example.org")),
                 51ull);
        QJsonObject profileEvent = typedResult(
            QStringLiteral("user_profile_result"), 51, true);
        profileEvent.insert(QStringLiteral("user_id"),
                            QStringLiteral("@bob:example.org"));
        profileEvent.insert(QStringLiteral("display_name"),
                            QStringLiteral("Bob"));
        profileEvent.insert(QStringLiteral("avatar_url"), QString());
        deliver(client, profileEvent);
        QCOMPARE(profile.count(), 1);
        QCOMPARE(profile.at(0).at(0).toULongLong(), 51ull);
        QCOMPARE(profile.at(0).at(1).toBool(), true);
        QCOMPARE(profile.at(0).at(2).toString(),
                 QStringLiteral("@bob:example.org"));
        deliver(client, profileEvent);
        QCOMPARE(profile.count(), 1);

        QSignalSpy mutual(&client, &MatrixClient::mutualRoomsReceived);
        QCOMPARE(client.admitOperationForTest(
                     52, matrix::operations::Family::Rooms,
                     QStringLiteral("mutual_rooms"),
                     QStringLiteral("@bob:example.org")),
                 52ull);
        QJsonObject mutualEvent = typedResult(
            QStringLiteral("mutual_rooms_result"), 52, true);
        mutualEvent.insert(QStringLiteral("user_id"),
                           QStringLiteral("@bob:example.org"));
        mutualEvent.insert(QStringLiteral("complete"), true);
        mutualEvent.insert(
            QStringLiteral("rooms"),
            QJsonArray{ QJsonObject{
                { QStringLiteral("room_id"), QStringLiteral("!shared:example.org") },
                { QStringLiteral("name"), QStringLiteral("Shared") },
                { QStringLiteral("avatar_url"), QString() },
                { QStringLiteral("is_direct"), false },
            } });
        deliver(client, mutualEvent);
        QCOMPARE(mutual.count(), 1);
        QCOMPARE(mutual.at(0).at(0).toULongLong(), 52ull);
        QCOMPARE(mutual.at(0).at(1).toString(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(mutual.at(0).at(2).toList().size(), 1);
        deliver(client, mutualEvent);
        QCOMPARE(mutual.count(), 1);

        QSignalSpy joinDate(&client, &MatrixClient::memberJoinDateReceived);
        QCOMPARE(client.admitOperationForTest(
                     53, matrix::operations::Family::Rooms,
                     QStringLiteral("member_join_date:@bob:example.org"),
                     QStringLiteral("!room:example.org")),
                 53ull);
        QJsonObject joinEvent = typedResult(
            QStringLiteral("member_join_date_result"), 53, true);
        joinEvent.insert(QStringLiteral("room_id"),
                         QStringLiteral("!room:example.org"));
        joinEvent.insert(QStringLiteral("user_id"),
                         QStringLiteral("@bob:example.org"));
        joinEvent.insert(QStringLiteral("joined_at_ms"), 1700000000000.0);
        deliver(client, joinEvent);
        QCOMPARE(joinDate.count(), 1);
        QCOMPARE(joinDate.at(0).at(0).toULongLong(), 53ull);
        QCOMPARE(joinDate.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(joinDate.at(0).at(2).toString(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(joinDate.at(0).at(3).toLongLong(), 1700000000000ll);
        deliver(client, joinEvent);
        QCOMPARE(joinDate.count(), 1);

        QSignalSpy recent(&client, &MatrixClient::userRecentEventsReceived);
        QCOMPARE(client.admitOperationForTest(
                     54, matrix::operations::Family::Rooms,
                     QStringLiteral("user_recent_events:@bob:example.org"),
                     QStringLiteral("!room:example.org")),
                 54ull);
        QJsonObject recentEvent = typedResult(
            QStringLiteral("user_recent_events"), 54, true);
        recentEvent.insert(QStringLiteral("room_id"),
                           QStringLiteral("!room:example.org"));
        recentEvent.insert(QStringLiteral("user_id"),
                           QStringLiteral("@bob:example.org"));
        recentEvent.insert(QStringLiteral("next_from"), QString());
        recentEvent.insert(QStringLiteral("messages"),
                           QJsonArray{ QStringLiteral("$one") });
        recentEvent.insert(QStringLiteral("state"), QJsonArray{});
        deliver(client, recentEvent);
        QCOMPARE(recent.count(), 1);
        QCOMPARE(recent.at(0).at(0).toULongLong(), 54ull);
        QCOMPARE(recent.at(0).at(3).toBool(), true);
        QCOMPARE(recent.at(0).at(4).toStringList().size(), 1);
        deliver(client, recentEvent);
        QCOMPARE(recent.count(), 1);
    }

    void profileDirectoryGenericFailureKeepsOnePublicSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy search(&client, &MatrixClient::userSearchFinished);
        QCOMPARE(client.admitOperationForTest(
                     55, matrix::operations::Family::Search,
                     QStringLiteral("user_search")),
                 55ull);
        deliver(client, genericOutcome(55, QStringLiteral("search"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(search.count(), 1);
        QCOMPARE(search.at(0).at(0).toULongLong(), 55ull);
        QCOMPARE(search.at(0).at(1).toBool(), false);
        QCOMPARE(search.at(0).at(4).toString(), QStringLiteral("network"));

        QSignalSpy joinDate(&client, &MatrixClient::memberJoinDateReceived);
        QCOMPARE(client.admitOperationForTest(
                     56, matrix::operations::Family::Rooms,
                     QStringLiteral("member_join_date:@bob:example.org"),
                     QStringLiteral("!room:example.org")),
                 56ull);
        deliver(client, genericOutcome(56, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(joinDate.count(), 1);
        QCOMPARE(joinDate.at(0).at(0).toULongLong(), 56ull);
        QCOMPARE(joinDate.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(joinDate.at(0).at(2).toString(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(joinDate.at(0).at(3).toLongLong(), 0ll);
    }

    void roomReadTypedTerminalsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     61, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 61ull);
        QJsonObject rosterEvent = typedResult(
            QStringLiteral("room_members"), 61, true);
        rosterEvent.insert(QStringLiteral("room_id"),
                           QStringLiteral("!room:example.org"));
        rosterEvent.insert(QStringLiteral("partial"), false);
        deliver(client, rosterEvent);
        QCOMPARE(roster.count(), 1);
        QCOMPARE(roster.at(0).at(0).toULongLong(), 61ull);
        QCOMPARE(roster.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        deliver(client, rosterEvent);
        QCOMPARE(roster.count(), 1);

        QSignalSpy check(&client, &MatrixClient::roomMemberCheckFinished);
        QCOMPARE(client.admitOperationForTest(
                     62, matrix::operations::Family::Rooms,
                     QStringLiteral("room_member_check"),
                     QStringLiteral("!room:example.org")),
                 62ull);
        QJsonObject checkEvent = QJsonObject{
            { QStringLiteral("type"), QStringLiteral("room_member_check") },
            { QStringLiteral("op_id"), 62.0 },
            { QStringLiteral("room_id"), QStringLiteral("!room:example.org") },
            { QStringLiteral("members"),
              QJsonArray{ QStringLiteral("@ada:example.org") } },
            { QStringLiteral("absent"),
              QJsonArray{ QStringLiteral("@gone:example.org") } },
        };
        deliver(client, checkEvent);
        QCOMPARE(check.count(), 1);
        QCOMPARE(check.at(0).at(0).toULongLong(), 62ull);
        deliver(client, checkEvent);
        QCOMPARE(check.count(), 1);

        QSignalSpy permissions(&client, &MatrixClient::roomOwnPermissionsReceived);
        QCOMPARE(client.admitOperationForTest(
                     63, matrix::operations::Family::Rooms,
                     QStringLiteral("room_own_permissions"),
                     QStringLiteral("!room:example.org")),
                 63ull);
        QJsonObject permissionEvent = QJsonObject{
            { QStringLiteral("type"), QStringLiteral("room_own_permissions") },
            { QStringLiteral("op_id"), 63.0 },
            { QStringLiteral("room_id"), QStringLiteral("!room:example.org") },
            { QStringLiteral("own_membership"), QStringLiteral("joined") },
        };
        deliver(client, permissionEvent);
        QCOMPARE(permissions.count(), 1);
        QCOMPARE(permissions.at(0).at(0).toULongLong(), 63ull);
        deliver(client, permissionEvent);
        QCOMPARE(permissions.count(), 1);
    }

    void roomMembersPartialSnapshotsDoNotSettleTheRead()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     64, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 64ull);

        QJsonObject partial = typedResult(
            QStringLiteral("room_members"), 64, true);
        partial.insert(QStringLiteral("partial"), true);
        deliver(client, partial);
        deliver(client, partial);
        QCOMPARE(roster.count(), 2);

        QJsonObject final = typedResult(
            QStringLiteral("room_members"), 64, true);
        final.insert(QStringLiteral("partial"), false);
        deliver(client, final);
        QCOMPARE(roster.count(), 3);
        deliver(client, final);
        QCOMPARE(roster.count(), 3);
    }

    void roomReadGenericFailureDispatchesOneFamilySignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     65, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 65ull);
        deliver(client, genericOutcome(65, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(roster.count(), 1);
        QCOMPARE(roster.at(0).at(0).toULongLong(), 65ull);
        QCOMPARE(roster.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(roster.at(0).at(2).toMap().value(QStringLiteral("ok")).toBool(),
                 false);
        deliver(client, genericOutcome(65, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(roster.count(), 1);

        QSignalSpy check(&client, &MatrixClient::roomMemberCheckFinished);
        QCOMPARE(client.admitOperationForTest(
                     66, matrix::operations::Family::Rooms,
                     QStringLiteral("room_member_check"),
                     QStringLiteral("!room:example.org")),
                 66ull);
        deliver(client, genericOutcome(66, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(check.count(), 1);
        QCOMPARE(check.at(0).at(0).toULongLong(), 66ull);
        QCOMPARE(check.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));

        QSignalSpy permissions(&client, &MatrixClient::roomOwnPermissionsReceived);
        QCOMPARE(client.admitOperationForTest(
                     67, matrix::operations::Family::Rooms,
                     QStringLiteral("room_own_permissions"),
                     QStringLiteral("!room:example.org")),
                 67ull);
        deliver(client, genericOutcome(67, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(permissions.count(), 1);
        QCOMPARE(permissions.at(0).at(0).toULongLong(), 67ull);
        QCOMPARE(permissions.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        deliver(client, genericOutcome(67, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(permissions.count(), 1);
    }

    void roomReadRefusalIsNotAnAcceptedOperation()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QSignalSpy check(&client, &MatrixClient::roomMemberCheckFinished);
        QSignalSpy permissions(&client, &MatrixClient::roomOwnPermissionsReceived);

        QCOMPARE(client.requestRoomMembers(QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(client.requestRoomMemberCheck(
                     QStringLiteral("!room:example.org"),
                     QStringList{ QStringLiteral("@ada:example.org") }),
                 0ull);
        QCOMPARE(client.requestRoomOwnPermissions(
                     QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(roster.count(), 0);
        QCOMPARE(check.count(), 0);
        QCOMPARE(permissions.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().refusedInvalid, 0ull);
    }

    void roomReadStaleTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     68, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 68ull);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        client.retireOperationsForTest();
        QJsonObject final = typedResult(
            QStringLiteral("room_members"), 68, true);
        final.insert(QStringLiteral("partial"), false);
        deliver(client, final);
        QCOMPARE(roster.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }
#endif
};

QTEST_MAIN(OperationLedgerTest)
#include "OperationLedgerTest.moc"
