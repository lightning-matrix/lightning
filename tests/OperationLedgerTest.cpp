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
        { QStringLiteral("kind"), QStringLiteral("rtc_call_reaction") },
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

    void rtcCallReactionUnknownAndEvictedTerminalsAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        const QJsonObject result = rtcSendResultEvent(
            92, true, QString(), QStringLiteral("$event"));
        deliver(client, result);
        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().unknown, 1ull);

        QCOMPARE(client.admitOperationForTest(
                     92, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_call_reaction")),
                 92ull);
        deliver(client, result);
        QCOMPARE(sendFinished.count(), 1);
        const matrix::operations::OperationLedger bounds;
        for (quint64 op = 1000; op < 1000 + bounds.capacity(); ++op) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Calls,
                         QStringLiteral("rtc_media_key")),
                     op);
            deliver(client, rtcKeySentResult(op, true, QString(), 1, 0));
        }
        const auto unknown = client.operationDiagnosticsForTest().unknown;
        deliver(client, result);
        QCOMPARE(client.operationDiagnosticsForTest().unknown, unknown + 1);
        QCOMPARE(sendFinished.count(), 1);
    }

    void unadmittedRtcNotifyResultIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        deliver(client, rtcSendResultEvent(93, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().unknown, 1ull);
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
        QSignalSpy handsFailed(&client, &MatrixClient::rtcHandsReadFailed);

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

        deliver(client, genericOutcome(before + 1, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(handsReceived.count(), 0);
        QCOMPARE(handsFailed.count(), 0);
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 3ull);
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
        QSignalSpy handsFailed(&client, &MatrixClient::rtcHandsReadFailed);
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
        deliver(client, genericOutcome(98, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(handsReceived.count(), 1);
        QCOMPARE(handsFailed.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 2ull);

        const QString room = QStringLiteral("!room:example.org");
        QCOMPARE(client.admitOperationForTest(
                     102, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"), room),
                 102ull);
        QJsonObject empty = rtcHandsEvent(102, room);
        empty.insert(QStringLiteral("hands"), QJsonArray{});
        deliver(client, empty);
        QCOMPARE(handsReceived.count(), 2);
        QCOMPARE(handsReceived.at(1).at(0).toULongLong(), 102ull);
        QVERIFY(handsReceived.at(1).at(2).toList().isEmpty());
        QCOMPARE(handsFailed.count(), 0);
        QCOMPARE(client.m_operations.pending(), 0);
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

        const matrix::operations::OperationLedger bounds;
        for (quint64 op = 1000; op < 1000 + bounds.capacity(); ++op) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Calls,
                         QStringLiteral("rtc_read_hands")),
                     op);
            deliver(client, rtcHandsEvent(op, QStringLiteral("!room:example.org")));
        }
        const auto unknown = client.operationDiagnosticsForTest().unknown;
        deliver(client, rtcSendResultEvent(99, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(client.operationDiagnosticsForTest().unknown, unknown + 1);
        QCOMPARE(sendFinished.count(), 1);
    }

    void rtcNotifyAndReadHandsGenericFailureUsesTheirFamilySignals_data()
    {
        QTest::addColumn<QString>("outcome");
        QTest::addColumn<QString>("category");
        QTest::addColumn<QString>("expected");
        QTest::newRow("failure") << QStringLiteral("failed")
                                 << QStringLiteral("network")
                                 << QStringLiteral("network");
        QTest::newRow("panic") << QStringLiteral("panicked") << QString()
                               << QStringLiteral("panicked");
        QTest::newRow("cancelled") << QStringLiteral("cancelled") << QString()
                                   << QStringLiteral("cancelled");
        QTest::newRow("missing-typed-answer") << QStringLiteral("succeeded")
                                              << QString()
                                              << QStringLiteral("unknown");
    }

    void rtcNotifyAndReadHandsGenericFailureUsesTheirFamilySignals()
    {
        QFETCH(QString, outcome);
        QFETCH(QString, category);
        QFETCH(QString, expected);
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);
        QSignalSpy handsFailed(&client, &MatrixClient::rtcHandsReadFailed);
        QSignalSpy callSend(&client, &MatrixClient::callSendFinished);
        const QString room = QStringLiteral("!room:example.org");

        QCOMPARE(client.admitOperationForTest(
                     100, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_notify"), room),
                 100ull);
        deliver(client, genericOutcome(100, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), false);
        QCOMPARE(sendFinished.at(0).at(2).toString(),
                 QStringLiteral("panicked"));

        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"), room),
                 101ull);
        QCOMPARE(client.m_operations.pending(), 1);
        const QJsonObject terminal = genericOutcome(
            101, QStringLiteral("calls"), outcome, category);
        deliver(client, terminal);
        QCOMPARE(handsFailed.count(), 1);
        QCOMPARE(handsFailed.at(0).at(0).toULongLong(), 101ull);
        QCOMPARE(handsFailed.at(0).at(1).toString(), room);
        QCOMPARE(handsFailed.at(0).at(2).toString(), expected);
        QCOMPARE(client.m_operations.pending(), 0);

        deliver(client, rtcHandsEvent(101, room));
        deliver(client, terminal);
        QCOMPARE(handsFailed.count(), 1);
        QCOMPARE(handsReceived.count(), 0);
        QCOMPARE(callSend.count(), 0);
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 2ull);
    }

    void rtcHandsLateTerminalsAfterRetirementAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);
        QSignalSpy handsFailed(&client, &MatrixClient::rtcHandsReadFailed);
        const QString room = QStringLiteral("!room:example.org");
        QCOMPARE(client.admitOperationForTest(
                     103, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"), room),
                 103ull);
        QCOMPARE(client.m_operations.pending(), 1);
        client.retireOperationsForTest();
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().detached, 1ull);
        deliver(client, genericOutcome(103, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        deliver(client, rtcHandsEvent(103, room));
        QCOMPARE(handsFailed.count(), 0);
        QCOMPARE(handsReceived.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 2ull);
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
#endif
};

QTEST_MAIN(OperationLedgerTest)
#include "OperationLedgerTest.moc"
