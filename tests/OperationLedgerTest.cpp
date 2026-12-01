#include "app/SettingsManager.h"
#include "matrix/OperationLedger.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#include "matrix_rust.h"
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

QJsonObject roomEditResult(quint64 opId, const QString &roomId,
                           const QString &field, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("room_edit_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("field"), field },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), ok ? QString() : QStringLiteral("forbidden") },
    };
}

QJsonObject roomUpgradeResult(quint64 opId, const QString &roomId, bool ok,
                              const QString &replacementRoomId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("room_upgrade_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("replacement_room_id"), replacementRoomId },
        { QStringLiteral("category"), ok ? QString() : QStringLiteral("forbidden") },
    };
}

QJsonObject spaceChildResult(quint64 opId, const QString &spaceId,
                             const QString &roomId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("space_child_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject spaceChildOrderResult(quint64 opId, const QString &spaceId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"),
          QStringLiteral("space_child_order_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject spaceChildSuggestedResult(quint64 opId, const QString &spaceId,
                                     const QString &roomId, bool suggested,
                                     bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"),
          QStringLiteral("space_child_suggested_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("suggested"), suggested },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject spaceChildRemovedResult(quint64 opId, const QString &spaceId,
                                    const QString &roomId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"),
          QStringLiteral("space_child_removed_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject oauthManagementUrlResult(quint64 opId, bool ok,
                                     const QString &url)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("oauth_management_url") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("url"), url },
    };
}

QJsonObject passwordChangeProbeResult(quint64 opId, bool known,
                                      bool canChange, const QString &url)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("password_change_probe") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("known"), known },
        { QStringLiteral("can_change"), canChange },
        { QStringLiteral("management_url"), url },
    };
}

QJsonObject passwordChangeResult(quint64 opId, bool ok,
                                 const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("password_change_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
    };
}

QJsonObject roomKeyExportResult(quint64 opId, bool ok, int exported,
                                const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("room_key_export_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("exported"), exported },
        { QStringLiteral("category"), category },
    };
}

QJsonObject callSendResult(quint64 opId, bool ok, const QString &category,
                           const QString &callId, const QString &eventId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("call_send_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("call_id"), callId },
        { QStringLiteral("event_id"), eventId },
    };
}

QJsonObject callTurnServersResult(quint64 opId, bool ok,
                                  const QString &category,
                                  const QString &username,
                                  const QString &password,
                                  const QStringList &uris, qint64 ttlSeconds)
{
    QJsonArray rows;
    for (const QString &uri : uris)
        rows.append(uri);
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("call_turn_servers") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("username"), username },
        { QStringLiteral("password"), password },
        { QStringLiteral("uris"), rows },
        { QStringLiteral("ttl_seconds"), static_cast<double>(ttlSeconds) },
    };
}

QJsonObject rtcSessionResult(quint64 opId, const QString &roomId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_session") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("slot_present"), false },
        { QStringLiteral("slot_closed"), false },
        { QStringLiteral("source"), QStringLiteral("server") },
        { QStringLiteral("raw_count"), 0 },
        { QStringLiteral("members"), QJsonArray{} },
    };
}

QJsonObject rtcTransportsResult(quint64 opId, const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_transports") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("server_answered"), category.isEmpty() },
        { QStringLiteral("category"), category },
        { QStringLiteral("server_transports"), QJsonArray{} },
        { QStringLiteral("participant_focus"), QJsonObject{} },
    };
}

QJsonObject rtcPublishedResult(quint64 opId, bool ok, const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_membership_published") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("event_id"), QStringLiteral("$event") },
        { QStringLiteral("delay_id"), QStringLiteral("delay-1") },
        { QStringLiteral("delayed_category"), QString() },
    };
}

QJsonObject rtcRetractedResult(quint64 opId, bool ok, const QString &category,
                               const QString &type = QStringLiteral(
                                   "rtc_membership_retracted"))
{
    return QJsonObject{
        { QStringLiteral("type"), type },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
    };
}

QJsonObject rtcKeySentResult(quint64 opId, bool ok, const QString &category,
                             int delivered, int keyIndex)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_key_sent") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("lifecycle"), 1.0 },
        { QStringLiteral("room_id"), QStringLiteral("!room:example.org") },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("delivered"), delivered },
        { QStringLiteral("key_index"), keyIndex },
        { QStringLiteral("undelivered"), QJsonArray{} },
    };
}

QJsonObject rtcSendResultEvent(quint64 opId, bool ok, const QString &category,
                               const QString &eventId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_send_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("event_id"), eventId },
    };
}

QJsonObject rtcHandResultEvent(quint64 opId, bool ok, bool raised,
                               const QString &category,
                               const QString &eventId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_hand_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("raised"), raised },
        { QStringLiteral("category"), category },
        { QStringLiteral("event_id"), eventId },
    };
}

QJsonObject rtcHandsEvent(quint64 opId, const QString &roomId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_hands") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("hands"), QJsonArray{
            QJsonObject{
                { QStringLiteral("user_id"), QStringLiteral("@b:example.org") },
                { QStringLiteral("device_id"), QStringLiteral("B") },
                { QStringLiteral("rtc_identity"),
                  QStringLiteral("@b:example.org:B") },
                { QStringLiteral("membership_event_id"),
                  QStringLiteral("$membership") },
                { QStringLiteral("reaction_event_id"),
                  QStringLiteral("$reaction") },
            },
        } },
    };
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
    void roomPolicyGenericFailureReachesEveryEditField()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!policy:example.org");
        int expected = 0;
        quint64 op = 50;
        for (const QString &field : { QStringLiteral("join_rule"),
                                      QStringLiteral("history_visibility"),
                                      QStringLiteral("guest_access"),
                                      QStringLiteral("directory_visibility") }) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Rooms, field, room),
                     op);
            deliver(client, genericOutcome(op, QStringLiteral("rooms"),
                                           QStringLiteral("failed"),
                                           QStringLiteral("network")));
            QCOMPARE(finished.count(), ++expected);
            QCOMPARE(finished.last().at(0).toULongLong(), op);
            QCOMPARE(finished.last().at(1).toString(), room);
            QCOMPARE(finished.last().at(2).toString(), field);
            QCOMPARE(finished.last().at(3).toBool(), false);
            QCOMPARE(finished.last().at(4).toString(),
                     QStringLiteral("network"));
            ++op;
        }
    }

    void roomPolicyTypedTerminalSuppressesTheLaterGenericOutcome()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!policy:example.org");
        QCOMPARE(client.admitOperationForTest(
                     70, matrix::operations::Family::Rooms,
                     QStringLiteral("join_rule"), room),
                 70ull);
        deliver(client, roomEditResult(70, room, QStringLiteral("join_rule"),
                                       true));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(3).toBool(), true);
        deliver(client, genericOutcome(70, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(finished.count(), 1);
        deliver(client, roomEditResult(70, room, QStringLiteral("join_rule"),
                                       true));
        QCOMPARE(finished.count(), 1);
    }

    void roomPolicyTypedTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!policy:example.org");
        QCOMPARE(client.admitOperationForTest(
                     71, matrix::operations::Family::Rooms,
                     QStringLiteral("guest_access"), room),
                 71ull);
        client.retireOperationsForTest();
        deliver(client, roomEditResult(71, room,
                                       QStringLiteral("guest_access"), true));
        QCOMPARE(finished.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void roomUpgradeGenericPanicReachesTheUpgradeSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomUpgradeFinished);
        const QString room = QStringLiteral("!old:example.org");
        QCOMPARE(client.admitOperationForTest(
                     72, matrix::operations::Family::Rooms,
                     QStringLiteral("room_upgrade"), room),
                 72ull);
        deliver(client, genericOutcome(72, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(0).toULongLong(), 72ull);
        QCOMPARE(finished.last().at(1).toString(), room);
        QCOMPARE(finished.last().at(2).toBool(), false);
        QCOMPARE(finished.last().at(3).toString(), QString());
        QCOMPARE(finished.last().at(4).toString(),
                 QStringLiteral("panicked"));
        deliver(client, roomUpgradeResult(72, room, true,
                                          QStringLiteral("!new:example.org")));
        QCOMPARE(finished.count(), 1);
    }

    void roomUpgradeTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomUpgradeFinished);
        const QString room = QStringLiteral("!old:example.org");
        QCOMPARE(client.admitOperationForTest(
                     73, matrix::operations::Family::Rooms,
                     QStringLiteral("room_upgrade"), room),
                 73ull);
        deliver(client, roomUpgradeResult(73, room, true,
                                          QStringLiteral("!new:example.org")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(2).toBool(), true);
        QCOMPARE(finished.last().at(3).toString(),
                 QStringLiteral("!new:example.org"));
        deliver(client, roomUpgradeResult(73, room, true,
                                          QStringLiteral("!new:example.org")));
        QCOMPARE(finished.count(), 1);
    }

    void anUnownedRoomEditTerminalStillReachesTheLegacyHandler()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!legacy:example.org");
        deliver(client, roomEditResult(74, room, QStringLiteral("topic"),
                                       true));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(0).toULongLong(), 74ull);
        QCOMPARE(finished.last().at(2).toString(), QStringLiteral("topic"));
    }

    void refusedRoomPolicyStartsDropTheirLateTerminals()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        client.handleRustEventForTest(QJsonObject{});

        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);
        QSignalSpy remove(&client,
                          &MatrixClient::spaceChildRemoveFinished);

        quint64 op = client.m_opCounter + 1;
        QCOMPARE(client.setRoomAltAliases(
                     room, { QStringLiteral("#alt:example.org") }),
                 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, roomEditResult(op, room,
                                       QStringLiteral("alt_aliases"), true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.setRoomCanonicalAlias(
                     room, QStringLiteral("#canonical:example.org")),
                 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, roomEditResult(op, room,
                                       QStringLiteral("canonical_alias"),
                                       true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.addRoomToSpace(space, room), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildResult(op, space, room, true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.setSpaceChildOrder(space, { room }), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildOrderResult(op, space, true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.setSpaceChildSuggested(space, room, true), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildSuggestedResult(op, space, room, true, true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.removeRoomFromSpace(space, room), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildRemovedResult(op, space, room, true));

        QCOMPARE(edit.count(), 0);
        QCOMPARE(add.count(), 0);
        QCOMPARE(order.count(), 0);
        QCOMPARE(suggested.count(), 0);
        QCOMPARE(remove.count(), 0);
    }

    void roomPolicyTypedTerminalsSettleOncePerFamily()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);

        QCOMPARE(client.admitOperationForTest(
                     80, matrix::operations::Family::Rooms,
                     QStringLiteral("alt_aliases"), room),
                 80ull);
        deliver(client, roomEditResult(80, room,
                                       QStringLiteral("alt_aliases"), false));
        QCOMPARE(edit.count(), 1);
        QCOMPARE(edit.last().at(2).toString(), QStringLiteral("alt_aliases"));
        QCOMPARE(edit.last().at(3).toBool(), false);
        deliver(client, roomEditResult(80, room,
                                       QStringLiteral("alt_aliases"), false));
        QCOMPARE(edit.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     81, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child"), space),
                 81ull);
        deliver(client, spaceChildResult(81, space, room, true));
        QCOMPARE(add.count(), 1);
        QCOMPARE(add.last().at(0).toULongLong(), 81ull);
        QCOMPARE(add.last().at(1).toString(), space);
        QCOMPARE(add.last().at(2).toString(), room);
        QCOMPARE(add.last().at(3).toBool(), true);
        deliver(client, spaceChildResult(81, space, room, true));
        QCOMPARE(add.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     82, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child_order"), space),
                 82ull);
        deliver(client, spaceChildOrderResult(82, space, false));
        QCOMPARE(order.count(), 1);
        QCOMPARE(order.last().at(0).toULongLong(), 82ull);
        QCOMPARE(order.last().at(1).toString(), space);
        QCOMPARE(order.last().at(2).toBool(), false);
        deliver(client, spaceChildOrderResult(82, space, false));
        QCOMPARE(order.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     83, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child_suggested"), space),
                 83ull);
        deliver(client,
                spaceChildSuggestedResult(83, space, room, true, false));
        QCOMPARE(suggested.count(), 1);
        QCOMPARE(suggested.last().at(0).toULongLong(), 83ull);
        QCOMPARE(suggested.last().at(1).toString(), space);
        QCOMPARE(suggested.last().at(2).toString(), room);
        QCOMPARE(suggested.last().at(3).toBool(), true);
        QCOMPARE(suggested.last().at(4).toBool(), false);
        deliver(client,
                spaceChildSuggestedResult(83, space, room, true, false));
        QCOMPARE(suggested.count(), 1);
    }

    void retiredRoomPolicyTerminalsAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);
        QSignalSpy remove(&client,
                          &MatrixClient::spaceChildRemoveFinished);
        for (quint64 op = 90; op <= 95; ++op) {
            const QString kind = op == 90 ? QStringLiteral("alt_aliases")
                : op == 91 ? QStringLiteral("canonical_alias")
                : op == 92 ? QStringLiteral("space_child")
                : op == 93 ? QStringLiteral("space_child_order")
                : op == 94 ? QStringLiteral("space_child_suggested")
                           : QStringLiteral("space_child_removed");
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Rooms, kind, space),
                     op);
        }
        client.retireOperationsForTest();
        deliver(client, roomEditResult(90, room,
                                       QStringLiteral("alt_aliases"), true));
        deliver(client, roomEditResult(91, room,
                                       QStringLiteral("canonical_alias"),
                                       true));
        deliver(client, spaceChildResult(92, space, room, true));
        deliver(client, spaceChildOrderResult(93, space, true));
        deliver(client, spaceChildSuggestedResult(94, space, room, true, true));
        deliver(client, spaceChildRemovedResult(95, space, room, true));
        QCOMPARE(edit.count(), 0);
        QCOMPARE(add.count(), 0);
        QCOMPARE(order.count(), 0);
        QCOMPARE(suggested.count(), 0);
        QCOMPARE(remove.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 6ull);
    }

    void roomPolicyGenericFailureReachesAliasesAndOrder()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);

        QCOMPARE(client.admitOperationForTest(
                     100, matrix::operations::Family::Rooms,
                     QStringLiteral("alt_aliases"), room),
                 100ull);
        deliver(client, genericOutcome(100, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(edit.count(), 1);
        QCOMPARE(edit.last().at(1).toString(), room);
        QCOMPARE(edit.last().at(2).toString(), QStringLiteral("alt_aliases"));
        QCOMPARE(edit.last().at(3).toBool(), false);
        QCOMPARE(edit.last().at(4).toString(), QStringLiteral("network"));

        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Rooms,
                     QStringLiteral("canonical_alias"), room),
                 101ull);
        deliver(client, genericOutcome(101, QStringLiteral("rooms"),
                                       QStringLiteral("cancelled")));
        QCOMPARE(edit.count(), 2);
        QCOMPARE(edit.last().at(2).toString(),
                 QStringLiteral("canonical_alias"));
        QCOMPARE(edit.last().at(4).toString(),
                 QStringLiteral("cancelled"));

        QCOMPARE(client.admitOperationForTest(
                     102, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child_order"), space),
                 102ull);
        deliver(client, genericOutcome(102, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(order.count(), 1);
        QCOMPARE(order.last().at(0).toULongLong(), 102ull);
        QCOMPARE(order.last().at(1).toString(), space);
        QCOMPARE(order.last().at(2).toBool(), false);
    }

    void spaceChildGenericFailureKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.handleRustEventForTest(QJsonObject{});
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        const quint64 generation = client.m_lifecycle.activeGeneration();
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);

        QCOMPARE(client.m_operations.begin(
                     110, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child"), space, room }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(110));
        deliver(client, genericOutcome(110, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(add.count(), 1);
        QCOMPARE(add.last().at(0).toULongLong(), 110ull);
        QCOMPARE(add.last().at(1).toString(), space);
        QCOMPARE(add.last().at(2).toString(), room);
        QCOMPARE(add.last().at(3).toBool(), false);

        QCOMPARE(client.m_operations.begin(
                     111, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child_suggested"), space, room, 1 }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(111));
        deliver(client, genericOutcome(111, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(suggested.count(), 1);
        QCOMPARE(suggested.last().at(0).toULongLong(), 111ull);
        QCOMPARE(suggested.last().at(1).toString(), space);
        QCOMPARE(suggested.last().at(2).toString(), room);
        QCOMPARE(suggested.last().at(3).toBool(), true);
        QCOMPARE(suggested.last().at(4).toBool(), false);
    }

    void spaceChildRemovalTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.handleRustEventForTest(QJsonObject{});
        const QString room = QStringLiteral("!child:example.org");
        const QString space = QStringLiteral("!space:example.org");
        const quint64 generation = client.m_lifecycle.activeGeneration();
        QSignalSpy remove(&client, &MatrixClient::spaceChildRemoveFinished);

        QCOMPARE(client.m_operations.begin(
                     120, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child_removed"), space, room }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(120));
        deliver(client, spaceChildRemovedResult(120, space, room, true));
        QCOMPARE(remove.count(), 1);
        QCOMPARE(remove.last().at(0).toULongLong(), 120ull);
        QCOMPARE(remove.last().at(1).toString(), space);
        QCOMPARE(remove.last().at(2).toString(), room);
        QCOMPARE(remove.last().at(3).toBool(), true);
        deliver(client, spaceChildRemovedResult(120, space, room, false));
        QCOMPARE(remove.count(), 1);
        deliver(client, genericOutcome(120, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(remove.count(), 1);
    }

    void spaceChildRemovalGenericFailureKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.handleRustEventForTest(QJsonObject{});
        const QString room = QStringLiteral("!child:example.org");
        const QString space = QStringLiteral("!space:example.org");
        const quint64 generation = client.m_lifecycle.activeGeneration();
        QSignalSpy remove(&client, &MatrixClient::spaceChildRemoveFinished);

        QCOMPARE(client.m_operations.begin(
                     121, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child_removed"), space, room }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(121));
        deliver(client, genericOutcome(121, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(remove.count(), 1);
        QCOMPARE(remove.last().at(0).toULongLong(), 121ull);
        QCOMPARE(remove.last().at(1).toString(), space);
        QCOMPARE(remove.last().at(2).toString(), room);
        QCOMPARE(remove.last().at(3).toBool(), false);
        deliver(client, spaceChildRemovedResult(121, space, room, true));
        QCOMPARE(remove.count(), 1);
    }

    void anUnownedSpaceChildRemovalTerminalStillReachesTheLegacyHandler()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy remove(&client, &MatrixClient::spaceChildRemoveFinished);
        const QString room = QStringLiteral("!child:example.org");
        const QString space = QStringLiteral("!space:example.org");
        deliver(client, spaceChildRemovedResult(122, space, room, true));
        QCOMPARE(remove.count(), 1);
        QCOMPARE(remove.last().at(0).toULongLong(), 122ull);
        QCOMPARE(remove.last().at(1).toString(), space);
        QCOMPARE(remove.last().at(2).toString(), room);
        QCOMPARE(remove.last().at(3).toBool(), true);
    }
    void backupActionTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     71, matrix::operations::Family::Identity,
                     QStringLiteral("backup_action")),
                 71ull);
        QJsonObject succeeded =
            typedResult(QStringLiteral("backup_action_result"), 71, true);
        succeeded.insert(QStringLiteral("action"), QStringLiteral("enable"));
        succeeded.insert(QStringLiteral("recovery_key"), QString());
        deliver(client, succeeded);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(1).toString(), QStringLiteral("enable"));
        QCOMPARE(finished.at(0).at(2).toBool(), true);

        QJsonObject failed =
            typedResult(QStringLiteral("backup_action_result"), 71, false);
        failed.insert(QStringLiteral("action"), QStringLiteral("enable"));
        failed.insert(QStringLiteral("category"), QStringLiteral("network"));
        deliver(client, failed);
        QCOMPARE(finished.count(), 1);
    }

    void crossSigningCancellationSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     72, matrix::operations::Family::Identity,
                     QStringLiteral("cross_signing")),
                 72ull);
        QJsonObject cancelled =
            typedResult(QStringLiteral("backup_action_result"), 72, false);
        cancelled.insert(QStringLiteral("action"),
                         QStringLiteral("reset_cross_signing"));
        cancelled.insert(QStringLiteral("category"), QStringLiteral("cancelled"));
        deliver(client, cancelled);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(2).toBool(), false);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("cancelled"));

        deliver(client, typedResult(QStringLiteral("backup_action_result"), 72, true));
        QCOMPARE(finished.count(), 1);
    }

    void deviceRenameTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy renamed(&client, &MatrixClient::deviceRenamed);
        QCOMPARE(client.admitOperationForTest(
                     70, matrix::operations::Family::Identity,
                     QStringLiteral("device_rename")),
                 70ull);
        QJsonObject failed = typedResult(QStringLiteral("device_renamed"), 70, false);
        failed.insert(QStringLiteral("category"), QStringLiteral("network"));
        deliver(client, failed);
        QCOMPARE(renamed.count(), 1);
        QCOMPARE(renamed.at(0).at(0).toULongLong(), 70ull);
        QCOMPARE(renamed.at(0).at(1).toBool(), false);
        QCOMPARE(renamed.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, typedResult(QStringLiteral("device_renamed"), 70, true));
        QCOMPARE(renamed.count(), 1);
    }

    void exportRefusalKeepsItsCategoryAndIsRecordedOnce()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        client.m_loggedIn = true;
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        const quint64 opId = client.exportRoomKeys(
            dir.filePath(QStringLiteral("keys.txt")),
            QStringLiteral("a passphrase long enough"));
        QVERIFY(opId != 0);
        QTRY_COMPARE(exported.count(), 1);
        QCOMPARE(exported.at(0).at(0).toULongLong(), opId);
        QCOMPARE(exported.at(0).at(1).toBool(), false);
        QCOMPARE(exported.at(0).at(3).toString(),
                 QStringLiteral("not_signed_in"));
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(client.m_operations.tombstones(), 1);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
        client.m_loggedIn = false;
    }

    void lateAuthAndExportTerminalsAfterRetirementAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     100, matrix::operations::Family::Auth,
                     QStringLiteral("password_change_probe")),
                 100ull);
        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Export,
                     QStringLiteral("room_key_export")),
                 101ull);
        QSignalSpy probed(&client, &MatrixClient::passwordChangeProbed);
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        client.retireOperationsForTest();
        deliver(client, passwordChangeProbeResult(100, true, true, QString()));
        deliver(client, roomKeyExportResult(101, true, 1, QString()));
        QCOMPARE(probed.count(), 0);
        QCOMPARE(exported.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 2ull);
    }

    void oauthManagementUrlFailureIsReportedOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     95, matrix::operations::Family::Auth,
                     QStringLiteral("oauth_management_url")),
                 95ull);
        QSignalSpy url(&client, &MatrixClient::oauthManagementUrlReceived);
        deliver(client, oauthManagementUrlResult(95, false, QString()));
        QCOMPARE(url.count(), 1);
        QCOMPARE(url.at(0).at(1).toBool(), false);
        deliver(client, genericOutcome(95, QStringLiteral("auth"),
                                       QStringLiteral("failed")));
        QCOMPARE(url.count(), 1);
    }

    void oauthManagementUrlTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     94, matrix::operations::Family::Auth,
                     QStringLiteral("oauth_management_url")),
                 94ull);
        QSignalSpy url(&client, &MatrixClient::oauthManagementUrlReceived);
        deliver(client, oauthManagementUrlResult(
                            94, true, QStringLiteral("https://hs.example/account")));
        QCOMPARE(url.count(), 1);
        QCOMPARE(url.at(0).at(0).toULongLong(), 94ull);
        QCOMPARE(url.at(0).at(1).toBool(), true);
        QCOMPARE(url.at(0).at(2).toString(),
                 QStringLiteral("https://hs.example/account"));

        deliver(client, oauthManagementUrlResult(94, true, QString()));
        QCOMPARE(url.count(), 1);
    }

    void passwordChangeSuccessKeepsThePublicSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     98, matrix::operations::Family::Auth,
                     QStringLiteral("password_change")),
                 98ull);
        QSignalSpy changed(&client, &MatrixClient::passwordChangeFinished);
        deliver(client, passwordChangeResult(98, true, QString()));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 98ull);
        QCOMPARE(changed.at(0).at(1).toBool(), true);
        QCOMPARE(changed.at(0).at(2).toString(), QString());
    }

    void passwordChangeTerminalSettlesOnceAndDropsALateGenericOutcome()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     97, matrix::operations::Family::Auth,
                     QStringLiteral("password_change")),
                 97ull);
        QSignalSpy changed(&client, &MatrixClient::passwordChangeFinished);
        deliver(client, passwordChangeResult(
                            97, false, QStringLiteral("wrong_password")));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 97ull);
        QCOMPARE(changed.at(0).at(1).toBool(), false);
        QCOMPARE(changed.at(0).at(2).toString(),
                 QStringLiteral("wrong_password"));

        deliver(client, genericOutcome(97, QStringLiteral("auth"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 1);
    }

    void passwordProbeAnswersSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     96, matrix::operations::Family::Auth,
                     QStringLiteral("password_change_probe")),
                 96ull);
        QSignalSpy probed(&client, &MatrixClient::passwordChangeProbed);
        deliver(client, passwordChangeProbeResult(
                            96, true, false, QStringLiteral("https://hs.example/")));
        QCOMPARE(probed.count(), 1);
        QCOMPARE(probed.at(0).at(0).toULongLong(), 96ull);
        QCOMPARE(probed.at(0).at(1).toBool(), true);
        QCOMPARE(probed.at(0).at(2).toBool(), false);
        QCOMPARE(probed.at(0).at(3).toString(),
                 QStringLiteral("https://hs.example/"));

        deliver(client, passwordChangeProbeResult(96, false, false, QString()));
        QCOMPARE(probed.count(), 1);
    }

    void refusedAccountStartsAreNotLeftPending()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        QCOMPARE(client.requestOAuthManagementUrl(QString()), 0ull);
        QCOMPARE(client.changePassword(QStringLiteral("current"),
                                       QStringLiteral("replacement"), false),
                 0ull);
        QCOMPARE(client.probePasswordChange(), 0ull);
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(client.m_operations.tombstones(), 3);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
    }

    void requestBackupProgressRefusalReturnsZero()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        QCOMPARE(client.requestBackupProgress(), 0ull);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
    }

    void retiredLifecycleDropsADeviceRenameTerminal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy renamed(&client, &MatrixClient::deviceRenamed);
        QCOMPARE(client.admitOperationForTest(
                     73, matrix::operations::Family::Identity,
                     QStringLiteral("device_rename")),
                 73ull);
        client.retireOperationsForTest();
        deliver(client, typedResult(QStringLiteral("device_renamed"), 73, true));
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void roomKeyExportTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     99, matrix::operations::Family::Export,
                     QStringLiteral("room_key_export")),
                 99ull);
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        deliver(client, roomKeyExportResult(99, true, 12, QString()));
        QCOMPARE(exported.count(), 1);
        QCOMPARE(exported.at(0).at(0).toULongLong(), 99ull);
        QCOMPARE(exported.at(0).at(1).toBool(), true);
        QCOMPARE(exported.at(0).at(2).toInt(), 12);
        QCOMPARE(exported.at(0).at(3).toString(), QString());

        deliver(client, roomKeyExportResult(99, false, 0,
                                            QStringLiteral("write_failed")));
        QCOMPARE(exported.count(), 1);
    }

    void setupInterruptedNoticeBypassesTheLedger()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QJsonObject notice =
            typedResult(QStringLiteral("backup_action_result"), 0, false);
        notice.insert(QStringLiteral("action"), QStringLiteral("enable"));
        notice.insert(QStringLiteral("category"),
                      QStringLiteral("setup_interrupted"));
        deliver(client, notice);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 0ull);
        QCOMPARE(finished.at(0).at(4).toString(),
                 QStringLiteral("setup_interrupted"));
    }

    void unadmittedAccountTerminalsAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy url(&client, &MatrixClient::oauthManagementUrlReceived);
        QSignalSpy probed(&client, &MatrixClient::passwordChangeProbed);
        QSignalSpy changed(&client, &MatrixClient::passwordChangeFinished);
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        deliver(client, oauthManagementUrlResult(
                            90, true, QStringLiteral("https://hs.example/account")));
        deliver(client, passwordChangeProbeResult(
                            91, true, true, QStringLiteral("https://hs.example/")));
        deliver(client, passwordChangeResult(92, true, QString()));
        deliver(client, roomKeyExportResult(93, true, 1, QString()));
        QCOMPARE(url.count(), 0);
        QCOMPARE(probed.count(), 0);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(exported.count(), 0);
    }
    void callSendSuccessSettlesOneTypedCompletion()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     60, matrix::operations::Family::Calls,
                     QStringLiteral("invite"), QStringLiteral("!room:example.org")),
                 60ull);
        QSignalSpy finished(&client, &MatrixClient::callSendFinished);
        deliver(client, callSendResult(60, true, QString(),
                                       QStringLiteral("call-1"),
                                       QStringLiteral("$event")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 60ull);
        QCOMPARE(finished.at(0).at(1).toBool(), true);
        QCOMPARE(finished.at(0).at(3).toString(), QStringLiteral("call-1"));
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("$event"));

        deliver(client, callSendResult(60, true, QString(),
                                       QStringLiteral("call-1"),
                                       QStringLiteral("$event")));
        QCOMPARE(finished.count(), 1);
    }

    void callSendFailureKeepsItsCategoryAndDropsALateGenericOutcome()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     61, matrix::operations::Family::Calls,
                     QStringLiteral("answer"), QStringLiteral("!room:example.org")),
                 61ull);
        QSignalSpy finished(&client, &MatrixClient::callSendFinished);
        deliver(client, callSendResult(61, false, QStringLiteral("network"),
                                       QStringLiteral("call-1"), QString()));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(1).toBool(), false);
        QCOMPARE(finished.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, genericOutcome(61, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(finished.count(), 1);
    }

    void lateCallSendResultAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     62, matrix::operations::Family::Calls,
                     QStringLiteral("negotiate"),
                     QStringLiteral("!room:example.org")),
                 62ull);
        QSignalSpy finished(&client, &MatrixClient::callSendFinished);
        client.retireOperationsForTest();
        deliver(client, callSendResult(62, true, QString(),
                                       QStringLiteral("call-1"),
                                       QStringLiteral("$event")));
        QCOMPARE(finished.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void callSendPanicOutcomeReachesTheCallControllerOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     63, matrix::operations::Family::Calls,
                     QStringLiteral("reject"), QStringLiteral("!room:example.org")),
                 63ull);
        QSignalSpy finished(&client, &MatrixClient::callSendFinished);
        deliver(client, genericOutcome(63, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 63ull);
        QCOMPARE(finished.at(0).at(1).toBool(), false);
        QCOMPARE(finished.at(0).at(2).toString(), QStringLiteral("panicked"));

        deliver(client, genericOutcome(63, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(finished.count(), 1);
    }

    void unadmittedCallSendResultIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::callSendFinished);
        deliver(client, callSendResult(64, true, QString(),
                                       QStringLiteral("call-1"),
                                       QStringLiteral("$event")));
        QCOMPARE(finished.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().unknown, 1ull);
    }

    void turnServerTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     65, matrix::operations::Family::Calls,
                     QStringLiteral("turn_servers")),
                 65ull);
        QSignalSpy turn(&client, &MatrixClient::callTurnServersReceived);
        QSignalSpy send(&client, &MatrixClient::callSendFinished);
        const QJsonObject succeeded = callTurnServersResult(
            65, true, QString(), QStringLiteral("user"),
            QStringLiteral("secret"), { QStringLiteral("turn:example.org") },
            3600);
        deliver(client, succeeded);
        QCOMPARE(turn.count(), 1);
        QCOMPARE(turn.at(0).at(0).toULongLong(), 65ull);
        QCOMPARE(turn.at(0).at(1).toBool(), true);
        QCOMPARE(turn.at(0).at(2).toString(), QStringLiteral("user"));
        QCOMPARE(turn.at(0).at(3).toString(), QStringLiteral("secret"));
        QCOMPARE(turn.at(0).at(4).toStringList(),
                 QStringList{ QStringLiteral("turn:example.org") });
        QCOMPARE(turn.at(0).at(5).toLongLong(), qint64(3600));
        QCOMPARE(send.count(), 0);

        deliver(client, succeeded);
        QCOMPARE(turn.count(), 1);
    }

    void turnServerFailureSettlesOnceAndDropsALateGenericOutcome()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     66, matrix::operations::Family::Calls,
                     QStringLiteral("turn_servers")),
                 66ull);
        QSignalSpy turn(&client, &MatrixClient::callTurnServersReceived);
        const QJsonObject failed = callTurnServersResult(
            66, false, QStringLiteral("network"), QString(), QString(),
            {}, 0);
        deliver(client, failed);
        QCOMPARE(turn.count(), 1);
        QCOMPARE(turn.at(0).at(1).toBool(), false);
        QCOMPARE(turn.at(0).at(6).toString(), QStringLiteral("network"));

        deliver(client, failed);
        QCOMPARE(turn.count(), 1);
        deliver(client, genericOutcome(66, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(turn.count(), 1);
    }

    void turnServerGenericPanicReachesTheCallControllerOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     67, matrix::operations::Family::Calls,
                     QStringLiteral("turn_servers")),
                 67ull);
        QSignalSpy turn(&client, &MatrixClient::callTurnServersReceived);
        QSignalSpy send(&client, &MatrixClient::callSendFinished);
        deliver(client, genericOutcome(67, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(turn.count(), 1);
        QCOMPARE(turn.at(0).at(0).toULongLong(), 67ull);
        QCOMPARE(turn.at(0).at(1).toBool(), false);
        QCOMPARE(turn.at(0).at(6).toString(), QStringLiteral("panicked"));
        QCOMPARE(send.count(), 0);

        deliver(client, genericOutcome(67, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(turn.count(), 1);
    }

    void lateTurnServerResultAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     68, matrix::operations::Family::Calls,
                     QStringLiteral("turn_servers")),
                 68ull);
        QSignalSpy turn(&client, &MatrixClient::callTurnServersReceived);
        client.retireOperationsForTest();
        deliver(client, callTurnServersResult(
                           68, true, QString(), QStringLiteral("user"),
                           QStringLiteral("secret"),
                           { QStringLiteral("turn:example.org") }, 3600));
        QCOMPARE(turn.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void refusedCallWrappersDropTheirLateTypedTerminal()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy finished(&client, &MatrixClient::callSendFinished);
        QSignalSpy turn(&client, &MatrixClient::callTurnServersReceived);

        quint64 before = client.m_opCounter;
        QCOMPARE(client.callHangup(QStringLiteral("!room:example.org"),
                                   QStringLiteral("call-1"),
                                   QStringLiteral("party-1"),
                                   QStringLiteral("user_hangup")),
                 0ull);
        quint64 opId = before + 1;
        QCOMPARE(client.m_opCounter, opId);
        deliver(client, callSendResult(opId, false,
                                       QStringLiteral("unavailable"),
                                       QStringLiteral("call-1"), QString()));

        before = client.m_opCounter;
        QCOMPARE(client.callSelectAnswer(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("call-1"), QStringLiteral("party-1"),
                     QStringLiteral("party-2")),
                 0ull);
        opId = before + 1;
        QCOMPARE(client.m_opCounter, opId);
        deliver(client, callSendResult(opId, false,
                                       QStringLiteral("unavailable"),
                                       QStringLiteral("call-1"), QString()));

        before = client.m_opCounter;
        QCOMPARE(client.callRtcDecline(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("$event:example.org")),
                 0ull);
        opId = before + 1;
        QCOMPARE(client.m_opCounter, opId);
        deliver(client, callSendResult(opId, false,
                                       QStringLiteral("unavailable"),
                                       QStringLiteral("call-1"), QString()));

        QVariantMap candidate;
        candidate.insert(QStringLiteral("candidate"),
                         QStringLiteral("candidate:1 1 udp 1 127.0.0.1 1 typ host"));
        before = client.m_opCounter;
        QCOMPARE(client.callCandidates(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("call-1"), QStringLiteral("party-1"),
                     { candidate }),
                 0ull);
        opId = before + 1;
        QCOMPARE(client.m_opCounter, opId);
        deliver(client, callSendResult(opId, false,
                                       QStringLiteral("unavailable"),
                                       QStringLiteral("call-1"), QString()));

        before = client.m_opCounter;
        QCOMPARE(client.requestCallTurnServers(), 0ull);
        opId = before + 1;
        QCOMPARE(client.m_opCounter, opId);
        deliver(client, callTurnServersResult(
                           opId, false, QStringLiteral("unavailable"),
                           QString(), QString(), {}, 0));

        QCOMPARE(finished.count(), 0);
        QCOMPARE(turn.count(), 0);
    }

    void rtcWrappersRefuseWithoutPendingAndDropTheirLateTerminal()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy session(&client, &MatrixClient::rtcSessionReceived);
        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);
        QSignalSpy retracted(&client, &MatrixClient::rtcMembershipRetracted);

        quint64 before = client.m_opCounter;
        QCOMPARE(client.rtcSession(QStringLiteral("!room:example.org"), false),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcSessionResult(before + 1,
                                         QStringLiteral("!room:example.org")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcTransports(QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcTransportsResult(before + 1,
                                            QStringLiteral("network")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcPublishMembership(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("https://focus.example.org"),
                     QStringLiteral("audio"), false),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcPublishedResult(before + 1, false,
                                           QStringLiteral("forbidden")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcRestartDelayedLeave(QStringLiteral("delay-1")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcRetractedResult(before + 1, false,
                                           QStringLiteral("network"),
                                           QStringLiteral("rtc_delayed_updated")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcRetractMembership(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("delay-1")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcRetractedResult(before + 1, false,
                                           QStringLiteral("network")));

        QCOMPARE(session.count(), 0);
        QCOMPARE(transports.count(), 0);
        QCOMPARE(published.count(), 0);
        QCOMPARE(retracted.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 5ull);
    }

    void rtcSessionTerminalSettlesOnceAndKeepsItsSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     80, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!room:example.org")),
                 80ull);
        QSignalSpy session(&client, &MatrixClient::rtcSessionReceived);
        QSignalSpy send(&client, &MatrixClient::callSendFinished);
        deliver(client, rtcSessionResult(80,
                                         QStringLiteral("!room:example.org")));
        QCOMPARE(session.count(), 1);
        QCOMPARE(session.at(0).at(0).toULongLong(), 80ull);
        QCOMPARE(send.count(), 0);

        deliver(client, rtcSessionResult(80,
                                         QStringLiteral("!room:example.org")));
        QCOMPARE(session.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcTransportsFailureKeepsItsTypedCategory()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     81, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_transports"),
                     QStringLiteral("!room:example.org")),
                 81ull);
        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        deliver(client, rtcTransportsResult(81, QStringLiteral("network")));
        QCOMPARE(transports.count(), 1);
        QCOMPARE(transports.at(0).at(1).toBool(), false);
        QCOMPARE(transports.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, rtcTransportsResult(81, QStringLiteral("network")));
        QCOMPARE(transports.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcMembershipTerminalsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);
        QSignalSpy retracted(&client, &MatrixClient::rtcMembershipRetracted);

        QCOMPARE(client.admitOperationForTest(
                     82, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!room:example.org")),
                 82ull);
        deliver(client, rtcPublishedResult(82, false,
                                           QStringLiteral("forbidden")));
        QCOMPARE(published.count(), 1);
        QCOMPARE(published.at(0).at(1).toBool(), false);
        QCOMPARE(published.at(0).at(2).toString(),
                 QStringLiteral("forbidden"));
        deliver(client, rtcPublishedResult(82, false,
                                           QStringLiteral("forbidden")));
        QCOMPARE(published.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     83, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_restart")),
                 83ull);
        deliver(client, rtcRetractedResult(
                           83, true, QString(),
                           QStringLiteral("rtc_delayed_updated")));
        QCOMPARE(retracted.count(), 1);
        QCOMPARE(retracted.at(0).at(1).toBool(), true);
        deliver(client, rtcRetractedResult(
                           83, true, QString(),
                           QStringLiteral("rtc_delayed_updated")));
        QCOMPARE(retracted.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     84, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_retract"),
                     QStringLiteral("!room:example.org")),
                 84ull);
        deliver(client, rtcRetractedResult(84, false,
                                           QStringLiteral("network")));
        QCOMPARE(retracted.count(), 2);
        QCOMPARE(retracted.at(1).at(1).toBool(), false);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 2ull);
    }

    void rtcLateTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     85, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!room:example.org")),
                 85ull);
        QSignalSpy session(&client, &MatrixClient::rtcSessionReceived);
        client.retireOperationsForTest();
        deliver(client, rtcSessionResult(85,
                                         QStringLiteral("!room:example.org")));
        QCOMPARE(session.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void rtcGenericFailureUsesTheFamilySignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);
        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        QSignalSpy send(&client, &MatrixClient::callSendFinished);

        QCOMPARE(client.admitOperationForTest(
                     86, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!room:example.org")),
                 86ull);
        deliver(client, genericOutcome(86, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(published.count(), 1);
        QCOMPARE(published.at(0).at(1).toBool(), false);
        QCOMPARE(published.at(0).at(2).toString(),
                 QStringLiteral("panicked"));

        QCOMPARE(client.admitOperationForTest(
                     87, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_transports"),
                     QStringLiteral("!room:example.org")),
                 87ull);
        deliver(client, genericOutcome(87, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(transports.count(), 1);
        QCOMPARE(transports.at(0).at(1).toBool(), false);
        QCOMPARE(transports.at(0).at(2).toString(),
                 QStringLiteral("panicked"));
        QCOMPARE(send.count(), 0);
    }

    void refusedRtcSendWrappersDropTheirLateTypedTerminal()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy hand(&client, &MatrixClient::rtcHandResult);

        quint64 before = client.m_opCounter;
        QCOMPARE(client.rtcSendMediaKey(QStringLiteral("!room:example.org"),
                                        QStringLiteral("AAAAAAAAAAAAAAAAAAAAAA=="),
                                        1, QStringLiteral("[]")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcKeySentResult(before + 1, true, QString(), 1, 1));

        before = client.m_opCounter;
        QCOMPARE(client.rtcSendCallReaction(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("$membership"),
                     QString::fromUtf8("👍"), QString()),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcSendResultEvent(before + 1, true, QString(),
                                           QStringLiteral("$event")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcSetHandRaised(QStringLiteral("!room:example.org"),
                                         QStringLiteral("$membership"),
                                         QString(), true),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcHandResultEvent(before + 1, true, true, QString(),
                                           QStringLiteral("$hand")));

        QCOMPARE(keySent.count(), 0);
        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(hand.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 3ull);
    }

    void rtcSendAdmissionRefusesWhenTheLedgerIsFull()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        for (quint64 op = 10000; op < 10000 + 512; ++op) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Calls,
                         QStringLiteral("fill")),
                     op);
        }
        const quint64 refused =
            client.operationDiagnosticsForTest().refusedBusy;
        QCOMPARE(client.rtcSendMediaKey(QStringLiteral("!room:example.org"),
                                        QStringLiteral("AAAAAAAAAAAAAAAAAAAAAA=="),
                                        1,
                                        QStringLiteral(
                                            "[{\"user_id\":\"@b:example.org\","
                                            "\"device_id\":\"B\"}]")),
                 0ull);
        QCOMPARE(client.rtcSendCallReaction(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("$membership"),
                     QString::fromUtf8("👍"), QString()),
                 0ull);
        QCOMPARE(client.rtcSetHandRaised(QStringLiteral("!room:example.org"),
                                         QStringLiteral("$membership"),
                                         QString(), true),
                 0ull);
        QCOMPARE(client.operationDiagnosticsForTest().refusedBusy,
                 refused + 3);
    }

    void rtcMediaKeyTerminalSettlesOnceAndKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     90, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_media_key"),
                     QStringLiteral("!room:example.org")),
                 90ull);
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        deliver(client, rtcKeySentResult(90, true, QString(), 2, 3));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(keySent.at(0).at(0).toULongLong(), 90ull);
        QCOMPARE(keySent.at(0).at(1).toBool(), true);
        QCOMPARE(keySent.at(0).at(3).toInt(), 2);
        QCOMPARE(keySent.at(0).at(4).toInt(), 3);

        deliver(client, rtcKeySentResult(90, true, QString(), 2, 3));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcMediaKeyFailureKeepsItsTypedCategory()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     91, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_media_key"),
                     QStringLiteral("!room:example.org")),
                 91ull);
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        deliver(client, rtcKeySentResult(91, false,
                                         QStringLiteral("network"), 0, 4));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(keySent.at(0).at(1).toBool(), false);
        QCOMPARE(keySent.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, genericOutcome(91, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(keySent.count(), 1);
    }

    void rtcCallReactionTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     92, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_call_reaction"),
                     QStringLiteral("!room:example.org")),
                 92ull);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        deliver(client, rtcSendResultEvent(92, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(0).toULongLong(), 92ull);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), true);
        QCOMPARE(sendFinished.at(0).at(3).toString(),
                 QStringLiteral("$event"));

        deliver(client, rtcSendResultEvent(92, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcNotifyTypedResultStaysUncorrelatedButDelivered()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        deliver(client, rtcSendResultEvent(93, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(0).toULongLong(), 93ull);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), true);
    }

    void rtcHandTerminalsSettleOnceAndKeepTheirKind()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy hand(&client, &MatrixClient::rtcHandResult);

        QCOMPARE(client.admitOperationForTest(
                     94, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_hand_raise"),
                     QStringLiteral("!room:example.org")),
                 94ull);
        deliver(client, rtcHandResultEvent(94, true, true, QString(),
                                           QStringLiteral("$hand")));
        QCOMPARE(hand.count(), 1);
        QCOMPARE(hand.at(0).at(0).toULongLong(), 94ull);
        QCOMPARE(hand.at(0).at(1).toBool(), true);
        QCOMPARE(hand.at(0).at(2).toBool(), true);
        QCOMPARE(hand.at(0).at(4).toString(), QStringLiteral("$hand"));
        deliver(client, rtcHandResultEvent(94, true, true, QString(),
                                           QStringLiteral("$hand")));
        QCOMPARE(hand.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     95, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_hand_lower"),
                     QStringLiteral("!room:example.org")),
                 95ull);
        deliver(client, rtcHandResultEvent(95, false, false,
                                           QStringLiteral("forbidden"),
                                           QString()));
        QCOMPARE(hand.count(), 2);
        QCOMPARE(hand.at(1).at(1).toBool(), false);
        QCOMPARE(hand.at(1).at(2).toBool(), false);
        QCOMPARE(hand.at(1).at(3).toString(), QStringLiteral("forbidden"));
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcNotifyAndReadHandsRefuseWhenTheLedgerIsFull()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        for (quint64 op = 10000; op < 10000 + 512; ++op) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Calls,
                         QStringLiteral("fill")),
                     op);
        }
        const quint64 refused =
            client.operationDiagnosticsForTest().refusedBusy;
        QCOMPARE(client.rtcNotify(QStringLiteral("!room:example.org"),
                                  QStringLiteral("ring"),
                                  QStringLiteral("audio"), 30000,
                                  QStringLiteral("$membership")),
                 0ull);
        QCOMPARE(client.rtcReadRaisedHands(
                     QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(client.operationDiagnosticsForTest().refusedBusy,
                 refused + 2);
    }

    void refusedRtcNotifyAndReadHandsDropTheirLateTypedTerminal()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);

        quint64 before = client.m_opCounter;
        QCOMPARE(client.rtcNotify(QStringLiteral("!room:example.org"),
                                  QStringLiteral("ring"),
                                  QStringLiteral("audio"), 30000,
                                  QStringLiteral("$membership")),
                 0ull);
        deliver(client, rtcSendResultEvent(before + 1, true, QString(),
                                           QStringLiteral("$event")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcReadRaisedHands(
                     QStringLiteral("!room:example.org")),
                 0ull);
        deliver(client, rtcHandsEvent(before + 1,
                                      QStringLiteral("!room:example.org")));

        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(handsReceived.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 2ull);
    }

    void rtcHandsTerminalSettlesOnceAndKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     98, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"),
                     QStringLiteral("!room:example.org")),
                 98ull);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);
        deliver(client, rtcHandsEvent(98,
                                      QStringLiteral("!room:example.org")));
        QCOMPARE(handsReceived.count(), 1);
        QCOMPARE(handsReceived.at(0).at(0).toULongLong(), 98ull);
        QCOMPARE(handsReceived.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        const QVariantList hands = handsReceived.at(0).at(2).toList();
        QCOMPARE(hands.size(), 1);
        QCOMPARE(hands.at(0).toMap()
                     .value(QStringLiteral("reactionEventId")).toString(),
                 QStringLiteral("$reaction"));

        deliver(client, rtcHandsEvent(98,
                                      QStringLiteral("!room:example.org")));
        QCOMPARE(handsReceived.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcNotifyTypedTerminalSettlesOnceAfterAdmission()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     99, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_notify"),
                     QStringLiteral("!room:example.org")),
                 99ull);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy callSend(&client, &MatrixClient::callSendFinished);
        deliver(client, rtcSendResultEvent(99, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(0).toULongLong(), 99ull);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), true);
        QCOMPARE(sendFinished.at(0).at(3).toString(),
                 QStringLiteral("$event"));
        QCOMPARE(callSend.count(), 0);

        deliver(client, rtcSendResultEvent(99, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcNotifyAndReadHandsGenericFailureUsesTheirFamilySignals()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);
        QSignalSpy callSend(&client, &MatrixClient::callSendFinished);

        QCOMPARE(client.admitOperationForTest(
                     100, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_notify"),
                     QStringLiteral("!room:example.org")),
                 100ull);
        deliver(client, genericOutcome(100, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), false);
        QCOMPARE(sendFinished.at(0).at(2).toString(),
                 QStringLiteral("panicked"));

        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"),
                     QStringLiteral("!room:example.org")),
                 101ull);
        deliver(client, genericOutcome(101, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(callSend.count(), 0);
        QCOMPARE(handsReceived.count(), 0);
    }

    void rtcSendGenericFailureUsesTheFamilySignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy hand(&client, &MatrixClient::rtcHandResult);

        QCOMPARE(client.admitOperationForTest(
                     96, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_hand_lower"),
                     QStringLiteral("!room:example.org")),
                 96ull);
        deliver(client, genericOutcome(96, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(hand.count(), 1);
        QCOMPARE(hand.at(0).at(1).toBool(), false);
        QCOMPARE(hand.at(0).at(2).toBool(), false);
        QCOMPARE(hand.at(0).at(3).toString(), QStringLiteral("panicked"));

        QCOMPARE(client.admitOperationForTest(
                     97, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_media_key"),
                     QStringLiteral("!room:example.org")),
                 97ull);
        deliver(client, genericOutcome(97, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(keySent.at(0).at(1).toBool(), false);
        QCOMPARE(keySent.at(0).at(2).toString(), QStringLiteral("timeout"));
        QCOMPARE(sendFinished.count(), 0);
    }

    void legacyUncorrelatedTerminalsStayWithTheirSingleConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!legacy:example.org");
        QSignalSpy action(&client, &MatrixClient::roomActionFailed);
        QSignalSpy markRead(&client, &MatrixClient::markRoomReadFailed);
        QSignalSpy advanced(&client, &MatrixClient::readMarkerAdvanced);

        deliver(client, QJsonObject{ { QStringLiteral("type"),
                                       QStringLiteral("room_action_error") },
                                     { QStringLiteral("room_id"), room },
                                     { QStringLiteral("action"),
                                       QStringLiteral("favourite") },
                                     { QStringLiteral("reason"),
                                       QStringLiteral("forbidden") } });
        QCOMPARE(action.count(), 1);
        QCOMPARE(action.at(0).at(0).toString(), QStringLiteral("favourite"));
        QCOMPARE(action.at(0).at(1).toString(), room);

        deliver(client, QJsonObject{ { QStringLiteral("type"),
                                       QStringLiteral("room_action_error") },
                                     { QStringLiteral("room_id"), room },
                                     { QStringLiteral("action"),
                                       QStringLiteral("mark_read") },
                                     { QStringLiteral("reason"),
                                       QStringLiteral("forbidden") } });
        QCOMPARE(markRead.count(), 1);
        QCOMPARE(markRead.at(0).at(0).toString(), room);

        deliver(client, QJsonObject{ { QStringLiteral("type"),
                                       QStringLiteral("read_marker_advanced") },
                                     { QStringLiteral("room_id"), room },
                                     { QStringLiteral("event_id"),
                                       QStringLiteral("$event:example.org") } });
        QCOMPARE(advanced.count(), 1);
        QCOMPARE(advanced.at(0).at(0).toString(), room);
    }
#endif
};

QTEST_MAIN(OperationLedgerTest)
#include "OperationLedgerTest.moc"
