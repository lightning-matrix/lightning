
#include "matrix/RustSdkMatrixClient.h"
#include "app/SettingsManager.h"
#include "crypto/BackupController.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

class E2eeBridgeTest : public QObject
{
    Q_OBJECT

    static QJsonObject device(const QString &id, bool current, bool verified,
                              bool crossSigned, bool trusted)
    {
        return QJsonObject{
            { QStringLiteral("device_id"), id },
            { QStringLiteral("display_name"), QString() },
            { QStringLiteral("last_seen_ts"), 0 },
            { QStringLiteral("last_seen_ip"), QString() },
            { QStringLiteral("is_current"), current },
            { QStringLiteral("has_crypto_identity"), true },
            { QStringLiteral("verified"), verified },
            { QStringLiteral("cross_signed"), crossSigned },
            { QStringLiteral("trusted"), trusted },
        };
    }

private Q_SLOTS:
    void theSessionsTrustFlagSurvivesTheBridge()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy lists(&client, &RustSdkMatrixClient::deviceListUpdated);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("device_list") },
            { QStringLiteral("ok"), true },
            { QStringLiteral("devices"), QJsonArray{
                device(QStringLiteral("CURRENT"), true, true, false, false),
                device(QStringLiteral("SASONLY"), false, true, false, true),
                device(QStringLiteral("SIGNEDONLY"), false, false, true, false),
            } },
        });
        QCOMPARE(lists.count(), 1);
        const QVariantList devices = lists.first().at(1).toList();
        QCOMPARE(devices.size(), 3);
        QHash<QString, bool> trusted;
        for (const QVariant &v : devices) {
            const QVariantMap d = v.toMap();
            QVERIFY2(d.contains(QStringLiteral("trusted")),
                     "the Sessions page reads `trusted`; the bridge dropped it");
            trusted.insert(d.value(QStringLiteral("deviceId")).toString(),
                           d.value(QStringLiteral("trusted")).toBool());
        }
        QCOMPARE(trusted.value(QStringLiteral("CURRENT")), false);
        QCOMPARE(trusted.value(QStringLiteral("SASONLY")), true);
        QCOMPARE(trusted.value(QStringLiteral("SIGNEDONLY")), false);
    }

    void aFetchedUndecryptableRowIsReplacedOnceAfterItsKeyArrives()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        int decrypted = 0;
        QString decryptedId;
        QObject::connect(&client, &RustSdkMatrixClient::eventDecrypted,
                         [&](const QString &, const TimelineEvent &event) {
                             ++decrypted;
                             decryptedId = event.eventId;
                         });
        const QString room = QStringLiteral("!gap:example.org");
        const QString eventId = QStringLiteral("$gap");
        const QJsonObject row{
            { QStringLiteral("event_id"), eventId },
            { QStringLiteral("sender"), QStringLiteral("@them:example.org") },
            { QStringLiteral("body"), QString() },
            { QStringLiteral("msgtype"), QStringLiteral("encrypted") },
            { QStringLiteral("timestamp_ms"), 1000 },
            { QStringLiteral("is_encrypted"), true },
            { QStringLiteral("is_decrypted"), false },
            { QStringLiteral("undecryptable"), true },
            { QStringLiteral("error_kind"), QStringLiteral("no_key") },
            { QStringLiteral("decrypted"), false },
            { QStringLiteral("backlog"), true },
            { QStringLiteral("fetched"), true },
        };
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("timeline_event") },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), row },
        });
        QCOMPARE(decrypted, 0);

        QJsonObject plain = row;
        plain.insert(QStringLiteral("body"), QStringLiteral("the recovered line"));
        plain.insert(QStringLiteral("msgtype"), QStringLiteral("text"));
        plain.insert(QStringLiteral("is_decrypted"), true);
        plain.insert(QStringLiteral("undecryptable"), false);
        plain.insert(QStringLiteral("decrypted"), true);
        const QJsonObject event{
            { QStringLiteral("type"), QStringLiteral("event_decrypted") },
            { QStringLiteral("lifecycle"), 1 },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), plain },
        };
        client.handleRustEventForTest(event);
        client.handleRustEventForTest(event);
        QCOMPARE(decrypted, 1);
        QCOMPARE(decryptedId, eventId);
    }

    void aFetchedUtdReplacementDoesNotHideAnUnrelatedHighlightGap()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QString gapRoom;
        int gapCount = 0;
        QObject::connect(&client, &RustSdkMatrixClient::roomHighlightsUnnotified,
                         [&](const QString &room, int count) {
                             gapRoom = room;
                             gapCount += count;
                         });
        const QString room = QStringLiteral("!gap:example.org");
        const auto list = [&](int highlights) {
            const QJsonObject info{
                { QStringLiteral("id"), room },
                { QStringLiteral("name"), QStringLiteral("r") },
                { QStringLiteral("membership"), QStringLiteral("joined") },
                { QStringLiteral("unread_count"), highlights },
                { QStringLiteral("highlight_count"), highlights },
                { QStringLiteral("encrypted"), false },
                { QStringLiteral("encryption_known"), true },
            };
            client.handleRustEventForTest(QJsonObject{
                { QStringLiteral("type"), QStringLiteral("room_snapshot") },
                { QStringLiteral("rooms"), QJsonArray{ info } },
            });
        };
        list(0);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("initial_sync_done") },
        });
        QVERIFY(client.initialSyncDone());

        list(1);
        const QString eventId = QStringLiteral("$fetched");
        const QJsonObject utd{
            { QStringLiteral("event_id"), eventId },
            { QStringLiteral("sender"), QStringLiteral("@them:example.org") },
            { QStringLiteral("body"), QString() },
            { QStringLiteral("msgtype"), QStringLiteral("encrypted") },
            { QStringLiteral("timestamp_ms"), 1000 },
            { QStringLiteral("is_encrypted"), true },
            { QStringLiteral("is_decrypted"), false },
            { QStringLiteral("undecryptable"), true },
            { QStringLiteral("error_kind"), QStringLiteral("no_key") },
            { QStringLiteral("decrypted"), false },
            { QStringLiteral("backlog"), true },
            { QStringLiteral("fetched"), true },
        };
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("timeline_event") },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), utd },
        });
        QJsonObject plain = utd;
        plain.insert(QStringLiteral("body"), QStringLiteral("recovered"));
        plain.insert(QStringLiteral("msgtype"), QStringLiteral("text"));
        plain.insert(QStringLiteral("is_decrypted"), true);
        plain.insert(QStringLiteral("undecryptable"), false);
        plain.insert(QStringLiteral("decrypted"), true);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("event_decrypted") },
            { QStringLiteral("lifecycle"), 1 },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), plain },
        });

        QTRY_COMPARE_WITH_TIMEOUT(gapCount, 1, 5000);
        QCOMPARE(gapRoom, room);
    }

    void aWrongRecoveryKeyIsReportedInOurWordsNotTheSdks()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy results(&client, &RustSdkMatrixClient::keyBackupResult);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("key_backup_status") },
            { QStringLiteral("state"), QStringLiteral("failed") },
            { QStringLiteral("category"), QStringLiteral("recovery_key_wrong") },
            { QStringLiteral("message"),
              QStringLiteral("Matrix Rust SDK key backup recover failed: The MAC "
                             "check for the secret storage key failed") },
        });
        QCOMPARE(results.count(), 1);
        QCOMPARE(results.first().at(0).toString(), QStringLiteral("failed"));
        const QString shown = results.first().at(1).toString();
        QCOMPARE(shown, BackupController::recoveryFailureText(
                            QStringLiteral("recovery_key_wrong")));
        QVERIFY2(!shown.contains(QStringLiteral("MAC"))
                     && !shown.contains(QStringLiteral("SDK")),
                 qPrintable(shown));
    }

    void aFailureAfterVerificationSaysTheSessionIsVerified()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy results(&client, &RustSdkMatrixClient::keyBackupResult);
        const auto failed = [&](const char *category, bool verified, bool became) {
            client.handleRustEventForTest(QJsonObject{
                { QStringLiteral("type"), QStringLiteral("key_backup_status") },
                { QStringLiteral("state"), QStringLiteral("failed") },
                { QStringLiteral("category"), QLatin1String(category) },
                { QStringLiteral("session_verified"), verified },
                { QStringLiteral("became_verified"), became },
            });
            return results.last().at(1).toString();
        };
        const QString became = failed("network", true, true);
        QVERIFY2(became.contains(QStringLiteral("now verified")), qPrintable(became));
        QVERIFY2(!became.contains(QStringLiteral("Verify this session")),
                 qPrintable(became));
        const QString already = failed("network", true, false);
        QVERIFY2(already.contains(QStringLiteral("is verified"))
                     && !already.contains(QStringLiteral("now")),
                 qPrintable(already));
        QVERIFY(!failed("network", false, false).contains(QStringLiteral("verified")));
        QCOMPARE(failed("recovery_key_wrong", true, false),
                 BackupController::recoveryFailureText(
                     QStringLiteral("recovery_key_wrong")));
        QCOMPARE(failed("recovery_key_malformed", true, false),
                 BackupController::recoveryFailureText(
                     QStringLiteral("recovery_key_malformed")));
    }

    void aDeferredReopenRunsOnlyForATimelineStillOpenAndStillOwed()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_recoveryReopens.setWindowMsForTest(40);
        const QString room = QStringLiteral("!r:example.org");
        int reopened = 0;
        int asked = 0;
        const auto admit = [&] {
            return client.admitRecoveryReopen(
                room, "test",
                [&client, &asked, room] {
                    ++asked;
                    return client.roomTimelineStillOpen(room);
                },
                [&reopened] { ++reopened; });
        };
        const auto exhaust = [&] {
            for (int i = 0; i < matrix::RecoveryReopenBudget::kMaxReopens; ++i)
                QVERIFY(admit());
            QVERIFY(!admit());
        };

        client.m_timelineTracker.request(room);
        exhaust();
        QTRY_COMPARE_WITH_TIMEOUT(reopened, 1, 2000);
        QTest::qWait(120);
        QCOMPARE(reopened, 1);
        QCOMPARE(asked, 1);

        client.m_recoveryReopens.clear();
        exhaust();
        client.m_timelineTracker.request(QStringLiteral("!other:example.org"));
        QTRY_COMPARE_WITH_TIMEOUT(asked, 2, 2000);
        QTest::qWait(120);
        QCOMPARE(reopened, 1);

        client.m_timelineTracker.request(room);
        client.m_recoveryReopens.clear();
        exhaust();
        client.m_recoveryReopens.clear();
        QTest::qWait(200);
        QCOMPARE(reopened, 1);
        QCOMPARE(asked, 2);
    }
};

QTEST_MAIN(E2eeBridgeTest)
#include "E2eeBridgeTest.moc"
