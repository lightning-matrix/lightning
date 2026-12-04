// Room-key import event routing: a refusal of a competing request is not the
// terminal of the import that already owns the bridge.
#include "app/SettingsManager.h"
#include "matrix/RustSdkMatrixClient.h"

#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

class RoomKeyImportTest : public QObject
{
    Q_OBJECT

    static QJsonObject event(const QString &type)
    {
        return QJsonObject{ { QStringLiteral("type"), type } };
    }

private Q_SLOTS:
    void aRefusalDoesNotSettleTheActiveImport()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy started(&client, &RustSdkMatrixClient::roomKeyImportStarted);
        QSignalSpy progress(&client, &RustSdkMatrixClient::roomKeyImportProgress);
        QSignalSpy done(&client, &RustSdkMatrixClient::roomKeyImportDone);
        QSignalSpy failed(&client, &RustSdkMatrixClient::roomKeyImportFailed);
        QSignalSpy refused(&client, &RustSdkMatrixClient::roomKeyImportRefused);

        client.handleRustEventForTest(event(QStringLiteral("room_key_import_started")));
        QCOMPARE(started.count(), 1);
        QCOMPARE(refused.count(), 0);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(done.count(), 0);

        QJsonObject competing = event(QStringLiteral("room_key_import_refused"));
        competing.insert(QStringLiteral("category"),
                         QStringLiteral("already_running"));
        competing.insert(QStringLiteral("message"),
                         QStringLiteral("A room-key import is already in progress."));
        client.handleRustEventForTest(competing);
        QCOMPARE(refused.count(), 1);
        QCOMPARE(refused.at(0).at(0).toString(),
                 QStringLiteral("already_running"));
        QCOMPARE(failed.count(), 0);
        QCOMPARE(done.count(), 0);
        QCOMPARE(started.count(), 1);

        QJsonObject progressEvent = event(QStringLiteral("room_key_import_progress"));
        progressEvent.insert(QStringLiteral("imported"), 4);
        progressEvent.insert(QStringLiteral("total"), 8);
        client.handleRustEventForTest(progressEvent);
        QCOMPARE(progress.count(), 1);

        QJsonObject doneEvent = event(QStringLiteral("room_key_import_done"));
        doneEvent.insert(QStringLiteral("imported"), 8);
        doneEvent.insert(QStringLiteral("total"), 8);
        doneEvent.insert(QStringLiteral("affected_rooms"), 2);
        client.handleRustEventForTest(doneEvent);
        QCOMPARE(done.count(), 1);
        QVERIFY2(failed.count() == 0, "only the owning import settles");
        QCOMPARE(refused.count(), 1);
    }

    void aTerminalFailureIsStillReportedAsAFailure()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy failed(&client, &RustSdkMatrixClient::roomKeyImportFailed);
        QSignalSpy refused(&client, &RustSdkMatrixClient::roomKeyImportRefused);

        QJsonObject terminal = event(QStringLiteral("room_key_import_failed"));
        terminal.insert(QStringLiteral("category"),
                        QStringLiteral("bad_passphrase"));
        terminal.insert(QStringLiteral("message"),
                        QStringLiteral("The passphrase is incorrect."));
        client.handleRustEventForTest(terminal);

        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(1).toString(),
                 QStringLiteral("bad_passphrase"));
        QCOMPARE(refused.count(), 0);
    }
};

QTEST_MAIN(RoomKeyImportTest)
#include "RoomKeyImportTest.moc"
