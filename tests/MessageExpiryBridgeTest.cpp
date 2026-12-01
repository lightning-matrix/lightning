#include "matrix/RustSdkMatrixClient.h"

#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "matrix_rust.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

namespace {

const QString kRoom = QStringLiteral("!expiry-bridge:example.org");
const QString kEvent = QStringLiteral("$expiry-bridge:example.org");
const QString kRoot = QStringLiteral("$expiry-root:example.org");

QJsonObject scheduledResult(quint64 opId, bool ok, const QString &category,
                            qint64 retryAfterMs = -1,
                            const QString &roomId = kRoom,
                            const QString &eventId = kEvent)
{
    QJsonObject payload{
        { QStringLiteral("type"), QStringLiteral("scheduled_redaction_finished") },
        { QStringLiteral("op_id"), double(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("event_id"), eventId },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
    };
    if (retryAfterMs >= 0)
        payload.insert(QStringLiteral("retry_after_ms"), double(retryAfterMs));
    return payload;
}

}

class MessageExpiryBridgeTest : public QObject
{
    Q_OBJECT

    static void remember(RustSdkMatrixClient &client, quint64 op,
                         quint64 generation)
    {
        client.m_pendingScheduledRedactions.insert(
            op, RustSdkMatrixClient::PendingScheduledRedaction{
                    generation, client.m_handleGeneration, kRoom, kEvent });
    }

private Q_SLOTS:
    void theBaseBackendDoesNotSupportScheduledRedaction()
    {
        MockMatrixClient client;
        QCOMPARE(client.requestScheduledOwnRedaction(kRoom, kEvent), quint64(0));
        QVERIFY(!client.supportsScheduledRedaction());
    }

    void opIdsAreNonZeroAndUnique()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_lifecycle.beginSession();
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        const quint64 first = client.requestScheduledOwnRedaction(kRoom, kEvent);
        const quint64 second = client.requestScheduledOwnRedaction(kRoom, kEvent);

        QVERIFY(first != 0);
        QVERIFY(second != 0);
        QVERIFY(first != second);
        QVERIFY(client.supportsScheduledRedaction());
        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 2);
        QCOMPARE(finished.at(0).at(0).toULongLong(), first);
        QCOMPARE(finished.at(1).at(0).toULongLong(), second);
    }

    void anImmediateRefusalArrivesAsynchronouslyExactlyOnce()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_lifecycle.beginSession();
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        const quint64 op = client.requestScheduledOwnRedaction(kRoom, kEvent);
        QVERIFY(op != 0);
        QCOMPARE(finished.count(), 0);

        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 1);
        const QList<QVariant> args = finished.at(0);
        QCOMPARE(args.at(0).toULongLong(), op);
        QCOMPARE(args.at(1).toString(), kRoom);
        QCOMPARE(args.at(2).toString(), kEvent);
        QCOMPARE(args.at(3).toBool(), false);
        QCOMPARE(args.at(4).toString(), QStringLiteral("rejected"));
        QCOMPARE(args.at(5).toLongLong(), qint64(-1));

        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 1);
    }

    void aFreshNoHandleClientStillRefusesAsynchronously()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        const quint64 op = client.requestScheduledOwnRedaction(kRoom, kEvent);
        QVERIFY(op != 0);
        QCOMPARE(finished.count(), 0);

        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), op);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("rejected"));
        QCOMPARE(finished.at(0).at(5).toLongLong(), qint64(-1));
    }

    void aCompositeThreadIdIsRefusedBeforeTheFfiBoundary()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        const quint64 generation = client.m_lifecycle.beginSession();
        client.m_handleGeneration = generation;
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        const QString composite = MatrixClient::threadTimelineId(kRoom, kRoot);
        client.m_scheduledRedactionFfiCalls = 0;
        const quint64 op = client.requestScheduledOwnRedaction(composite, kEvent);
        QVERIFY(op != 0);
        QCOMPARE(finished.count(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), op);
        QCOMPARE(finished.at(0).at(3).toBool(), false);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("rejected"));
        QCOMPARE(client.m_scheduledRedactionFfiCalls, quint64(0));

        const QString nullRoom =
            QStringLiteral("!room") + QChar(0) + QStringLiteral(":example.org");
        finished.clear();
        const quint64 nullRoomOp =
            client.requestScheduledOwnRedaction(nullRoom, kEvent);
        QVERIFY(nullRoomOp != 0);
        QCOMPARE(finished.count(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), nullRoomOp);
        QCOMPARE(finished.at(0).at(1).toString(), nullRoom);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("rejected"));
        QCOMPARE(client.m_scheduledRedactionFfiCalls, quint64(0));

        const QString nullEvent =
            QStringLiteral("$event") + QChar(0) + QStringLiteral(":example.org");
        finished.clear();
        const quint64 nullEventOp =
            client.requestScheduledOwnRedaction(kRoom, nullEvent);
        QVERIFY(nullEventOp != 0);
        QCOMPARE(finished.count(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), nullEventOp);
        QCOMPARE(finished.at(0).at(2).toString(), nullEvent);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("rejected"));
        QCOMPARE(client.m_scheduledRedactionFfiCalls, quint64(0));

        finished.clear();
        const quint64 valid = client.requestScheduledOwnRedaction(kRoom, kEvent);
        QVERIFY(valid != 0);
        QCOMPARE(client.m_scheduledRedactionFfiCalls, quint64(1));
        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("rejected"));
    }

    void aRequestDuringSignOutWithTheHandleStillInstalledSkipsTheFfi()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        const quint64 generation = client.m_lifecycle.beginSession();
        client.m_handleGeneration = generation;
        client.m_lifecycle.beginSignOut(generation);
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        client.m_scheduledRedactionFfiCalls = 0;
        const quint64 op = client.requestScheduledOwnRedaction(kRoom, kEvent);
        QVERIFY(op != 0);
        QCOMPARE(finished.count(), 0);

        QCoreApplication::processEvents();
        QCOMPARE(client.m_scheduledRedactionFfiCalls, quint64(0));
        QCOMPARE(finished.count(), 0);
    }

    void aRequestAfterLifecycleInvalidationWithTheHandleInstalledSkipsTheFfi()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        const quint64 generation = client.m_lifecycle.beginSession();
        client.m_handleGeneration = generation;
        client.m_lifecycle.invalidate();
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        client.m_scheduledRedactionFfiCalls = 0;
        const quint64 op = client.requestScheduledOwnRedaction(kRoom, kEvent);
        QVERIFY(op != 0);
        QCOMPARE(finished.count(), 0);

        QCoreApplication::processEvents();
        QCOMPARE(client.m_scheduledRedactionFfiCalls, quint64(0));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), op);
        QCOMPARE(finished.at(0).at(1).toString(), kRoom);
        QCOMPARE(finished.at(0).at(2).toString(), kEvent);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("rejected"));
    }

    void aRequestFromTheDetachAbandonedCallbackSkipsTheFfi()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            if (client.m_rustHandle) {
                mx_rust_destroy(client.m_rustHandle);
                client.m_rustHandle = nullptr;
            }
        });
        const quint64 generation = client.m_lifecycle.beginSession();
        client.m_handleGeneration = generation;
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);
        quint64 op = 0;
        bool handleInstalled = false;
        connect(&client, &MatrixClient::sendsAbandoned, this, [&] {
            handleInstalled = client.m_rustHandle != nullptr;
            client.m_scheduledRedactionFfiCalls = 0;
            op = client.requestScheduledOwnRedaction(kRoom, kEvent);
        });

        QVERIFY(client.detachSession());
        QVERIFY(handleInstalled);
        QVERIFY(op != 0);
        QCOMPARE(client.m_scheduledRedactionFfiCalls, quint64(0));
        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 0);
    }

    void aResultForAnotherLifecycleIsIgnored()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const quint64 oldGeneration = client.m_lifecycle.beginSession();
        const quint64 op = client.nextOpId();
        remember(client, op, oldGeneration);
        client.m_lifecycle.beginSession();
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        client.handleRustEventForTest(scheduledResult(op, true, QString()));

        QCOMPARE(finished.count(), 0);
    }

    void aResultForAReplacedHandleIsIgnored()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const quint64 generation = client.m_lifecycle.beginSession();
        const quint64 op = client.nextOpId();
        remember(client, op, generation);
        ++client.m_handleGeneration;
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        client.handleRustEventForTest(scheduledResult(op, true, QString()));

        QCOMPARE(finished.count(), 0);
    }

    void aMismatchedTargetIsIgnoredWithoutConsumingThePendingOp()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const quint64 generation = client.m_lifecycle.beginSession();
        const quint64 op = client.nextOpId();
        remember(client, op, generation);
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        client.handleRustEventForTest(
            scheduledResult(op, true, QString(), -1,
                            QStringLiteral("!other:example.org"), kEvent));
        QCOMPARE(finished.count(), 0);
        QVERIFY(client.m_pendingScheduledRedactions.contains(op));

        client.handleRustEventForTest(
            scheduledResult(op, true, QString(), -1, kRoom,
                            QStringLiteral("$other:example.org")));
        QCOMPARE(finished.count(), 0);
        QVERIFY(client.m_pendingScheduledRedactions.contains(op));

        client.handleRustEventForTest(scheduledResult(op, true, QString()));
        QCOMPARE(finished.count(), 1);
        QVERIFY(!client.m_pendingScheduledRedactions.contains(op));
    }

    void anUnknownOpIsIgnoredAndACurrentResultArrivesOnce()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const quint64 generation = client.m_lifecycle.beginSession();
        QSignalSpy finished(&client, &MatrixClient::scheduledRedactionFinished);

        client.handleRustEventForTest(
            scheduledResult(client.nextOpId(), true, QString()));
        QCOMPARE(finished.count(), 0);

        const quint64 op = client.nextOpId();
        remember(client, op, generation);
        const QJsonObject result =
            scheduledResult(op, false, QStringLiteral("rate_limited"), 2500);
        client.handleRustEventForTest(result);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), op);
        QCOMPARE(finished.at(0).at(3).toBool(), false);
        QCOMPARE(finished.at(0).at(4).toString(),
                 QStringLiteral("rate_limited"));
        QCOMPARE(finished.at(0).at(5).toLongLong(), qint64(2500));

        client.handleRustEventForTest(result);
        QCOMPARE(finished.count(), 1);
    }

    void aScheduledResultDoesNotEmitASecondInvalidation()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const quint64 generation = client.m_lifecycle.beginSession();
        const quint64 op = client.nextOpId();
        remember(client, op, generation);
        QSignalSpy redacted(&client, &MatrixClient::eventRedacted);

        client.handleRustEventForTest(scheduledResult(op, true, QString()));

        QCOMPARE(redacted.count(), 0);
    }
};

QTEST_GUILESS_MAIN(MessageExpiryBridgeTest)
#include "MessageExpiryBridgeTest.moc"
