#include "app/TrayAvailabilityWatch.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>

namespace {
const QString kService = QStringLiteral("org.kde.StatusNotifierWatcher");
const QString kPath = QStringLiteral("/StatusNotifierWatcher");
}

class TrayAvailabilityWatchTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        const QString daemon = QStandardPaths::findExecutable("dbus-daemon");
        if (daemon.isEmpty())
            return;
        QStringList args{ QStringLiteral("--nofork"),
                          QStringLiteral("--print-address=1") };
        const QString packaged = QFileInfo(daemon).absolutePath()
            + QStringLiteral("/../share/dbus-1/session.conf");
        args << (QFileInfo::exists(packaged)
                     ? QStringLiteral("--config-file=%1")
                           .arg(QFileInfo(packaged).canonicalFilePath())
                     : QStringLiteral("--session"));
        m_daemon.start(daemon, args);
        QVERIFY(m_daemon.waitForStarted(5000));
        QVERIFY(m_daemon.waitForReadyRead(5000));
        m_address = QString::fromUtf8(m_daemon.readLine()).trimmed();
        QVERIFY(!m_address.isEmpty());
    }

    void cleanupTestCase()
    {
        if (m_daemon.state() != QProcess::NotRunning) {
            m_daemon.kill();
            m_daemon.waitForFinished(3000);
        }
    }

    void cleanup()
    {
        for (const char *name : { "tray-client", "tray-host" })
            QDBusConnection::disconnectFromBus(QString::fromLatin1(name));
    }

    void aPresentWatcherIsNeverPolledAndItsChangesAskOnce()
    {
        if (m_address.isEmpty())
            QSKIP("dbus-daemon not found; this suite needs a private bus");
        QDBusConnection host = connectAs("tray-host");
        QVERIFY(host.registerService(kService));

        TrayAvailabilityWatch watch;
        watch.setPollIntervalMs(20);
        QSignalSpy checks(&watch, &TrayAvailabilityWatch::checkNeeded);
        watch.start(connectAs("tray-client"), true);
        QVERIFY(!watch.polling());
        QTest::qWait(200);
        QCOMPARE(checks.count(), 0);

        QVERIFY(host.send(QDBusMessage::createSignal(
            kPath, kService, QStringLiteral("StatusNotifierHostRegistered"))));
        QTRY_COMPARE(checks.count(), 1);
        QVERIFY(host.send(QDBusMessage::createSignal(
            kPath, kService, QStringLiteral("StatusNotifierHostUnregistered"))));
        QTRY_COMPARE(checks.count(), 2);

        // Gone: ask once, then the legacy poll takes over.
        QVERIFY(host.unregisterService(kService));
        QTRY_VERIFY(checks.count() >= 3);
        QTRY_VERIFY(watch.polling());
        QTRY_VERIFY(checks.count() >= 5);

        QVERIFY(host.registerService(kService));
        QTRY_VERIFY(!watch.polling());
        const int settled = checks.count();
        QTest::qWait(200);
        QCOMPARE(checks.count(), settled);
    }

    void withoutALegacyTrayAnAbsentWatcherIsNotPolled()
    {
        if (m_address.isEmpty())
            QSKIP("dbus-daemon not found; this suite needs a private bus");
        TrayAvailabilityWatch watch;
        watch.setPollIntervalMs(20);
        QSignalSpy checks(&watch, &TrayAvailabilityWatch::checkNeeded);
        watch.start(connectAs("tray-client"), false);
        QVERIFY(!watch.polling());

        QDBusConnection host = connectAs("tray-host");
        QVERIFY(host.registerService(kService));
        QTRY_COMPARE(checks.count(), 1);
        QVERIFY(host.unregisterService(kService));
        QTRY_COMPARE(checks.count(), 2);
        QVERIFY(!watch.polling());
    }

    void aMissingBusStillChecksForALegacyTray()
    {
        TrayAvailabilityWatch watch;
        watch.setPollIntervalMs(20);
        QSignalSpy checks(&watch, &TrayAvailabilityWatch::checkNeeded);
        watch.start(QDBusConnection(QStringLiteral("tray-no-such-bus")), true);
        QTRY_VERIFY(checks.count() >= 2);
    }

    void theControllerAsksOnlyThroughTheWatch()
    {
        QFile file(QStringLiteral(REPO_ROOT "/src/app/AppController.cpp"));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString source = QString::fromUtf8(file.readAll());
        QVERIFY(source.contains(QStringLiteral("m_trayWatch.start()")));
        QVERIFY(!source.contains(QStringLiteral("m_trayAvailabilityTimer")));
    }

private:
    QDBusConnection connectAs(const char *name)
    {
        return QDBusConnection::connectToBus(m_address,
                                             QString::fromLatin1(name));
    }

    QProcess m_daemon;
    QString m_address;
};

QTEST_GUILESS_MAIN(TrayAvailabilityWatchTest)
#include "TrayAvailabilityWatchTest.moc"
