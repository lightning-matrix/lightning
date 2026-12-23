
#include "app/GlobalShortcutsPortal.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "calls/PortalRequest.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QVersionNumber>

namespace {

const auto kService = QStringLiteral("org.freedesktop.portal.Desktop");
const auto kPath = QStringLiteral("/org/freedesktop/portal/desktop");
const auto kInterface = QStringLiteral("org.freedesktop.portal.GlobalShortcuts");
const auto kSessionInterface = QStringLiteral("org.freedesktop.portal.Session");
const auto kInhibit = QStringLiteral("org.freedesktop.portal.Inhibit");
const auto kMonitorHandle =
    QStringLiteral("/org/freedesktop/portal/desktop/session/test/monitor");
const auto kSessionHandle =
    QStringLiteral("/org/freedesktop/portal/desktop/session/test/lightning");

bool qtRegistersHostPortalItself()
{
    return QVersionNumber::fromString(QLatin1String(qVersion()))
               >= QVersionNumber(6, 10, 1)
        && qEnvironmentVariableIntValue("QT_NO_XDG_DESKTOP_PORTAL") == 0;
}

struct BoundShortcut
{
    QString id;
    QVariantMap properties;
};

QDBusArgument &operator<<(QDBusArgument &arg, const BoundShortcut &s)
{
    arg.beginStructure();
    arg << s.id << s.properties;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, BoundShortcut &s)
{
    arg.beginStructure();
    arg >> s.id >> s.properties;
    arg.endStructure();
    return arg;
}

}

Q_DECLARE_METATYPE(BoundShortcut)
Q_DECLARE_METATYPE(QList<BoundShortcut>)

namespace {

class FakePortal : public QDBusVirtualObject
{
public:
    enum class Mode {
        Answer,
        NoInterface,
        Decline,
        HoldResponses,
        BindNothing,
        BindAllButLast,
        /// GNOME's Cancel button: answered by releaseHeld().
        Cancel,
        /// The same answer, at once.
        Fail,
        NoKeys,
        NoRegistry,
    };

    explicit FakePortal(const QDBusConnection &bus) : m_bus(bus) {}

    QString introspect(const QString &) const override { return {}; }

    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &) override
    {
        QMutexLocker lock(&m_mutex);
        m_calls.append(message);
        const QString member = message.member();
        if (message.interface() == QLatin1String("org.freedesktop.DBus.Properties")) {
            if (m_mode == Mode::NoInterface) {
                m_bus.send(message.createErrorReply(
                    QDBusError::UnknownInterface, QStringLiteral("no")));
            } else {
                m_bus.send(message.createReply(QVariant::fromValue(
                    QDBusVariant(QVariant::fromValue<uint>(m_version)))));
            }
            return true;
        }
        if (message.interface() == QLatin1String("org.freedesktop.host.portal.Registry")) {
            if (m_mode == Mode::NoRegistry) {
                m_bus.send(message.createErrorReply(
                    QDBusError::UnknownInterface, QStringLiteral("no")));
            } else {
                m_bus.send(message.createReply());
            }
            return true;
        }
        if (message.interface() == kSessionInterface) {
            m_bus.send(message.createReply());
            return true;
        }
        if (member == QLatin1String("CreateSession")
            || member == QLatin1String("CreateMonitor")
            || member == QLatin1String("BindShortcuts")) {
            const bool monitor = member == QLatin1String("CreateMonitor");
            const bool create =
                monitor || member == QLatin1String("CreateSession");
            const QVariantMap options = qdbus_cast<QVariantMap>(
                message.arguments().last().value<QDBusArgument>());
            const QString token = options.value("handle_token").toString();
            const QString request =
                portal::predictedRequestPath(message.service(), token);
            m_bus.send(message.createReply(
                QVariant::fromValue(QDBusObjectPath(request))));
            QVariantMap results;
            if (create) {
                results.insert("session_handle",
                               monitor ? kMonitorHandle : kSessionHandle);
            } else {
                QList<BoundShortcut> bound;
                if (m_mode != Mode::BindNothing)
                    bound = qdbus_cast<QList<BoundShortcut>>(
                        message.arguments().value(1).value<QDBusArgument>());
                if (m_mode == Mode::BindAllButLast && !bound.isEmpty())
                    bound.removeLast();
                for (BoundShortcut &shortcut : bound) {
                    const QString own =
                        shortcut.properties.value("preferred_trigger").toString();
                    shortcut.properties.insert(
                        "trigger_description",
                        m_mode == Mode::NoKeys
                            ? QString() : m_keys.value(shortcut.id, own));
                }
                results.insert("shortcuts", QVariant::fromValue(bound));
            }
            const uint response = create ? 0
                : m_mode == Mode::Decline ? 1
                : m_mode == Mode::Cancel || m_mode == Mode::Fail ? 2 : 0;
            if (m_mode == Mode::HoldResponses
                || (m_mode == Mode::Cancel && !create))
                m_held.append({ request, response, results });
            else
                sendResponse(request, response, results);
            return true;
        }
        m_bus.send(message.createReply());
        return true;
    }

    void reset(Mode mode, uint version = 2)
    {
        QMutexLocker lock(&m_mutex);
        m_mode = mode;
        m_version = version;
        m_calls.clear();
        m_held.clear();
        m_keys.clear();
    }
    void setDesktopKey(const QString &id, const QString &key)
    {
        QMutexLocker lock(&m_mutex);
        m_keys.insert(id, key);
    }
    void emitChanged(const QString &session, const QString &id,
                     const QString &key)
    {
        const QList<BoundShortcut> changed{ BoundShortcut{
            id, { { QStringLiteral("trigger_description"), key } } } };
        QDBusMessage signal = QDBusMessage::createSignal(
            kPath, kInterface, QStringLiteral("ShortcutsChanged"));
        signal << QVariant::fromValue(QDBusObjectPath(session))
               << QVariant::fromValue(changed);
        m_bus.send(signal);
    }
    void releaseHeld()
    {
        QMutexLocker lock(&m_mutex);
        for (const Held &h : std::as_const(m_held))
            sendResponse(h.request, h.response, h.results);
        m_held.clear();
    }
    int count(const QString &member) const
    {
        QMutexLocker lock(&m_mutex);
        int n = 0;
        for (const QDBusMessage &call : m_calls)
            n += call.member() == member ? 1 : 0;
        return n;
    }
    int firstIndex(const QString &member) const
    {
        QMutexLocker lock(&m_mutex);
        for (int i = 0; i < m_calls.size(); ++i) {
            if (m_calls.at(i).member() == member)
                return i;
        }
        return -1;
    }
    QDBusMessage last(const QString &member) const
    {
        QMutexLocker lock(&m_mutex);
        for (auto it = m_calls.crbegin(); it != m_calls.crend(); ++it) {
            if (it->member() == member)
                return *it;
        }
        return {};
    }
    void emitSessionState(const QVariantMap &state)
    {
        QDBusMessage signal = QDBusMessage::createSignal(
            kPath, kInhibit, QStringLiteral("StateChanged"));
        signal << QVariant::fromValue(QDBusObjectPath(kMonitorHandle)) << state;
        m_bus.send(signal);
    }
    void emitKey(const QString &signalName, const QString &session,
                 const QString &id, qulonglong stamp = 0,
                 const QString &token = QString())
    {
        QDBusMessage signal = QDBusMessage::createSignal(kPath, kInterface,
                                                         signalName);
        signal << QVariant::fromValue(QDBusObjectPath(session)) << id
               << QVariant::fromValue<qulonglong>(stamp)
               << (token.isEmpty()
                       ? QVariantMap{}
                       : QVariantMap{ { QStringLiteral("activation_token"),
                                        token } });
        m_bus.send(signal);
    }
    void emitClosed(const QString &session)
    {
        QDBusMessage signal =
            QDBusMessage::createSignal(session, kSessionInterface,
                                       QStringLiteral("Closed"));
        signal << QVariantMap{};
        m_bus.send(signal);
    }

private:
    struct Held
    {
        QString request;
        uint response;
        QVariantMap results;
    };
    void sendResponse(const QString &request, uint response,
                      const QVariantMap &results)
    {
        QDBusMessage signal = QDBusMessage::createSignal(
            request, QStringLiteral("org.freedesktop.portal.Request"),
            QStringLiteral("Response"));
        signal << response << results;
        m_bus.send(signal);
    }

    QDBusConnection m_bus;
    mutable QMutex m_mutex;
    Mode m_mode = Mode::Answer;
    uint m_version = 2;
    QList<QDBusMessage> m_calls;
    QList<Held> m_held;
    QHash<QString, QString> m_keys;
};

QStringList callActions()
{
    return { QStringLiteral("call.toggleMute"),
             QStringLiteral("call.toggleDeafen"),
             QStringLiteral("call.leave") };
}

QList<GlobalShortcutBackend::Binding> callBindings(
    const ShortcutRegistry &registry)
{
    QList<GlobalShortcutBackend::Binding> out;
    const QStringList ids = callActions();
    for (const QString &id : ids)
        out.append(GlobalShortcutBackend::Binding{
            id, registry.descriptionFor(id), registry.sequenceFor(id), false });
    return out;
}

}

class GlobalShortcutsPortalTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();

    void portalTriggerFollowsTheShortcutsSpec();
    void portalTriggerNamesNonLetterKeysAsKeysyms();
    void aSingleKeyIsNeverProposedAsADesktopTrigger();
    void theAppIdRegistrationMatchesWhatQtOwns();
    void aPortalWithoutTheRegistryStillWorks();
    void aRestartedPortalIsNoticedAndTheSessionIsMadeAgain();
    void aBindThatBoundNothingIsNotActive();
    void destroyingAnActivePortalEmitsNothing();
    void itIsOffAndTouchesNoBusUntilEnabled();
    void enablingBindsTheCallActionsWithTheRegistrysLabels();
    void aPressedActionIsRoutedAndAnotherSessionsIsNot();
    void releaseIsForwardedToo();
    void disablingClosesTheSessionAndStopsRouting();
    void turningItOffWhileTheSessionIsBeingMadeClosesIt();
    void aDesktopWithoutTheInterfaceSaysSo();
    void aMissingPortalSaysSo();
    void aDeclinedBindIsFailedAndRoutesNothing_data();
    void aDeclinedBindIsFailedAndRoutesNothing();
    void aRefusalNamesOnlyWhatWasNotBoundBefore();
    void aBindWithoutKeysSaysSo();
    void theDesktopsOwnKeyIsReportedAndFollowed();
    void aDesktopKeyIsRecognisedHoweverItIsWritten();
    void aHeldKeyThatRepeatsIsOnePress();
    void twoQuickPressesAreTwo();
    void aLostReleaseEndsAHoldOnlyWhereKeysRepeat_data();
    void aLostReleaseEndsAHoldOnlyWhereKeysRepeat();
    void aFailureThatNobodyClickedIsNotARefusal();
    void aRefusalWhileTheSessionEndsIsNotKept();
    void pushToTalkMayUseAPlainKey();
    void aPlainKeyIsHeldThroughSilence();
    void lockingTheSessionEndsAHold();
    void aSwallowedRepeatLeavesNoActivationToken();
    void theSignalsOwnTimeTellsATapFromARelease();
    void aSessionTheDesktopEndsIsFailed();
    void configureNeedsPortalVersionTwo();
    void anotherSetOfKeysGetsAnotherSession();
    void lookingForAPortalStartsNoSession();
    void anUnboundOrKeylessShortcutSaysSo();

private:
    void cancelTheDialog();
    void enableTalk(GlobalShortcutsPortal &portal, const QString &key);
    void enableAndWait(GlobalShortcutsPortal &portal,
                       const ShortcutRegistry &registry);

    QProcess m_daemon;
    QTemporaryDir m_configDir;
    QThread m_fakeThread;
    FakePortal *m_fake = nullptr;
};

void GlobalShortcutsPortalTest::initTestCase()
{
    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(
        QStringLiteral("global-shortcuts-portal-test"));
    QGuiApplication::setDesktopFileName(
        QStringLiteral("org.example.LightningTest"));
    qunsetenv("XDG_CURRENT_DESKTOP");
    qDBusRegisterMetaType<BoundShortcut>();
    qDBusRegisterMetaType<QList<BoundShortcut>>();

    const QString daemon = QStandardPaths::findExecutable("dbus-daemon");
    if (daemon.isEmpty())
        QSKIP("dbus-daemon not found; this suite needs a private bus");
    QStringList args{QStringLiteral("--nofork"),
                     QStringLiteral("--print-address=1")};
    QVERIFY(m_configDir.isValid());
    QFile config(m_configDir.filePath(QStringLiteral("bus.conf")));
    QVERIFY(config.open(QIODevice::WriteOnly));
    config.write("<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus "
                 "Bus Configuration 1.0//EN\" \"http://www.freedesktop.org/"
                 "standards/dbus/1.0/busconfig.dtd\">\n"
                 "<busconfig><type>session</type>"
                 "<listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>"
                 "<policy context=\"default\">"
                 "<allow send_destination=\"*\" eavesdrop=\"true\"/>"
                 "<allow eavesdrop=\"true\"/><allow own=\"*\"/>"
                 "</policy></busconfig>\n");
    config.close();
    args << QStringLiteral("--config-file=%1").arg(config.fileName());
    m_daemon.start(daemon, args);
    QVERIFY(m_daemon.waitForStarted(5000));
    QVERIFY(m_daemon.waitForReadyRead(5000));
    const QByteArray address = m_daemon.readLine().trimmed();
    QVERIFY(!address.isEmpty());

    qputenv("DBUS_SESSION_BUS_ADDRESS", address);
    QVERIFY(QDBusConnection::sessionBus().isConnected());

    QDBusConnection fakeBus = QDBusConnection::connectToBus(
        QString::fromLatin1(address), QStringLiteral("fake-portal"));
    QVERIFY(fakeBus.isConnected());
    QVERIFY(fakeBus.registerService(kService));
    m_fakeThread.start();
    m_fake = new FakePortal(fakeBus);
    m_fake->moveToThread(&m_fakeThread);
    QVERIFY(fakeBus.registerVirtualObject(kPath, m_fake,
                                          QDBusConnection::SubPath));
}

void GlobalShortcutsPortalTest::cleanupTestCase()
{
    QDBusConnection::disconnectFromBus(QStringLiteral("fake-portal"));
    if (m_fake)
        m_fake->deleteLater();
    m_fakeThread.quit();
    m_fakeThread.wait(3000);
    m_fake = nullptr;
    if (m_daemon.state() != QProcess::NotRunning) {
        m_daemon.kill();
        m_daemon.waitForFinished(3000);
    }
}

void GlobalShortcutsPortalTest::init()
{
    QSettings settings;
    settings.clear();
    settings.sync();
    QDBusConnection fakeBus(QStringLiteral("fake-portal"));
    if (!fakeBus.interface()->isServiceRegistered(kService))
        fakeBus.registerService(kService);
    QTest::qWait(150);
    m_fake->reset(FakePortal::Mode::Answer);
}

void GlobalShortcutsPortalTest::enableAndWait(
    GlobalShortcutsPortal &portal, const ShortcutRegistry &registry)
{
    portal.setBindings(callBindings(registry));
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Active,
                              5000);
}

void GlobalShortcutsPortalTest::portalTriggerFollowsTheShortcutsSpec()
{
    QCOMPARE(GlobalShortcutsPortal::portalTrigger(QStringLiteral("Ctrl+Shift+U")),
             QStringLiteral("CTRL+SHIFT+U"));
    QCOMPARE(GlobalShortcutsPortal::portalTrigger(QStringLiteral("Ctrl+Alt+A")),
             QStringLiteral("CTRL+ALT+A"));
    QCOMPARE(GlobalShortcutsPortal::portalTrigger(QStringLiteral("Meta+F5")),
             QStringLiteral("LOGO+F5"));
    QCOMPARE(GlobalShortcutsPortal::portalTrigger(QStringLiteral("Ctrl+K, Ctrl+C")),
             QString());
    QCOMPARE(GlobalShortcutsPortal::portalTrigger(QString()), QString());
}

void GlobalShortcutsPortalTest::portalTriggerNamesNonLetterKeysAsKeysyms()
{
    const auto t = [](const char *text) {
        return GlobalShortcutsPortal::portalTrigger(QString::fromLatin1(text));
    };
    QCOMPARE(t("Ctrl+Space"), QStringLiteral("CTRL+space"));
    QCOMPARE(t("Ctrl+PgUp"), QStringLiteral("CTRL+Page_Up"));
    QCOMPARE(t("Alt+Esc"), QStringLiteral("ALT+Escape"));
    QCOMPARE(t("Ctrl+Shift+Left"), QStringLiteral("CTRL+SHIFT+Left"));
    QCOMPARE(t("Ctrl+,"), QStringLiteral("CTRL+comma"));
    QCOMPARE(t("Ctrl+F12"), QStringLiteral("CTRL+F12"));
    QCOMPARE(t("Ctrl+1"), QStringLiteral("CTRL+1"));
    QCOMPARE(t("Ctrl+Backspace"), QStringLiteral("CTRL+BackSpace"));
    QCOMPARE(t("Media Play"), QString());
    QCOMPARE(t("Ctrl+Volume Up"), QString());
}

void GlobalShortcutsPortalTest::aSingleKeyIsNeverProposedAsADesktopTrigger()
{
    const auto t = [](const char *text) {
        return GlobalShortcutsPortal::portalTrigger(QString::fromLatin1(text));
    };
    QCOMPARE(t("."), QString());
    QCOMPARE(t("Num+."), QString());
    QCOMPARE(t("M"), QString());
    QCOMPARE(t("F5"), QString());
    QCOMPARE(t("Shift+M"), QString());
    QCOMPARE(t("Alt+M"), QStringLiteral("ALT+M"));
}

void GlobalShortcutsPortalTest::theAppIdRegistrationMatchesWhatQtOwns()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 1);
    if (qtRegistersHostPortalItself()) {
        QCOMPARE(m_fake->count(QStringLiteral("Register")), 0);
        return;
    }
    QCOMPARE(m_fake->count(QStringLiteral("Register")), 1);
    const QDBusMessage reg = m_fake->last(QStringLiteral("Register"));
    QCOMPARE(reg.interface(),
             QStringLiteral("org.freedesktop.host.portal.Registry"));
    QCOMPARE(reg.arguments().value(0).toString(),
             QStringLiteral("org.example.LightningTest"));
    QVERIFY(m_fake->firstIndex(QStringLiteral("Register")) >= 0);
    QVERIFY(m_fake->firstIndex(QStringLiteral("Register"))
            < m_fake->firstIndex(QStringLiteral("CreateSession")));
}

void GlobalShortcutsPortalTest::aPortalWithoutTheRegistryStillWorks()
{
    m_fake->reset(FakePortal::Mode::NoRegistry);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QCOMPARE(m_fake->count(QStringLiteral("Register")),
             qtRegistersHostPortalItself() ? 0 : 1);
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 1);
    QGuiApplication::setDesktopFileName(QString());
    m_fake->reset(FakePortal::Mode::Answer);
    GlobalShortcutsPortal bare;
    enableAndWait(bare, registry);
    QGuiApplication::setDesktopFileName(
        QStringLiteral("org.example.LightningTest"));
    QCOMPARE(m_fake->count(QStringLiteral("Register")), 0);
}

void GlobalShortcutsPortalTest::aRestartedPortalIsNoticedAndTheSessionIsMadeAgain()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QDBusConnection fakeBus(QStringLiteral("fake-portal"));
    QVERIFY(fakeBus.unregisterService(kService));
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(),
                              GlobalShortcutsPortal::Unavailable, 5000);
    QVERIFY(!portal.canConfigure());
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle,
                    QStringLiteral("call.toggleMute"));
    QTest::qWait(200);
    QCOMPARE(activated.count(), 0);

    QVERIFY(fakeBus.registerService(kService));
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Active,
                              5000);
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 2);
    QCOMPARE(m_fake->count(QStringLiteral("BindShortcuts")), 2);
}

void GlobalShortcutsPortalTest::aBindThatBoundNothingIsNotActive()
{
    m_fake->reset(FakePortal::Mode::BindNothing);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    portal.setBindings(callBindings(registry));
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("BindShortcuts")), 1,
                              5000);
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(),
                              GlobalShortcutsPortal::Failed, 5000);
    QVERIFY(portal.statusText().contains(QStringLiteral("did not bind")));
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle,
                    QStringLiteral("call.toggleMute"));
    QTest::qWait(200);
    QCOMPARE(activated.count(), 0);
}

void GlobalShortcutsPortalTest::destroyingAnActivePortalEmitsNothing()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    auto *portal = new GlobalShortcutsPortal;
    enableAndWait(*portal, registry);
    QSignalSpy states(portal, &GlobalShortcutsPortal::stateChanged);
    delete portal;
    QCOMPARE(states.count(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("Close")), 1, 5000);
}

void GlobalShortcutsPortalTest::itIsOffAndTouchesNoBusUntilEnabled()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    QCOMPARE(portal.state(), GlobalShortcutsPortal::Off);
    QTest::qWait(300);
    QCOMPARE(m_fake->count(QStringLiteral("Get")), 0);
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 0);
    QVERIFY(!portal.canConfigure());
}

void GlobalShortcutsPortalTest::enablingBindsTheCallActionsWithTheRegistrysLabels()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    QSignalSpy states(&portal, &GlobalShortcutsPortal::stateChanged);
    portal.setBindings(callBindings(registry));
    QCOMPARE(portal.state(), GlobalShortcutsPortal::Connecting);
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Active,
                              5000);

    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 1);
    const QVariantList create =
        m_fake->last(QStringLiteral("CreateSession")).arguments();
    const QVariantMap createOptions =
        qdbus_cast<QVariantMap>(create.value(0).value<QDBusArgument>());
    QVERIFY(!createOptions.value("handle_token").toString().isEmpty());
    QVERIFY(!createOptions.value("session_handle_token").toString().isEmpty());

    QCOMPARE(m_fake->count(QStringLiteral("BindShortcuts")), 1);
    const QVariantList bind =
        m_fake->last(QStringLiteral("BindShortcuts")).arguments();
    QCOMPARE(bind.value(0).value<QDBusObjectPath>().path(), kSessionHandle);
    const QList<BoundShortcut> shortcuts =
        qdbus_cast<QList<BoundShortcut>>(bind.value(1).value<QDBusArgument>());
    QStringList ids;
    for (const BoundShortcut &s : shortcuts) {
        ids << s.id;
        QCOMPARE(s.properties.value("description").toString(),
                 registry.descriptionFor(s.id));
        QVERIFY(!s.properties.value("description").toString().isEmpty());
        QCOMPARE(s.properties.value("preferred_trigger").toString(),
                 GlobalShortcutsPortal::portalTrigger(
                     registry.sequenceFor(s.id)));
    }
    QCOMPARE(ids, callActions());
    QVERIFY(ids.contains(QStringLiteral("call.toggleMute")));
    QVERIFY(ids.contains(QStringLiteral("call.toggleDeafen")));
    QVERIFY(ids.contains(QStringLiteral("call.leave")));
    QCOMPARE(bind.value(2).toString(), QString());
    QVERIFY(!qdbus_cast<QVariantMap>(bind.value(3).value<QDBusArgument>())
                 .value("handle_token").toString().isEmpty());
}

void GlobalShortcutsPortalTest::aPressedActionIsRoutedAndAnotherSessionsIsNot()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);

    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle,
                    QStringLiteral("call.toggleMute"));
    QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, 5000);
    QCOMPARE(activated.at(0).at(0).toString(),
             QStringLiteral("call.toggleMute"));

    m_fake->emitKey(QStringLiteral("Activated"),
                    QStringLiteral("/org/freedesktop/portal/desktop/session/other/x"),
                    QStringLiteral("call.leave"));
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle,
                    QStringLiteral("room.markRead"));
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle,
                    QStringLiteral("call.toggleDeafen"));
    QTRY_VERIFY_WITH_TIMEOUT(activated.count() >= 2, 5000);
    QTest::qWait(300);
    QCOMPARE(activated.count(), 2);
    QCOMPARE(activated.at(0).at(0).toString(),
             QStringLiteral("call.toggleMute"));
    QCOMPARE(activated.at(1).at(0).toString(),
             QStringLiteral("call.toggleDeafen"));
}

void GlobalShortcutsPortalTest::releaseIsForwardedToo()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QSignalSpy deactivated(&portal, &GlobalShortcutsPortal::deactivated);
    m_fake->emitKey(QStringLiteral("Deactivated"), kSessionHandle,
                    QStringLiteral("call.toggleDeafen"));
    QTRY_COMPARE_WITH_TIMEOUT(deactivated.count(), 1, 5000);
    QCOMPARE(deactivated.at(0).at(0).toString(),
             QStringLiteral("call.toggleDeafen"));
}

void GlobalShortcutsPortalTest::disablingClosesTheSessionAndStopsRouting()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);

    portal.setBindings({});
    QCOMPARE(portal.state(), GlobalShortcutsPortal::Off);
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("Close")), 1, 5000);
    QCOMPARE(m_fake->last(QStringLiteral("Close")).path(), kSessionHandle);

    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle,
                    QStringLiteral("call.toggleMute"));
    QTest::qWait(300);
    QCOMPARE(activated.count(), 0);

    enableAndWait(portal, registry);
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 2);
}

void GlobalShortcutsPortalTest::turningItOffWhileTheSessionIsBeingMadeClosesIt()
{
    m_fake->reset(FakePortal::Mode::HoldResponses);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    portal.setBindings(callBindings(registry));
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("CreateSession")), 1,
                              5000);
    portal.setBindings({});
    m_fake->releaseHeld();
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("Close")), 1, 5000);
    QCOMPARE(m_fake->last(QStringLiteral("Close")).path(), kSessionHandle);
    QCOMPARE(m_fake->count(QStringLiteral("BindShortcuts")), 0);
    QCOMPARE(portal.state(), GlobalShortcutsPortal::Off);
}

void GlobalShortcutsPortalTest::aDesktopWithoutTheInterfaceSaysSo()
{
    m_fake->reset(FakePortal::Mode::NoInterface);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    portal.setBindings(callBindings(registry));
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(),
                              GlobalShortcutsPortal::Unavailable, 5000);
    QVERIFY(portal.statusText().contains(QStringLiteral("Plasma 6")));
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 0);
    QVERIFY(!portal.canConfigure());
}

void GlobalShortcutsPortalTest::aMissingPortalSaysSo()
{
    QDBusConnection fakeBus(QStringLiteral("fake-portal"));
    QVERIFY(fakeBus.unregisterService(kService));
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    portal.setBindings(callBindings(registry));
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(),
                              GlobalShortcutsPortal::Unavailable, 5000);
    QVERIFY(portal.statusText().contains(QStringLiteral("xdg-desktop-portal")));
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 0);
}

void GlobalShortcutsPortalTest::aDeclinedBindIsFailedAndRoutesNothing_data()
{
    QTest::addColumn<bool>("gnome");
    QTest::newRow("KDE answers 1") << false;
    QTest::newRow("GNOME answers 2") << true;
}

void GlobalShortcutsPortalTest::aDeclinedBindIsFailedAndRoutesNothing()
{
    QFETCH(bool, gnome);
    m_fake->reset(gnome ? FakePortal::Mode::Cancel : FakePortal::Mode::Decline);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    QSignalSpy declined(&portal, &GlobalShortcutsPortal::declined);
    portal.setBindings(callBindings(registry));
    if (gnome)
        cancelTheDialog();
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Failed,
                              5000);
    QTRY_COMPARE_WITH_TIMEOUT(declined.count(), 1, 5000);
    QCOMPARE(declined.at(0).at(0).toStringList(), callActions());
    QVERIFY(portal.statusText().contains(QStringLiteral("not allowed")));
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle,
                    QStringLiteral("call.toggleMute"));
    QTest::qWait(300);
    QCOMPARE(activated.count(), 0);
}

void GlobalShortcutsPortalTest::aSessionTheDesktopEndsIsFailed()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    m_fake->emitClosed(kSessionHandle);
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Failed,
                              5000);
    QCOMPARE(m_fake->count(QStringLiteral("Close")), 0);
}

void GlobalShortcutsPortalTest::configureNeedsPortalVersionTwo()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    {
        m_fake->reset(FakePortal::Mode::Answer, 1);
        GlobalShortcutsPortal portal;
        enableAndWait(portal, registry);
        QVERIFY(!portal.canConfigure());
        portal.configure();
        QTest::qWait(300);
        QCOMPARE(m_fake->count(QStringLiteral("ConfigureShortcuts")), 0);
    }
    {
        m_fake->reset(FakePortal::Mode::Answer, 2);
        GlobalShortcutsPortal portal;
        enableAndWait(portal, registry);
        QVERIFY(portal.canConfigure());
        portal.configure();
        QTRY_COMPARE_WITH_TIMEOUT(
            m_fake->count(QStringLiteral("ConfigureShortcuts")), 1, 5000);
        QCOMPARE(m_fake->last(QStringLiteral("ConfigureShortcuts"))
                     .arguments().value(0).value<QDBusObjectPath>().path(),
                 kSessionHandle);
    }
}

void GlobalShortcutsPortalTest::anotherSetOfKeysGetsAnotherSession()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);

    auto bindings = callBindings(registry);
    bindings[0].description = QStringLiteral("another language");
    portal.setBindings(bindings);
    QCOMPARE(portal.state(), GlobalShortcutsPortal::Active);
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 1);

    bindings[0].sequence = QStringLiteral("Ctrl+Alt+M");
    portal.setBindings(bindings);
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("BindShortcuts")), 2,
                              5000);
    QCOMPARE(m_fake->count(QStringLiteral("Close")), 1);
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Active,
                              5000);
}

void GlobalShortcutsPortalTest::lookingForAPortalStartsNoSession()
{
    {
        GlobalShortcutsPortal portal;
        portal.refresh();
        QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("Get")), 1, 5000);
        QTest::qWait(200);
        QCOMPARE(portal.state(), GlobalShortcutsPortal::Off);
        QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 0);
    }
    m_fake->reset(FakePortal::Mode::NoInterface);
    GlobalShortcutsPortal portal;
    portal.refresh();
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(),
                              GlobalShortcutsPortal::Unavailable, 5000);
    QCOMPARE(m_fake->count(QStringLiteral("CreateSession")), 0);
    m_fake->reset(FakePortal::Mode::Answer);
    portal.refresh();
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Off, 5000);
}

void GlobalShortcutsPortalTest::anUnboundOrKeylessShortcutSaysSo()
{
    m_fake->reset(FakePortal::Mode::BindAllButLast);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    auto bindings = callBindings(registry);
    bindings[1].sequence.clear();
    portal.setBindings(bindings);
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Active,
                              5000);
    QCOMPARE(portal.problemFor(bindings.at(0).actionId), QString());
    QVERIFY(portal.problemFor(bindings.at(1).actionId)
                .contains(QStringLiteral("has no key")));
    QVERIFY(portal.problemFor(bindings.at(2).actionId)
                .contains(QStringLiteral("did not accept")));
}

void GlobalShortcutsPortalTest::aRefusalNamesOnlyWhatWasNotBoundBefore()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    m_fake->reset(FakePortal::Mode::Cancel);
    QSignalSpy declined(&portal, &GlobalShortcutsPortal::declined);
    const QString share = QStringLiteral("call.toggleScreenShare");
    auto bindings = callBindings(registry);
    bindings.append(GlobalShortcutBackend::Binding{
        share, registry.descriptionFor(share), registry.sequenceFor(share),
        false });
    portal.setBindings(bindings);
    cancelTheDialog();
    QTRY_COMPARE_WITH_TIMEOUT(declined.count(), 1, 5000);
    QCOMPARE(declined.at(0).at(0).toStringList(), QStringList{ share });
}

void GlobalShortcutsPortalTest::aBindWithoutKeysSaysSo()
{
    m_fake->reset(FakePortal::Mode::NoKeys);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    const QStringList ids = callActions();
    for (const QString &id : ids) {
        QVERIFY(portal.needsDesktopKey(id));
        QVERIFY(portal.problemFor(id).contains(QStringLiteral("has no key")));
    }
    QVERIFY(portal.canConfigure());

    QSignalSpy states(&portal, &GlobalShortcutsPortal::stateChanged);
    m_fake->emitChanged(kSessionHandle, ids.first(),
                        QStringLiteral("Ctrl+Shift+M"));
    QTRY_COMPARE_WITH_TIMEOUT(states.count(), 1, 5000);
    QVERIFY(!portal.needsDesktopKey(ids.first()));
    QCOMPARE(portal.problemFor(ids.first()), QString());
    QVERIFY(portal.needsDesktopKey(ids.last()));
}

void GlobalShortcutsPortalTest::theDesktopsOwnKeyIsReportedAndFollowed()
{
    const QString mute = QStringLiteral("call.toggleMute");
    const QString leave = QStringLiteral("call.leave");
    m_fake->setDesktopKey(mute, QStringLiteral("Meta+F9"));
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QCOMPARE(portal.desktopKeyFor(mute), QStringLiteral("Meta+F9"));
    QCOMPARE(portal.desktopKeyFor(leave), QString());

    m_fake->emitChanged(
        QStringLiteral("/org/freedesktop/portal/desktop/session/other/x"),
        leave, QStringLiteral("Meta+F1"));
    m_fake->emitChanged(kSessionHandle, mute, QStringLiteral("Meta+F10"));
    QTRY_COMPARE_WITH_TIMEOUT(portal.desktopKeyFor(mute),
                              QStringLiteral("Meta+F10"), 5000);
    QCOMPARE(portal.desktopKeyFor(leave), QString());
    m_fake->emitChanged(kSessionHandle, mute, registry.sequenceFor(mute));
    QTRY_COMPARE_WITH_TIMEOUT(portal.desktopKeyFor(mute), QString(), 5000);
    QCOMPARE(portal.state(), GlobalShortcutsPortal::Active);
}

void GlobalShortcutsPortalTest::aDesktopKeyIsRecognisedHoweverItIsWritten()
{
    const QString ours = QStringLiteral("Ctrl+Shift+M");
    for (const char *text :
         { "Ctrl+Shift+M", "Shift+Ctrl+M", "CTRL+SHIFT+M",
           "<Control><Shift>m", "Press <Control><Shift>m" })
        QVERIFY2(GlobalShortcutsPortal::sameKey(QString::fromLatin1(text), ours),
                 text);
    for (const char *text : { "Ctrl+M", "Ctrl+Alt+M", "Ctrl+Shift+N", "" })
        QVERIFY2(!GlobalShortcutsPortal::sameKey(QString::fromLatin1(text), ours),
                 text);
    QVERIFY(GlobalShortcutsPortal::sameKey(QStringLiteral("<Super>Page_Up"),
                                           QStringLiteral("Meta+PgUp")));
    QVERIFY(!GlobalShortcutsPortal::sameKey(ours, QString()));
    for (const auto &[text, shown] :
         { std::pair{ "Press <Shift><Control>y", "Ctrl+Shift+Y" },
           std::pair{ "<Super>Page_Up", "Super+Page_Up" },
           std::pair{ "Press F9", "Press F9" },
           std::pair{ "Press <Hyper>y", "Press <Hyper>y" } }) {
        QCOMPARE(GlobalShortcutsPortal::readableKey(QString::fromLatin1(text)),
                 QString::fromLatin1(shown));
    }
}

void GlobalShortcutsPortalTest::aHeldKeyThatRepeatsIsOnePress()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    QSignalSpy deactivated(&portal, &GlobalShortcutsPortal::deactivated);
    const QString mute = QStringLiteral("call.toggleMute");
    for (int i = 0; i < 10; ++i)
        m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, mute);
    QTRY_COMPARE_WITH_TIMEOUT(deactivated.count(), 1, 5000);
    QCOMPARE(activated.count(), 1);
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, mute);
    QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 2, 5000);
}

void GlobalShortcutsPortalTest::twoQuickPressesAreTwo()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    const QString mute = QStringLiteral("call.toggleMute");
    for (int i = 0; i < 2; ++i) {
        m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, mute);
        m_fake->emitKey(QStringLiteral("Deactivated"), kSessionHandle, mute);
    }
    QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 2, 5000);
    QTest::qWait(300);
    QCOMPARE(activated.count(), 2);
}

void GlobalShortcutsPortalTest::aLostReleaseEndsAHoldOnlyWhereKeysRepeat_data()
{
    QTest::addColumn<QByteArray>("desktop");
    QTest::addColumn<int>("releases");
    QTest::newRow("GNOME") << QByteArray("ubuntu:GNOME") << 1;
    QTest::newRow("KDE") << QByteArray("KDE") << 0;
}

void GlobalShortcutsPortalTest::aLostReleaseEndsAHoldOnlyWhereKeysRepeat()
{
    QFETCH(QByteArray, desktop);
    QFETCH(int, releases);
    qputenv("XDG_CURRENT_DESKTOP", desktop);
    GlobalShortcutsPortal portal;
    qunsetenv("XDG_CURRENT_DESKTOP");
    const QString talk = QStringLiteral("call.pushToTalk");
    portal.setBindings({ GlobalShortcutBackend::Binding{
        talk, QStringLiteral("Push to talk"), QStringLiteral("Ctrl+Alt+T"),
        true } });
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Active,
                              5000);
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    QSignalSpy deactivated(&portal, &GlobalShortcutsPortal::deactivated);
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, talk);
    QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, 5000);
    QTest::qWait(1500);
    QCOMPARE(deactivated.count(), releases);
    QCOMPARE(activated.count(), 1);
}

void GlobalShortcutsPortalTest::cancelTheDialog()
{
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("BindShortcuts")), 1,
                              5000);
    QTest::qWait(500);
    m_fake->releaseHeld();
}

void GlobalShortcutsPortalTest::enableTalk(GlobalShortcutsPortal &portal,
                                           const QString &key)
{
    portal.setBindings({ GlobalShortcutBackend::Binding{
        QStringLiteral("call.pushToTalk"), QStringLiteral("Push to talk"), key,
        true } });
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Active,
                              5000);
}

void GlobalShortcutsPortalTest::aFailureThatNobodyClickedIsNotARefusal()
{
    m_fake->reset(FakePortal::Mode::Fail);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    QSignalSpy declined(&portal, &GlobalShortcutsPortal::declined);
    portal.setBindings(callBindings(registry));
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Failed,
                              5000);
    QVERIFY(portal.statusText().contains(QStringLiteral("could not bind")));
    QTest::qWait(1300);
    QCOMPARE(declined.count(), 0);
}

void GlobalShortcutsPortalTest::aRefusalWhileTheSessionEndsIsNotKept()
{
    m_fake->reset(FakePortal::Mode::Cancel);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    QSignalSpy declined(&portal, &GlobalShortcutsPortal::declined);
    portal.setBindings(callBindings(registry));
    cancelTheDialog();
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(), GlobalShortcutsPortal::Failed,
                              5000);
    QDBusConnection fakeBus(QStringLiteral("fake-portal"));
    QVERIFY(fakeBus.unregisterService(kService));
    QTRY_COMPARE_WITH_TIMEOUT(portal.state(),
                              GlobalShortcutsPortal::Unavailable, 900);
    QTest::qWait(1300);
    QCOMPARE(declined.count(), 0);
}

void GlobalShortcutsPortalTest::pushToTalkMayUseAPlainKey()
{
    const auto t = [](const char *text) {
        return GlobalShortcutsPortal::portalTrigger(QString::fromLatin1(text),
                                                    true);
    };
    QCOMPARE(t("F13"), QStringLiteral("F13"));
    QCOMPARE(t("V"), QStringLiteral("V"));
    QCOMPARE(t("Num+5"), QStringLiteral("KP_5"));
    QCOMPARE(t("Num+."), QString());
    QCOMPARE(t("Shift+V"), QString());
    QCOMPARE(t("Ctrl+V"), QStringLiteral("CTRL+V"));

    for (const char *plain : { "F13", "v", "Press F13", "Num+5", "+" })
        QVERIFY2(!GlobalShortcutsPortal::hasModifier(QString::fromLatin1(plain)),
                 plain);
    for (const char *with : { "Ctrl+V", "Shift+F13", "<Shift>F13" })
        QVERIFY2(GlobalShortcutsPortal::hasModifier(QString::fromLatin1(with)),
                 with);

    GlobalShortcutsPortal portal;
    enableTalk(portal, QStringLiteral("F13"));
    const auto shortcuts = qdbus_cast<QList<BoundShortcut>>(
        m_fake->last(QStringLiteral("BindShortcuts")).arguments().value(1)
            .value<QDBusArgument>());
    QCOMPARE(shortcuts.size(), 1);
    QCOMPARE(shortcuts.first().properties.value("preferred_trigger").toString(),
             QStringLiteral("F13"));
}

void GlobalShortcutsPortalTest::aPlainKeyIsHeldThroughSilence()
{
    qputenv("XDG_CURRENT_DESKTOP", "GNOME");
    GlobalShortcutsPortal portal;
    qunsetenv("XDG_CURRENT_DESKTOP");
    enableTalk(portal, QStringLiteral("F13"));
    const QString talk = QStringLiteral("call.pushToTalk");
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    QSignalSpy deactivated(&portal, &GlobalShortcutsPortal::deactivated);
    for (int i = 0; i < 5; ++i)
        m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, talk);
    QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, 5000);
    QTest::qWait(1500);
    QCOMPARE(deactivated.count(), 0);
    m_fake->emitKey(QStringLiteral("Deactivated"), kSessionHandle, talk);
    QTRY_COMPARE_WITH_TIMEOUT(deactivated.count(), 1, 5000);
}

void GlobalShortcutsPortalTest::lockingTheSessionEndsAHold()
{
    const QString talk = QStringLiteral("call.pushToTalk");
    const QString active = QStringLiteral("screensaver-active");
    {
        GlobalShortcutsPortal portal;
        enableTalk(portal, QStringLiteral("Ctrl+Alt+T"));
        QTRY_COMPARE_WITH_TIMEOUT(
            m_fake->count(QStringLiteral("CreateMonitor")), 1, 5000);
        QTest::qWait(300);
        QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
        QSignalSpy deactivated(&portal, &GlobalShortcutsPortal::deactivated);
        m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, talk);
        QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 1, 5000);
        m_fake->emitSessionState({ { active, false } });
        QTest::qWait(200);
        QCOMPARE(deactivated.count(), 0);
        m_fake->emitSessionState({ { active, true } });
        QTRY_COMPARE_WITH_TIMEOUT(deactivated.count(), 1, 5000);
        m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, talk);
        QTest::qWait(300);
        QCOMPARE(activated.count(), 1);

        m_fake->emitSessionState(
            { { active, false },
              { QStringLiteral("session-state"), QVariant::fromValue<uint>(2) } });
        QTRY_COMPARE_WITH_TIMEOUT(
            m_fake->count(QStringLiteral("QueryEndResponse")), 1, 5000);
        m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, talk);
        QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 2, 5000);
    }
    QTRY_COMPARE_WITH_TIMEOUT(m_fake->count(QStringLiteral("Close")), 2, 5000);

    m_fake->reset(FakePortal::Mode::Answer);
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal toggles;
    enableAndWait(toggles, registry);
    QTest::qWait(200);
    QCOMPARE(m_fake->count(QStringLiteral("CreateMonitor")), 0);
}

void GlobalShortcutsPortalTest::aSwallowedRepeatLeavesNoActivationToken()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    const QString mute = QStringLiteral("call.toggleMute");
    QStringList tokens;
    QObject::connect(&portal, &GlobalShortcutsPortal::activated, &portal,
                     [&](const QString &) {
                         tokens.append(portal.takeActivationToken());
                     });
    QSignalSpy deactivated(&portal, &GlobalShortcutsPortal::deactivated);
    for (int i = 0; i < 4; ++i)
        m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, mute, 0,
                        QStringLiteral("token%1").arg(i));
    QTRY_COMPARE_WITH_TIMEOUT(deactivated.count(), 1, 5000);
    QCOMPARE(tokens, QStringList{ QStringLiteral("token0") });
    QCOMPARE(portal.takeActivationToken(), QString());
}

void GlobalShortcutsPortalTest::theSignalsOwnTimeTellsATapFromARelease()
{
    SettingsManager settings;
    ShortcutRegistry registry(&settings);
    GlobalShortcutsPortal portal;
    enableAndWait(portal, registry);
    QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
    const QString mute = QStringLiteral("call.toggleMute");
    // Read in one go, as after a stall: a press whose release was lost, then a
    // tap of 80 ms.
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, mute, 1000);
    m_fake->emitKey(QStringLiteral("Activated"), kSessionHandle, mute, 1700);
    m_fake->emitKey(QStringLiteral("Deactivated"), kSessionHandle, mute, 1780);
    QTRY_COMPARE_WITH_TIMEOUT(activated.count(), 2, 5000);
}

QTEST_MAIN(GlobalShortcutsPortalTest)
#include "GlobalShortcutsPortalTest.moc"
