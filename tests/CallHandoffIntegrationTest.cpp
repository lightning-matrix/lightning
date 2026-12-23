#include <QtTest>

#include "calls/RtcController.h"
#include "calls/SfuCallController.h"
#include "matrix/MockMatrixClient.h"

#include <QDateTime>

#include <memory>

struct Transport;

class FakeClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    QString device;
    quint64 accountGen = 0;
    Transport *transport = nullptr;

    QString currentDeviceId() const override { return device; }
    QString currentUserId() const override
    {
        return QStringLiteral("@me:mock.local");
    }
    quint64 sessionGeneration() const override { return accountGen; }
    bool supportsMatrixRtc() const override { return true; }
    quint64 rtcSession(const QString &, bool = false) override
    {
        return lastReadOp = ++readSeq;
    }
    bool callHandoffBegin(const CallHandoffCommand &) override
    {
        return true;
    }
    quint64 callHandoffSend(const CallHandoffCommand &command) override;

    void emitControl(const CallHandoffControl &control)
    {
        Q_EMIT callHandoffControl(control);
    }
    void emitOutcome(quint64 opId, CallHandoffOp op, bool ok,
                     bool indeterminate = false)
    {
        CallHandoffOutcome outcome;
        outcome.opId = opId;
        outcome.op = op;
        outcome.ok = ok;
        outcome.indeterminate = indeterminate;
        Q_EMIT callHandoffSendOutcome(outcome);
    }

    QVector<CallHandoffCommand> sends;
    quint64 lastReadOp = 0;

private:
    quint64 readSeq = 0;
};

struct Transport {
    struct Packet {
        CallHandoffCommand cmd;
        quint64 opId = 0;
        QString senderDevice;
        QString recipientDevice;
        quint64 senderAccountGen = 0;
    };
    struct Outcome {
        QString senderDevice;
        quint64 opId = 0;
        CallHandoffOp op = CallHandoffOp::Request;
        bool ok = true;
        bool indeterminate = false;
    };

    QVector<Packet> pending;
    QVector<Packet> held;
    QVector<Outcome> outcomes;
    QVector<Packet> submittedLog;
    QVector<Packet> deliveredLog;

    int dropRequest = 0;
    int dropReady = 0;
    int dropCancel = 0;
    int dropComplete = 0;
    int failCompleteOutcomes = 0;
    int duplicateReady = 0;
    bool holdReady = false;

    std::function<FakeClient *(const QString &)> clientFor;

    quint64 submit(FakeClient *sender, const CallHandoffCommand &cmd)
    {
        const quint64 opId = ++seq;
        Packet packet;
        packet.cmd = cmd;
        packet.opId = opId;
        packet.senderDevice = sender->device;
        packet.senderAccountGen = sender->accountGen;
        packet.recipientDevice = sender->device == cmd.sourceDevice
            ? cmd.targetDevice
            : cmd.sourceDevice;
        submittedLog.append(packet);

        bool failOutcome = false;
        if (cmd.op == CallHandoffOp::Complete && failCompleteOutcomes > 0) {
            --failCompleteOutcomes;
            failOutcome = true;
        }
        outcomes.append(Outcome{sender->device, opId, cmd.op, !failOutcome,
                                failOutcome});

        auto dropOnce = [this](int &count) {
            if (count <= 0)
                return false;
            --count;
            return true;
        };
        switch (cmd.op) {
        case CallHandoffOp::Request:
            if (dropOnce(dropRequest))
                return opId;
            break;
        case CallHandoffOp::Ready:
            if (dropOnce(dropReady))
                return opId;
            if (holdReady) {
                holdReady = false;
                held.append(packet);
                return opId;
            }
            break;
        case CallHandoffOp::Cancel:
            if (dropOnce(dropCancel))
                return opId;
            break;
        case CallHandoffOp::Complete:
            if (dropOnce(dropComplete))
                return opId;
            break;
        case CallHandoffOp::Reject:
            break;
        }
        pending.append(packet);
        if (cmd.op == CallHandoffOp::Ready && duplicateReady > 0) {
            --duplicateReady;
            pending.append(packet);
        }
        return opId;
    }

    void releaseHeld()
    {
        pending.append(held);
        held.clear();
    }

    static CallHandoffControl controlFor(const Packet &packet)
    {
        const CallHandoffCommand &cmd = packet.cmd;
        CallHandoffControl control;
        control.accountGeneration = packet.senderAccountGen;
        control.op = cmd.op;
        control.handoffId = cmd.handoffId;
        control.roomId = cmd.roomId;
        control.slotId = cmd.slotId;
        control.sourceDevice = cmd.sourceDevice;
        control.targetDevice = cmd.targetDevice;
        control.sourceMember = cmd.sourceMember;
        control.targetMember = cmd.targetMember;
        control.sourceEpoch = cmd.sourceEpoch;
        control.reason = cmd.reason;
        control.hasPreviousIntent = cmd.op == CallHandoffOp::Ready;
        control.microphone = cmd.microphone;
        control.camera = cmd.camera;
        return control;
    }

    void pump()
    {
        for (int iter = 0; iter < 128; ++iter) {
            QCoreApplication::processEvents();
            bool progressed = false;
            while (!outcomes.isEmpty()) {
                const Outcome outcome = outcomes.takeFirst();
                if (FakeClient *client = clientFor(outcome.senderDevice))
                    client->emitOutcome(outcome.opId, outcome.op, outcome.ok,
                                        outcome.indeterminate);
                progressed = true;
            }
            while (!pending.isEmpty()) {
                const Packet packet = pending.takeFirst();
                deliveredLog.append(packet);
                if (FakeClient *client = clientFor(packet.recipientDevice))
                    client->emitControl(controlFor(packet));
                progressed = true;
            }
            if (!progressed)
                break;
        }
        QCoreApplication::processEvents();
    }

    int submittedCount(CallHandoffOp op, const QString &senderDevice) const
    {
        int count = 0;
        for (const Packet &packet : submittedLog) {
            if (packet.cmd.op == op && packet.senderDevice == senderDevice)
                ++count;
        }
        return count;
    }

    int deliveredCount(CallHandoffOp op, const QString &senderDevice) const
    {
        int count = 0;
        for (const Packet &packet : deliveredLog) {
            if (packet.cmd.op == op && packet.senderDevice == senderDevice)
                ++count;
        }
        return count;
    }

private:
    quint64 seq = 0;
};

quint64 FakeClient::callHandoffSend(const CallHandoffCommand &command)
{
    sends.append(command);
    return transport ? transport->submit(this, command) : 0;
}

namespace {

RtcParticipant participant(const QString &device, const QString &memberId,
                           bool ownDevice, qint64 joinedAtMs)
{
    RtcParticipant row;
    row.userId = QStringLiteral("@me:mock.local");
    row.deviceId = device;
    row.protocolMemberId = memberId;
    row.rtcIdentity = memberId;
    row.wireFormat = QStringLiteral("rtc");
    row.joinedAtMs = joinedAtMs;
    row.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 3600000;
    row.encrypted = true;
    row.authenticated = true;
    row.ownUser = true;
    row.ownDevice = ownDevice;
    row.displayName = device;
    return row;
}

struct Endpoint {
    qint64 now = 0;
    QSet<QString> trust;
    int joinCalls = 0;
    bool joinOk = true;
    bool joinMicrophone = false;
    bool joinCamera = false;
    QString joinRoom;
    quint64 quiesceSeq = 0;
    std::unique_ptr<FakeClient> client;
    std::unique_ptr<RtcController> rtc;
    std::unique_ptr<SfuCallController> call;

    bool publishing() const
    {
        return call && call->active()
            && (!call->microphoneMuted() || call->cameraOn()
                || call->screenSharing());
    }
};

struct Pair {
    Transport transport;
    std::unique_ptr<Endpoint> src;
    std::unique_ptr<Endpoint> tgt;
    qint64 srcFrames = 0;
    qint64 tgtFrames = 0;
    qint64 overlapTicks = 0;

    const QString room = QStringLiteral("!handoff-int:mock.local");
    const QString srcDevice = QStringLiteral("SOURCEDEV");
    const QString tgtDevice = QStringLiteral("TARGETDEV");
    const QString srcMemberId = QStringLiteral("source-instance");
    const QString tgtMemberId = QStringLiteral("target-instance");

    Pair()
    {
        transport.clientFor = [this](const QString &device) -> FakeClient * {
            if (device == srcDevice && src)
                return src->client.get();
            if (device == tgtDevice && tgt)
                return tgt->client.get();
            return nullptr;
        };
        src = makeSource(7, true);
        tgt = makeTarget(9);
    }

    std::unique_ptr<Endpoint> makeSource(quint64 accountGen, bool inCall)
    {
        auto ep = std::make_unique<Endpoint>();
        ep->now = 100000;
        ep->trust = {srcDevice, tgtDevice};
        ep->client = std::make_unique<FakeClient>(nullptr);
        ep->client->device = srcDevice;
        ep->client->accountGen = accountGen;
        ep->client->transport = &transport;
        ep->call = std::make_unique<SfuCallController>(nullptr);
        SfuCallController *call = ep->call.get();
        Endpoint *raw = ep.get();
        call->setClient(ep->client.get());
        call->setHandoffClockForTest([raw] { return raw->now; });
        call->setHandoffTrustResolver(
            [raw](const QString &device) { return raw->trust.contains(device); });
        call->setHandoffQuiesceHookForTest([raw] { return ++raw->quiesceSeq; });
        if (inCall) {
            call->setMembershipForTest(room, QString());
            call->setCallStateForTest(SfuCallController::State::Connected);
            call->setLocalMediaStateForTest(true, false);
        }
        return ep;
    }

    std::unique_ptr<Endpoint> makeTarget(quint64 accountGen)
    {
        auto ep = std::make_unique<Endpoint>();
        ep->now = 50000;
        ep->trust = {srcDevice, tgtDevice};
        ep->client = std::make_unique<FakeClient>(nullptr);
        ep->client->device = tgtDevice;
        ep->client->accountGen = accountGen;
        ep->client->transport = &transport;
        ep->rtc = std::make_unique<RtcController>(nullptr);
        ep->rtc->setClient(ep->client.get());
        Endpoint *raw = ep.get();
        ep->rtc->setDeviceTrustResolver(
            [raw](const QString &, const QString &device) {
                return raw->trust.contains(device);
            });
        ep->call = std::make_unique<SfuCallController>(nullptr);
        SfuCallController *call = ep->call.get();
        call->setClient(ep->client.get());
        call->setRtcController(ep->rtc.get());
        call->setHandoffClockForTest([raw] { return raw->now; });
        call->setHandoffTrustResolver(
            [raw](const QString &device) { return raw->trust.contains(device); });
        call->setHandoffJoinHookForTest(
            [raw](const QString &joinedRoomId, bool microphone, bool camera) {
                ++raw->joinCalls;
                raw->joinRoom = joinedRoomId;
                raw->joinMicrophone = microphone;
                raw->joinCamera = camera;
                return raw->joinOk;
            });
        return ep;
    }

    void seedSession(Endpoint *ep, const QVector<RtcParticipant> &people)
    {
        ep->rtc->setCurrentRoom(room, true);
        ep->rtc->refresh(room);
        RtcSessionData session;
        session.roomId = room;
        session.participants = people;
        Q_EMIT ep->client->rtcSessionReceived(ep->client->lastReadOp, session);
        QCoreApplication::processEvents();
    }

    bool startTargetMove()
    {
        seedSession(tgt.get(),
                    {participant(srcDevice, srcMemberId, false, 1000)});
        if (!tgt->call->moveCallHere(room, srcDevice, true, true))
            return false;
        seedSession(tgt.get(),
                    {participant(srcDevice, srcMemberId, false, 1000),
                     participant(tgtDevice, tgtMemberId, true, 2000)});
        pump();
        return tgt->call->handoffState() == QLatin1String("waiting")
            && tgt->joinCalls == 1 && tgt->joinMicrophone && tgt->joinCamera;
    }

    bool beginMove()
    {
        return startTargetMove()
            && src->call->handoffState() == QLatin1String("moving")
            && src->call->handoffPauseActive() && !src->publishing()
            && !tgt->publishing();
    }

    bool quiesce()
    {
        const quint64 generation =
            src->call->handoffQuiesceGenerationForTest();
        if (generation == 0
            || !src->call->confirmHandoffQuiescedForTest(generation))
            return false;
        pump();
        return src->call->handoffState() == QLatin1String("paused")
            && src->call->handoffReadyMayHaveBeenSent();
    }

    bool targetJoinTransport()
    {
        tgt->call->setCallStateForTest(SfuCallController::State::Connecting);
        const bool invoked = QMetaObject::invokeMethod(
            tgt->call.get(), "onSfuJoined", Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("@me:mock.local:TARGETDEV")),
            Q_ARG(QVariantList, QVariantList()),
            Q_ARG(QVariantList, QVariantList()),
            Q_ARG(QByteArray, QByteArray()));
        pump();
        return invoked
            && tgt->call->handoffState() == QLatin1String("moved");
    }

    void pump() { transport.pump(); }

    void tick(Endpoint *)
    {
        // tickHandoff is a plain method on a 250 ms timer, not a slot.
        QTest::qWait(300);
        pump();
    }

    void advanceFrames(int count)
    {
        for (int i = 0; i < count; ++i) {
            const bool sourcePublishing = src->publishing();
            const bool targetPublishing = tgt && tgt->publishing();
            srcFrames += sourcePublishing ? 1 : 0;
            tgtFrames += targetPublishing ? 1 : 0;
            overlapTicks += (sourcePublishing && targetPublishing) ? 1 : 0;
        }
    }
};

Transport::Packet firstSubmitted(const Pair &pair, CallHandoffOp op,
                                 const QString &senderDevice)
{
    for (const Transport::Packet &packet : pair.transport.submittedLog) {
        if (packet.cmd.op == op && packet.senderDevice == senderDevice)
            return packet;
    }
    return {};
}

} // namespace

class CallHandoffIntegrationTest : public QObject
{
    Q_OBJECT

private slots:
    void cooperativeMovePublishesOnceWithExactFrames();
    void aHeldMicrophoneIsHandedOverAsMuted_data();
    void aHeldMicrophoneIsHandedOverAsMuted();
    void aMuteWhileQuiescingReachesReady();
    void dropRequestTimesOutTargetWithoutFencingSource();
    void dropReadyLeavesSourcePausedTargetFailed();
    void dropCompleteRetransmitsUntilDelivered();
    void dropCancelAfterReadyNeverResumesSource();
    void lateReadyAfterTargetTimeoutIsIgnored();
    void duplicateReadyActivatesOnce();
    void crashTargetAfterReadyLeavesSourcePaused();
    void sourceSleepReconnectKeepsCommittedPause();
    void oldReplayAfterNewCallIsIgnored();
    void sourceTrustRevokedBeforeReadyRestoresSource();
    void targetTrustRevokedAfterReadyStopsTargetKeepsSourcePaused();
    void sourceTrustRevokedAfterReadyKeepsPause();
    void simultaneousSecondRequestRejectedBusy();
    void quiescenceTimeoutRestoresSourceAndFailsTarget();
    void restartBothEndpointsNeverRejoinsOrUnmutes();
};

void CallHandoffIntegrationTest::cooperativeMovePublishesOnceWithExactFrames()
{
    Pair pair;
    pair.advanceFrames(3);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.tgtFrames, 0);

    QVERIFY(pair.beginMove());
    QVERIFY(pair.tgt->joinMicrophone);
    QVERIFY(pair.tgt->joinCamera);
    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.tgtFrames, 0);
    QVERIFY(pair.src->call->microphoneMuted());
    QVERIFY(!pair.src->call->cameraOn());

    QVERIFY(pair.quiesce());
    QVERIFY2(firstSubmitted(pair, CallHandoffOp::Ready, pair.srcDevice)
                 .cmd.microphone,
             "an ordinary live microphone must hand over as on");
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("moving"));
    QVERIFY(pair.tgt->call->handoffTargetFenceHeld());
    QVERIFY(!pair.tgt->publishing());
    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.tgtFrames, 0);

    QVERIFY(pair.targetJoinTransport());
    QVERIFY(!pair.src->publishing());
    QVERIFY(!pair.src->call->active());
    QVERIFY(!pair.src->call->handoffPauseActive());
    QVERIFY(pair.tgt->publishing());
    QVERIFY(pair.tgt->call->cameraOn());

    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Request,
                                           pair.tgtDevice),
             1);
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Ready,
                                           pair.srcDevice),
             1);
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Complete,
                                           pair.tgtDevice),
             1);
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Complete,
                                           pair.tgtDevice),
             1);

    pair.advanceFrames(4);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.tgtFrames, 4);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::aHeldMicrophoneIsHandedOverAsMuted_data()
{
    QTest::addColumn<bool>("releasedWhileMoving");
    QTest::newRow("released while moving") << true;
    QTest::newRow("still held at Ready") << false;
}

void CallHandoffIntegrationTest::aHeldMicrophoneIsHandedOverAsMuted()
{
    QFETCH(bool, releasedWhileMoving);
    Pair pair;
    SfuCallController *source = pair.src->call.get();
    source->setMicrophoneMuted(true);
    source->setMicrophoneHeldOpen(true);
    QVERIFY(!source->microphoneMuted());

    QVERIFY(pair.beginMove());
    if (releasedWhileMoving)
        source->setMicrophoneHeldOpen(false);
    QVERIFY(pair.quiesce());
    const Transport::Packet ready =
        firstSubmitted(pair, CallHandoffOp::Ready, pair.srcDevice);
    QVERIFY(!ready.cmd.handoffId.isEmpty());
    QVERIFY(!ready.cmd.microphone);
    QVERIFY(ready.cmd.camera);

    QVERIFY(pair.targetJoinTransport());
    QVERIFY(pair.tgt->call->microphoneMuted());
    QVERIFY(pair.tgt->call->cameraOn());
}

void CallHandoffIntegrationTest::aMuteWhileQuiescingReachesReady()
{
    Pair pair;
    QVERIFY(!pair.src->call->microphoneMuted());
    QVERIFY(pair.beginMove());
    pair.src->call->setMicrophoneMuted(true);
    QVERIFY(pair.quiesce());
    const Transport::Packet ready =
        firstSubmitted(pair, CallHandoffOp::Ready, pair.srcDevice);
    QVERIFY(!ready.cmd.handoffId.isEmpty());
    QVERIFY(!ready.cmd.microphone);
    QVERIFY(ready.cmd.camera);
}

void CallHandoffIntegrationTest::dropRequestTimesOutTargetWithoutFencingSource()
{
    Pair pair;
    pair.transport.dropRequest = 1;
    QVERIFY(pair.startTargetMove());
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("idle"));
    QVERIFY(!pair.src->call->handoffPauseActive());
    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 2);
    QCOMPARE(pair.tgtFrames, 0);

    pair.tgt->now += 10001;
    pair.tick(pair.tgt.get());
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));
    QCOMPARE(pair.tgt->call->handoffReason(), QStringLiteral("expired"));
    QVERIFY(!pair.tgt->publishing());
    pair.advanceFrames(1);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Request,
                                           pair.tgtDevice),
             0);
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Request,
                                           pair.tgtDevice),
             1);
}

void CallHandoffIntegrationTest::dropReadyLeavesSourcePausedTargetFailed()
{
    Pair pair;
    pair.advanceFrames(3);
    QVERIFY(pair.beginMove());
    pair.transport.dropReady = 1;
    QVERIFY(pair.quiesce());
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Ready,
                                           pair.srcDevice),
             0);

    pair.tgt->now += 10001;
    pair.tick(pair.tgt.get());
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));
    QCOMPARE(pair.tgt->call->handoffReason(), QStringLiteral("expired"));
    QVERIFY(pair.tgt->call->handoffJoinAnywayAvailable());
    QVERIFY(!pair.tgt->publishing());

    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    pair.advanceFrames(3);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.tgtFrames, 0);

    pair.src->now += 20000;
    pair.tick(pair.src.get());
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    pair.advanceFrames(1);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::dropCompleteRetransmitsUntilDelivered()
{
    Pair pair;
    pair.advanceFrames(2);
    QVERIFY(pair.beginMove());
    QVERIFY(pair.quiesce());
    pair.transport.dropComplete = 1;
    pair.transport.failCompleteOutcomes = 1;
    QVERIFY(pair.targetJoinTransport());
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Complete,
                                           pair.tgtDevice),
             2);
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Complete,
                                           pair.tgtDevice),
             1);
    QVERIFY(!pair.src->call->active());
    QVERIFY(pair.tgt->publishing());
    pair.advanceFrames(3);
    QCOMPARE(pair.srcFrames, 2);
    QCOMPARE(pair.tgtFrames, 3);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::dropCancelAfterReadyNeverResumesSource()
{
    Pair pair;
    pair.advanceFrames(2);
    QVERIFY(pair.beginMove());
    QVERIFY(pair.quiesce());
    pair.transport.dropCancel = 1;
    pair.tgt->call->cancelHandoff();
    pair.pump();

    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));
    QVERIFY(!pair.tgt->publishing());
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Cancel,
                                           pair.tgtDevice),
             1);
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Cancel,
                                           pair.tgtDevice),
             0);
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());

    pair.src->now += 20000;
    pair.tick(pair.src.get());
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 2);
    QCOMPARE(pair.tgtFrames, 0);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::lateReadyAfterTargetTimeoutIsIgnored()
{
    Pair pair;
    QVERIFY(pair.beginMove());
    pair.transport.holdReady = true;
    QVERIFY(pair.quiesce());
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("waiting"));

    pair.tgt->now += 10001;
    pair.tick(pair.tgt.get());
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));

    const int targetSendsBefore = pair.transport.submittedCount(
        CallHandoffOp::Complete, pair.tgtDevice);
    pair.transport.releaseHeld();
    pair.pump();
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));
    QVERIFY(!pair.tgt->publishing());
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Complete,
                                           pair.tgtDevice),
             targetSendsBefore);
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    pair.advanceFrames(2);
    QCOMPARE(pair.tgtFrames, 0);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::duplicateReadyActivatesOnce()
{
    Pair pair;
    QVERIFY(pair.beginMove());
    pair.transport.duplicateReady = 1;
    QVERIFY(pair.quiesce());
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Ready,
                                           pair.srcDevice),
             2);
    QVERIFY(pair.targetJoinTransport());
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Complete,
                                           pair.tgtDevice),
             1);
    pair.advanceFrames(2);
    QCOMPARE(pair.tgtFrames, 2);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::crashTargetAfterReadyLeavesSourcePaused()
{
    Pair pair;
    pair.advanceFrames(3);
    QVERIFY(pair.beginMove());
    QVERIFY(pair.quiesce());
    const Transport::Packet ready =
        firstSubmitted(pair, CallHandoffOp::Ready, pair.srcDevice);
    QVERIFY(!ready.cmd.handoffId.isEmpty());

    pair.tgt = pair.makeTarget(11);
    pair.pump();
    QVERIFY(!pair.tgt->call->active());
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("idle"));
    QCOMPARE(pair.tgt->joinCalls, 0);

    const int submittedBefore = pair.transport.submittedLog.size();
    pair.tgt->client->emitControl(Transport::controlFor(ready));
    pair.pump();
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("idle"));
    QCOMPARE(pair.tgt->joinCalls, 0);
    QCOMPARE(pair.transport.submittedLog.size(), submittedBefore);

    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    pair.src->now += 20000;
    pair.tick(pair.src.get());
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    pair.advanceFrames(3);
    QCOMPARE(pair.srcFrames, 3);
    QCOMPARE(pair.tgtFrames, 0);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::sourceSleepReconnectKeepsCommittedPause()
{
    Pair pair;
    pair.advanceFrames(2);
    QVERIFY(pair.beginMove());
    QVERIFY(pair.quiesce());

    const bool invoked = QMetaObject::invokeMethod(
        pair.src->call.get(), "onSfuJoined", Qt::DirectConnection,
        Q_ARG(QString, QStringLiteral("@me:mock.local:SOURCEDEV")),
        Q_ARG(QVariantList, QVariantList()),
        Q_ARG(QVariantList, QVariantList()),
        Q_ARG(QByteArray, QByteArray()));
    pair.pump();
    QVERIFY(invoked);
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    QVERIFY(!pair.src->call->cameraOn());
    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 2);
    QCOMPARE(pair.tgtFrames, 0);

    QVERIFY(pair.targetJoinTransport());
    QVERIFY(!pair.src->call->active());
    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 2);
    QCOMPARE(pair.tgtFrames, 2);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::oldReplayAfterNewCallIsIgnored()
{
    Pair pair;
    QVERIFY(pair.beginMove());
    const Transport::Packet oldRequest =
        firstSubmitted(pair, CallHandoffOp::Request, pair.tgtDevice);
    QVERIFY(pair.quiesce());
    QVERIFY(pair.targetJoinTransport());
    QVERIFY(!pair.src->call->active());
    pair.tgt->call->leave();
    pair.pump();
    QVERIFY(!pair.tgt->publishing());

    pair.src->call->setMembershipForTest(pair.room, QString());
    pair.src->call->setCallStateForTest(SfuCallController::State::Connected);
    pair.src->call->setLocalMediaStateForTest(true, false);
    pair.src->call->setMicrophoneMuted(false);
    pair.src->rtc = std::make_unique<RtcController>(nullptr);
    pair.src->rtc->setClient(pair.src->client.get());
    pair.src->call->setRtcController(pair.src->rtc.get());
    pair.seedSession(pair.src.get(),
                     {participant(pair.srcDevice,
                                  QStringLiteral("source-instance-2"), true,
                                  9000)});
    pair.pump();
    QVERIFY(pair.src->publishing());

    const int submittedBefore = pair.transport.submittedLog.size();
    const qint64 srcFramesBefore = pair.srcFrames;
    pair.advanceFrames(1);
    pair.src->client->emitControl(Transport::controlFor(oldRequest));
    pair.pump();
    QVERIFY(!pair.src->call->handoffPauseActive());
    QVERIFY(pair.src->publishing());
    QCOMPARE(pair.transport.submittedLog.size(), submittedBefore);

    const Transport::Packet oldComplete =
        firstSubmitted(pair, CallHandoffOp::Complete, pair.tgtDevice);
    pair.src->client->emitControl(Transport::controlFor(oldComplete));
    pair.pump();
    QVERIFY(pair.src->call->active());
    QVERIFY(pair.src->publishing());
    QCOMPARE(pair.transport.submittedLog.size(), submittedBefore);

    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, srcFramesBefore + 3);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::sourceTrustRevokedBeforeReadyRestoresSource()
{
    Pair pair;
    pair.advanceFrames(2);
    QVERIFY(pair.beginMove());
    pair.src->trust.remove(pair.tgtDevice);
    pair.tick(pair.src.get());

    QVERIFY(!pair.src->call->handoffPauseActive());
    QVERIFY(!pair.src->call->microphoneMuted());
    QVERIFY(pair.src->call->cameraOn());
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Reject,
                                           pair.srcDevice),
             1);
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Reject,
                                           pair.srcDevice),
             1);
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));
    QVERIFY(!pair.tgt->publishing());

    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 4);
    QCOMPARE(pair.tgtFrames, 0);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::targetTrustRevokedAfterReadyStopsTargetKeepsSourcePaused()
{
    Pair pair;
    pair.advanceFrames(2);
    QVERIFY(pair.beginMove());
    QVERIFY(pair.quiesce());
    pair.tgt->trust.remove(pair.srcDevice);
    pair.tick(pair.tgt.get());

    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));
    QVERIFY(pair.tgt->call->microphoneMuted());
    QVERIFY(!pair.tgt->publishing());
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Cancel,
                                           pair.tgtDevice),
             1);
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());

    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 2);
    QCOMPARE(pair.tgtFrames, 0);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::sourceTrustRevokedAfterReadyKeepsPause()
{
    Pair pair;
    pair.advanceFrames(2);
    QVERIFY(pair.beginMove());
    QVERIFY(pair.quiesce());
    pair.src->trust.remove(pair.tgtDevice);
    pair.tick(pair.src.get());

    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("paused"));
    QVERIFY(pair.src->call->microphoneMuted());
    QCOMPARE(pair.transport.submittedCount(CallHandoffOp::Reject,
                                           pair.srcDevice),
             0);
    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 2);
    QCOMPARE(pair.tgtFrames, 0);
}

void CallHandoffIntegrationTest::simultaneousSecondRequestRejectedBusy()
{
    Pair pair;
    QVERIFY(pair.beginMove());
    QVERIFY(!pair.tgt->call->moveCallHere(pair.room, pair.srcDevice, true,
                                          true));
    QCOMPARE(pair.tgt->joinCalls, 1);

    CallHandoffControl second =
        Transport::controlFor(firstSubmitted(pair, CallHandoffOp::Request,
                                             pair.tgtDevice));
    second.handoffId =
        QStringLiteral("000000000000000000000000000000ff");
    second.targetDevice = QStringLiteral("TARGET2");
    second.targetMember.memberId = QStringLiteral("target2-instance");
    const int submittedBefore = pair.transport.submittedLog.size();
    pair.src->client->emitControl(second);
    pair.pump();

    // The second operation never binds: the source sends nothing for it and
    // stays committed to the first move.
    QCOMPARE(pair.transport.submittedLog.size(), submittedBefore);
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("moving"));

    QVERIFY(pair.quiesce());
    QVERIFY(pair.targetJoinTransport());
    pair.advanceFrames(2);
    QCOMPARE(pair.tgtFrames, 2);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::quiescenceTimeoutRestoresSourceAndFailsTarget()
{
    Pair pair;
    pair.advanceFrames(2);
    QVERIFY(pair.beginMove());
    pair.src->now += 10001;
    pair.tick(pair.src.get());

    QVERIFY(!pair.src->call->handoffPauseActive());
    QVERIFY(!pair.src->call->microphoneMuted());
    QVERIFY(pair.src->call->cameraOn());
    QCOMPARE(pair.transport.deliveredCount(CallHandoffOp::Reject,
                                           pair.srcDevice),
             1);
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("failed"));
    QVERIFY(!pair.tgt->publishing());

    pair.advanceFrames(2);
    QCOMPARE(pair.srcFrames, 4);
    QCOMPARE(pair.tgtFrames, 0);
    QCOMPARE(pair.overlapTicks, 0);
}

void CallHandoffIntegrationTest::restartBothEndpointsNeverRejoinsOrUnmutes()
{
    Pair pair;
    QVERIFY(pair.beginMove());
    QVERIFY(pair.quiesce());
    const Transport::Packet oldRequest =
        firstSubmitted(pair, CallHandoffOp::Request, pair.tgtDevice);
    const Transport::Packet oldReady =
        firstSubmitted(pair, CallHandoffOp::Ready, pair.srcDevice);
    QVERIFY(!oldRequest.cmd.handoffId.isEmpty());
    QVERIFY(!oldReady.cmd.handoffId.isEmpty());

    pair.src = pair.makeSource(21, false);
    pair.tgt = pair.makeTarget(23);
    const int submittedBefore = pair.transport.submittedLog.size();
    pair.transport.pending.clear();
    pair.transport.outcomes.clear();

    pair.src->client->emitControl(Transport::controlFor(oldRequest));
    pair.tgt->client->emitControl(Transport::controlFor(oldReady));
    pair.pump();

    QVERIFY(!pair.src->call->active());
    QVERIFY(!pair.tgt->call->active());
    QCOMPARE(pair.src->call->handoffState(), QStringLiteral("idle"));
    QCOMPARE(pair.tgt->call->handoffState(), QStringLiteral("idle"));
    QVERIFY(!pair.src->call->handoffPauseActive());
    QCOMPARE(pair.tgt->joinCalls, 0);
    QCOMPARE(pair.transport.submittedLog.size(), submittedBefore);

    pair.advanceFrames(3);
    QCOMPARE(pair.srcFrames, 0);
    QCOMPARE(pair.tgtFrames, 0);
    QCOMPARE(pair.overlapTicks, 0);
}

QTEST_MAIN(CallHandoffIntegrationTest)
#include "CallHandoffIntegrationTest.moc"
