// AppController's notification glue on a full controller (mock backend,
// offscreen): which owner each notification signal reaches, and what the
// call announcement does with the user's switches. The pure decisions behind
// it are in NotificationNoticesTest; this proves the production wiring uses
// them.
//
// Each case fails on the code before it, for the reason written beside it.
#include <QtTest/QtTest>

#include <QQuickWindow>
#include <QSignalSpy>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AccountManager.h"
#include "auth/AuthManager.h"
#include "calls/CallController.h"
#include "calls/CallSoundController.h"
#include "matrix/CallSignal.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "models/ActivityModel.h"
#include "models/ReadReceiptCoordinator.h"
#include "notifications/NotificationManager.h"
#include "storage/SecretStore.h"

#include "support/LabsAppHarness.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
const QString kRoom = QStringLiteral("!dm-bob:mock.local");
const QString kPeer = QStringLiteral("@bob:mock.local");

CallSignal invite(const QString &callId, const QString &sender = kPeer)
{
    CallSignal s;
    s.kind = CallSignal::Kind::Invite;
    s.roomId = kRoom;
    s.eventId = QStringLiteral("$invite-") + callId;
    s.sender = sender;
    s.callId = callId;
    s.partyId = QStringLiteral("peer-party");
    s.lifetimeMs = 60000;
    s.originServerTs = QDateTime::currentMSecsSinceEpoch();
    s.version = QStringLiteral("1");
    s.sessionType = QStringLiteral("offer");
    s.hasDescription = true;
    return s;
}

CallSignal hangup(const QString &callId, const QString &sender = kPeer)
{
    CallSignal s;
    s.kind = CallSignal::Kind::Hangup;
    s.roomId = kRoom;
    s.eventId = QStringLiteral("$hangup-") + callId;
    s.sender = sender;
    s.callId = callId;
    s.partyId = QStringLiteral("peer-party");
    s.reason = QStringLiteral("user_hangup");
    return s;
}

class FakeSecretStore final : public SecretStore
{
public:
    explicit FakeSecretStore(QObject *parent = nullptr) : SecretStore(parent) {}
    bool isSecure() const override { return true; }
    bool isAvailable() const override { return true; }
    QString backendName() const override { return QStringLiteral("test"); }
    bool storeSecret(const QString &userId, const QString &key,
                     const QString &value) override
    {
        m_values.insert(userId + QLatin1Char('/') + key, value);
        return true;
    }
    QString readSecret(const QString &userId,
                       const QString &key) const override
    {
        return m_values.value(userId + QLatin1Char('/') + key);
    }
    bool lastReadFailed() const override { return false; }
    bool deleteSecret(const QString &userId, const QString &key) override
    {
        m_values.remove(userId + QLatin1Char('/') + key);
        return true;
    }
    bool clearAccountSecrets(const QString &userId) override
    {
        const QString prefix = userId + QLatin1Char('/');
        for (auto it = m_values.begin(); it != m_values.end();) {
            if (it.key().startsWith(prefix))
                it = m_values.erase(it);
            else
                ++it;
        }
        return true;
    }
    QString lastError() const override { return {}; }

private:
    QHash<QString, QString> m_values;
};
}

class NotificationGlueTest : public QObject
{
    Q_OBJECT

private:
    static bool login(AppController &controller)
    {
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        return loginSpy.wait(kSignalTimeoutMs);
    }

    static MockMatrixClient *mock(AppController &controller)
    {
        auto *client = controller.findChild<MockMatrixClient *>();
        if (client) {
            MemberInfo self;
            self.userId = controller.auth()->currentUserId();
            self.displayName = QStringLiteral("Alice");
            client->setRoomMemberForTest(kRoom, self);
        }
        return client;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("notification-glue-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
        labstest::clearSettings();
    }

    void aReplyForAnotherAccountsCardSendsAsThatAccount()
    {
        labstest::ScriptedLabsBridge bridge;
        labstest::BridgeScope bridgeScope(&bridge);
        labstest::LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        labstest::saveAccountsAndSignInAlice(app);
        QVERIFY(labstest::startLiveAccounts(app, bridge, { labstest::kBob }));
        bridge.setStoreHeldForever(labstest::kBob, true);
        auto *client = mock(app);
        QVERIFY(client);
        QStringList senders;
        QStringList bodies;
        bool sentWhileSwitching = false;
        QObject::connect(client, &MatrixClient::eventAppended, this,
                         [&app, &senders, &bodies, &sentWhileSwitching](const QString &,
                                          const TimelineEvent &event) {
                             if (event.body.startsWith(QStringLiteral("from bob"))) {
                                 senders << app.auth()->currentUserId();
                                 bodies << event.body;
                                 sentWhileSwitching |= app.accountSwitching();
                             }
                         });

        Q_EMIT app.notificationsForTest()->replyRequested(
            labstest::kBob, kRoom, QString(), QStringLiteral("from bob 1"));
        Q_EMIT app.notificationsForTest()->replyRequested(
            labstest::kBob, kRoom, QString(), QStringLiteral("from bob 2"));
        bridge.setStoreHeldForever(labstest::kBob, false);

        QTRY_COMPARE_WITH_TIMEOUT(senders.size(), 2, 20000);
        QCOMPARE(senders, (QStringList{ labstest::kBob, labstest::kBob }));
        QCOMPARE(bodies, (QStringList{ QStringLiteral("from bob 1"),
                                      QStringLiteral("from bob 2") }));
        QVERIFY(!sentWhileSwitching);
        QCOMPARE(app.auth()->currentUserId(), labstest::kBob);
        QVERIFY(!app.accountSwitching());
    }

    void anUnavailableRoomReportsFailureInsteadOfDiscardingTheRead()
    {
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        QVERIFY(login(app));
        auto *client = mock(app);
        QVERIFY(client);
        const QString room = QStringLiteral("!missing:mock.local");
        QVERIFY(client->roomInfo(room).id.isEmpty());
        app.setParkedOpenTimeoutMsForTest(20);
        app.settings()->setNotificationsEnabled(true);
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();
        QSignalSpy receipts(client, &MatrixClient::readReceiptAccepted);

        Q_EMIT notices->markReadRequested(app.auth()->currentUserId(), room,
                                         QStringLiteral("$missing:mock.local"));

        QTRY_COMPARE(notices->genericNoticeCountForTest(), before + 1);
        QCOMPARE(receipts.count(), 0);
    }

    void aCurrentAccountWithoutItsRecordCannotRunAnAction()
    {
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        labstest::saveAccountsAndSignInAlice(app);
        auto *client = mock(app);
        QVERIFY(client);
        app.accounts()->removeAccount(labstest::kAlice);
        QVERIFY(!app.settings()->hasSavedAccount(labstest::kAlice));
        QCOMPARE(client->currentUserId(), labstest::kAlice);
        app.settings()->setNotificationsEnabled(true);
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();
        QSignalSpy sent(client, &MatrixClient::eventAppended);

        Q_EMIT notices->replyRequested(labstest::kAlice, kRoom, QString(),
                                       QStringLiteral("must not send"));

        QTRY_COMPARE(notices->genericNoticeCountForTest(), before + 1);
        QCOMPARE(sent.count(), 0);
    }

    void anActionBehindAnotherCannotOutliveItsAccount()
    {
        for (const bool removeRecord : { true, false }) {
            labstest::clearSettings();
            labstest::LabsEnvScope env(false);
            AppController app(AppController::MockBackend, false,
                              labstest::inMemoryKeyring());
            labstest::saveAccountsAndSignInAlice(app);
            auto *client = mock(app);
            QVERIFY(client);
            const QVariantMap record = app.settings()->accountRecord(labstest::kBob);
            const QString homeserver = record.value(QStringLiteral("homeserver")).toString();
            const QString device = record.value(QStringLiteral("deviceId")).toString();
            QVERIFY(!homeserver.isEmpty());
            QVERIFY(!device.isEmpty());
            const QString absent = QStringLiteral("!waiting:mock.local");
            QVERIFY(client->roomInfo(absent).id.isEmpty());
            app.setParkedOpenTimeoutMsForTest(60000);
            app.settings()->setNotificationsEnabled(true);
            auto *notices = app.notificationsForTest();
            const int before = notices->genericNoticeCountForTest();
            QStringList senders;
            connect(client, &MatrixClient::eventAppended, this,
                    [client, &senders](const QString &, const TimelineEvent &event) {
                if (event.body == QStringLiteral("stale queued reply"))
                    senders << client->currentUserId();
            });

            Q_EMIT notices->markReadRequested(labstest::kAlice, absent,
                                             QStringLiteral("$waiting:mock.local"));
            Q_EMIT notices->replyRequested(labstest::kBob, kRoom, QString(),
                                           QStringLiteral("stale queued reply"));
            QCOMPARE(notices->genericNoticeCountForTest(), before);
            if (removeRecord) {
                app.accounts()->removeAccount(labstest::kBob);
                QVERIFY(!app.settings()->hasSavedAccount(labstest::kBob));
            } else {
                app.settings()->saveSession(homeserver, labstest::kBob,
                                            device + QStringLiteral("-replacement"),
                                            QStringLiteral("replacement-token-fixture"));
            }
            app.settings()->saveSession(homeserver, labstest::kBob, device,
                                        QStringLiteral("restored-token-fixture"));
            app.settings()->setActiveAccountUserId(labstest::kAlice);
            app.accounts()->removeAccount(labstest::kAlice);

            QTRY_COMPARE(notices->genericNoticeCountForTest(), before + 2);
            QVERIFY(senders.isEmpty());
            QCOMPARE(client->currentUserId(), labstest::kAlice);
            QVERIFY(!app.accountSwitching());
        }
    }

    void aNeverSavedCurrentAccountCanReply()
    {
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        QVERIFY(login(app));
        auto *client = mock(app);
        QVERIFY(client);
        const QString user = client->currentUserId();
        QVERIFY(!app.settings()->hasSavedAccount(user));
        QStringList senders;
        connect(client, &MatrixClient::eventAppended, this,
                [client, &senders](const QString &, const TimelineEvent &event) {
            if (event.body == QStringLiteral("legacy current reply"))
                senders << client->currentUserId();
        });

        Q_EMIT app.notificationsForTest()->replyRequested(
            user, kRoom, QString(), QStringLiteral("legacy current reply"));

        QTRY_COMPARE(senders, QStringList{ user });
        QVERIFY(!app.accountSwitching());
    }

    void aCancelledReleaseCannotReviveAnOldReply()
    {
        labstest::ScriptedLabsBridge bridge;
        labstest::BridgeScope bridgeScope(&bridge);
        labstest::LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        labstest::saveAccountsAndSignInAlice(app);
        QVERIFY(labstest::startLiveAccounts(app, bridge, { labstest::kBob }));
        bridge.setStoreHeldForever(labstest::kBob, true);
        app.setParkedOpenTimeoutMsForTest(60000);
        app.settings()->setNotificationsEnabled(true);
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();
        auto *client = mock(app);
        QVERIFY(client);
        QStringList senders;
        QStringList bodies;
        connect(client, &MatrixClient::eventAppended, this,
                [&app, &senders, &bodies](const QString &, const TimelineEvent &event) {
            if (event.body == QStringLiteral("cancelled reply")
                || event.body == QStringLiteral("alice reply")) {
                senders << app.auth()->currentUserId();
                bodies << event.body;
            }
        });

        Q_EMIT notices->replyRequested(labstest::kBob, kRoom, QString(),
                                       QStringLiteral("cancelled reply"));
        Q_EMIT notices->replyRequested(labstest::kAlice, kRoom, QString(),
                                       QStringLiteral("alice reply"));
        QVERIFY(app.liveAccountsStepsForTest().contains(
            QStringLiteral("switch:release ") + labstest::kBob));
        app.settings()->setLabsConcurrentAccounts(false);
        QTRY_COMPARE(notices->genericNoticeCountForTest(), before + 1);
        QTRY_COMPARE(bodies, QStringList{ QStringLiteral("alice reply") });
        QCOMPARE(senders, QStringList{ labstest::kAlice });
        bridge.setStoreHeldForever(labstest::kBob, false);
        QTRY_VERIFY_WITH_TIMEOUT(!app.liveAccountsActive(), 20000);
        app.switchToAccount(labstest::kBob);
        QTRY_COMPARE(app.auth()->currentUserId(), labstest::kBob);
        QTRY_VERIFY(!app.accountSwitching());
        QCOMPARE(bodies, QStringList{ QStringLiteral("alice reply") });
        QCOMPARE(senders, QStringList{ labstest::kAlice });
    }

    void aMarkReadForAnotherAccountsCardReadsAsThatAccount()
    {
        labstest::ScriptedLabsBridge bridge;
        labstest::BridgeScope bridgeScope(&bridge);
        labstest::LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        labstest::saveAccountsAndSignInAlice(app);
        app.settings()->setLabsConcurrentAccounts(true);
        QVERIFY(app.liveAccountsActive());
        auto *client = mock(app);
        QVERIFY(client);
        TimelineEvent seen;
        seen.eventId = QStringLiteral("$seen:mock.local");
        seen.roomId = kRoom;
        seen.sender = kPeer;
        seen.type = TimelineEvent::TextMessage;
        seen.body = QStringLiteral("read me");
        seen.status = TimelineEvent::Sent;
        client->appendEventForTest(kRoom, seen);
        QStringList readers;
        QObject::connect(client, &MatrixClient::readReceiptAccepted, this,
                         [&app, &readers](const QString &roomId,
                                          const QString &) {
                             if (roomId == kRoom)
                                 readers << app.auth()->currentUserId();
                         });

        Q_EMIT app.notificationsForTest()->markReadRequested(
            labstest::kBob, kRoom, seen.eventId);

        QTRY_COMPARE_WITH_TIMEOUT(readers.size(), 1, 20000);
        QCOMPARE(readers.first(), labstest::kBob);
        QCOMPARE(app.auth()->currentUserId(), labstest::kBob);
    }

    void anActionForARemovedAccountIsNotSentAsTheOneInFront()
    {
        labstest::ScriptedLabsBridge bridge;
        labstest::BridgeScope bridgeScope(&bridge);
        labstest::LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        labstest::saveAccountsAndSignInAlice(app);
        app.removeAccount(labstest::kBob);
        QTRY_VERIFY(!app.settings()->hasSavedAccount(labstest::kBob));
        auto *client = mock(app);
        QVERIFY(client);
        int appended = 0;
        QObject::connect(client, &MatrixClient::eventAppended, this,
                         [&appended](const QString &, const TimelineEvent &) {
                             ++appended;
                         });
        app.settings()->setNotificationsEnabled(true);
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();

        Q_EMIT notices->replyRequested(labstest::kBob, kRoom, QString(),
                                       QStringLiteral("lost"));

        QTRY_COMPARE_WITH_TIMEOUT(notices->genericNoticeCountForTest(),
                                  before + 1, 5000);
        QCOMPARE(app.auth()->currentUserId(), labstest::kAlice);
        QCOMPARE(app.settings()->activeAccountUserId(), labstest::kAlice);
        QCOMPARE(appended, 0);
    }

    void anActionForAFailedBackgroundHostDoesNotFallBack()
    {
        labstest::ScriptedLabsBridge bridge;
        labstest::BridgeScope bridgeScope(&bridge);
        labstest::LabsEnvScope env(true);
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        labstest::saveAccountsAndSignInAlice(app);
        QVERIFY(labstest::startLiveAccounts(app, bridge, { labstest::kBob }));
        bridge.setStoreHeldForever(labstest::kBob, true);
        app.setParkedOpenTimeoutMsForTest(500);
        auto *client = mock(app);
        QVERIFY(client);
        int appended = 0;
        QObject::connect(client, &MatrixClient::eventAppended, this,
                         [&appended](const QString &, const TimelineEvent &) {
                             ++appended;
                         });
        app.settings()->setNotificationsEnabled(true);
        auto *notices = app.notificationsForTest();
        const int before = notices->genericNoticeCountForTest();

        Q_EMIT notices->replyRequested(labstest::kBob, kRoom, QString(),
                                       QStringLiteral("held"));

        QTRY_COMPARE_WITH_TIMEOUT(notices->genericNoticeCountForTest(),
                                  before + 1, 5000);
        QCOMPARE(app.auth()->currentUserId(), labstest::kAlice);
        QCOMPARE(appended, 0);
        QVERIFY(app.liveAccountsStepsForTest().contains(
            QStringLiteral("switch:release ") + labstest::kBob));
        bridge.setStoreHeldForever(labstest::kBob, false);
    }

    void aRedialInsideTheOldCooldownIsAnnouncedInFull()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        auto *notices = controller.notificationsForTest();

        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.calls()->state() == CallController::State::Ringing,
            kSignalTimeoutMs);
        QVERIFY(controller.calls()->rejectIncoming());

        client->emitCallSignalForTest(invite(QStringLiteral("call-2")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(), CallController::State::Ringing, kSignalTimeoutMs);
        const int before = notices->genericNoticeCountForTest();
        client->emitCallSignalForTest(hangup(QStringLiteral("call-2")));
        QVERIFY2(notices->genericNoticeCountForTest() == before + 1,
                 "the redial was never announced, so its missed-call notice "
                 "never came");
    }

    void aBacklogCopyDoesNotSilenceTheLiveCopyOfTheSameEvent()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        QSignalSpy delivered(controller.notificationsForTest(),
                             &NotificationManager::messageDelivered);

        TimelineEvent reply;
        reply.eventId = QStringLiteral("$fresh-thread-reply:mock.local");
        reply.roomId = kRoom;
        reply.sender = kPeer;
        reply.type = TimelineEvent::TextMessage;
        reply.body = QStringLiteral("a new reply");
        reply.threadRootId = QStringLiteral("$root:mock.local");
        reply.timestamp = QDateTime::currentDateTimeUtc();

        TimelineEvent history = reply;
        history.backlog = true;
        Q_EMIT client->liveEventObserved(kRoom, history);
        Q_EMIT client->liveEventObserved(kRoom, reply);
        QTRY_COMPARE_WITH_TIMEOUT(delivered.count(), 1, 10000);

        Q_EMIT client->liveEventObserved(kRoom, reply);
        QTest::qWait(200);
        QCOMPARE(delivered.count(), 1);
    }

    void automationOnlyObservesReceivedReadableMessagesFromOthers()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        auto *automation = controller.automation();
        auto *followUps = controller.followUps();
        QVERIFY(automation);
        QVERIFY(followUps);
        QVERIFY(!automation->addRule(QStringLiteral("Bugs"),
                                     QStringLiteral("bug"), QString(),
                                     QStringLiteral("reply")).isEmpty());

        const QString self = client->currentUserId();
        QVERIFY(!self.isEmpty());
        const QString ignored = QStringLiteral("@ignored:mock.local");
        Q_EMIT client->ignoredUsersChanged({ ignored });

        const auto event = [](const QString &id, const QString &sender,
                              const QString &body) {
            TimelineEvent e;
            e.eventId = id;
            e.roomId = kRoom;
            e.sender = sender;
            e.type = TimelineEvent::TextMessage;
            e.body = body;
            e.timestamp = QDateTime::currentDateTimeUtc();
            return e;
        };

        Q_EMIT client->liveEventObserved(
            kRoom, event(QStringLiteral("$own:mock.local"), self,
                         QStringLiteral("bug from me")));
        Q_EMIT client->liveEventObserved(
            kRoom, event(QStringLiteral("$ignored:mock.local"), ignored,
                         QStringLiteral("bug from ignored")));
        TimelineEvent undecryptable = event(
            QStringLiteral("$utd:mock.local"), kPeer,
            QStringLiteral("bug placeholder"));
        undecryptable.undecryptable = true;
        Q_EMIT client->liveEventObserved(kRoom, undecryptable);
        QTest::qWait(100);

        QCOMPARE(followUps->stateOf(kRoom, QStringLiteral("$own:mock.local")),
                 QString());
        QCOMPARE(followUps->stateOf(kRoom,
                                    QStringLiteral("$ignored:mock.local")),
                 QString());
        QCOMPARE(followUps->stateOf(kRoom, QStringLiteral("$utd:mock.local")),
                 QString());
        QVERIFY(automation->runLog().isEmpty());

        Q_EMIT client->liveEventObserved(
            kRoom, event(QStringLiteral("$incoming:mock.local"), kPeer,
                         QStringLiteral("a bug to follow up")));
        QCOMPARE(followUps->stateOf(kRoom,
                                    QStringLiteral("$incoming:mock.local")),
                 QStringLiteral("reply"));
        QCOMPARE(automation->runLog().size(), 1);
    }

    void aBurstOfFreshCallIdsIsStillBounded()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        auto *notices = controller.notificationsForTest();
        for (int i = 1; i <= notices::RingAnnounceLimiter::kMaxNewCallsPerWindow;
             ++i) {
            client->emitCallSignalForTest(
                invite(QStringLiteral("burst-%1").arg(i)));
            QTRY_VERIFY_WITH_TIMEOUT(
                controller.calls()->state() == CallController::State::Ringing,
                kSignalTimeoutMs);
            QVERIFY(controller.calls()->rejectIncoming());
        }
        client->emitCallSignalForTest(invite(QStringLiteral("burst-over")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(), CallController::State::Ringing, kSignalTimeoutMs);
        const int before = notices->genericNoticeCountForTest();
        client->emitCallSignalForTest(hangup(QStringLiteral("burst-over")));
        QCOMPARE(notices->genericNoticeCountForTest(), before);
    }

    void turningMessageSoundsOffDoesNotSilenceCalls()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        controller.settings()->setNotificationSound(0);
        QVERIFY(controller.settings()->ringForCalls());
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(), CallController::State::Ringing, kSignalTimeoutMs);
        QVERIFY2(controller.notificationsForTest()->callSoundActiveForTest(),
                 "the message sound setting silenced the call ring");
    }

    void theRingSwitchStillSilencesTheRing()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        controller.settings()->setRingForCalls(false);
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(), CallController::State::Ringing, kSignalTimeoutMs);
        QVERIFY(!controller.notificationsForTest()->callSoundActiveForTest());
    }

    void closingTheCallCardStopsOurRinger()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(), CallController::State::Ringing, kSignalTimeoutMs);
        QVERIFY(!controller.callSounds()->isRingSilenced(
            QStringLiteral("call-1")));
        Q_EMIT controller.notificationsForTest()->callCardDismissed(
            QStringLiteral("call-1"));
        QVERIFY(controller.callSounds()->isRingSilenced(
            QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(), CallController::State::Ringing, kSignalTimeoutMs);
    }

    void aCardForARoomTheUserIsNotInDoesNotOpenIt()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        controller.setCurrentRoomId(QString());
        QSignalSpy told(&controller, &AppController::errorReported);
        QSignalSpy routed(&controller,
                          &AppController::notificationOpenRequested);
        Q_EMIT controller.notificationsForTest()->openRequested(
            QStringLiteral("!gone:mock.local"), QStringLiteral("$e:mock"),
            QString());
        QVERIFY2(controller.currentRoomId().isEmpty(),
                 "a card for a room the user is not in opened that room");
        bool explained = false;
        for (const auto &call : told) {
            if (!call.at(0).toString().isEmpty())
                explained = true;
        }
        QVERIFY2(explained, "the refusal was silent");
        QCOMPARE(routed.count(), 1);
        QVERIFY(routed.at(0).at(0).toString().isEmpty());
        Q_EMIT controller.notificationsForTest()->openRequested(
            kRoom, QStringLiteral("$e:mock"), QString());
        QCOMPARE(controller.currentRoomId(), kRoom);
    }

    void addingAnAccountStartsWithAnEmptyBell()
    {
        const QString alice = QStringLiteral("@alice:one.example");
        AppController app(AppController::MockBackend);
        FakeSecretStore secrets;
        app.settings()->setSecretStore(&secrets);
        app.settings()->saveSession(QStringLiteral("https://one.example"),
                                    alice, QStringLiteral("ALICEDEV"),
                                    QStringLiteral("alice-token-fixture"));
        app.switchToAccount(alice);
        QTRY_VERIFY(!app.accountSwitching());
        QTRY_COMPARE(app.auth()->currentUserId(), alice);

        auto *activity = qobject_cast<ActivityModel *>(app.activity());
        QVERIFY(activity);
        TimelineEvent mention;
        mention.eventId = QStringLiteral("$alice-mention:mock.local");
        mention.roomId = kRoom;
        mention.sender = QStringLiteral("@carol:mock.local");
        mention.type = TimelineEvent::TextMessage;
        mention.body = QStringLiteral("hey alice");
        mention.mentionsMe = true;
        mention.timestamp = QDateTime::currentDateTimeUtc();
        activity->ingest(mention, QStringLiteral("General"));
        const auto listsAlicesMention = [activity] {
            const int role = activity->roleNames().key(QByteArrayLiteral("eventId"),
                                                       -1);
            for (int row = 0; row < activity->rowCount(); ++row) {
                if (activity->index(row, 0).data(role).toString()
                    == QStringLiteral("$alice-mention:mock.local"))
                    return true;
            }
            return false;
        };
        QVERIFY2(listsAlicesMention(), "fixture: the mention was not listed");

        app.showLogin();
        app.auth()->login(QStringLiteral("https://two.example"),
                          QStringLiteral("bob"), QStringLiteral("pw"));
        QTRY_COMPARE(app.auth()->currentUserId(),
                     QStringLiteral("@bob:two.example"));
        QTRY_VERIFY2(!listsAlicesMention(),
                     "the added account's bell lists the previous account's "
                     "mention");
    }

    void receiptsFollowTheMainWindowNotTheApplication()
    {
        AppController controller(AppController::MockBackend);
        QQuickWindow main;
        QQuickWindow pip;
        controller.registerMainWindow(&main);
        main.resize(200, 200);
        pip.resize(100, 100);
        main.show();
        main.requestActivate();
        if (!QTest::qWaitForWindowActive(&main))
            QSKIP("this platform plugin cannot activate windows");
        QTRY_VERIFY(controller.readReceipts()->windowActive());

        pip.show();
        pip.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&pip));
        QCOMPARE(QGuiApplication::applicationState(), Qt::ApplicationActive);
        QTRY_VERIFY2(!controller.readReceipts()->windowActive(),
                     "a focused call window counted as the user reading the "
                     "room in the main window");

        main.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&main));
        QTRY_VERIFY(controller.readReceipts()->windowActive());

        QQuickWindow fullScreen;
        fullScreen.setTransientParent(&main);
        fullScreen.resize(100, 100);
        fullScreen.show();
        fullScreen.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&fullScreen));
        QVERIFY2(main.isActive(),
                 "fixture: isActive() no longer includes transient children, "
                 "so this case cannot tell the implementations apart");
        QTRY_VERIFY2(!controller.readReceipts()->windowActive(),
                     "a focused full-screen call window (transient child of "
                     "the main window) counted as the user reading the room");
        fullScreen.hide();

        main.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&main));
        QTRY_VERIFY(controller.readReceipts()->windowActive());
        QWindow menu;
        menu.setTransientParent(&main);
        menu.resize(50, 50);
        menu.show();
        menu.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&menu));
        QTest::qWait(50);
        QVERIFY2(controller.readReceipts()->windowActive(),
                 "a menu window opened by the main window paused receipts");
        menu.hide();

        main.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&main));
        QTRY_VERIFY(controller.readReceipts()->windowActive());
        main.hide();
        QTRY_VERIFY(!controller.readReceipts()->windowActive());
    }

    void focusOnACallWindowIsNotFocusOnTheMainWindow()
    {
        QQuickWindow main;
        QQuickWindow fullScreen;
        fullScreen.setTransientParent(&main);
        QQuickWindow pip;
        QWindow menu;
        menu.setTransientParent(&main);
        QWindow menuOfTheCall;
        menuOfTheCall.setTransientParent(&fullScreen);

        QVERIFY(AppController::focusBelongsToMainWindow(&main, &main));
        QVERIFY(AppController::focusBelongsToMainWindow(&main, &menu));
        QVERIFY(!AppController::focusBelongsToMainWindow(&main, nullptr));
        QVERIFY2(!AppController::focusBelongsToMainWindow(&main, &fullScreen),
                 "a transient Qt Quick window counted as the main window");
        QVERIFY(!AppController::focusBelongsToMainWindow(&main, &pip));
        QVERIFY2(!AppController::focusBelongsToMainWindow(&main,
                                                          &menuOfTheCall),
                 "a menu of the full-screen call counted as the main window");
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(NotificationGlueTest)
#include "NotificationGlueTest.moc"
