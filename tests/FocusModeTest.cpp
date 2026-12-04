// Cognitive focus mode (JOB-P-075) on a full controller (mock backend,
// offscreen): message cards are held and summed up once on exit, calls and
// security-style generic notices still come through, and the mode never
// writes the user's own switches.
#include <QtTest/QtTest>
#include <QGuiApplication>

#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "calls/CallController.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"
#include "notifications/NotificationManager.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
const QString kRoom = QStringLiteral("!general:mock.local");
const QString kPeer = QStringLiteral("@peer:mock.local");
}

class FocusModeTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;

    static bool login(AppController &controller)
    {
        QSignalSpy spy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return spy.wait(kSignalTimeoutMs);
    }

    static MockMatrixClient *mock(AppController &controller)
    {
        return controller.findChild<MockMatrixClient *>();
    }

    static CallSignal invite(const QString &callId)
    {
        CallSignal s;
        s.kind = CallSignal::Kind::Invite;
        s.roomId = QStringLiteral("!dm-bob:mock.local");
        s.eventId = QStringLiteral("$invite-") + callId;
        s.sender = QStringLiteral("@bob:mock.local");
        s.callId = callId;
        s.partyId = QStringLiteral("peer-party");
        s.lifetimeMs = 60000;
        s.originServerTs = QDateTime::currentMSecsSinceEpoch();
        s.version = QStringLiteral("1");
        s.sessionType = QStringLiteral("offer");
        s.hasDescription = true;
        return s;
    }

    static TimelineEvent freshText(const QString &eventId)
    {
        TimelineEvent e;
        e.eventId = eventId;
        e.roomId = kRoom;
        e.sender = kPeer;
        e.type = TimelineEvent::TextMessage;
        e.body = QStringLiteral("a fresh message");
        e.timestamp = QDateTime::currentDateTimeUtc();
        return e;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("focus-mode-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void focusModeHoldsMessageCardsAndSumsUpOnExit()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        auto *notices = controller.notificationsForTest();
        QVERIFY(notices);

        controller.settings()->setFocusMode(true);

        QSignalSpy delivered(notices, &NotificationManager::messageDelivered);
        Q_EMIT client->liveEventObserved(
            kRoom, freshText(QStringLiteral("$focus-1:mock.local")));
        QTRY_COMPARE_WITH_TIMEOUT(notices->heldCount(QStringLiteral("focus:")),
                                  1, 10000);
        QCOMPARE(delivered.count(), 0);

        Q_EMIT client->liveEventObserved(
            kRoom, freshText(QStringLiteral("$focus-2:mock.local")));
        QTRY_COMPARE_WITH_TIMEOUT(notices->heldCount(QStringLiteral("focus:")),
                                  2, 10000);
        QCOMPARE(delivered.count(), 0);

        const int before = notices->genericNoticeCountForTest();
        controller.settings()->setFocusMode(false);
        QCOMPARE(notices->heldCount(QStringLiteral("focus:")), 0);
        QCOMPARE(notices->genericNoticeCountForTest(), before + 1);
        QTest::qWait(400);
        QCOMPARE(delivered.count(), 0);
    }

    void focusModeLeavesCallsAndSecurityNoticesAlone()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        auto *notices = controller.notificationsForTest();
        QVERIFY(notices);
        controller.settings()->setFocusMode(true);

        const CallSignal signal = invite(QStringLiteral("call-focus"));
        MemberInfo self;
        self.userId = client->currentUserId();
        client->setRoomMemberForTest(signal.roomId, self);
        client->emitCallSignalForTest(signal);
        QTRY_COMPARE(controller.calls()->state(), CallController::State::Ringing);

        const int before = notices->genericNoticeCountForTest();
        notices->showGeneric(QStringLiteral("Verify this session"),
                             QStringLiteral("A session wants to be verified."),
                             QString(), {}, true, QString(), QString());
        QCOMPARE(notices->genericNoticeCountForTest(), before + 1);
        controller.calls()->rejectIncoming();
    }

    void theUserOwnSwitchesSurviveTheMode()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *settings = controller.settings();
        settings->setReducedMotion(false);
        settings->setRoomListVisible(true);
        settings->setSpacesRailVisible(true);

        settings->setFocusMode(true);
        QCOMPARE(settings->reducedMotion(), false);
        QVERIFY(!settings->roomListVisible());
        QVERIFY(!settings->spacesRailVisible());

        // A temporary in-focus show must not survive the mode either way.
        settings->setRoomListVisible(true);
        settings->setFocusMode(false);
        QCOMPARE(settings->roomListVisible(), true);
        QCOMPARE(settings->spacesRailVisible(), true);

        settings->setRoomListVisible(false);
        settings->setSpacesRailVisible(false);
        settings->setFocusMode(true);
        settings->setFocusMode(false);
        QCOMPARE(settings->roomListVisible(), false);
        QCOMPARE(settings->spacesRailVisible(), false);
    }

    void mainQmlForcesReducedMotionUnderFocusMode()
    {
        QFile main(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/Main.qml"));
        QVERIFY(main.open(QIODevice::ReadOnly));
        const QString s = QString::fromUtf8(main.readAll());
        const int at = s.indexOf(QStringLiteral("property: \"reducedMotion\""));
        QVERIFY(at > 0);
        const QString binding = s.mid(at, 220);
        QVERIFY2(binding.contains(QStringLiteral("focusMode")),
                 qPrintable(binding));
    }
};

QTEST_MAIN(FocusModeTest)
#include "FocusModeTest.moc"
