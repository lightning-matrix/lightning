#include "app/GlobalShortcutController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"

#include <QGuiApplication>
#include <QHash>
#include <QKeyEvent>
#include <QSet>
#include <QSettings>
#include <QSignalSpy>
#include <QTest>
#include <QWindow>

#include <memory>
#include <optional>
#include <utility>

namespace {

const auto kMute = QStringLiteral("call.toggleMute");
const auto kDeafen = QStringLiteral("call.toggleDeafen");
const auto kLeave = QStringLiteral("call.leave");
const auto kShare = QStringLiteral("call.toggleScreenShare");
const auto kTalk = QStringLiteral("call.pushToTalk");
const auto kWindow = QStringLiteral("app.toggleWindow");
const auto kTalkKey = QStringLiteral("Ctrl+Alt+T");

class FakeBackend : public HotkeyBackend
{
public:
    explicit FakeBackend(bool desktopKeys = false) : desktop(desktopKeys) {}
    ~FakeBackend() override { ungrabAll(); }

    State state() const override
    {
        return forced ? *forced : HotkeyBackend::state();
    }
    void force(std::optional<State> state)
    {
        forced = state;
        Q_EMIT stateChanged();
    }
    QStringList keys() const
    {
        QStringList out = grabbed.values();
        out.sort();
        return out;
    }
    QString takeActivationToken() override
    {
        return std::exchange(token, QString());
    }
    void down(const QString &key) { pressed(grabbed.key(key, -1)); }
    void up(const QString &key) { released(grabbed.key(key, -1)); }

    QSet<QString> taken;
    QHash<int, QString> grabbed;
    int grabs = 0;
    bool desktop = false;
    bool desktopOwnsKeys() const override { return desktop; }
    std::optional<State> forced;
    QString token;

protected:
    Grab grab(int id, QKeyCombination key) override
    {
        const QString text =
            QKeySequence(key).toString(QKeySequence::PortableText);
        ++grabs;
        if (taken.contains(text))
            return Grab::Taken;
        grabbed.insert(id, text);
        return Grab::Ok;
    }
    void ungrab(int id) override { grabbed.remove(id); }
};

struct FakeCall
{
    QString id = QStringLiteral("group:!r:x");
    bool deafened = false;
    bool muted = true;
    QStringList log;
};

struct Fixture
{
    SettingsManager settings;
    ShortcutRegistry registry{ &settings };
    FakeBackend *backend;
    GlobalShortcutController controller{ &settings, &registry, backend };
    FakeCall call;
    QWindow window;

    explicit Fixture(bool desktop = false)
        : backend(new FakeBackend(desktop))
    {
        controller.setMicrophone(
            { [this] { return call.deafened ? QString() : call.id; },
              [this](const QString &id, bool muted) {
                  call.muted = muted;
                  call.log.append(id + (muted ? QStringLiteral(" muted")
                                              : QStringLiteral(" live")));
              } });
    }
    void makeTalkGlobal()
    {
        QCOMPARE(registry.setBinding(kTalk, kTalkKey), QString());
        controller.setGlobal(kTalk, true);
    }
    void key(QEvent::Type type, int code, Qt::KeyboardModifiers mods,
             quint32 scan, bool repeat = false)
    {
        QKeyEvent event(type, code, mods, scan, 0, 0, QString(), repeat);
        QCoreApplication::sendEvent(&window, &event);
    }
};

}

class GlobalShortcutControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("global-shortcut-controller-test"));
    }
    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void onlyTheSixActionsCanBeGlobalAndAllAreOff()
    {
        Fixture f;
        const QSet<QString> expected{ kMute, kDeafen, kLeave,
                                      kShare, kTalk, kWindow };
        QSet<QString> eligible;
        for (int row = 0; row < f.registry.rowCount(); ++row) {
            const QString id = f.registry.data(f.registry.index(row),
                                               ShortcutRegistry::IdRole).toString();
            if (f.controller.eligible(id))
                eligible.insert(id);
            QVERIFY(!f.controller.isGlobal(id));
        }
        QCOMPARE(eligible, expected);
        QVERIFY(!f.controller.anyGlobal());
        QCOMPARE(f.backend->grabs, 0);

        const QString camera = QStringLiteral("call.toggleCamera");
        f.controller.setGlobal(camera, true);
        QVERIFY(!f.controller.isGlobal(camera));
        QCOMPARE(f.settings.globalShortcutActions(), QStringList());
    }

    void theToggleRegistersTheKeyAndLeavesTheInAppShortcutAlone()
    {
        Fixture f;
        const QString key = f.registry.sequenceFor(kMute);
        f.controller.setGlobal(kMute, true);
        QCOMPARE(f.backend->keys(), QStringList{ key });
        QCOMPARE(f.registry.sequenceFor(kMute), key);
        {
            SettingsManager reopened;
            QCOMPARE(reopened.globalShortcutActions(), QStringList{ kMute });
        }
        f.controller.setGlobal(kMute, false);
        QCOMPARE(f.backend->keys(), QStringList());
        QCOMPARE(f.registry.sequenceFor(kMute), key);
        QVERIFY(f.controller.claimInApp(kMute));
    }

    void theOldSwitchBecomesTheThreeCallActionsOnce()
    {
        {
            QSettings old;
            old.setValue(QStringLiteral("shell/globalShortcuts"), true);
        }
        {
            Fixture f;
            QVERIFY(f.controller.isGlobal(kMute));
            QVERIFY(f.controller.isGlobal(kDeafen));
            QVERIFY(f.controller.isGlobal(kLeave));
            QVERIFY(!f.controller.isGlobal(kShare));
            QVERIFY(!f.controller.isGlobal(kTalk));
            QCOMPARE(f.backend->keys().size(), 3);
            f.controller.setGlobal(kMute, false);
            f.controller.setGlobal(kDeafen, false);
            f.controller.setGlobal(kLeave, false);
        }
        Fixture again;
        QVERIFY2(!again.controller.anyGlobal(),
                 "the old switch came back after the user turned it all off");
    }

    void theOldSwitchLeftOffTurnsNothingOn()
    {
        {
            QSettings old;
            old.setValue(QStringLiteral("shell/globalShortcuts"), false);
        }
        Fixture f;
        QVERIFY(!f.controller.anyGlobal());
    }

    void aTakenKeyIsReportedAndRetriedWhenSettingsOpen()
    {
        Fixture f;
        const QString key = f.registry.sequenceFor(kMute);
        f.backend->taken.insert(key);
        f.controller.setGlobal(kMute, true);
        f.controller.setGlobal(kLeave, true);
        QVERIFY(f.controller.noteFor(kMute).contains(QStringLiteral("Another app")));
        QCOMPARE(f.controller.noteFor(kLeave), QString());
        QCOMPARE(f.backend->keys(),
                 QStringList{ f.registry.sequenceFor(kLeave) });
        QVERIFY(f.controller.claimInApp(kMute));

        f.backend->taken.clear();
        QSignalSpy changed(&f.controller, &GlobalShortcutController::changed);
        f.controller.refresh();
        QCOMPARE(f.controller.noteFor(kMute), QString());
        QVERIFY(f.backend->keys().contains(key));
        QCOMPARE(changed.count(), 1);
    }

    void aRefusedKeyIsNotAskedForAgainUntilTheUserDoes()
    {
        {
            Fixture f(true);
            f.controller.setGlobal(kMute, true);
            f.controller.setGlobal(kLeave, true);
            Q_EMIT f.backend->declined({ kMute });
            QCOMPARE(f.backend->keys(),
                     QStringList{ f.registry.sequenceFor(kLeave) });
            QVERIFY(f.controller.isGlobal(kMute));
            QVERIFY(f.controller.noteFor(kMute)
                        .contains(QStringLiteral("not allowed")));
            QCOMPARE(f.controller.noteFor(kLeave), QString());
        }
        {
            Fixture elsewhere(false);
            QCOMPARE(elsewhere.backend->keys().size(), 2);
            QCOMPARE(elsewhere.controller.noteFor(kMute), QString());
        }
        Fixture f(true);
        QCOMPARE(f.backend->keys(),
                 QStringList{ f.registry.sequenceFor(kLeave) });
        f.controller.setGlobal(kMute, false);
        f.controller.setGlobal(kMute, true);
        QCOMPARE(f.backend->keys().size(), 2);
        QCOMPARE(f.controller.noteFor(kMute), QString());
    }

    void rebindingAndResettingRegisterAgain()
    {
        Fixture f;
        const QString shipped = f.registry.sequenceFor(kMute);
        f.controller.setGlobal(kMute, true);
        QCOMPARE(f.registry.setBinding(kMute, QStringLiteral("Ctrl+Alt+M")),
                 QString());
        QCOMPARE(f.backend->keys(), QStringList{ QStringLiteral("Ctrl+Alt+M") });
        const int grabs = f.backend->grabs;
        QCOMPARE(f.registry.setBinding(QStringLiteral("nav.quickSwitcher"),
                                       QStringLiteral("Ctrl+Alt+K")),
                 QString());
        QCOMPARE(f.backend->grabs, grabs);
        f.registry.resetToDefault(kMute);
        QCOMPARE(f.backend->keys(), QStringList{ shipped });
    }

    void aKeylessOrBareKeySaysWhatItNeeds()
    {
        Fixture f;
        f.controller.setGlobal(kTalk, true);
        QVERIFY(f.controller.noteFor(kTalk).contains(QStringLiteral("needs a key")));
        QCOMPARE(f.backend->grabs, 0);
        QCOMPARE(f.registry.setBinding(kTalk, QStringLiteral("V")), QString());
        QVERIFY(f.controller.noteFor(kTalk).contains(QStringLiteral("Ctrl, Alt")));
        QCOMPARE(f.backend->grabs, 0);
        QCOMPARE(f.registry.setBinding(kTalk, QStringLiteral("F8")), QString());
        QCOMPARE(f.controller.noteFor(kTalk), QString());
        QCOMPARE(f.backend->keys(), QStringList{ QStringLiteral("F8") });
    }

    void oneKeyPressRunsTheActionOnce()
    {
        Fixture f;
        f.controller.setGlobal(kMute, true);
        const QString key = f.registry.sequenceFor(kMute);
        QSignalSpy ran(&f.controller, &GlobalShortcutController::activated);
        QVERIFY(f.controller.claimInApp(kMute));
        f.backend->down(key);
        QCOMPARE(ran.count(), 0);
        QTest::qWait(450);
        f.backend->down(key);
        QCOMPARE(ran.count(), 1);
        QVERIFY(!f.controller.claimInApp(kMute));
        QVERIFY(f.controller.claimInApp(kLeave));
        f.backend->down(key);
        QCOMPARE(ran.count(), 2);
    }

    void theLockAllowsWhatItAllowsInTheApp()
    {
        Fixture f;
        for (const QString &id : GlobalShortcutController::eligibleActions()) {
            if (f.registry.sequenceFor(id).isEmpty())
                QCOMPARE(f.registry.setBinding(
                             id, id == kTalk ? kTalkKey
                                             : QStringLiteral("Ctrl+Alt+W")),
                         QString());
            f.controller.setGlobal(id, true);
        }
        f.controller.setLocked(true);
        QSignalSpy ran(&f.controller, &GlobalShortcutController::activated);
        for (const QString &id : { kDeafen, kShare, kTalk })
            f.backend->down(f.registry.sequenceFor(id));
        QCOMPARE(ran.count(), 0);
        QVERIFY(f.call.log.isEmpty());
        for (const QString &id : { kMute, kLeave, kWindow })
            f.backend->down(f.registry.sequenceFor(id));
        QCOMPARE(ran.count(), 3);
        f.controller.pushToTalkPressed();
        QVERIFY(f.call.log.isEmpty());
    }

    void shutdownGivesEveryKeyBackForGood()
    {
        Fixture f;
        f.controller.setGlobal(kMute, true);
        f.makeTalkGlobal();
        f.backend->down(kTalkKey);
        QVERIFY(!f.call.muted);
        f.controller.shutdown();
        QVERIFY(f.call.muted);
        QCOMPARE(f.backend->keys(), QStringList());
        f.controller.setGlobal(kLeave, true);
        QCOMPARE(f.backend->keys(), QStringList());
    }

    void anActivationTokenLivesOnlyWhileAWindowIsRaised()
    {
        qunsetenv("XDG_ACTIVATION_TOKEN");
        Fixture f;
        QCOMPARE(f.registry.setBinding(kWindow, QStringLiteral("Ctrl+Alt+W")),
                 QString());
        f.controller.setGlobal(kWindow, true);
        bool raise = false;
        QByteArray seen;
        QObject::connect(&f.controller, &GlobalShortcutController::activated,
                         &f.controller, [&](const QString &) {
                             if (raise)
                                 f.controller.useActivationToken();
                             seen = qgetenv("XDG_ACTIVATION_TOKEN");
                         });
        f.backend->token = QStringLiteral("first");
        f.backend->down(QStringLiteral("Ctrl+Alt+W"));
        QCOMPARE(seen, QByteArray());
        QCOMPARE(f.backend->token, QString());
        f.controller.useActivationToken();
        QVERIFY(!qEnvironmentVariableIsSet("XDG_ACTIVATION_TOKEN"));

        raise = true;
        f.backend->token = QStringLiteral("second");
        f.backend->down(QStringLiteral("Ctrl+Alt+W"));
        QCOMPARE(seen, QByteArray("second"));
        QVERIFY(!qEnvironmentVariableIsSet("XDG_ACTIVATION_TOKEN"));
    }

    void anUnavailableBackendIsReported()
    {
        Fixture f;
        QVERIFY(f.controller.available());
        f.backend->force(GlobalShortcutBackend::Unavailable);
        QVERIFY(!f.controller.available());
    }

    void talkIsLiveOnlyWhileTheGlobalKeyIsHeld()
    {
        Fixture f;
        f.makeTalkGlobal();
        f.backend->down(kTalkKey);
        QVERIFY(f.controller.pushToTalkHeld());
        f.backend->down(kTalkKey);
        f.backend->down(kTalkKey);
        QCOMPARE(f.call.log, QStringList{ QStringLiteral("group:!r:x live") });
        Q_EMIT qGuiApp->focusWindowChanged(nullptr);
        QVERIFY2(!f.call.muted, "a global hold must survive losing the focus");
        f.backend->up(kTalkKey);
        QVERIFY(f.call.muted);
        QCOMPARE(f.call.log.size(), 2);
        f.backend->up(kTalkKey);
        QCOMPARE(f.call.log.size(), 2);
    }

    void talkNeedsACallThatCanBeSpokenInto()
    {
        Fixture f;
        f.makeTalkGlobal();
        f.call.deafened = true;
        f.backend->down(kTalkKey);
        f.call.deafened = false;
        f.call.id.clear();
        f.backend->down(kTalkKey);
        f.controller.pushToTalkPressed();
        QVERIFY(f.call.log.isEmpty());
        QVERIFY(!f.controller.pushToTalkHeld());
    }

    void releasingTheInAppKeyMutes_data()
    {
        QTest::addColumn<int>("key");
        QTest::addColumn<quint32>("scan");
        QTest::newRow("the key itself") << int(Qt::Key_T) << quint32(28);
        QTest::newRow("its modifier") << int(Qt::Key_Control) << quint32(37);
        QTest::newRow("another layout") << 0x0415 << quint32(28);
    }
    void releasingTheInAppKeyMutes()
    {
        QFETCH(int, key);
        QFETCH(quint32, scan);
        Fixture f;
        QCOMPARE(f.registry.setBinding(kTalk, kTalkKey), QString());
        f.controller.pushToTalkPressed();
        QVERIFY(!f.call.muted);
        const auto mods = Qt::ControlModifier | Qt::AltModifier;
        f.key(QEvent::KeyRelease, key, mods, scan, true);
        f.key(QEvent::KeyPress, key, mods, scan, true);
        QVERIFY2(!f.call.muted, "auto-repeat ended the hold");
        f.key(QEvent::KeyRelease, key, mods, scan);
        QVERIFY(f.call.muted);
        QCOMPARE(f.call.log.size(), 2);
    }

    void typingAnotherKeyDuringAnInAppHoldKeepsIt()
    {
        Fixture f;
        QCOMPARE(f.registry.setBinding(kTalk, kTalkKey), QString());
        f.controller.pushToTalkPressed();
        QTest::qWait(50);
        f.key(QEvent::KeyPress, Qt::Key_J, Qt::NoModifier, 44);
        f.key(QEvent::KeyRelease, Qt::Key_J, Qt::NoModifier, 44);
        QVERIFY(!f.call.muted);
        // A second press of the key means its release was lost.
        f.key(QEvent::KeyPress, Qt::Key_T, Qt::NoModifier, 28);
        f.key(QEvent::KeyRelease, Qt::Key_T, Qt::NoModifier, 28);
        QVERIFY(f.call.muted);
    }

    void anInAppHoldEndsWithTheFocus_data()
    {
        QTest::addColumn<bool>("window");
        QTest::newRow("window") << true;
        QTest::newRow("application") << false;
    }
    void anInAppHoldEndsWithTheFocus()
    {
        QFETCH(bool, window);
        Fixture f;
        f.controller.pushToTalkPressed();
        QVERIFY(!f.call.muted);
        if (window)
            Q_EMIT qGuiApp->focusWindowChanged(nullptr);
        else
            Q_EMIT qGuiApp->applicationStateChanged(Qt::ApplicationInactive);
        QVERIFY(f.call.muted);
        QVERIFY(!f.controller.pushToTalkHeld());
    }

    void aPressBothWaysIsOneHoldAndOneReleaseEndsIt()
    {
        Fixture f;
        f.makeTalkGlobal();
        f.controller.pushToTalkPressed();
        f.backend->down(kTalkKey);
        QCOMPARE(f.call.log.size(), 1);
        Q_EMIT qGuiApp->focusWindowChanged(nullptr);
        QVERIFY(!f.call.muted);
        f.backend->up(kTalkKey);
        QVERIFY(f.call.muted);

        f.controller.pushToTalkPressed();
        f.backend->down(kTalkKey);
        f.key(QEvent::KeyRelease, Qt::Key_T, Qt::NoModifier, 28);
        QVERIFY2(f.call.muted, "a lost global release left the microphone open");
    }

    void everythingElseThatEndsAGlobalHoldMutes_data()
    {
        QTest::addColumn<QString>("how");
        for (const char *how :
             { "lock", "call ends", "another call", "deafen", "backend fails",
               "backend goes", "turned off", "rebound", "time limit" })
            QTest::newRow(how) << QString::fromLatin1(how);
    }
    void everythingElseThatEndsAGlobalHoldMutes()
    {
        QFETCH(QString, how);
        Fixture f;
        f.makeTalkGlobal();
        f.controller.setHoldLimitForTesting(
            how == QLatin1String("time limit") ? 50 : 60000);
        f.backend->down(kTalkKey);
        QVERIFY(!f.call.muted);
        f.controller.callChanged();
        QVERIFY2(!f.call.muted, "an unrelated call change ended the hold");

        if (how == QLatin1String("lock")) {
            f.controller.setLocked(true);
        } else if (how == QLatin1String("call ends")) {
            f.call.id.clear();
            f.controller.callChanged();
        } else if (how == QLatin1String("another call")) {
            f.call.id = QStringLiteral("group:!other:x");
            f.controller.callChanged();
        } else if (how == QLatin1String("deafen")) {
            f.call.deafened = true;
            f.controller.callChanged();
        } else if (how == QLatin1String("backend fails")) {
            f.backend->force(GlobalShortcutBackend::Failed);
        } else if (how == QLatin1String("backend goes")) {
            f.backend->force(GlobalShortcutBackend::Unavailable);
        } else if (how == QLatin1String("turned off")) {
            f.controller.setGlobal(kTalk, false);
        } else if (how == QLatin1String("rebound")) {
            QCOMPARE(f.registry.setBinding(kTalk, QStringLiteral("Ctrl+Alt+Y")),
                     QString());
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(f.call.muted, 2000);
        }
        QVERIFY(f.call.muted);
        QCOMPARE(f.call.log.last(), QStringLiteral("group:!r:x muted"));
        QCOMPARE(f.call.log.size(), 2);
        QVERIFY(!f.controller.pushToTalkHeld());
    }
};

QTEST_MAIN(GlobalShortcutControllerTest)
#include "GlobalShortcutControllerTest.moc"
