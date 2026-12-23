// Push to talk on a full AppController (mock backend) and the real call
// controllers. GlobalShortcutControllerTest proves the rules against fakes;
// this proves AppController connects them.
#include <QtTest/QtTest>

#include <QSettings>
#include <QSignalSpy>

#include <memory>

#include "app/AppController.h"
#include "app/AppLockController.h"
#include "app/GlobalShortcutController.h"
#include "calls/CallController.h"
#include "calls/CallMediaBackend.h"
#include "calls/SfuCallController.h"
#include "matrix/MockMatrixClient.h"

namespace {
constexpr int kTimeoutMs = 8000;
const QString kRoom = QStringLiteral("!dm-bob:mock.local");
const QString kPasscode = QStringLiteral("secret1");

class SignalingClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    bool supportsCallSignaling() const override { return true; }
    quint64 callInvite(const QString &, const QString &, const QString &,
                       const QString &, const QString &, quint64,
                       const QString &, const QString &) override
    {
        return ++m_ops;
    }

private:
    quint64 m_ops = 0;
};

class MutableEngine : public CallMediaBackend
{
public:
    using CallMediaBackend::CallMediaBackend;
    void createOffer(const QString &) override {}
    void createAnswer(const QString &, const QString &) override {}
    void setRemoteAnswer(const QString &, const QString &) override {}
    void addRemoteCandidate(const QString &, const QString &, const QString &,
                            int) override {}
    void setIceServers(const QStringList &, const QString &,
                       const QString &) override {}
    void close(const QString &) override {}
    bool supportsMuteControl() const override { return true; }
    void setMicrophoneMuted(const QString &, bool muted) override
    {
        micMuted = muted;
    }

    bool micMuted = true;
};

struct App
{
    SignalingClient client;
    MutableEngine engine;
    AppController controller{ AppController::MockBackend };

    ~App()
    {
        controller.calls()->setClient(nullptr);
        controller.calls()->setMediaBackend(nullptr);
    }

    GlobalShortcutController *keys() { return controller.globalShortcuts(); }
    SfuCallController *group() { return controller.groupCall(); }
    CallController *direct() { return controller.calls(); }

    void joinGroupCall()
    {
        group()->setMembershipForTest(QStringLiteral("!group:mock.local"),
                                      QString());
        group()->setCallStateForTest(SfuCallController::State::Connected);
        Q_EMIT group()->stateChanged();
        group()->setMicrophoneMuted(true);
    }
    bool placeDirectCall()
    {
        direct()->setClient(&client);
        direct()->setMediaBackend(&engine);
        if (!direct()->placeCallWithOffer(kRoom, QStringLiteral("v=0 sdp")))
            return false;
        direct()->setMicrophoneMuted(true);
        return true;
    }
    bool start(bool groupCall)
    {
        if (groupCall)
            joinGroupCall();
        else if (!placeDirectCall())
            return false;
        return muted(groupCall);
    }
    bool muted(bool groupCall)
    {
        return groupCall ? group()->microphoneMuted()
                         : direct()->microphoneMuted();
    }
    bool hold(bool groupCall)
    {
        keys()->pushToTalkPressed();
        return keys()->pushToTalkHeld() && !muted(groupCall);
    }
    bool setPasscode()
    {
        AppLockController *lock = controller.appLock();
        lock->setScryptLogNForTest(10);
        QSignalSpy done(lock, &AppLockController::operationFinished);
        lock->setPasscode(kPasscode);
        return (done.count() > 0 || done.wait(kTimeoutMs))
            && QTest::qWaitFor([lock] { return lock->enabled(); }, kTimeoutMs);
    }
};
}

class PushToTalkWiringTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;

    static void bothLanes()
    {
        QTest::addColumn<bool>("group");
        QTest::newRow("group call") << true;
        QTest::newRow("1:1 call") << false;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("push-to-talk-wiring-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void theLockMutesAndRefusesAHold_data() { bothLanes(); }
    void theLockMutesAndRefusesAHold()
    {
        QFETCH(bool, group);
        App app;
        QVERIFY(app.setPasscode());
        QVERIFY(app.start(group));
        QVERIFY(app.hold(group));
        app.controller.appLock()->lockNow();
        QVERIFY(app.controller.appLock()->locked());
        QVERIFY(app.muted(group));
        app.keys()->pushToTalkPressed();
        QVERIFY(app.muted(group));
        QVERIFY(!app.keys()->pushToTalkHeld());
    }

    void anAppThatStartsLockedRefusesAHold()
    {
        {
            App first;
            QVERIFY(first.setPasscode());
        }
        App app;
        QVERIFY(app.controller.appLock()->locked());
        QVERIFY(app.start(true));
        app.keys()->pushToTalkPressed();
        QVERIFY(app.muted(true));
    }

    void deafeningEndsTheHoldForGood_data() { bothLanes(); }
    void deafeningEndsTheHoldForGood()
    {
        QFETCH(bool, group);
        App app;
        QVERIFY(app.start(group));
        QVERIFY(app.hold(group));
        if (group)
            app.group()->setDeafened(true);
        else
            app.direct()->setDeafened(true);
        QVERIFY(!app.keys()->pushToTalkHeld());
        app.keys()->pushToTalkPressed();
        QVERIFY(!app.keys()->pushToTalkHeld());
        if (group)
            app.group()->setDeafened(false);
        else
            app.direct()->setDeafened(false);
        QVERIFY2(app.muted(group), "undeafening reopened a released microphone");
        if (!group)
            QVERIFY(app.engine.micMuted);
    }

    // 1:1 calls have no handoff.
    void aHandoffEndsTheHoldForGood()
    {
        App app;
        QVERIFY(app.start(true));
        app.group()->setHandoffQuiesceHookForTest([] { return quint64(7); });
        QVERIFY(app.hold(true));
        QVERIFY(app.group()->pauseForHandoff());
        QVERIFY(!app.keys()->pushToTalkHeld());
        app.keys()->pushToTalkPressed();
        QVERIFY(!app.keys()->pushToTalkHeld());
        app.group()->restoreHandoffPublishing();
        QVERIFY(!app.group()->handoffPauseActive());
        QVERIFY(app.muted(true));
    }

    void leavingEndsTheHold_data() { bothLanes(); }
    void leavingEndsTheHold()
    {
        QFETCH(bool, group);
        App app;
        QVERIFY(app.start(group));
        QVERIFY(app.hold(group));
        if (group)
            app.group()->leave();
        else
            QVERIFY(app.direct()->hangup());
        QVERIFY(!app.keys()->pushToTalkHeld());
        QVERIFY(app.muted(group));
    }

    // leave() also reports a media change, which would hide a missing
    // connection to the call state.
    void aCallThatOnlyChangesStateEndsTheHold()
    {
        App app;
        QVERIFY(app.start(true));
        QVERIFY(app.hold(true));
        app.group()->setCallStateForTest(SfuCallController::State::Failed);
        Q_EMIT app.group()->stateChanged();
        QVERIFY(!app.keys()->pushToTalkHeld());
        QVERIFY(app.muted(true));
    }

    void quittingEndsTheHold_data() { bothLanes(); }
    void quittingEndsTheHold()
    {
        QFETCH(bool, group);
        App app;
        QVERIFY(app.start(group));
        QVERIFY(app.hold(group));
        app.controller.prepareForShutdown();
        QVERIFY(!app.keys()->pushToTalkHeld());
        QVERIFY(app.muted(group));
        app.keys()->pushToTalkPressed();
        QVERIFY(!app.keys()->pushToTalkHeld());
    }

    void aHoldIsNotRememberedAsALiveMicrophone()
    {
        App app;
        QVERIFY(app.start(true));
        app.group()->setHandoffQuiesceHookForTest([] { return quint64(7); });
        // The hold flag must reach the controller, or a handoff would restore
        // the microphone as one that was on before the release arrives.
        app.group()->disconnect(app.keys());
        QVERIFY(app.hold(true));
        QVERIFY(app.group()->pauseForHandoff());
        app.group()->restoreHandoffPublishing();
        QVERIFY(app.muted(true));
    }
};

QTEST_MAIN(PushToTalkWiringTest)
#include "PushToTalkWiringTest.moc"
