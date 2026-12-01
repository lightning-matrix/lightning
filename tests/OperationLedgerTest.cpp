#include "app/SettingsManager.h"
#include "matrix/OperationLedger.h"

#include <QEvent>
#include <QJsonDocument>
#include <QJsonObject>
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

    void exportRefusalKeepsItsCategoryAndIsRecordedOnce()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_handleGeneration = client.m_lifecycle.beginSession();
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

    void queuedExportRefusalIsDroppedAfterRetirement_data()
    {
        QTest::addColumn<int>("retirement");
        QTest::newRow("invalidated") << 0;
        QTest::newRow("new-session") << 1;
        QTest::newRow("sign-out") << 2;
    }

    void queuedExportRefusalIsDroppedAfterRetirement()
    {
        QFETCH(int, retirement);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_handleGeneration = client.m_lifecycle.beginSession();
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        client.m_loggedIn = true;
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        const quint64 opId = client.exportRoomKeys(
            dir.filePath(QStringLiteral("keys.txt")),
            QStringLiteral("a passphrase long enough"));
        QVERIFY(opId != 0);
        QCOMPARE(exported.count(), 0);
        client.retireOperationsForTest();
        if (retirement == 0)
            client.m_lifecycle.invalidate();
        else if (retirement == 1)
            client.m_lifecycle.beginSession();
        else
            client.m_lifecycle.beginSignOut(client.m_handleGeneration);
        QCoreApplication::sendPostedEvents(&client, QEvent::MetaCall);
        QCOMPARE(exported.count(), 0);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
        client.m_loggedIn = false;
    }
#endif
};

QTEST_MAIN(OperationLedgerTest)
#include "OperationLedgerTest.moc"
