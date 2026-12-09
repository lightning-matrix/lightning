#include "app/SettingsManager.h"

#include "i18n/TimeLocale.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <optional>

namespace {

const auto kPortalService = QStringLiteral("org.freedesktop.portal.Desktop");
const auto kPortalPath = QStringLiteral("/org/freedesktop/portal/desktop");
const auto kPortalInterface = QStringLiteral("org.freedesktop.portal.Settings");
const auto kGnomeInterface = QStringLiteral("org.gnome.desktop.interface");
const auto kGnomeClockFormat = QStringLiteral("clock-format");

class FakeSettingsPortal : public QDBusVirtualObject
{
public:
    explicit FakeSettingsPortal(const QDBusConnection &bus) : m_bus(bus) {}

    QString introspect(const QString &) const override
    {
        return QStringLiteral(
            "<interface name=\"org.freedesktop.portal.Settings\">"
            "<method name=\"Read\"><arg type=\"s\" direction=\"in\"/>"
            "<arg type=\"s\" direction=\"in\"/>"
            "<arg type=\"v\" direction=\"out\"/></method>"
            "<method name=\"ReadOne\"><arg type=\"s\" direction=\"in\"/>"
            "<arg type=\"s\" direction=\"in\"/>"
            "<arg type=\"v\" direction=\"out\"/></method>"
            "<signal name=\"SettingChanged\"><arg type=\"s\"/>"
            "<arg type=\"s\"/><arg type=\"v\"/></signal>"
            "</interface>");
    }

    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &) override
    {
        if (message.member() != QLatin1String("Read")
            && message.member() != QLatin1String("ReadOne")) {
            m_bus.send(message.createReply());
            return true;
        }
        const QString ns = message.arguments().value(0).toString();
        const QString key = message.arguments().value(1).toString();
        if (ns == kGnomeInterface && key == kGnomeClockFormat
            && m_clockFormat.has_value()) {
            m_bus.send(message.createReply(QVariant::fromValue(
                QDBusVariant(QVariant(*m_clockFormat)))));
        } else {
            m_bus.send(message.createErrorReply(QDBusError::UnknownProperty,
                                                QStringLiteral("no")));
        }
        return true;
    }

    void setClockFormat(std::optional<QString> format)
    {
        m_clockFormat = std::move(format);
    }

    bool hasClockFormat() const { return m_clockFormat.has_value(); }

    void emitClockFormatChanged(const QString &format)
    {
        m_clockFormat = format;
        QDBusMessage signal = QDBusMessage::createSignal(
            kPortalPath, kPortalInterface, QStringLiteral("SettingChanged"));
        signal << kGnomeInterface << kGnomeClockFormat
               << QVariant::fromValue(QDBusVariant(QVariant(format)));
        m_bus.send(signal);
    }

private:
    QDBusConnection m_bus;
    std::optional<QString> m_clockFormat;
};

void setTimeLocale(const char *locale)
{
    qunsetenv("LC_ALL");
    qputenv("LANG", locale);
    qputenv("LC_TIME", locale);
}

QString writeCosmicMilitaryTime(const QString &configHome, const QString &value)
{
    const QString directory = configHome
        + QStringLiteral("/cosmic/com.system76.CosmicAppletTime/v1");
    QDir().mkpath(directory);
    const QString path = directory + QStringLiteral("/military_time");
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return {};
    file.write(value.toUtf8());
    file.close();
    return path;
}

}

class DesktopClockTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void thePortalWinsOverAnAmericanLocale();
    void thePortalCanAskForTwelveHourInA24HourLocale();
    void withoutAPortalTheLocaleDecides();
    void aPortalChangeAppliesWithoutRestart();
    void theCosmicConfigIsUsedWhenThePortalHasNoClockPreference();
    void thePortalOutranksTheCosmicConfig();
    void aCosmicConfigChangeAppliesWithoutRestart();

private:
    void usePortal(std::optional<QString> clockFormat);
    bool waitForFormat(SettingsManager &settings, const QString &expected);

    QProcess m_daemon;
    QDBusConnection *m_fakeBus = nullptr;
    FakeSettingsPortal *m_fake = nullptr;
    bool m_registered = false;
    QTemporaryDir m_configHome;
};

void DesktopClockTest::initTestCase()
{
    QVERIFY(m_configHome.isValid());
    const QString daemon = QStandardPaths::findExecutable(QStringLiteral("dbus-daemon"));
    if (daemon.isEmpty())
        QSKIP("dbus-daemon not found; this suite needs a private bus");
    QStringList args{QStringLiteral("--nofork"),
                     QStringLiteral("--print-address=1")};
    const QString packaged = QFileInfo(daemon).absolutePath()
        + QStringLiteral("/../share/dbus-1/session.conf");
    if (QFileInfo::exists(packaged))
        args << QStringLiteral("--config-file=%1")
                    .arg(QFileInfo(packaged).canonicalFilePath());
    else
        args << QStringLiteral("--session");
    m_daemon.start(daemon, args);
    QVERIFY(m_daemon.waitForStarted(5000));
    QVERIFY(m_daemon.waitForReadyRead(5000));
    const QByteArray address = m_daemon.readLine().trimmed();
    QVERIFY(!address.isEmpty());
    qputenv("DBUS_SESSION_BUS_ADDRESS", address);

    m_fakeBus = new QDBusConnection(QDBusConnection::connectToBus(
        QString::fromLatin1(address), QStringLiteral("fake-settings")));
    QVERIFY(m_fakeBus->isConnected());
    m_fake = new FakeSettingsPortal(*m_fakeBus);
    QVERIFY(m_fakeBus->registerVirtualObject(kPortalPath, m_fake));

    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(QStringLiteral("desktop-clock-test"));
}

void DesktopClockTest::cleanupTestCase()
{
    if (m_registered)
        m_fakeBus->unregisterService(kPortalService);
    delete m_fake;
    m_fake = nullptr;
    QDBusConnection::disconnectFromBus(QStringLiteral("fake-settings"));
    delete m_fakeBus;
    m_fakeBus = nullptr;
    if (m_daemon.state() != QProcess::NotRunning) {
        m_daemon.kill();
        m_daemon.waitForFinished(3000);
    }
}

void DesktopClockTest::init()
{
    usePortal(std::nullopt);
    qunsetenv("HOST_XDG_CONFIG_HOME");
    qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
    const QString cosmic = m_configHome.path()
        + QStringLiteral("/cosmic/com.system76.CosmicAppletTime/v1");
    QDir(cosmic).removeRecursively();
}

void DesktopClockTest::cleanup()
{
    usePortal(std::nullopt);
    QLocale::setDefault(QLocale::system());
}

void DesktopClockTest::usePortal(std::optional<QString> clockFormat)
{
    m_fake->setClockFormat(std::move(clockFormat));
    if (m_registered && !m_fake->hasClockFormat()) {
        m_fakeBus->unregisterService(kPortalService);
        m_registered = false;
    } else if (!m_registered && m_fake->hasClockFormat()) {
        m_registered = m_fakeBus->registerService(kPortalService);
        QVERIFY(m_registered);
    }
}

bool DesktopClockTest::waitForFormat(SettingsManager &settings,
                                     const QString &expected)
{
    return QTest::qWaitFor(
        [&] { return settings.clockTimeFormat() == expected; }, 5000);
}

void DesktopClockTest::thePortalWinsOverAnAmericanLocale()
{
    setTimeLocale("en_US.UTF-8");
    QLocale::setDefault(QLocale(QStringLiteral("en_US")));
    const auto restore = qScopeGuard([] { QLocale::setDefault(QLocale::system()); });
    usePortal(QStringLiteral("24h"));
    SettingsManager settings;
    QVERIFY2(waitForFormat(settings, QStringLiteral("HH:mm")),
             qPrintable(settings.clockTimeFormat()));
}

void DesktopClockTest::thePortalCanAskForTwelveHourInA24HourLocale()
{
    setTimeLocale("de_DE.UTF-8");
    QLocale::setDefault(QLocale(QStringLiteral("de_DE")));
    const auto restore = qScopeGuard([] { QLocale::setDefault(QLocale::system()); });
    usePortal(QStringLiteral("12h"));
    SettingsManager settings;
    QVERIFY2(waitForFormat(settings, QStringLiteral("h:mm AP")),
             qPrintable(settings.clockTimeFormat()));
}

void DesktopClockTest::withoutAPortalTheLocaleDecides()
{
    setTimeLocale("en_GB.UTF-8");
    QLocale::setDefault(QLocale(QStringLiteral("en_GB")));
    const auto restore = qScopeGuard([] { QLocale::setDefault(QLocale::system()); });
    SettingsManager settings;
    QVERIFY(!i18n::usesTwelveHourClock(settings.clockTimeFormat()));

    QLocale::setDefault(QLocale(QStringLiteral("en_US")));
    setTimeLocale("en_US.UTF-8");
    SettingsManager american;
    QVERIFY(i18n::usesTwelveHourClock(american.clockTimeFormat()));
}

void DesktopClockTest::aPortalChangeAppliesWithoutRestart()
{
    setTimeLocale("en_US.UTF-8");
    QLocale::setDefault(QLocale(QStringLiteral("en_US")));
    const auto restore = qScopeGuard([] { QLocale::setDefault(QLocale::system()); });
    usePortal(QStringLiteral("24h"));
    SettingsManager settings;
    QVERIFY(waitForFormat(settings, QStringLiteral("HH:mm")));
    m_fake->emitClockFormatChanged(QStringLiteral("12h"));
    QVERIFY2(waitForFormat(settings, QStringLiteral("h:mm AP")),
             qPrintable(settings.clockTimeFormat()));
}

void DesktopClockTest::theCosmicConfigIsUsedWhenThePortalHasNoClockPreference()
{
    setTimeLocale("en_US.UTF-8");
    QLocale::setDefault(QLocale(QStringLiteral("en_US")));
    const auto restore = qScopeGuard([] { QLocale::setDefault(QLocale::system()); });
    QVERIFY(!writeCosmicMilitaryTime(m_configHome.path(),
                                     QStringLiteral("true")).isEmpty());
    SettingsManager settings;
    QVERIFY2(waitForFormat(settings, QStringLiteral("HH:mm")),
             qPrintable(settings.clockTimeFormat()));
}

void DesktopClockTest::thePortalOutranksTheCosmicConfig()
{
    setTimeLocale("en_GB.UTF-8");
    QLocale::setDefault(QLocale(QStringLiteral("en_GB")));
    const auto restore = qScopeGuard([] { QLocale::setDefault(QLocale::system()); });
    QVERIFY(!writeCosmicMilitaryTime(m_configHome.path(),
                                     QStringLiteral("true")).isEmpty());
    usePortal(QStringLiteral("12h"));
    SettingsManager settings;
    QVERIFY2(waitForFormat(settings, QStringLiteral("h:mm AP")),
             qPrintable(settings.clockTimeFormat()));
}

void DesktopClockTest::aCosmicConfigChangeAppliesWithoutRestart()
{
    setTimeLocale("en_US.UTF-8");
    QLocale::setDefault(QLocale(QStringLiteral("en_US")));
    const auto restore = qScopeGuard([] { QLocale::setDefault(QLocale::system()); });
    const QString path = writeCosmicMilitaryTime(m_configHome.path(),
                                                 QStringLiteral("true"));
    QVERIFY(!path.isEmpty());
    SettingsManager settings;
    QVERIFY(waitForFormat(settings, QStringLiteral("HH:mm")));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write("false");
    file.close();
    QVERIFY2(waitForFormat(settings, QStringLiteral("h:mm AP")),
             qPrintable(settings.clockTimeFormat()));
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    DesktopClockTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "DesktopClockTest.moc"
