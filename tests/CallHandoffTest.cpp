#include <QtTest>

#include "calls/CallHandoff.h"

#include <QSet>

#include <algorithm>
#include <random>
#include <type_traits>
#include <utility>

using namespace lightning::calls;

namespace {

QString hex32(qulonglong value)
{
    return QStringLiteral("%1").arg(value, 32, 16, QChar('0'));
}

HandoffOperationKey tombstoneKey(int index)
{
    HandoffOperationKey key;
    key.accountGeneration = 1;
    key.callGeneration = 1;
    key.handoffId = hex32(static_cast<qulonglong>(index));
    key.roomId = QStringLiteral("!room:test");
    key.slotId = QStringLiteral("m.call#room");
    key.sourceDevice = QStringLiteral("SOURCE");
    key.targetDevice = QStringLiteral("TARGET");
    key.sourceMember = HandoffMember{QStringLiteral("stable4143"),
                                     QStringLiteral("source"), 0};
    key.targetMember = HandoffMember{QStringLiteral("stable4143"),
                                     QStringLiteral("target"), 0};
    return key;
}

struct BusStats {
    int sent = 0;
    int dropped = 0;
    int duplicated = 0;
};

struct Harness {
    qint64 now = 1000;
    quint64 accountGeneration = 7;
    quint64 callGeneration = 11;
    QString roomId = QStringLiteral("!handoff:test");
    QString slotId = QStringLiteral("m.call#room");
    QString sourceDevice = QStringLiteral("SOURCE");
    QString targetDevice = QStringLiteral("TARGET");
    QSet<QString> trusted;
    HandoffMember sourceMember{QStringLiteral("stable4143"),
                               QStringLiteral("source-instance"), 0};
    HandoffMember targetMember{QStringLiteral("stable4143"),
                               QStringLiteral("target-instance"), 0};
    HandoffIntent sourceIntent{true, true, false};
    HandoffIntent targetAllowed{true, true, false};
    bool sourcePublishing = true;
    bool targetPublishing = false;
    int maxPublishers = 1;
    int idCounter = 0;
    int epochCounter = 0;
    HandoffTombstones sourceTombstones;
    HandoffTombstones targetTombstones;
    CallHandoffSource source;
    CallHandoffTarget target;

    Harness()
        : Harness(7, 11,
                  HandoffMember{QStringLiteral("stable4143"),
                                QStringLiteral("source-instance"), 0},
                  HandoffMember{QStringLiteral("stable4143"),
                                QStringLiteral("target-instance"), 0},
                  QStringLiteral("SOURCE"), QStringLiteral("TARGET"))
    {
    }

    Harness(quint64 account, quint64 call, HandoffMember sourceM,
            HandoffMember targetM, QString sourceD, QString targetD,
            HandoffIntent sourceIntentArg = HandoffIntent{true, true, false})
        : accountGeneration(account)
        , callGeneration(call)
        , sourceDevice(std::move(sourceD))
        , targetDevice(std::move(targetD))
        , sourceMember(std::move(sourceM))
        , targetMember(std::move(targetM))
        , sourceIntent(std::move(sourceIntentArg))
        , sourceTombstones([this] { return now; })
        , targetTombstones([this] { return now; })
        , source(makeSourceConfig())
        , target(makeTargetConfig())
    {
        trusted.insert(sourceDevice);
        trusted.insert(targetDevice);
        maxPublishers = publishers();
    }

    HandoffSourceConfig makeSourceConfig()
    {
        HandoffSourceConfig config;
        config.accountGeneration = accountGeneration;
        config.callGeneration = callGeneration;
        config.roomId = roomId;
        config.slotId = slotId;
        config.localDevice = sourceDevice;
        config.localMember = sourceMember;
        config.localIntent = sourceIntent;
        config.clock = [this] { return now; };
        config.isTrusted = [this](const QString &device) {
            return trusted.contains(device);
        };
        config.tombstones = &sourceTombstones;
        config.newSourceEpoch = [this] {
            return hex32(static_cast<qulonglong>(++epochCounter));
        };
        return config;
    }

    HandoffTargetConfig makeTargetConfig()
    {
        HandoffTargetConfig config;
        config.accountGeneration = accountGeneration;
        config.callGeneration = callGeneration;
        config.roomId = roomId;
        config.slotId = slotId;
        config.localDevice = targetDevice;
        config.allowedIntent = targetAllowed;
        config.clock = [this] { return now; };
        config.isTrusted = [this](const QString &device) {
            return trusted.contains(device);
        };
        config.tombstones = &targetTombstones;
        config.newHandoffId = [this] {
            return hex32(static_cast<qulonglong>(++idCounter));
        };
        return config;
    }

    int publishers() const
    {
        return (sourcePublishing ? 1 : 0) + (targetPublishing ? 1 : 0);
    }

    void recordPublishers()
    {
        maxPublishers = qMax(maxPublishers, publishers());
    }

    HandoffEnvelope envelope(const HandoffCommand &command, bool fromTarget) const
    {
        HandoffEnvelope message;
        message.version = kHandoffWireVersion;
        message.op = command.op;
        message.handoffId = command.key.handoffId;
        message.roomId = command.key.roomId;
        message.slotId = command.key.slotId;
        message.sourceDevice = command.key.sourceDevice;
        message.targetDevice = command.key.targetDevice;
        message.sourceMember = command.key.sourceMember;
        message.targetMember = command.key.targetMember;
        message.sourceEpoch = command.sourceEpoch;
        message.previousIntent = command.intent;
        message.reason = command.reason;
        message.accountGeneration = command.key.accountGeneration;
        message.callGeneration = command.key.callGeneration;
        message.decodedBytes = 512;
        if (fromTarget) {
            message.authenticatedSender = command.key.targetDevice;
            message.authenticatedRecipient = command.key.sourceDevice;
        } else {
            message.authenticatedSender = command.key.sourceDevice;
            message.authenticatedRecipient = command.key.targetDevice;
        }
        return message;
    }

    void applySourceCommand(const HandoffCommand &command)
    {
        switch (command.type) {
        case HandoffCommandType::StopPublishing:
        case HandoffCommandType::TeardownLocalMedia:
            sourcePublishing = false;
            break;
        case HandoffCommandType::RestorePublishing:
            sourcePublishing = command.intent.any();
            break;
        case HandoffCommandType::SendReady:
        case HandoffCommandType::SendReject:
        case HandoffCommandType::SendCancel:
            target.receive(envelope(command, false));
            break;
        default:
            break;
        }
        recordPublishers();
    }

    void applyTargetCommand(const HandoffCommand &command)
    {
        switch (command.type) {
        case HandoffCommandType::SetPublishing:
            targetPublishing = command.intent.any();
            break;
        case HandoffCommandType::StopPublishing:
        case HandoffCommandType::LeaveTemporaryMembership:
        case HandoffCommandType::TeardownLocalMedia:
            targetPublishing = false;
            break;
        case HandoffCommandType::SendRequest:
        case HandoffCommandType::SendComplete:
        case HandoffCommandType::SendCancel:
            source.receive(envelope(command, true));
            break;
        default:
            break;
        }
        recordPublishers();
    }

    void replaySource(const QVector<HandoffCommand> &commands)
    {
        for (const HandoffCommand &command : commands)
            applySourceCommand(command);
    }

    void replayTarget(const QVector<HandoffCommand> &commands)
    {
        for (const HandoffCommand &command : commands)
            applyTargetCommand(command);
    }

    void applySourceCommands()
    {
        replaySource(source.takeCommands());
    }

    void applyTargetCommands()
    {
        replayTarget(target.takeCommands());
    }

    void pump()
    {
        for (int i = 0; i < 32; ++i) {
            applySourceCommands();
            applyTargetCommands();
        }
        recordPublishers();
    }

    void pumpLossy(std::mt19937 &rng, BusStats &stats, int rounds = 8)
    {
        for (int round = 0; round < rounds; ++round) {
            struct Pending {
                HandoffEnvelope envelope;
                bool toTarget;
            };
            QVector<Pending> pending;
            for (const HandoffCommand &command : source.takeCommands()) {
                if (command.type == HandoffCommandType::SendReady
                    || command.type == HandoffCommandType::SendReject
                    || command.type == HandoffCommandType::SendCancel) {
                    pending.append({envelope(command, false), true});
                } else {
                    applySourceCommand(command);
                }
            }
            for (const HandoffCommand &command : target.takeCommands()) {
                if (command.type == HandoffCommandType::SendRequest
                    || command.type == HandoffCommandType::SendComplete
                    || command.type == HandoffCommandType::SendCancel) {
                    pending.append({envelope(command, true), false});
                } else {
                    applyTargetCommand(command);
                }
            }
            std::shuffle(pending.begin(), pending.end(), rng);
            for (const Pending &item : pending) {
                ++stats.sent;
                if (std::uniform_real_distribution<double>(0.0, 1.0)(rng)
                    < 0.15) {
                    ++stats.dropped;
                    continue;
                }
                if (item.toTarget)
                    target.receive(item.envelope);
                else
                    source.receive(item.envelope);
                recordPublishers();
                if (std::uniform_real_distribution<double>(0.0, 1.0)(rng)
                    < 0.25) {
                    ++stats.duplicated;
                    if (item.toTarget)
                        target.receive(item.envelope);
                    else
                        source.receive(item.envelope);
                    recordPublishers();
                }
            }
            recordPublishers();
        }
    }

    bool begin()
    {
        target.beginMove(sourceDevice, sourceMember);
        pump();
        if (target.state() != CallHandoffTarget::State::JoiningMuted)
            return false;
        target.membershipJoined(targetMember);
        pump();
        return target.state() == CallHandoffTarget::State::WaitingForReady
            && source.state() == CallHandoffSource::State::Quiescing;
    }

    bool beginLossy(std::mt19937 &rng, BusStats &stats)
    {
        target.beginMove(sourceDevice, sourceMember);
        pumpLossy(rng, stats);
        if (target.state() != CallHandoffTarget::State::JoiningMuted)
            return false;
        target.membershipJoined(targetMember);
        pumpLossy(rng, stats);
        return target.state() == CallHandoffTarget::State::WaitingForReady;
    }

    HandoffEnvelope requestEnvelope()
    {
        target.beginMove(sourceDevice, sourceMember);
        target.membershipJoined(targetMember);
        for (const HandoffCommand &command : target.takeCommands()) {
            if (command.type == HandoffCommandType::SendRequest)
                return envelope(command, true);
        }
        return {};
    }

    HandoffEnvelope syntheticRequest(const QString &handoffId) const
    {
        HandoffEnvelope message;
        message.version = kHandoffWireVersion;
        message.op = HandoffOp::Request;
        message.handoffId = handoffId;
        message.roomId = roomId;
        message.slotId = slotId;
        message.sourceDevice = sourceDevice;
        message.targetDevice = targetDevice;
        message.sourceMember = sourceMember;
        message.targetMember = targetMember;
        message.accountGeneration = accountGeneration;
        message.callGeneration = callGeneration;
        message.decodedBytes = 512;
        message.authenticatedSender = targetDevice;
        message.authenticatedRecipient = sourceDevice;
        return message;
    }

    HandoffEnvelope readyEnvelope()
    {
        source.quiescenceConfirmed();
        for (const HandoffCommand &command : source.takeCommands()) {
            if (command.type == HandoffCommandType::SendReady)
                return envelope(command, false);
        }
        return {};
    }

    HandoffEnvelope cancelEnvelope(const HandoffEnvelope &base,
                                   bool fromTarget) const
    {
        HandoffEnvelope message;
        message.version = kHandoffWireVersion;
        message.op = HandoffOp::Cancel;
        message.handoffId = base.handoffId;
        message.roomId = base.roomId;
        message.slotId = base.slotId;
        message.sourceDevice = base.sourceDevice;
        message.targetDevice = base.targetDevice;
        message.sourceMember = base.sourceMember;
        message.targetMember = base.targetMember;
        message.reason = HandoffReason::Cancelled;
        message.accountGeneration = base.accountGeneration;
        message.callGeneration = base.callGeneration;
        message.decodedBytes = 256;
        if (fromTarget) {
            message.authenticatedSender = targetDevice;
            message.authenticatedRecipient = sourceDevice;
        } else {
            message.authenticatedSender = sourceDevice;
            message.authenticatedRecipient = targetDevice;
        }
        return message;
    }

    HandoffEnvelope completeEnvelope() const
    {
        HandoffEnvelope message;
        message.version = kHandoffWireVersion;
        message.op = HandoffOp::Complete;
        message.handoffId = target.activeHandoffId();
        message.roomId = roomId;
        message.slotId = slotId;
        message.sourceDevice = sourceDevice;
        message.targetDevice = targetDevice;
        message.sourceMember = sourceMember;
        message.targetMember = targetMember;
        message.sourceEpoch = target.sourceEpoch();
        message.accountGeneration = accountGeneration;
        message.callGeneration = callGeneration;
        message.decodedBytes = 256;
        message.authenticatedSender = targetDevice;
        message.authenticatedRecipient = sourceDevice;
        return message;
    }

    bool successToActive()
    {
        if (!begin())
            return false;
        source.quiescenceConfirmed();
        pump();
        if (target.state() != CallHandoffTarget::State::Activating)
            return false;
        target.publishingConfirmed();
        pump();
        return target.state() == CallHandoffTarget::State::Active
            && source.state() == CallHandoffSource::State::Closed;
    }
};

HandoffEnvelope handoffEnvelope(const HandoffCommand &command, bool fromTarget)
{
    HandoffEnvelope message;
    message.version = kHandoffWireVersion;
    message.op = command.op;
    message.handoffId = command.key.handoffId;
    message.roomId = command.key.roomId;
    message.slotId = command.key.slotId;
    message.sourceDevice = command.key.sourceDevice;
    message.targetDevice = command.key.targetDevice;
    message.sourceMember = command.key.sourceMember;
    message.targetMember = command.key.targetMember;
    message.sourceEpoch = command.sourceEpoch;
    message.previousIntent = command.intent;
    message.reason = command.reason;
    message.accountGeneration = command.key.accountGeneration;
    message.callGeneration = command.key.callGeneration;
    message.decodedBytes = 512;
    if (fromTarget) {
        message.authenticatedSender = command.key.targetDevice;
        message.authenticatedRecipient = command.key.sourceDevice;
    } else {
        message.authenticatedSender = command.key.sourceDevice;
        message.authenticatedRecipient = command.key.targetDevice;
    }
    return message;
}

// Scripted transport between the two pure handoff machines: it decides
// whether an outgoing message is delivered, refused, or left indeterminate.
struct HandoffPair {
    enum class ReadyDelivery { Deliver, Refuse, Timeout };

    qint64 now = 5000;
    int idCounter = 0;
    int epochCounter = 0;
    QSet<QString> trusted{ QStringLiteral("SOURCE"),
                          QStringLiteral("TARGET") };
    HandoffTombstones tombstones{ [this] { return now; } };
    HandoffMember sourceMember{ QStringLiteral("stable4143"),
                                QStringLiteral("source-instance"), 0 };
    HandoffMember targetMember{ QStringLiteral("stable4143"),
                                QStringLiteral("target-instance"), 0 };
    CallHandoffSource source;
    CallHandoffTarget target;
    QVector<HandoffCommand> sourceCommands;
    QVector<HandoffCommand> targetCommands;
    ReadyDelivery readyDelivery = ReadyDelivery::Deliver;
    bool duplicateReady = false;

    HandoffPair()
        : source(sourceConfig())
        , target(targetConfig())
    {
    }

    HandoffSourceConfig sourceConfig()
    {
        HandoffSourceConfig config;
        config.accountGeneration = 7;
        config.callGeneration = 11;
        config.roomId = QStringLiteral("!handoff:test");
        config.slotId = QStringLiteral("m.call#room");
        config.localDevice = QStringLiteral("SOURCE");
        config.localMember = sourceMember;
        config.localIntent = HandoffIntent{ true, true, false };
        config.clock = [this] { return now; };
        config.isTrusted = [this](const QString &device) {
            return trusted.contains(device);
        };
        config.tombstones = &tombstones;
        config.newSourceEpoch = [this] {
            return hex32(static_cast<qulonglong>(++epochCounter));
        };
        return config;
    }

    HandoffTargetConfig targetConfig()
    {
        HandoffTargetConfig config;
        config.accountGeneration = 7;
        config.callGeneration = 11;
        config.roomId = QStringLiteral("!handoff:test");
        config.slotId = QStringLiteral("m.call#room");
        config.localDevice = QStringLiteral("TARGET");
        config.allowedIntent = HandoffIntent{ true, true, false };
        config.clock = [this] { return now; };
        config.isTrusted = [this](const QString &device) {
            return trusted.contains(device);
        };
        config.tombstones = &tombstones;
        config.newHandoffId = [this] {
            return hex32(static_cast<qulonglong>(++idCounter));
        };
        return config;
    }

    bool begin()
    {
        target.beginMove(QStringLiteral("SOURCE"), sourceMember);
        pump();
        if (target.state() != CallHandoffTarget::State::JoiningMuted)
            return false;
        target.membershipJoined(targetMember);
        pump();
        return target.state() == CallHandoffTarget::State::WaitingForReady
            && source.state() == CallHandoffSource::State::Quiescing;
    }

    void routeSourceCommand(const HandoffCommand &command)
    {
        sourceCommands.append(command);
        switch (command.type) {
        case HandoffCommandType::SendReady:
            if (readyDelivery != ReadyDelivery::Deliver)
                break;
            target.receive(handoffEnvelope(command, false));
            if (duplicateReady)
                target.receive(handoffEnvelope(command, false));
            break;
        case HandoffCommandType::SendReject:
        case HandoffCommandType::SendCancel:
            target.receive(handoffEnvelope(command, false));
            break;
        default:
            break;
        }
    }

    void routeTargetCommand(const HandoffCommand &command)
    {
        targetCommands.append(command);
        switch (command.type) {
        case HandoffCommandType::SendRequest:
        case HandoffCommandType::SendComplete:
        case HandoffCommandType::SendCancel:
            source.receive(handoffEnvelope(command, true));
            break;
        default:
            break;
        }
    }

    void pump()
    {
        for (int i = 0; i < 32; ++i) {
            const QVector<HandoffCommand> fromSource = source.takeCommands();
            for (const HandoffCommand &command : fromSource)
                routeSourceCommand(command);
            const QVector<HandoffCommand> fromTarget = target.takeCommands();
            for (const HandoffCommand &command : fromTarget)
                routeTargetCommand(command);
            if (fromSource.isEmpty() && fromTarget.isEmpty())
                break;
        }
    }

    void deliverLateReady()
    {
        for (const HandoffCommand &command : sourceCommands) {
            if (command.type == HandoffCommandType::SendReady) {
                target.receive(handoffEnvelope(command, false));
                return;
            }
        }
    }
};

int countType(const QVector<HandoffCommand> &commands, HandoffCommandType type)
{
    int count = 0;
    for (const HandoffCommand &command : commands) {
        if (command.type == type)
            ++count;
    }
    return count;
}

HandoffCommand firstType(const QVector<HandoffCommand> &commands,
                         HandoffCommandType type)
{
    for (const HandoffCommand &command : commands) {
        if (command.type == type)
            return command;
    }
    return {};
}

} // namespace

class CallHandoffTest : public QObject
{
    Q_OBJECT

private slots:
    void success_basic();
    void screen_share_ready_masked();
    void endpoint_types_are_not_movable();
    void envelope_reject_invalid();
    void direction_authenticated_endpoints();
    void identity_own_user_cross_signed_only();
    void member_instance_mismatch();
    void bounds_envelope();
    void bounds_tombstones();
    void idempotence_same_state_response();
    void duplicate_every_message();
    void target_simultaneous();
    void loss_request();
    void loss_ready();
    void loss_complete();
    void reorder_generated_sequences();
    void timeout_target_waiting();
    void timeout_source_quiescing();
    void timeout_activation();
    void timeout_late_ready_ignored();
    void cancel_source_each_state();
    void cancel_target_each_state();
    void reject_source_each_request();
    void trust_revoked_pending();
    void trust_changed_after_ready();
    void partition_source();
    void partition_target();
    void restart_no_auto_rejoin();
    void replay_sdk_and_tombstones();
    void stale_new_call_isolation();
    void fence_no_source_auto_resume();
    void fence_no_target_publish_before_ready();
    void cooperative_single_transmitter();
    void join_anyway_starts_muted();
    void aRefusedReadySendKeepsTheSourceFenced();
    void anAcceptedHandoffMovesTheCallOnce();
    void anIndeterminateReadyTimeoutNeverResumesTheSource();
    void aDuplicateReadyActivatesTheTargetOnce();
};

void CallHandoffTest::success_basic()
{
    Harness h;
    QVERIFY(h.begin());
    const QString activeId = h.source.activeHandoffId();
    QVERIFY(h.source.state() == CallHandoffSource::State::Quiescing);
    QVERIFY(!h.source.readyMayHaveBeenSent());
    QVERIFY(!h.sourcePublishing);
    QVERIFY(!h.targetPublishing);

    h.source.quiescenceConfirmed();
    h.pump();
    QVERIFY(h.source.readyMayHaveBeenSent());
    QVERIFY(h.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(h.target.state() == CallHandoffTarget::State::Activating);
    QVERIFY(h.targetPublishing);
    QVERIFY(h.maxPublishers <= 1);

    h.target.publishingConfirmed();
    auto targetCommands = h.target.takeCommands();
    HandoffCommand complete =
        firstType(targetCommands, HandoffCommandType::SendComplete);
    h.source.receive(h.envelope(complete, true));
    auto sourceCommands = h.source.takeCommands();
    QCOMPARE(firstType(sourceCommands, HandoffCommandType::TeardownLocalMedia)
                 .key.handoffId,
             activeId);
    h.replaySource(sourceCommands);
    QVERIFY(h.source.state() == CallHandoffSource::State::Closed);
    QVERIFY(h.target.state() == CallHandoffTarget::State::Active);
    QVERIFY(h.sourceTombstones.size() >= 1);
    QVERIFY(h.targetTombstones.size() >= 1);
    QVERIFY(h.maxPublishers <= 1);

    Harness leaving;
    QVERIFY(leaving.begin());
    const QString leaveId = leaving.source.activeHandoffId();
    leaving.source.userLeave();
    QCOMPARE(firstType(leaving.source.takeCommands(),
                       HandoffCommandType::TeardownLocalMedia)
                 .key.handoffId,
             leaveId);
    QVERIFY(leaving.source.state() == CallHandoffSource::State::Closed);
}

void CallHandoffTest::screen_share_ready_masked()
{
    Harness h(7, 11,
              HandoffMember{QStringLiteral("stable4143"),
                            QStringLiteral("source-instance"), 0},
              HandoffMember{QStringLiteral("stable4143"),
                            QStringLiteral("target-instance"), 0},
              QStringLiteral("SOURCE"), QStringLiteral("TARGET"),
              HandoffIntent{true, true, true});
    QVERIFY(h.begin());
    h.source.quiescenceConfirmed();
    h.pump();
    QVERIFY(h.target.state() == CallHandoffTarget::State::Activating);
    QVERIFY(h.target.localIntent().microphone);
    QVERIFY(h.target.localIntent().camera);
    QVERIFY(!h.target.localIntent().screenShare);
    QVERIFY(h.maxPublishers <= 1);
    h.target.publishingConfirmed();
    h.pump();
    QVERIFY(h.source.state() == CallHandoffSource::State::Closed);
}

void CallHandoffTest::endpoint_types_are_not_movable()
{
    static_assert(!std::is_copy_constructible_v<CallHandoffSource>);
    static_assert(!std::is_copy_assignable_v<CallHandoffSource>);
    static_assert(!std::is_move_constructible_v<CallHandoffSource>);
    static_assert(!std::is_move_assignable_v<CallHandoffSource>);
    static_assert(!std::is_copy_constructible_v<CallHandoffTarget>);
    static_assert(!std::is_copy_assignable_v<CallHandoffTarget>);
    static_assert(!std::is_move_constructible_v<CallHandoffTarget>);
    static_assert(!std::is_move_assignable_v<CallHandoffTarget>);
}

void CallHandoffTest::envelope_reject_invalid()
{
    const QVector<std::function<void(HandoffEnvelope &)>> mutations = {
        [](HandoffEnvelope &e) { e.version = 2; },
        [](HandoffEnvelope &e) { e.handoffId = QString(32, QLatin1Char('A')); },
        [](HandoffEnvelope &e) { e.decodedBytes = kHandoffEnvelopeCap + 1; },
        [](HandoffEnvelope &e) { e.roomId = QString(300, QLatin1Char('a')); },
        [](HandoffEnvelope &e) { e.handoffId.clear(); },
    };
    for (const auto &mutate : mutations) {
        Harness h;
        HandoffEnvelope request = h.requestEnvelope();
        mutate(request);
        h.source.receive(request);
        const auto commands = h.source.takeCommands();
        QCOMPARE(countType(commands, HandoffCommandType::SendReject), 1);
        QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
                == HandoffReason::InvalidEnvelope);
        QVERIFY(h.source.state() == CallHandoffSource::State::Idle);
    }

    Harness h;
    HandoffEnvelope selfTarget = h.requestEnvelope();
    selfTarget.targetDevice = selfTarget.sourceDevice;
    selfTarget.authenticatedSender = selfTarget.targetDevice;
    h.source.receive(selfTarget);
    QVERIFY(h.source.state() == CallHandoffSource::State::Idle);
}

void CallHandoffTest::direction_authenticated_endpoints()
{
    Harness h;
    HandoffEnvelope request = h.requestEnvelope();
    request.authenticatedSender = h.sourceDevice;
    h.source.receive(request);
    QVERIFY(h.source.takeCommands().isEmpty());
    QVERIFY(h.source.state() == CallHandoffSource::State::Idle);

    Harness ready;
    QVERIFY(ready.begin());
    HandoffEnvelope message = ready.readyEnvelope();
    message.authenticatedSender = ready.targetDevice;
    ready.target.receive(message);
    QVERIFY(ready.target.state() == CallHandoffTarget::State::WaitingForReady);
    QVERIFY(!ready.targetPublishing);

    message.authenticatedSender = QStringLiteral("THIRD");
    ready.target.receive(message);
    QVERIFY(ready.target.state() == CallHandoffTarget::State::WaitingForReady);

    message.op = HandoffOp::Request;
    ready.target.receive(message);
    QVERIFY(ready.target.state() == CallHandoffTarget::State::WaitingForReady);

    HandoffEnvelope wrongSource = ready.completeEnvelope();
    wrongSource.authenticatedSender = QStringLiteral("THIRD");
    ready.source.receive(wrongSource);
    QVERIFY(ready.source.state() == CallHandoffSource::State::Paused);

    Harness competing;
    QVERIFY(competing.begin());
    const QString acceptedId = competing.source.activeHandoffId();
    HandoffEnvelope third = competing.syntheticRequest(hex32(802));
    third.authenticatedSender = QStringLiteral("THIRD");
    competing.source.receive(third);
    QVERIFY(competing.source.takeCommands().isEmpty());
    QVERIFY(competing.source.state() == CallHandoffSource::State::Quiescing);
    QCOMPARE(competing.source.activeHandoffId(), acceptedId);
}

void CallHandoffTest::identity_own_user_cross_signed_only()
{
    Harness source;
    HandoffEnvelope request = source.requestEnvelope();
    source.trusted.remove(source.targetDevice);
    source.source.receive(request);
    auto commands = source.source.takeCommands();
    QCOMPARE(countType(commands, HandoffCommandType::SendReject), 1);
    QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
            == HandoffReason::Untrusted);
    QVERIFY(source.source.state() == CallHandoffSource::State::Idle);

    Harness target;
    target.trusted.remove(target.targetDevice);
    target.target.beginMove(target.sourceDevice, target.sourceMember);
    QVERIFY(target.target.state() == CallHandoffTarget::State::Idle);
    QVERIFY(countType(target.target.takeCommands(), HandoffCommandType::Fail)
            == 1);

    Harness self;
    self.target.beginMove(self.targetDevice, self.sourceMember);
    QVERIFY(self.target.state() == CallHandoffTarget::State::Idle);

    Harness untrustedSource;
    untrustedSource.trusted.remove(untrustedSource.sourceDevice);
    untrustedSource.target.beginMove(untrustedSource.sourceDevice,
                                     untrustedSource.sourceMember);
    QVERIFY(untrustedSource.target.state() == CallHandoffTarget::State::Idle);
}

void CallHandoffTest::member_instance_mismatch()
{
    Harness h;
    HandoffEnvelope request = h.requestEnvelope();
    HandoffEnvelope stale = request;
    stale.sourceMember.memberId = QStringLiteral("other-source");
    h.source.receive(stale);
    QVERIFY(h.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(h.source.takeCommands().isEmpty());

    stale = request;
    stale.callGeneration = h.callGeneration + 1;
    h.source.receive(stale);
    QVERIFY(h.source.state() == CallHandoffSource::State::Idle);

    Harness stable(7, 11,
                   HandoffMember{QStringLiteral("stable4143"),
                                 QStringLiteral("source-instance"), 12345},
                   HandoffMember{QStringLiteral("stable4143"),
                                 QStringLiteral("target-instance"), 0},
                   QStringLiteral("SOURCE"), QStringLiteral("TARGET"));
    HandoffEnvelope stableRequest = stable.requestEnvelope();
    stableRequest.sourceMember.joinedAtMs = 0;
    stable.source.receive(stableRequest);
    QVERIFY(stable.source.state() == CallHandoffSource::State::Quiescing);
    HandoffEnvelope stableReady = stable.readyEnvelope();
    stable.target.receive(stableReady);
    QVERIFY(stable.target.state() == CallHandoffTarget::State::Activating);

    Harness legacy(7, 11,
                   HandoffMember{QStringLiteral("legacy3401"),
                                 QStringLiteral("legacy"), 5000},
                   HandoffMember{QStringLiteral("legacy3401"),
                                 QStringLiteral("legacy-target"), 6000},
                   QStringLiteral("SOURCE"), QStringLiteral("TARGET"));
    HandoffEnvelope oldJoin = legacy.requestEnvelope();
    oldJoin.sourceMember.joinedAtMs = 4999;
    legacy.source.receive(oldJoin);
    QVERIFY(legacy.source.state() == CallHandoffSource::State::Idle);

    HandoffEnvelope currentJoin = legacy.syntheticRequest(hex32(555));
    legacy.source.receive(currentJoin);
    QVERIFY(legacy.source.state() == CallHandoffSource::State::Quiescing);
}

void CallHandoffTest::bounds_envelope()
{
    Harness h;
    HandoffEnvelope request = h.syntheticRequest(QString(31, QLatin1Char('a')));
    h.source.receive(request);
    QVERIFY(countType(h.source.takeCommands(), HandoffCommandType::SendReject)
            == 1);

    request = h.syntheticRequest(hex32(700));
    request.sourceDevice = QString(256, QLatin1Char('d'));
    h.source.receive(request);
    QVERIFY(countType(h.source.takeCommands(), HandoffCommandType::SendReject)
            == 1);

    request = h.syntheticRequest(hex32(701));
    request.op = HandoffOp::Ready;
    request.sourceEpoch = QString(32, QLatin1Char('a'));
    h.source.receive(request);
    QVERIFY(h.source.takeCommands().isEmpty());
    QVERIFY(h.source.state() == CallHandoffSource::State::Idle);
}

void CallHandoffTest::bounds_tombstones()
{
    qint64 now = 0;
    HandoffTombstones tombstones([&now] { return now; });
    for (int i = 0; i < 300; ++i) {
        tombstones.add(tombstoneKey(i));
        QVERIFY(tombstones.size() <= kHandoffMaxTombstones);
    }
    QVERIFY(tombstones.contains(tombstoneKey(299)));
    QVERIFY(!tombstones.contains(tombstoneKey(0)));

    now += kHandoffTombstoneTtlMs + 1;
    QCOMPARE(tombstones.size(), 0);

    tombstones.add(tombstoneKey(1));
    now += 100;
    tombstones.add(tombstoneKey(1));
    QCOMPARE(tombstones.size(), 1);
}

void CallHandoffTest::idempotence_same_state_response()
{
    Harness h;
    HandoffEnvelope request = h.requestEnvelope();
    h.source.receive(request);
    h.source.quiescenceConfirmed();
    auto initial = h.source.takeCommands();
    HandoffCommand ready = firstType(initial, HandoffCommandType::SendReady);
    QVERIFY(!ready.sourceEpoch.isEmpty());
    h.replaySource(initial);

    int resends = 0;
    for (int i = 0; i < 5; ++i) {
        h.source.receive(request);
        const auto commands = h.source.takeCommands();
        resends += countType(commands, HandoffCommandType::SendReady);
        const HandoffCommand again =
            firstType(commands, HandoffCommandType::SendReady);
        if (!again.sourceEpoch.isEmpty())
            QCOMPARE(again.sourceEpoch, ready.sourceEpoch);
    }
    QCOMPARE(resends, kHandoffMaxRetransmissions);
    QVERIFY(h.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!h.sourcePublishing);
}

void CallHandoffTest::duplicate_every_message()
{
    Harness h;
    HandoffEnvelope request = h.requestEnvelope();
    h.source.receive(request);
    h.source.takeCommands();
    h.source.receive(request);
    QVERIFY(h.source.takeCommands().isEmpty());
    QVERIFY(h.source.state() == CallHandoffSource::State::Quiescing);

    Harness quiescing;
    QVERIFY(quiescing.begin());
    HandoffEnvelope earlyComplete = quiescing.completeEnvelope();
    earlyComplete.sourceEpoch = hex32(123);
    quiescing.source.receive(earlyComplete);
    QVERIFY(quiescing.source.state() == CallHandoffSource::State::Quiescing);
    QVERIFY(!quiescing.sourcePublishing);
    QVERIFY(quiescing.source.takeCommands().isEmpty());

    Harness active;
    QVERIFY(active.begin());
    HandoffEnvelope ready = active.readyEnvelope();
    active.target.receive(ready);
    active.target.receive(ready);
    auto targetCommands = active.target.takeCommands();
    QCOMPARE(countType(targetCommands, HandoffCommandType::SetPublishing), 1);
    QVERIFY(active.target.state() == CallHandoffTarget::State::Activating);

    active.target.publishingConfirmed();
    auto completeCommands = active.target.takeCommands();
    HandoffCommand complete =
        firstType(completeCommands, HandoffCommandType::SendComplete);
    QVERIFY(!complete.sourceEpoch.isEmpty());
    const QString activeId = active.source.activeHandoffId();
    active.source.receive(active.completeEnvelope());
    auto sourceCommands = active.source.takeCommands();
    QCOMPARE(firstType(sourceCommands, HandoffCommandType::TeardownLocalMedia)
                 .key.handoffId,
             activeId);
    active.replaySource(sourceCommands);
    QVERIFY(active.source.state() == CallHandoffSource::State::Closed);
    active.source.receive(active.completeEnvelope());
    QVERIFY(active.source.state() == CallHandoffSource::State::Closed);
    QVERIFY(active.source.takeCommands().isEmpty());
    QVERIFY(active.maxPublishers <= 1);
}

void CallHandoffTest::target_simultaneous()
{
    Harness h;
    HandoffEnvelope first = h.requestEnvelope();
    h.source.receive(first);
    QVERIFY(h.source.state() == CallHandoffSource::State::Quiescing);

    HandoffEnvelope second = first;
    second.handoffId = hex32(900);
    second.targetDevice = QStringLiteral("TARGET-2");
    second.targetMember.memberId = QStringLiteral("target-2");
    second.authenticatedSender = second.targetDevice;
    h.source.receive(second);
    auto commands = h.source.takeCommands();
    QCOMPARE(countType(commands, HandoffCommandType::SendReject), 1);
    QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
            == HandoffReason::Busy);
    QCOMPARE(h.source.activeHandoffId(), first.handoffId);

    Harness target;
    target.target.beginMove(target.sourceDevice, target.sourceMember);
    target.target.beginMove(target.sourceDevice, target.sourceMember);
    QCOMPARE(countType(target.target.takeCommands(),
                       HandoffCommandType::JoinTemporaryMembership),
             1);
}

void CallHandoffTest::loss_request()
{
    Harness h;
    h.target.beginMove(h.sourceDevice, h.sourceMember);
    h.pump();
    h.target.membershipJoined(h.targetMember);
    const auto commands = h.target.takeCommands();
    QCOMPARE(countType(commands, HandoffCommandType::SendRequest), 1);
    QVERIFY(h.target.state() == CallHandoffTarget::State::WaitingForReady);

    h.now += kHandoffTargetDeadlineMs;
    h.target.tick();
    h.pump();
    QVERIFY(h.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!h.targetPublishing);
    QVERIFY(!h.target.localIntent().any());
}

void CallHandoffTest::loss_ready()
{
    Harness h;
    QVERIFY(h.begin());
    h.source.quiescenceConfirmed();
    const auto commands = h.source.takeCommands();
    QCOMPARE(countType(commands, HandoffCommandType::SendReady), 1);
    QVERIFY(h.source.readyMayHaveBeenSent());
    QVERIFY(!h.sourcePublishing);

    h.now += kHandoffPausedDeadlineMs + 1;
    h.source.tick();
    h.pump();
    QVERIFY(h.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!h.sourcePublishing);
    QVERIFY(h.source.readyMayHaveBeenSent());

    h.source.transportLost();
    h.source.transportRestored();
    h.pump();
    QVERIFY(h.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!h.sourcePublishing);
    QVERIFY(h.target.state() == CallHandoffTarget::State::WaitingForReady);
}

void CallHandoffTest::loss_complete()
{
    Harness h;
    QVERIFY(h.begin());
    h.source.quiescenceConfirmed();
    h.pump();
    QVERIFY(h.target.state() == CallHandoffTarget::State::Activating);
    h.target.publishingConfirmed();
    QCOMPARE(countType(h.target.takeCommands(),
                       HandoffCommandType::SendComplete),
             1);
    QVERIFY(h.target.state() == CallHandoffTarget::State::Active);

    int resends = 0;
    for (int i = 0; i < 5; ++i) {
        h.target.transportLost();
        h.target.transportRestored();
        resends += countType(h.target.takeCommands(),
                             HandoffCommandType::SendComplete);
    }
    QCOMPARE(resends, kHandoffMaxRetransmissions);
    QVERIFY(h.target.state() == CallHandoffTarget::State::Active);
    QVERIFY(h.maxPublishers <= 1);
    QVERIFY(h.source.state() == CallHandoffSource::State::Paused);
}

void CallHandoffTest::reorder_generated_sequences()
{
    std::mt19937 rng(0x5eed1234);
    BusStats stats;
    for (int run = 0; run < 200; ++run) {
        Harness h;
        bool begun = false;
        if (run % 2 == 0)
            begun = h.beginLossy(rng, stats);
        for (int step = 0; step < 12; ++step) {
            switch (rng() % 11) {
            case 0:
                h.now += static_cast<qint64>(rng() % 25000);
                h.source.tick();
                h.target.tick();
                break;
            case 1:
                if (begun)
                    h.source.quiescenceConfirmed();
                break;
            case 2:
                h.target.publishingConfirmed();
                break;
            case 3:
                h.target.publishingFailed();
                break;
            case 4:
                h.target.transportLost();
                h.target.transportRestored();
                break;
            case 5:
                h.source.transportLost();
                h.source.transportRestored();
                break;
            case 6: {
                const QString device = (rng() % 2) ? h.sourceDevice
                                                   : h.targetDevice;
                if (h.trusted.contains(device))
                    h.trusted.remove(device);
                else
                    h.trusted.insert(device);
                h.source.trustChanged();
                h.target.trustChanged();
                break;
            }
            case 7:
                if (begun)
                    h.source.quiescenceConfirmed();
                break;
            case 8:
                h.target.userCancel();
                break;
            case 9:
                break;
            case 10:
                break;
            }
            h.pumpLossy(rng, stats);
            QVERIFY(h.maxPublishers <= 1);
            QVERIFY(h.sourceTombstones.size() <= kHandoffMaxTombstones);
            QVERIFY(h.targetTombstones.size() <= kHandoffMaxTombstones);
        }
    }
    QVERIFY(stats.sent > 0);
    QVERIFY(stats.dropped > 0);
    QVERIFY(stats.duplicated > 0);
}

void CallHandoffTest::timeout_target_waiting()
{
    Harness h;
    QVERIFY(h.begin());
    h.now += kHandoffTargetDeadlineMs - 1;
    h.target.tick();
    QVERIFY(h.target.state() == CallHandoffTarget::State::WaitingForReady);
    h.now += 1;
    h.target.tick();
    h.pump();
    QVERIFY(h.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!h.targetPublishing);

    HandoffEnvelope late = h.readyEnvelope();
    h.target.receive(late);
    h.pump();
    QVERIFY(h.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!h.targetPublishing);
    QVERIFY(h.maxPublishers <= 1);
}

void CallHandoffTest::timeout_source_quiescing()
{
    Harness h;
    QVERIFY(h.begin());
    QVERIFY(!h.source.readyMayHaveBeenSent());
    h.now += kHandoffQuiescenceDeadlineMs;
    h.source.tick();
    const auto commands = h.source.takeCommands();
    QCOMPARE(countType(commands, HandoffCommandType::SendReject), 1);
    QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
            == HandoffReason::QuiescenceTimeout);
    QCOMPARE(countType(commands, HandoffCommandType::RestorePublishing), 1);
    QVERIFY(firstType(commands, HandoffCommandType::RestorePublishing)
                .intent.any());
    h.replaySource(commands);
    QVERIFY(h.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(h.sourcePublishing);
    QVERIFY(!h.source.readyMayHaveBeenSent());
}

void CallHandoffTest::timeout_activation()
{
    Harness h;
    QVERIFY(h.begin());
    HandoffEnvelope ready = h.readyEnvelope();
    h.target.receive(ready);
    h.pump();
    QVERIFY(h.target.state() == CallHandoffTarget::State::Activating);
    QVERIFY(h.targetPublishing);

    h.now += kHandoffActivationDeadlineMs;
    h.target.tick();
    h.pump();
    QVERIFY(h.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!h.targetPublishing);
    QVERIFY(h.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!h.sourcePublishing);
}

void CallHandoffTest::timeout_late_ready_ignored()
{
    Harness waiting;
    QVERIFY(waiting.begin());
    HandoffEnvelope late = waiting.readyEnvelope();
    waiting.now += kHandoffTargetDeadlineMs;
    waiting.target.tick();
    waiting.pump();
    waiting.target.receive(late);
    waiting.pump();
    QVERIFY(waiting.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!waiting.targetPublishing);

    Harness active;
    QVERIFY(active.begin());
    HandoffEnvelope ready = active.readyEnvelope();
    active.target.receive(ready);
    active.pump();
    active.target.publishingConfirmed();
    active.pump();
    QVERIFY(active.target.state() == CallHandoffTarget::State::Active);
    active.target.receive(ready);
    active.pump();
    QVERIFY(active.target.state() == CallHandoffTarget::State::Active);
    QVERIFY(active.maxPublishers <= 1);
}

void CallHandoffTest::cancel_source_each_state()
{
    Harness idle;
    HandoffEnvelope request = idle.requestEnvelope();
    HandoffEnvelope cancel = idle.cancelEnvelope(request, true);
    idle.source.receive(cancel);
    QVERIFY(idle.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(idle.source.takeCommands().isEmpty());

    Harness quiescing;
    request = quiescing.requestEnvelope();
    quiescing.source.receive(request);
    quiescing.source.receive(quiescing.cancelEnvelope(request, true));
    auto commands = quiescing.source.takeCommands();
    QCOMPARE(countType(commands, HandoffCommandType::RestorePublishing), 1);
    quiescing.replaySource(commands);
    QVERIFY(quiescing.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(quiescing.sourcePublishing);

    Harness paused;
    QVERIFY(paused.begin());
    HandoffEnvelope ready = paused.readyEnvelope();
    paused.source.receive(paused.cancelEnvelope(ready, true));
    QVERIFY(paused.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!paused.sourcePublishing);
    QVERIFY(paused.source.takeCommands().isEmpty());

    Harness closed;
    QVERIFY(closed.successToActive());
    closed.source.receive(closed.completeEnvelope());
    QVERIFY(closed.source.state() == CallHandoffSource::State::Closed);
    QVERIFY(closed.source.takeCommands().isEmpty());
}

void CallHandoffTest::cancel_target_each_state()
{
    Harness idle;
    idle.target.userCancel();
    QVERIFY(idle.target.state() == CallHandoffTarget::State::Idle);
    QVERIFY(idle.target.takeCommands().isEmpty());

    Harness joining;
    joining.target.beginMove(joining.sourceDevice, joining.sourceMember);
    joining.target.userCancel();
    joining.pump();
    QVERIFY(joining.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!joining.targetPublishing);

    Harness waiting;
    QVERIFY(waiting.begin());
    waiting.target.userCancel();
    waiting.pump();
    QVERIFY(waiting.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!waiting.targetPublishing);

    Harness activating;
    QVERIFY(activating.begin());
    HandoffEnvelope ready = activating.readyEnvelope();
    activating.target.receive(ready);
    activating.pump();
    activating.target.userCancel();
    activating.pump();
    QVERIFY(activating.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!activating.targetPublishing);

    Harness active;
    QVERIFY(active.successToActive());
    active.target.userCancel();
    active.pump();
    QVERIFY(active.target.state() == CallHandoffTarget::State::Idle);
    QVERIFY(!active.targetPublishing);
}

void CallHandoffTest::reject_source_each_request()
{
    Harness invalid;
    HandoffEnvelope request = invalid.requestEnvelope();
    request.version = 99;
    invalid.source.receive(request);
    auto commands = invalid.source.takeCommands();
    QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
            == HandoffReason::InvalidEnvelope);

    Harness untrusted;
    request = untrusted.requestEnvelope();
    untrusted.trusted.remove(untrusted.targetDevice);
    untrusted.source.receive(request);
    commands = untrusted.source.takeCommands();
    QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
            == HandoffReason::Untrusted);

    Harness busy;
    request = busy.requestEnvelope();
    busy.source.receive(request);
    HandoffEnvelope other = request;
    other.handoffId = hex32(77);
    other.targetDevice = QStringLiteral("TARGET-2");
    other.targetMember.memberId = QStringLiteral("target-2");
    other.authenticatedSender = other.targetDevice;
    busy.source.receive(other);
    commands = busy.source.takeCommands();
    QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
            == HandoffReason::Busy);

    Harness activating;
    QVERIFY(activating.begin());
    HandoffEnvelope ready = activating.readyEnvelope();
    activating.target.receive(ready);
    activating.pump();
    QVERIFY(activating.target.state() == CallHandoffTarget::State::Activating);
    QVERIFY(activating.targetPublishing);
    HandoffEnvelope reject = ready;
    reject.op = HandoffOp::Reject;
    reject.reason = HandoffReason::Busy;
    reject.sourceEpoch.clear();
    activating.target.receive(reject);
    activating.pump();
    QVERIFY(activating.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!activating.targetPublishing);
    QVERIFY(activating.maxPublishers <= 1);
}

void CallHandoffTest::trust_revoked_pending()
{
    Harness sourceQuiescing;
    QVERIFY(sourceQuiescing.begin());
    sourceQuiescing.trusted.remove(sourceQuiescing.targetDevice);
    sourceQuiescing.source.trustChanged();
    auto commands = sourceQuiescing.source.takeCommands();
    QVERIFY(firstType(commands, HandoffCommandType::SendReject).reason
            == HandoffReason::TrustChanged);
    sourceQuiescing.replaySource(commands);
    QVERIFY(sourceQuiescing.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(sourceQuiescing.sourcePublishing);

    Harness targetWaiting;
    QVERIFY(targetWaiting.begin());
    targetWaiting.trusted.remove(targetWaiting.sourceDevice);
    targetWaiting.target.trustChanged();
    targetWaiting.pump();
    QVERIFY(targetWaiting.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!targetWaiting.targetPublishing);

    Harness targetActivating;
    QVERIFY(targetActivating.begin());
    HandoffEnvelope ready = targetActivating.readyEnvelope();
    targetActivating.target.receive(ready);
    targetActivating.pump();
    targetActivating.trusted.remove(targetActivating.sourceDevice);
    targetActivating.target.trustChanged();
    targetActivating.pump();
    QVERIFY(targetActivating.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!targetActivating.targetPublishing);

    Harness sourcePaused;
    QVERIFY(sourcePaused.begin());
    sourcePaused.readyEnvelope();
    sourcePaused.trusted.remove(sourcePaused.targetDevice);
    sourcePaused.source.trustChanged();
    QVERIFY(sourcePaused.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!sourcePaused.sourcePublishing);
    QVERIFY(sourcePaused.source.takeCommands().isEmpty());
}

void CallHandoffTest::trust_changed_after_ready()
{
    Harness source;
    QVERIFY(source.begin());
    source.readyEnvelope();
    source.trusted.remove(source.targetDevice);
    source.source.trustChanged();
    source.pump();
    QVERIFY(source.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!source.sourcePublishing);
    QVERIFY(source.maxPublishers <= 1);

    Harness active;
    QVERIFY(active.successToActive());
    active.trusted.remove(active.sourceDevice);
    active.trusted.remove(active.targetDevice);
    active.source.trustChanged();
    active.target.trustChanged();
    active.pump();
    QVERIFY(active.source.state() == CallHandoffSource::State::Closed);
    QVERIFY(active.target.state() == CallHandoffTarget::State::Active);
    QVERIFY(active.maxPublishers <= 1);
}

void CallHandoffTest::partition_source()
{
    Harness quiescing;
    QVERIFY(quiescing.begin());
    quiescing.source.transportLost();
    auto commands = quiescing.source.takeCommands();
    QCOMPARE(countType(commands, HandoffCommandType::RestorePublishing), 1);
    quiescing.replaySource(commands);
    QVERIFY(quiescing.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(quiescing.sourcePublishing);

    Harness paused;
    QVERIFY(paused.begin());
    paused.readyEnvelope();
    paused.source.transportLost();
    paused.source.transportRestored();
    paused.pump();
    QVERIFY(paused.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!paused.sourcePublishing);
    QVERIFY(paused.source.takeCommands().isEmpty());
}

void CallHandoffTest::partition_target()
{
    Harness waiting;
    QVERIFY(waiting.begin());
    waiting.target.transportLost();
    QVERIFY(waiting.target.state() == CallHandoffTarget::State::WaitingForReady);
    waiting.now += kHandoffTargetDeadlineMs;
    waiting.target.tick();
    waiting.pump();
    QVERIFY(waiting.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!waiting.targetPublishing);

    Harness activating;
    QVERIFY(activating.begin());
    HandoffEnvelope ready = activating.readyEnvelope();
    activating.target.receive(ready);
    activating.pump();
    activating.target.transportLost();
    QVERIFY(activating.target.state() == CallHandoffTarget::State::Activating);
    activating.now += kHandoffActivationDeadlineMs;
    activating.target.tick();
    activating.pump();
    QVERIFY(activating.target.state() == CallHandoffTarget::State::Failed);
    QVERIFY(!activating.targetPublishing);

    Harness active;
    QVERIFY(active.successToActive());
    active.target.transportLost();
    QCOMPARE(countType(active.target.takeCommands(),
                       HandoffCommandType::SendComplete),
             1);
    QVERIFY(active.target.state() == CallHandoffTarget::State::Active);
    QVERIFY(active.maxPublishers <= 1);
}

void CallHandoffTest::restart_no_auto_rejoin()
{
    Harness source;
    QVERIFY(source.begin());
    source.readyEnvelope();
    source.source.resetForRestart();
    QVERIFY(source.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(!source.source.localIntent().any());
    QVERIFY(source.source.takeCommands().isEmpty());

    Harness target;
    QVERIFY(target.successToActive());
    target.target.resetForRestart();
    QVERIFY(target.target.state() == CallHandoffTarget::State::Idle);
    QVERIFY(!target.target.localIntent().any());
    QVERIFY(target.target.takeCommands().isEmpty());
}

void CallHandoffTest::replay_sdk_and_tombstones()
{
    Harness h;
    QVERIFY(h.successToActive());
    HandoffEnvelope complete = h.completeEnvelope();
    QVERIFY(h.sourceTombstones.contains(complete.key()));
    QVERIFY(h.targetTombstones.contains(complete.key()));
    h.source.receive(complete);
    QVERIFY(h.source.state() == CallHandoffSource::State::Closed);
    QVERIFY(h.source.takeCommands().isEmpty());

    h.target.receive(h.cancelEnvelope(complete, false));
    QVERIFY(h.target.state() == CallHandoffTarget::State::Active);
    h.target.receive(h.completeEnvelope());
    QVERIFY(h.target.state() == CallHandoffTarget::State::Active);

    Harness replay;
    HandoffEnvelope request = replay.requestEnvelope();
    replay.source.receive(request);
    HandoffEnvelope cancel = replay.cancelEnvelope(request, true);
    replay.source.receive(cancel);
    replay.pump();
    QVERIFY(replay.source.state() == CallHandoffSource::State::Idle);
    HandoffEnvelope replayed = request;
    replayed.handoffId = request.handoffId;
    replay.source.receive(replayed);
    QVERIFY(replay.source.takeCommands().isEmpty());
}

void CallHandoffTest::stale_new_call_isolation()
{
    Harness first;
    HandoffEnvelope old = first.requestEnvelope();
    first.source.receive(old);
    QVERIFY(first.source.state() == CallHandoffSource::State::Quiescing);

    Harness next(7, 12, first.sourceMember, first.targetMember,
                 first.sourceDevice, first.targetDevice);
    next.source.receive(old);
    QVERIFY(next.source.state() == CallHandoffSource::State::Idle);
    QVERIFY(next.source.takeCommands().isEmpty());

    HandoffEnvelope fresh = old;
    fresh.callGeneration = 12;
    fresh.sourceMember.memberId = QStringLiteral("new-instance");
    next.source.receive(fresh);
    QVERIFY(next.source.state() == CallHandoffSource::State::Idle);

    fresh.sourceMember = next.sourceMember;
    fresh.targetMember = next.targetMember;
    fresh.handoffId = hex32(4242);
    next.source.receive(fresh);
    QVERIFY(next.source.state() == CallHandoffSource::State::Quiescing);
}

void CallHandoffTest::fence_no_source_auto_resume()
{
    Harness h;
    QVERIFY(h.begin());
    HandoffEnvelope request = h.syntheticRequest(hex32(777));
    HandoffEnvelope ready = h.readyEnvelope();
    QVERIFY(!ready.sourceEpoch.isEmpty());

    h.source.receive(h.cancelEnvelope(ready, true));
    h.source.trustChanged();
    h.source.transportLost();
    h.source.transportRestored();
    h.now += kHandoffPausedDeadlineMs * 2;
    h.source.tick();
    h.source.receive(request);
    h.pump();

    QVERIFY(h.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(!h.sourcePublishing);
    QCOMPARE(countType(h.source.takeCommands(),
                       HandoffCommandType::RestorePublishing),
             0);
}

void CallHandoffTest::fence_no_target_publish_before_ready()
{
    Harness h;
    h.target.beginMove(h.sourceDevice, h.sourceMember);
    h.pump();
    QVERIFY(!h.targetPublishing);
    QVERIFY(h.target.state() == CallHandoffTarget::State::JoiningMuted);

    HandoffEnvelope early;
    early.version = kHandoffWireVersion;
    early.op = HandoffOp::Ready;
    early.handoffId = h.target.activeHandoffId();
    early.roomId = h.roomId;
    early.slotId = h.slotId;
    early.sourceDevice = h.sourceDevice;
    early.targetDevice = h.targetDevice;
    early.sourceMember = h.sourceMember;
    early.targetMember = h.targetMember;
    early.sourceEpoch = hex32(1);
    early.previousIntent = {true, true, false};
    early.accountGeneration = h.accountGeneration;
    early.callGeneration = h.callGeneration;
    early.decodedBytes = 256;
    early.authenticatedSender = h.sourceDevice;
    early.authenticatedRecipient = h.targetDevice;
    h.target.receive(early);
    QVERIFY(!h.targetPublishing);

    h.target.membershipJoined(h.targetMember);
    h.pump();
    QVERIFY(!h.targetPublishing);

    HandoffEnvelope ready = h.readyEnvelope();
    h.target.receive(ready);
    h.pump();
    QVERIFY(h.targetPublishing);
    QVERIFY(h.maxPublishers <= 1);
}

void CallHandoffTest::cooperative_single_transmitter()
{
    std::mt19937 rng(0xc0ffee);
    BusStats stats;
    for (int run = 0; run < 200; ++run) {
        Harness h;
        if (!h.beginLossy(rng, stats))
            continue;
        h.source.quiescenceConfirmed();
        h.pumpLossy(rng, stats);
        for (int step = 0; step < 10; ++step) {
            switch (rng() % 6) {
            case 0:
                h.target.publishingConfirmed();
                break;
            case 1:
                h.target.transportLost();
                break;
            case 2:
                h.target.transportRestored();
                break;
            case 3:
                h.now += static_cast<qint64>(rng() % 20000);
                h.target.tick();
                break;
            case 4:
                h.target.userCancel();
                break;
            case 5:
                break;
            }
            h.pumpLossy(rng, stats);
            QVERIFY(h.maxPublishers <= 1);
            QVERIFY(h.sourceTombstones.size() <= kHandoffMaxTombstones);
            QVERIFY(h.targetTombstones.size() <= kHandoffMaxTombstones);
        }
        QVERIFY(h.maxPublishers <= 1);
    }
    QVERIFY(stats.sent > 0);
    QVERIFY(stats.dropped > 0);
    QVERIFY(stats.duplicated > 0);

    Harness success;
    QVERIFY(success.successToActive());
    QVERIFY(success.maxPublishers <= 1);
}

void CallHandoffTest::join_anyway_starts_muted()
{
    Harness h;
    const HandoffJoinAnywayPlan plan = h.target.joinAnywayPlan();
    QVERIFY(plan.warned);
    QVERIFY(!plan.intent.any());
    QCOMPARE(countType(plan.commands, HandoffCommandType::JoinTemporaryMembership),
             1);
    QCOMPARE(countType(plan.commands, HandoffCommandType::SetPublishing), 1);
    QCOMPARE(countType(plan.commands, HandoffCommandType::SendRequest), 0);
    QCOMPARE(countType(plan.commands, HandoffCommandType::SendComplete), 0);
    QVERIFY(h.target.state() == CallHandoffTarget::State::Idle);
    QVERIFY(!h.targetPublishing);
}

void CallHandoffTest::aRefusedReadySendKeepsTheSourceFenced()
{
    HandoffPair pair;
    pair.readyDelivery = HandoffPair::ReadyDelivery::Refuse;
    QVERIFY(pair.begin());
    pair.source.quiescenceConfirmed();
    pair.pump();
    QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(pair.source.readyMayHaveBeenSent());
    QCOMPARE(countType(pair.sourceCommands,
                                 HandoffCommandType::RestorePublishing),
             0);
    QVERIFY(pair.target.state()
            == CallHandoffTarget::State::WaitingForReady);
}

void CallHandoffTest::anAcceptedHandoffMovesTheCallOnce()
{
    HandoffPair pair;
    QVERIFY(pair.begin());
    pair.source.quiescenceConfirmed();
    pair.pump();
    QCOMPARE(countType(pair.targetCommands,
                                 HandoffCommandType::SetPublishing),
             1);
    QVERIFY(pair.target.state() == CallHandoffTarget::State::Activating);
    pair.target.publishingConfirmed();
    pair.pump();
    QVERIFY(pair.target.state() == CallHandoffTarget::State::Active);
    QVERIFY(pair.source.state() == CallHandoffSource::State::Closed);
    QCOMPARE(countType(pair.targetCommands,
                                 HandoffCommandType::SendComplete),
             1);
    QCOMPARE(countType(pair.sourceCommands,
                                 HandoffCommandType::TeardownLocalMedia),
             1);
}

void CallHandoffTest::anIndeterminateReadyTimeoutNeverResumesTheSource()
{
    HandoffPair pair;
    pair.readyDelivery = HandoffPair::ReadyDelivery::Timeout;
    QVERIFY(pair.begin());
    pair.source.quiescenceConfirmed();
    pair.pump();
    QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
    QVERIFY(pair.source.readyMayHaveBeenSent());

    pair.now += kHandoffTargetDeadlineMs + 1;
    pair.target.tick();
    QVERIFY(pair.target.state() == CallHandoffTarget::State::Failed);
    pair.deliverLateReady();
    pair.pump();
    QVERIFY(pair.target.state() == CallHandoffTarget::State::Failed);
    QCOMPARE(countType(pair.targetCommands,
                                 HandoffCommandType::SetPublishing),
             0);

    pair.now += kHandoffPausedDeadlineMs + 1;
    pair.source.tick();
    pair.pump();
    QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
    QCOMPARE(countType(pair.sourceCommands,
                                 HandoffCommandType::RestorePublishing),
             0);

    HandoffEnvelope lateComplete;
    lateComplete.version = kHandoffWireVersion;
    lateComplete.op = HandoffOp::Complete;
    lateComplete.handoffId = pair.source.activeHandoffId();
    lateComplete.roomId = QStringLiteral("!handoff:test");
    lateComplete.slotId = QStringLiteral("m.call#room");
    lateComplete.sourceDevice = QStringLiteral("SOURCE");
    lateComplete.targetDevice = QStringLiteral("TARGET");
    lateComplete.sourceMember = pair.sourceMember;
    lateComplete.targetMember = pair.targetMember;
    lateComplete.sourceEpoch = pair.source.sourceEpoch();
    lateComplete.accountGeneration = 7;
    lateComplete.callGeneration = 11;
    lateComplete.authenticatedSender = QStringLiteral("TARGET");
    lateComplete.authenticatedRecipient = QStringLiteral("SOURCE");
    pair.source.receive(lateComplete);
    pair.pump();
    QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
    QCOMPARE(countType(pair.sourceCommands,
                                 HandoffCommandType::TeardownLocalMedia),
             0);
}

void CallHandoffTest::aDuplicateReadyActivatesTheTargetOnce()
{
    HandoffPair pair;
    pair.duplicateReady = true;
    QVERIFY(pair.begin());
    pair.source.quiescenceConfirmed();
    pair.pump();
    QVERIFY(pair.target.state() == CallHandoffTarget::State::Activating);
    QCOMPARE(countType(pair.targetCommands,
                                 HandoffCommandType::SetPublishing),
             1);
    QCOMPARE(countType(pair.targetCommands,
                                 HandoffCommandType::SendComplete),
             0);
}

QTEST_APPLESS_MAIN(CallHandoffTest)

#include "CallHandoffTest.moc"
