#include <QtTest/QtTest>

#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>

namespace {
void settle()
{
    for (int i = 0; i < 6; ++i) {
        QCoreApplication::processEvents();
        QTest::qWait(20);
    }
}
}

class LockScreenQmlTest : public QObject
{
    Q_OBJECT

    QQmlApplicationEngine *m_engine = nullptr;
    QObject *m_app = nullptr;
    QQuickWindow *m_window = nullptr;
    QObject *m_lock = nullptr;

    QQuickItem *item(const char *name) const
    {
        return m_window ? m_window->findChild<QQuickItem *>(
                              QLatin1String(name)) : nullptr;
    }
    QObject *stub(const char *name) const
    {
        return m_app ? m_app->findChild<QObject *>(QLatin1String(name))
                     : nullptr;
    }
    static void click(QQuickItem *button)
    {
        QVERIFY(button);
        QVERIFY(QMetaObject::invokeMethod(button, "click"));
    }

private Q_SLOTS:
    void init()
    {
        m_engine = new QQmlApplicationEngine;
        QQmlComponent stubComponent(m_engine);
        stubComponent.setData(R"QML(
import QtQuick
QtObject {
    objectName: "stubApp"
    property var appLock: QtObject {
        objectName: "stubLock"
        property bool locked: true
        property bool enabled: true
        property int timeoutMinutes: 5
        property int failedAttempts: 0
        property bool resetInProgress: false
        property string resetError: ""
        property bool resetCalled: false
        property bool verifying: false
        property string lastError: ""
        property int retryAfterSeconds: 0
        property int accountCount: 3
        property int unlockCalls: 0
        signal operationFinished(string op, bool ok, string error)
        function unlock(p) {
            unlockCalls += 1
            verifying = true
            if (p === "secret1" || p === "1234"
                    || p === "letter-pass") {
                locked = false
                verifying = false
                lastError = ""
                operationFinished("unlock", true, "")
                return
            }
            failedAttempts += 1
            verifying = false
            lastError = "wrong"
            operationFinished("unlock", false, "wrong")
        }
        function resetForForgottenPasscode(confirmation) {
            if (confirmation !== "SIGN OUT")
                return
            resetCalled = true
        }
        function lockNow() { locked = true }
    }
    property var groupCall: QtObject {
        objectName: "stubGroupCall"
        property bool active: false
        property bool microphoneMuted: false
        property int muteCalls: 0
        property int leaveCalls: 0
        function toggleMicrophoneMuted() {
            microphoneMuted = !microphoneMuted
            muteCalls += 1
        }
        function leave() { leaveCalls += 1 }
    }
    property var calls: QtObject {
        objectName: "stubCalls"
        property int state: 0
        property bool ringing: false
        property bool rtcRing: false
        property bool microphoneMuted: false
        property int muteCalls: 0
        property int hangupCalls: 0
        function toggleMicrophoneMuted() {
            microphoneMuted = !microphoneMuted
            muteCalls += 1
        }
        function hangup() { hangupCalls += 1 }
    }
}
)QML", QUrl());
        m_app = stubComponent.create();
        QVERIFY2(m_app, qPrintable(stubComponent.errorString()));
        m_app->setParent(m_engine);
        m_engine->rootContext()->setContextProperty("app", m_app);

        QQmlComponent sceneComponent(m_engine);
        sceneComponent.setData(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    visible: true
    width: 800
    height: 600
    Rectangle {
        objectName: "behindContent"
        anchors.fill: parent
        color: "red"
    }
    LockScreen { objectName: "testLockScreen" }
}
)QML", QUrl());
        m_window = qobject_cast<QQuickWindow *>(sceneComponent.create());
        QVERIFY2(m_window, qPrintable(sceneComponent.errorString()));
        m_lock = m_window->findChild<QObject *>(QStringLiteral("testLockScreen"));
        QVERIFY(m_lock);
        m_window->requestActivate();
        settle();
    }

    void cleanup()
    {
        delete m_window;
        m_window = nullptr;
        delete m_engine;
        m_engine = nullptr;
        m_app = nullptr;
        m_lock = nullptr;
    }

    void theLockCoversTheWindowAndTakesFocus()
    {
        auto *screen = item("testLockScreen");
        QVERIFY(screen);
        QVERIFY(screen->isVisible());
        QVERIFY(screen->z() >= 1000);
        QVERIFY(item("lockPasscodeField"));
        QVERIFY(item("lockPasscodeField")->hasActiveFocus());
        QVERIFY(item("lockPasscodeField")->property("echoMode").toInt() == 2);
    }

    void aWrongPasscodeShowsAnErrorAndStaysLocked()
    {
        auto *field = item("lockPasscodeField");
        auto *error = item("lockError");
        QVERIFY(field);
        QVERIFY(error);
        field->setProperty("text", QStringLiteral("0000"));
        click(item("lockUnlockButton"));
        settle();
        QVERIFY(m_lock->property("visible").toBool());
        QVERIFY(error->isVisible());
        QVERIFY2(error->property("text").toString().contains(
                     QStringLiteral("not correct")),
                 qPrintable(error->property("text").toString()));
        QCOMPARE(field->property("text").toString(), QString());
    }

    void theCorrectPasscodeUnlocksAndHidesTheLock()
    {
        auto *field = item("lockPasscodeField");
        QVERIFY(field);
        field->setProperty("text", QStringLiteral("1234"));
        click(item("lockUnlockButton"));
        settle();
        QVERIFY(!m_lock->property("visible").toBool());
        QVERIFY(!item("testLockScreen")->isVisible());
    }

    void forgotShowsOnlyTheAccountCountAndCanReset()
    {
        click(item("lockForgotButton"));
        settle();
        auto *warning = item("lockForgotWarning");
        QVERIFY(warning);
        QVERIFY(warning->isVisible());
        const QString text = warning->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("3 accounts")),
                 qPrintable(text));
        QVERIFY2(!text.contains(QLatin1Char('@')), "an account id was shown");
        QVERIFY2(!text.contains(QStringLiteral("alice")),
                 "an account name was shown");

        auto *confirm = item("lockResetConfirmField");
        QVERIFY(confirm);
        QVERIFY(!item("lockResetButton")->property("enabled").toBool());
        confirm->setProperty("text", QStringLiteral("sign out"));
        QVERIFY(!item("lockResetButton")->property("enabled").toBool());
        confirm->setProperty("text", QStringLiteral("SIGN OUT"));
        QVERIFY(item("lockResetButton")->property("enabled").toBool());
        click(item("lockResetButton"));
        QVERIFY(stub("stubLock")->property("resetCalled").toBool());
    }

    void aRingingCallAsksForAnUnlock()
    {
        stub("stubCalls")->setProperty("ringing", true);
        settle();
        auto *hint = item("lockIncomingCallHint");
        QVERIFY(hint);
        QVERIFY(hint->isVisible());
        QCOMPARE(hint->property("text").toString(),
                 QStringLiteral("Unlock to answer"));
    }

    void thePasscodeFieldAcceptsLetters()
    {
        auto *field = item("lockPasscodeField");
        QVERIFY(field);
        QCOMPARE(field->property("inputMethodHints").toInt()
                     & int(Qt::ImhDigitsOnly), 0);
        field->setProperty("text", QStringLiteral("letter-pass"));
        click(item("lockUnlockButton"));
        settle();
        QVERIFY(!m_lock->property("visible").toBool());
    }

    void anUnlockWhileVerifyingStartsNothing()
    {
        auto *lock = stub("stubLock");
        lock->setProperty("verifying", true);
        auto *field = item("lockPasscodeField");
        QVERIFY(field);
        field->setProperty("text", QStringLiteral("1234"));
        click(item("lockUnlockButton"));
        QCOMPARE(lock->property("unlockCalls").toInt(), 0);
        lock->setProperty("verifying", false);
    }

    void anActiveGroupCallKeepsMuteAndLeaveOnTheLock()
    {
        auto *group = stub("stubGroupCall");
        group->setProperty("active", true);
        settle();
        auto *card = item("lockCallCard");
        QVERIFY(card);
        QVERIFY(card->isVisible());

        click(item("lockCallMuteButton"));
        QCOMPARE(group->property("muteCalls").toInt(), 1);
        QVERIFY(group->property("microphoneMuted").toBool());
        QCOMPARE(item("lockCallMuteButton")->property("text").toString(),
                 QStringLiteral("Unmute"));

        click(item("lockCallLeaveButton"));
        QCOMPARE(group->property("leaveCalls").toInt(), 1);
    }

    void anActiveOneToOneCallKeepsMuteAndLeaveOnTheLock()
    {
        auto *calls = stub("stubCalls");
        calls->setProperty("state", 4); // CallController.Active
        settle();
        QVERIFY(item("lockCallCard")->isVisible());

        click(item("lockCallMuteButton"));
        QCOMPARE(calls->property("muteCalls").toInt(), 1);
        click(item("lockCallLeaveButton"));
        QCOMPARE(calls->property("hangupCalls").toInt(), 1);
    }
};

QTEST_MAIN(LockScreenQmlTest)
#include "LockScreenQmlTest.moc"
