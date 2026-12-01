// The call ring policy wired to its real owners on a full AppController (mock
// backend): ignored senders, muted rooms, backlog suppression from the sync
// lifecycle, and the ringForCalls setting. CallController's own tests use
// injected functors; this proves the production wiring exists.
#include <QtTest/QtTest>

#include <QSignalSpy>

#include "accounts/SessionScheduler.h"
#include "app/AppController.h"
#include "app/ModerationController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "calls/CallController.h"
#include "calls/CallMediaBackend.h"
#include "calls/OneToOneDm.h"
#include "calls/SfuCallController.h"
#include "matrix/CallSignal.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "notifications/NotificationManager.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
const QString kRoom = QStringLiteral("!dm-bob:mock.local");

CallSignal invite(const QString &callId,
                  const QString &sender = QStringLiteral("@bob:mock.local"),
                  const QString &roomId = kRoom)
{
    CallSignal s;
    s.kind = CallSignal::Kind::Invite;
    s.roomId = roomId;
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

CallSignal answer(const QString &callId)
{
    CallSignal s;
    s.kind = CallSignal::Kind::Answer;
    s.roomId = kRoom;
    s.eventId = QStringLiteral("$answer-") + callId;
    s.sender = QStringLiteral("@peer:mock.local");
    s.callId = callId;
    s.partyId = QStringLiteral("peer-party");
    return s;
}

class SignalingClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    bool supportsCallSignaling() const override { return true; }
    quint64 callInvite(const QString &roomId, const QString &callId,
                       const QString &partyId, const QString &offerType,
                       const QString &offerSdp, quint64 lifetimeMs,
                       const QString &invitee,
                       const QString &streamMetadataJson) override
    {
        Q_UNUSED(roomId); Q_UNUSED(callId); Q_UNUSED(partyId);
        Q_UNUSED(offerType); Q_UNUSED(offerSdp); Q_UNUSED(lifetimeMs);
        Q_UNUSED(invitee); Q_UNUSED(streamMetadataJson);
        return ++opCounter;
    }

    quint64 opCounter = 0;
};

class RecordingMediaEngine : public CallMediaBackend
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
    void requestTransportHealth(const QString &callId) override
    {
        healthRequests.append(callId);
    }
    void requestTransportHealthAfterResume(const QString &callId,
                                           quint64 probeId) override
    {
        healthRequests.append(callId);
        lastProbeId = probeId;
    }
    void deliverConnected(const QString &callId) { Q_EMIT connected(callId); }
    void deliverTransportHealth(const QString &callId, TransportHealth health)
    {
        Q_EMIT transportHealthChanged(callId, health);
    }
    void deliverProbeResult(const QString &callId, quint64 probeId,
                            TransportHealth health)
    {
        Q_EMIT transportHealthProbeResult(callId, probeId, health);
    }

    QStringList healthRequests;
    quint64 lastProbeId = 0;
};
}

class CallRingPolicyTest : public QObject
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
    void aNotificationActionUnderTheWrongAccountIsRefused()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        NotificationManager *notifications = controller.notificationsForTest();
        QVERIFY(notifications);

        const int noticesBefore = notifications->genericNoticeCountForTest();

        Q_EMIT notifications->replyRequested(
            QStringLiteral("@someone-else:other.example"),
            QStringLiteral("!general:mock.local"), QString(),
            QStringLiteral("this must not be sent"));

        QCOMPARE(notifications->genericNoticeCountForTest(), noticesBefore + 1);

        Q_EMIT notifications->markReadRequested(
            QStringLiteral("@someone-else:other.example"),
            QStringLiteral("!general:mock.local"), QString());
        QCOMPARE(notifications->genericNoticeCountForTest(), noticesBefore + 2);

        Q_EMIT notifications->replyRequested(
            QString(), QStringLiteral("!general:mock.local"), QString(),
            QStringLiteral("nor this"));
        QCOMPARE(notifications->genericNoticeCountForTest(), noticesBefore + 3);

        const QString own = controller.auth()->currentUserId();
        QVERIFY(!own.isEmpty());
        Q_EMIT notifications->markReadRequested(
            own, QStringLiteral("!general:mock.local"), QString());
        QCOMPARE(notifications->genericNoticeCountForTest(), noticesBefore + 3);
    }

    void callLanePrefersMatrixRtcAndFallsBackToDmOnlyLegacy()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));

        // The mock has no MatrixRTC and no media engine, so neither lane is
        // available: no button.
        QVERIFY(!controller.canStartCall(QStringLiteral("!general:mock.local")));
        QCOMPARE(controller.preferredCallLane(
                     QStringLiteral("!general:mock.local")),
                 QString());

        QVERIFY(!controller.canStartCall(QString()));

        QSignalSpy refused(&controller, &AppController::callStartRefused);
        QVERIFY(!controller.startCall(QStringLiteral("!general:mock.local")));
        QCOMPARE(refused.count(), 1);
        QVERIFY(!refused.at(0).at(0).toString().isEmpty());
    }

    void aLegacyCallGetsResumeHealthWithNoBackgroundAccount()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        QVERIFY2(controller.settings()->keepRunningUserIds().isEmpty(),
                 "this case must run without an active background account");
        auto *scheduler =
            controller.findChild<lightning::accounts::SessionScheduler *>(
                QString(), Qt::FindDirectChildrenOnly);
        QVERIFY(scheduler);
        QVERIFY(!scheduler->probeRunning());

        SignalingClient terminal;
        RecordingMediaEngine engine;
        controller.calls()->setClient(&terminal);
        controller.calls()->setMediaBackend(&engine);
        QVERIFY(controller.calls()->placeCallWithOffer(
            kRoom, QStringLiteral("v=0 sdp")));
        const QString callId = controller.calls()->activeCallId();
        QVERIFY(!callId.isEmpty());
        terminal.emitCallSignalForTest(answer(callId));
        QCOMPARE(controller.calls()->state(),
                 CallController::State::Connecting);
        engine.deliverConnected(callId);
        QCOMPARE(controller.calls()->state(), CallController::State::Active);
        QVERIFY(scheduler->probeRunning());

        Q_EMIT scheduler->resumeDetected();
        QCOMPARE(engine.healthRequests, QStringList{callId});
        QVERIFY(controller.calls()->mediaConnectionWarning());
        engine.deliverProbeResult(
            callId, engine.lastProbeId,
            CallMediaBackend::TransportHealth::Connected);
        QVERIFY(!controller.calls()->mediaConnectionWarning());

        QVERIFY(terminal.detachSession());
        QCOMPARE(controller.calls()->state(), CallController::State::Ended);
        QVERIFY(!scheduler->probeRunning());
        Q_EMIT scheduler->resumeDetected();
        QCOMPARE(engine.healthRequests, QStringList{callId});
        controller.calls()->setClient(nullptr);
        controller.calls()->setMediaBackend(nullptr);
    }

    void theChosenCallFormatDecidesTheLaneWhereTheRoomCanUseIt()
    {
        class Engine : public CallMediaBackend
        {
        public:
            using CallMediaBackend::CallMediaBackend;
            void createOffer(const QString &) override {}
            void createAnswer(const QString &, const QString &) override {}
            void setRemoteAnswer(const QString &, const QString &) override {}
            void addRemoteCandidate(const QString &, const QString &,
                                    const QString &, int) override {}
            void setIceServers(const QStringList &, const QString &,
                               const QString &) override {}
            void close(const QString &) override {}
            bool supportsVideo() const override { return true; }
        };
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        Engine engine;
        controller.calls()->setMediaBackend(&engine);
        QString dm;
        const auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        for (const RoomInfo &room : mock->rooms()) {
            if (calls::oneToOneDmPeer(room, true).isEmpty())
                continue;
            dm = room.id;
            break;
        }
        QVERIFY2(!dm.isEmpty(), "the mock needs an unambiguous 1:1 DM");

        QCOMPARE(controller.settings()->callFormat(), QStringLiteral("auto"));
        QCOMPARE(controller.preferredCallLane(dm), QStringLiteral("legacy"));
        QVariantMap formats = controller.callFormats(dm);
        QCOMPARE(formats.value("legacy").toBool(), true);
        QCOMPARE(formats.value("matrixrtc").toBool(), false);
        QCOMPARE(formats.value("video").toBool(), true);
        QCOMPARE(formats.value("autoLane").toString(), QStringLiteral("legacy"));

        controller.settings()->setCallFormat(QStringLiteral("legacy"));
        QCOMPARE(controller.preferredCallLane(dm), QStringLiteral("legacy"));
        QCOMPARE(controller.preferredCallLane(
                     QStringLiteral("!general:mock.local")),
                 QString());

        controller.settings()->setCallFormat(QStringLiteral("hologram"));
        QCOMPARE(controller.settings()->callFormat(), QStringLiteral("auto"));
        controller.calls()->setMediaBackend(nullptr);
    }

    void aRoutedAccountIsToldWhyItCannotCall()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);
        QVERIFY(mock->setProperty("simulatedNetworkRoute", true));
        QSignalSpy refused(&controller, &AppController::callStartRefused);
        QSignalSpy shown(&controller, &AppController::errorReported);
        QVERIFY(!controller.startCall(QStringLiteral("!general:mock.local")));
        QCOMPARE(refused.count(), 1);
        QVERIFY2(refused.at(0).at(0).toString().contains(QLatin1String("proxy")),
                 qPrintable(refused.at(0).at(0).toString()));
        QCOMPARE(shown.count(), 1);
        QCOMPARE(shown.at(0).at(0).toString(), refused.at(0).at(0).toString());
    }

    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("call-ring-policy-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void backlogGateFollowsInitialSyncState()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        // The mock reports initialSyncDone after login, so the wired backlog
        // gate is open.
        QVERIFY(controller.calls()->shouldRing());
    }

    void mutedRoomRingsStateButNotPolicy()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        controller.settings()->setRoomNotificationMode(kRoom, 2);
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        QVERIFY(!controller.calls()->shouldRing());
        controller.settings()->setRoomNotificationMode(kRoom, 0);
        QVERIFY(controller.calls()->shouldRing());
    }

    void aLegacyInviteInAThreeMemberRoomDoesNotRing()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        QSignalSpy started(controller.calls(),
                           &CallController::incomingCallStarted);
        client->emitCallSignalForTest(invite(
            QStringLiteral("call-3"), QStringLiteral("@bob:mock.local"),
            QStringLiteral("!general:mock.local")));
        QTest::qWait(100);
        QCOMPARE(controller.calls()->state(), CallController::State::Idle);
        QCOMPARE(started.size(), 0);
    }

    void ignoredSenderNeverEvenRings()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        Q_EMIT client->ignoredUsersChanged(
            QStringList{ QStringLiteral("@bob:mock.local") });
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.moderation()->isIgnored(
                QStringLiteral("@bob:mock.local")),
            kSignalTimeoutMs);
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QCOMPARE(controller.calls()->state(), CallController::State::Idle);
    }

    void ringForCallsSettingRoundTrips()
    {
        AppController controller(AppController::MockBackend);
        QCOMPARE(controller.settings()->ringForCalls(), true);
        QSignalSpy changed(controller.settings(),
                           &SettingsManager::ringForCallsChanged);
        controller.settings()->setRingForCalls(false);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.settings()->ringForCalls(), false);
        controller.settings()->setRingForCalls(false);
        QCOMPARE(changed.count(), 1);
    }

    void theAutomaticPopOutIsOptIn()
    {
        AppController controller(AppController::MockBackend);
        QCOMPARE(controller.settings()->callPictureInPicture(), false);
        QSignalSpy changed(controller.settings(),
                           &SettingsManager::callPictureInPictureChanged);
        controller.settings()->setCallPictureInPicture(true);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.settings()->callPictureInPicture(), true);
    }

    void missedCallClassificationIsExact()
    {
        using ER = CallController::EndReason;
        QVERIFY(CallController::isMissedCallReason(ER::InviteTimeout));
        QVERIFY(CallController::isMissedCallReason(ER::RemoteHangup));
        QVERIFY(!CallController::isMissedCallReason(ER::LocalReject));
        QVERIFY(!CallController::isMissedCallReason(ER::AnsweredElsewhere));
        QVERIFY(!CallController::isMissedCallReason(ER::DeclinedElsewhere));
        QVERIFY(!CallController::isMissedCallReason(ER::SessionLost));
        QVERIFY(!CallController::isMissedCallReason(ER::GlareReplaced));
        QVERIFY(!CallController::isMissedCallReason(ER::MediaFailed));
    }

    void missedNoticeOnlyForAnnouncedRings()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        auto *notices = controller.notificationsForTest();

        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        const int before = notices->genericNoticeCountForTest();
        CallSignal hangup;
        hangup.kind = CallSignal::Kind::Hangup;
        hangup.roomId = kRoom;
        hangup.eventId = QStringLiteral("$hangup-1");
        hangup.sender = QStringLiteral("@bob:mock.local");
        hangup.callId = QStringLiteral("call-1");
        hangup.partyId = QStringLiteral("peer-party");
        hangup.reason = QStringLiteral("user_hangup");
        client->emitCallSignalForTest(hangup);
        QCOMPARE(notices->genericNoticeCountForTest(), before + 1);

        controller.settings()->setRoomNotificationMode(kRoom, 2);
        client->emitCallSignalForTest(
            invite(QStringLiteral("call-2"),
                   QStringLiteral("@bob:mock.local")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        const int muted = notices->genericNoticeCountForTest();
        CallSignal hangup2 = hangup;
        hangup2.eventId = QStringLiteral("$hangup-2");
        hangup2.callId = QStringLiteral("call-2");
        hangup2.sender = QStringLiteral("@bob:mock.local");
        client->emitCallSignalForTest(hangup2);
        QCOMPARE(notices->genericNoticeCountForTest(), muted);
    }

    void senderRingCooldownBoundsAnnouncements()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        auto *notices = controller.notificationsForTest();
        for (int i = 1; i <= 3; ++i) {
            client->emitCallSignalForTest(invite(QStringLiteral("call-%1").arg(i)));
            QTRY_VERIFY_WITH_TIMEOUT(
                controller.calls()->state() == CallController::State::Ringing,
                kSignalTimeoutMs);
            QVERIFY(controller.calls()->rejectIncoming());
        }
        client->emitCallSignalForTest(invite(QStringLiteral("call-4")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        const int before = notices->genericNoticeCountForTest();
        CallSignal hangup;
        hangup.kind = CallSignal::Kind::Hangup;
        hangup.roomId = kRoom;
        hangup.eventId = QStringLiteral("$hangup-x");
        hangup.sender = QStringLiteral("@bob:mock.local");
        hangup.callId = QStringLiteral("call-4");
        hangup.partyId = QStringLiteral("peer-party");
        hangup.reason = QStringLiteral("user_hangup");
        client->emitCallSignalForTest(hangup);
        QCOMPARE(notices->genericNoticeCountForTest(), before);
    }

    void declineFromNotificationReachesTheCall()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        Q_EMIT controller.notificationsForTest()->callDeclineRequested(
            QStringLiteral("some-other-call"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        Q_EMIT controller.notificationsForTest()->callDeclineRequested(
            QStringLiteral("call-1"));
        QCOMPARE(controller.calls()->state(), CallController::State::Ended);
        QCOMPARE(controller.calls()->endReason(),
                 CallController::EndReason::LocalReject);
    }

    // `canStartCall()` is a Q_INVOKABLE, so a binding on it records no
    // dependency, and its answer rides asynchronous RtcController state. Both
    // call gates read `callGateRevision`; this pins that it moves.
    void theCallGateRevisionMovesWithTheStateItsAnswerDependsOn()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        QVERIFY(controller.rtc());
        QSignalSpy bumped(&controller,
                          &AppController::callGateRevisionChanged);
        const int before = controller.callGateRevision();

        controller.rtc()->setMediaAvailable(
            !controller.rtc()->mediaAvailable());
        QVERIFY2(controller.callGateRevision() > before,
                 "RTC availability changed and the call gate's revision did "
                 "not move, so every binding on canStartCall() keeps the "
                 "answer it had at room-open");
        QVERIFY(bumped.count() >= 1);

        const int afterAvailability = controller.callGateRevision();
        controller.rtc()->setRoomEncrypted(QStringLiteral("!sess:mock.local"),
                                           true);
        QVERIFY2(controller.callGateRevision() > afterAvailability,
                 "a room's session changed and the call gate's revision did "
                 "not move");
    }

    void theCallLaneSeesARoomsEncryptionWithoutOpeningIt()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        QVERIFY(controller.rtc());
        // The mock reports this room as known-unencrypted; asserted so the
        // case cannot pass on broken code if the fixture changes.
        const QVariantMap room = controller.roomList()->findRoom(kRoom);
        QVERIFY2(!room.isEmpty(), "the fixture room is not in the room list");
        QVERIFY2(room.value(QStringLiteral("encryptionKnown")).toBool(),
                 "the fixture room's encryption is UNKNOWN, so fail-closed "
                 "is the correct answer and this case proves nothing");
        QVERIFY(!room.value(QStringLiteral("encrypted")).toBool());

        QCOMPARE(controller.currentRoomId(), QString());
        QVERIFY2(!controller.rtc()->roomEncrypted(kRoom),
                 "a room the client knows is unencrypted still read as "
                 "encrypted because nothing had opened it — so a call "
                 "answered from the incoming-call card requires encryption "
                 "the caller is not using, and drops all of their media");
    }

    void openingARoomBeforeItsEncryptionIsKnownDoesNotPinItEncrypted()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        // The mock gives a freshly joined room `encryptionKnown = false`.
        const QString fresh = QStringLiteral("!fresh:mock.local");
        QVERIFY(client->joinRoomByIdOrAlias(fresh, {}) != 0);
        QTRY_VERIFY(!controller.roomList()->findRoom(fresh).isEmpty());
        QVERIFY2(!controller.roomList()
                      ->findRoom(fresh)
                      .value(QStringLiteral("encryptionKnown"))
                      .toBool(),
                 "the fixture room's encryption is already KNOWN, so this "
                 "case never enters the window it is written for");

        controller.openRoom(fresh);
        QTRY_COMPARE(controller.currentRoomId(), fresh);
        QVERIFY2(controller.rtc()->roomEncrypted(fresh),
                 "an unknown room stopped failing closed, which is the "
                 "silent downgrade §6 forbids");

        controller.rtc()->setRoomEncrypted(fresh, false);
        QVERIFY2(!controller.rtc()->roomEncrypted(fresh),
                 "opening the room while its encryption was unknown pinned "
                 "it as encrypted for the session, so every call in it "
                 "required encryption no peer was using");
    }

    void acceptFromNotificationOpensTheCallsRoom()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        auto *client = mock(controller);
        QVERIFY(client);
        QCOMPARE(controller.currentRoomId(), QString());
        client->emitCallSignalForTest(invite(QStringLiteral("call-1")));
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        Q_EMIT controller.notificationsForTest()->callAcceptRequested(
            QStringLiteral("some-other-call"));
        QCOMPARE(controller.currentRoomId(), QString());
        QTRY_COMPARE_WITH_TIMEOUT(controller.calls()->state(),
                                  CallController::State::Ringing,
                                  kSignalTimeoutMs);
        Q_EMIT controller.notificationsForTest()->callAcceptRequested(
            QStringLiteral("call-1"));
        QVERIFY2(!controller.currentRoomId().isEmpty(),
                 "Answer on the notification left the user wherever they "
                 "were: the room is opened BEFORE the answer is attempted "
                 "precisely so a refusal is visible");
        QCOMPARE(controller.currentRoomId(),
                 controller.calls()->activeRoomId());
    }

    void aWithdrawnCallRefusalReachesTheStatusStrip()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        QSignalSpy errors(&controller, &AppController::errorReported);
        QVERIFY(errors.isValid());

        auto *call = controller.groupCall();
        QVERIFY(call);
        QVERIFY(QMetaObject::invokeMethod(
            call, "callFailed", Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("You cannot join calls here."))));
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.at(0).at(0).toString(),
                 QStringLiteral("You cannot join calls here."));

        QVERIFY(QMetaObject::invokeMethod(call, "callFailed",
                                          Qt::DirectConnection,
                                          Q_ARG(QString, QString{})));
        QVERIFY2(errors.size() == 2,
                 "the withdrawal never reached the status strip, so a refusal "
                 "from an earlier attempt goes on being displayed over a call "
                 "the user successfully joined");
        QVERIFY2(errors.at(1).at(0).toString().isEmpty(),
                 "the withdrawal arrived carrying text, which would replace "
                 "one stale sentence with another instead of clearing it");
    }

    // A notification click must open the room (app.openRoom()), not merely set
    // currentRoomId: openRoom() is the only caller of openRoomTimeline(), so
    // otherwise the room never gets a live SDK timeline or history. The SDK
    // open is not observable on the mock, so this checks openRoom()'s other
    // effect: leaving the Settings screen. Covers the desktop notification and
    // the Activity Center row, which share the handler.
    void aNotificationClickOpensTheRoomRatherThanJustSelectingIt()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        NotificationManager *notifications = controller.notificationsForTest();
        QVERIFY(notifications);

        controller.setCurrentRoomId(QString());
        controller.showSettings();
        QCOMPARE(controller.currentScreen(), AppController::SettingsScreen);

        Q_EMIT notifications->openRequested(kRoom, QStringLiteral("$ev:mock"),
                                            QString());

        QCOMPARE(controller.currentRoomId(), kRoom);
        QVERIFY2(controller.currentScreen() == AppController::MainScreen,
                 "a notification click did not go through openRoom(), so the "
                 "room was SELECTED and never OPENED: on the Rust backend no "
                 "SDK timeline is subscribed for it, the room shows only the "
                 "background sync mirror and can never paginate");

        controller.setCurrentRoomId(QString());
        controller.showSettings();
        auto *activity = controller.activity();
        QVERIFY(activity);
        QVERIFY(QMetaObject::invokeMethod(
            activity, "openRequested", Qt::DirectConnection,
            Q_ARG(QString, kRoom), Q_ARG(QString, QStringLiteral("$ev:mock")),
            Q_ARG(QString, QString{})));
        QCOMPARE(controller.currentRoomId(), kRoom);
        QVERIFY2(controller.currentScreen() == AppController::MainScreen,
                 "an Activity Center row selects the room without opening it, "
                 "which is the same broken half-state a notification click "
                 "produced");
    }

    void aTimelineIdIsNeverHandedToTheRoomOpener()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(login(controller));
        NotificationManager *notifications = controller.notificationsForTest();
        QVERIFY(notifications);

        controller.setCurrentRoomId(QString{});
        QVERIFY(controller.currentRoomId().isEmpty());

        QSignalSpy routed(&controller,
                          &AppController::notificationOpenRequested);
        const QString root = QStringLiteral("$root:mock.local");
        const QString composite = MatrixClient::threadTimelineId(kRoom, root);
        QVERIFY(MatrixClient::isThreadTimelineId(composite));
        Q_EMIT notifications->openRequested(composite, QStringLiteral("$ev:mock"),
                                            QString{});

        QVERIFY2(controller.currentRoomId() == kRoom,
                 qPrintable(QStringLiteral(
                     "a notification for a thread opened \"%1\" instead of "
                     "its room: an empty result means the composite was "
                     "refused and nothing opened, and the composite itself "
                     "means it reached the opener — which on the Rust backend "
                     "closes the reader's live timeline and then fails to "
                     "parse")
                     .arg(controller.currentRoomId())));
        QCOMPARE(routed.count(), 1);
        QCOMPARE(routed.at(0).at(0).toString(), kRoom);
        QCOMPARE(routed.at(0).at(2).toString(), root);
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_MAIN(CallRingPolicyTest)
#include "CallRingPolicyTest.moc"
