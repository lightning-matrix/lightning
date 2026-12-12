#include "matrix/RustSdkMatrixClient.h"
#include "matrix/MatrixClient.h"
#include "app/SettingsManager.h"

#include <QSignalSpy>
#include <QtTest>

class StoreMaintenanceTest : public QObject
{
    Q_OBJECT

    static bool maintenanceRefused(const QSignalSpy &errors)
    {
        for (const QList<QVariant> &row : errors) {
            if (row.value(0).toString().contains(QStringLiteral("Storage maintenance")))
                return true;
        }
        return false;
    }

private Q_SLOTS:
    void maintenanceGatesEverySendPath()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        MatrixClient *generic = &client;
        QVERIFY(generic->setStoreMaintenance(true));
        QVERIFY(generic->storeMaintenance());

        QSignalSpy errors(&client, &MatrixClient::errorOccurred);
        const QString room = QStringLiteral("!room:example.org");

        client.sendTextMessage(room, QStringLiteral("hi"));
        QVERIFY2(maintenanceRefused(errors), "sendTextMessage is not gated");

        errors.clear();
        client.editMessage(room, QStringLiteral("$ev"), QStringLiteral("new"),
                           QStringList{QStringLiteral("@a:example.org")});
        QVERIFY2(maintenanceRefused(errors), "mention editMessage is not gated");

        errors.clear();
        client.editMessage(room, QStringLiteral("$ev"), QStringLiteral("new"),
                           QStringList{QStringLiteral("@a:example.org")},
                           QVariantMap{{QStringLiteral("x"), QStringLiteral("y")}});
        QVERIFY2(maintenanceRefused(errors), "formatted editMessage is not gated");

        errors.clear();
        client.sendThreadReplyTo(room, QStringLiteral("$root"),
                                 QStringLiteral("$reply"), QStringLiteral("body"),
                                 QStringList{QStringLiteral("@a:example.org")},
                                 QVariantMap{{QStringLiteral("x"), QStringLiteral("y")}});
        QVERIFY2(maintenanceRefused(errors), "thread reply is not gated");

        errors.clear();
        QCOMPARE(client.sendAttachment(room, QStringLiteral("/tmp/x.bin"),
                                       QStringLiteral("x.bin"),
                                       QStringLiteral("application/octet-stream"),
                                       QString(), 0, 0, false, 0, QString()),
                 quint64(0));
        QVERIFY2(maintenanceRefused(errors), "sendAttachment is not gated");

        errors.clear();
        QCOMPARE(client.sendVoiceMessage(room, QStringLiteral("/tmp/x.ogg"),
                                         QStringLiteral("audio/ogg"), 1000,
                                         QList<int>{1}, QString()),
                 quint64(0));
        QVERIFY2(maintenanceRefused(errors), "sendVoiceMessage is not gated");

        errors.clear();
        QCOMPARE(client.callInvite(room, QStringLiteral("call1"),
                                   QStringLiteral("party1"),
                                   QStringLiteral("offer"),
                                   QStringLiteral("v=0"), 60000,
                                   QStringLiteral("@a:example.org"), QString()),
                 quint64(0));
        QVERIFY2(maintenanceRefused(errors), "callInvite is not gated");

        errors.clear();
        QCOMPARE(client.startRoomExport(room, 0, 10, 0, 0), quint64(0));
        QVERIFY2(maintenanceRefused(errors), "startRoomExport is not gated");

        errors.clear();
        QCOMPARE(client.sendRoomContent(room, QStringLiteral("{}"), QString()),
                 quint64(0));
        QVERIFY2(maintenanceRefused(errors), "sendRoomContent is not gated");

        QVERIFY(generic->setStoreMaintenance(false));
        QVERIFY(!generic->storeMaintenance());

        errors.clear();
        client.sendTextMessage(room, QStringLiteral("hi"));
        QVERIFY(!maintenanceRefused(errors));

        errors.clear();
        QCOMPARE(client.callInvite(room, QStringLiteral("call1"),
                                   QStringLiteral("party1"),
                                   QStringLiteral("offer"),
                                   QStringLiteral("v=0"), 60000,
                                   QStringLiteral("@a:example.org"), QString()),
                 quint64(0));
        QVERIFY(!maintenanceRefused(errors));
    }
};

QTEST_MAIN(StoreMaintenanceTest)
#include "StoreMaintenanceTest.moc"
