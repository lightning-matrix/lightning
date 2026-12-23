#include "calls/CallHandoff.h"

#include <QChar>
#include <QDateTime>
#include <QPair>
#include <QRandomGenerator>

#include <utility>

namespace lightning::calls {

namespace {

HandoffClock defaultClock()
{
    return [] { return QDateTime::currentMSecsSinceEpoch(); };
}

QString randomHex128()
{
    static const QString digits = QStringLiteral("0123456789abcdef");
    QString out;
    out.reserve(32);
    for (int i = 0; i < 32; ++i)
        out.append(digits.at(QRandomGenerator::system()->bounded(16)));
    return out;
}

bool isHexId(const QString &value)
{
    if (value.size() != kHandoffIdChars)
        return false;
    for (const QChar c : value) {
        const ushort u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f')))
            return false;
    }
    return true;
}

bool isScalarId(const QString &value)
{
    if (value.isEmpty() || value.toUtf8().size() > kHandoffScalarIdMax)
        return false;
    for (const QChar c : value) {
        if (c.isNull() || c.category() == QChar::Other_Control)
            return false;
    }
    return true;
}

bool isKnownReason(HandoffReason reason)
{
    switch (reason) {
    case HandoffReason::None:
    case HandoffReason::Busy:
    case HandoffReason::AlreadyMoved:
    case HandoffReason::Untrusted:
    case HandoffReason::InvalidEnvelope:
    case HandoffReason::QuiescenceTimeout:
    case HandoffReason::ActivationTimeout:
    case HandoffReason::PublishFailed:
    case HandoffReason::JoinFailed:
    case HandoffReason::TrustChanged:
    case HandoffReason::Expired:
    case HandoffReason::Cancelled:
    case HandoffReason::Rejected:
        return true;
    }
    return false;
}

bool isKnownOp(HandoffOp op)
{
    switch (op) {
    case HandoffOp::Request:
    case HandoffOp::Ready:
    case HandoffOp::Complete:
    case HandoffOp::Cancel:
    case HandoffOp::Reject:
        return true;
    }
    return false;
}

bool commonValid(const HandoffEnvelope &envelope)
{
    if (!isKnownOp(envelope.op))
        return false;
    if (envelope.version != kHandoffWireVersion)
        return false;
    if (!isHexId(envelope.handoffId))
        return false;
    if (!isScalarId(envelope.roomId) || !isScalarId(envelope.slotId))
        return false;
    if (!isScalarId(envelope.sourceDevice)
        || !isScalarId(envelope.targetDevice)) {
        return false;
    }
    if (envelope.sourceDevice == envelope.targetDevice)
        return false;
    if (!envelope.sourceMember.valid() || !envelope.targetMember.valid())
        return false;
    if (envelope.decodedBytes > kHandoffEnvelopeCap)
        return false;
    if (!isScalarId(envelope.authenticatedSender)
        || !isScalarId(envelope.authenticatedRecipient)) {
        return false;
    }
    switch (envelope.op) {
    case HandoffOp::Request:
        return envelope.reason == HandoffReason::None;
    case HandoffOp::Ready:
        return isHexId(envelope.sourceEpoch)
            && !envelope.previousIntent.screenShare
            && envelope.reason == HandoffReason::None;
    case HandoffOp::Complete:
        return isHexId(envelope.sourceEpoch)
            && envelope.reason == HandoffReason::None;
    case HandoffOp::Cancel:
    case HandoffOp::Reject:
        return envelope.reason != HandoffReason::None
            && isKnownReason(envelope.reason);
    }
    return false;
}

} // namespace

bool HandoffMember::valid() const
{
    if (!isScalarId(memberId))
        return false;
    if (protocol == QStringLiteral("legacy3401"))
        return joinedAtMs > 0;
    return protocol == QStringLiteral("stable4143");
}

bool HandoffMember::operator==(const HandoffMember &other) const
{
    if (protocol != other.protocol || memberId != other.memberId)
        return false;
    if (protocol == QStringLiteral("stable4143"))
        return true;
    return joinedAtMs == other.joinedAtMs;
}

bool HandoffOperationKey::operator==(const HandoffOperationKey &other) const
{
    return accountGeneration == other.accountGeneration
        && callGeneration == other.callGeneration
        && handoffId == other.handoffId && roomId == other.roomId
        && slotId == other.slotId && sourceDevice == other.sourceDevice
        && targetDevice == other.targetDevice
        && sourceMember == other.sourceMember
        && targetMember == other.targetMember;
}

HandoffOperationKey HandoffEnvelope::key() const
{
    HandoffOperationKey out;
    out.accountGeneration = accountGeneration;
    out.callGeneration = callGeneration;
    out.handoffId = handoffId;
    out.roomId = roomId;
    out.slotId = slotId;
    out.sourceDevice = sourceDevice;
    out.targetDevice = targetDevice;
    out.sourceMember = sourceMember;
    out.targetMember = targetMember;
    return out;
}

HandoffTombstones::HandoffTombstones(HandoffClock clock)
    : m_clock(clock ? std::move(clock) : defaultClock())
{
}

void HandoffTombstones::sweep() const
{
    const qint64 cutoff = m_clock() - kHandoffTombstoneTtlMs;
    for (int i = m_entries.size() - 1; i >= 0; --i) {
        if (m_entries.at(i).second < cutoff)
            m_entries.removeAt(i);
    }
}

void HandoffTombstones::add(const HandoffOperationKey &key)
{
    sweep();
    const qint64 at = m_clock();
    for (auto &entry : m_entries) {
        if (entry.first == key) {
            entry.second = at;
            return;
        }
    }
    if (m_entries.size() >= kHandoffMaxTombstones)
        m_entries.removeFirst();
    m_entries.append({key, at});
}

bool HandoffTombstones::contains(const HandoffOperationKey &key) const
{
    sweep();
    for (const auto &entry : m_entries) {
        if (entry.first == key)
            return true;
    }
    return false;
}

void HandoffTombstones::clear()
{
    m_entries.clear();
}

int HandoffTombstones::size() const
{
    sweep();
    return m_entries.size();
}

CallHandoffSource::CallHandoffSource(HandoffSourceConfig config)
    : m_config(std::move(config))
{
    if (!m_config.clock)
        m_config.clock = defaultClock();
    if (!m_config.newSourceEpoch)
        m_config.newSourceEpoch = randomHex128;
    if (!m_config.isTrusted)
        m_config.isTrusted = [](const QString &) { return false; };
    m_ownedTombstones = HandoffTombstones(m_config.clock);
    m_tombstones = m_config.tombstones ? m_config.tombstones
                                       : &m_ownedTombstones;
    m_priorIntent = m_config.localIntent;
    m_localIntent = m_config.localIntent;
}

qint64 CallHandoffSource::now() const
{
    return m_config.clock();
}

bool CallHandoffSource::trusted(const QString &deviceId) const
{
    return !deviceId.isEmpty() && m_config.isTrusted(deviceId);
}

QString CallHandoffSource::activeHandoffId() const
{
    return m_key ? m_key->handoffId : QString();
}

QVector<HandoffCommand> CallHandoffSource::takeCommands()
{
    QVector<HandoffCommand> out;
    out.swap(m_commands);
    return out;
}

bool CallHandoffSource::contextMatches(const HandoffEnvelope &envelope) const
{
    return envelope.accountGeneration == m_config.accountGeneration
        && envelope.callGeneration == m_config.callGeneration
        && envelope.authenticatedRecipient == m_config.localDevice;
}

bool CallHandoffSource::basicValid(const HandoffEnvelope &envelope) const
{
    if (!commonValid(envelope))
        return false;
    if (!m_config.roomId.isEmpty() && envelope.roomId != m_config.roomId)
        return false;
    if (!m_config.slotId.isEmpty() && envelope.slotId != m_config.slotId)
        return false;
    return true;
}

bool CallHandoffSource::sameActiveKey(const HandoffEnvelope &envelope) const
{
    return m_key && *m_key == envelope.key();
}

bool CallHandoffSource::tombstoned(const HandoffEnvelope &envelope) const
{
    return m_tombstones->contains(envelope.key());
}

HandoffCommand CallHandoffSource::makeSend(HandoffCommandType type,
                                           HandoffOp op,
                                           HandoffReason reason,
                                           HandoffIntent intent) const
{
    HandoffCommand command;
    command.type = type;
    command.op = op;
    command.reason = reason;
    command.intent = intent;
    command.sourceEpoch = m_sourceEpoch;
    command.accountGeneration = m_config.accountGeneration;
    command.callGeneration = m_config.callGeneration;
    if (m_key)
        command.key = *m_key;
    return command;
}

void CallHandoffSource::push(HandoffCommandType type, HandoffOp op,
                             HandoffReason reason, HandoffIntent intent)
{
    m_commands.append(makeSend(type, op, reason, intent));
}

void CallHandoffSource::reject(const HandoffEnvelope &envelope,
                               HandoffReason reason)
{
    if (envelope.authenticatedRecipient != m_config.localDevice)
        return;
    HandoffCommand command;
    command.type = HandoffCommandType::SendReject;
    command.op = HandoffOp::Reject;
    command.reason = reason;
    command.key = envelope.key();
    command.accountGeneration = m_config.accountGeneration;
    command.callGeneration = m_config.callGeneration;
    m_commands.append(command);
}

void CallHandoffSource::acceptRequest(const HandoffEnvelope &envelope)
{
    m_key = envelope.key();
    m_priorIntent = m_localIntent;
    m_localIntent = {};
    m_state = State::Quiescing;
    m_tombstoned = false;
    m_readyMayHaveBeenSent = false;
    m_readyRetransmissions = 0;
    m_quiescenceDeadlineMs = now() + kHandoffQuiescenceDeadlineMs;
    push(HandoffCommandType::AcquirePublishingFence, HandoffOp::Request);
    push(HandoffCommandType::StopPublishing, HandoffOp::Request);
}

void CallHandoffSource::sendReady()
{
    m_sourceEpoch = m_config.newSourceEpoch();
    m_state = State::Paused;
    m_readyMayHaveBeenSent = true;
    m_pausedDeadlineMs = now() + kHandoffPausedDeadlineMs;
    push(HandoffCommandType::CommitPublishingFence, HandoffOp::Ready);
    push(HandoffCommandType::SendReady, HandoffOp::Ready,
         HandoffReason::None, m_priorIntent.withoutScreenShare());
}

void CallHandoffSource::addTombstone()
{
    if (m_key)
        m_tombstones->add(*m_key);
}

void CallHandoffSource::restoreBeforeReady()
{
    addTombstone();
    m_commands.append(makeSend(HandoffCommandType::RestorePublishing,
                               HandoffOp::Cancel, HandoffReason::None,
                               m_priorIntent));
    m_localIntent = m_priorIntent;
    m_state = State::Idle;
    m_key.reset();
    m_tombstoned = false;
    m_readyMayHaveBeenSent = false;
}

void CallHandoffSource::receive(const HandoffEnvelope &envelope)
{
    if (!contextMatches(envelope))
        return;
    switch (envelope.op) {
    case HandoffOp::Request: {
        if (m_state == State::Closed)
            return;
        if (tombstoned(envelope))
            return;
        if (!basicValid(envelope)) {
            if (envelope.authenticatedSender == envelope.targetDevice)
                reject(envelope, HandoffReason::InvalidEnvelope);
            return;
        }
        if (m_key) {
            if (envelope.authenticatedSender != envelope.targetDevice)
                return;
            if (sameActiveKey(envelope)) {
                if (m_state == State::Quiescing)
                    return;
                if (m_state == State::Paused && !m_tombstoned
                    && m_readyRetransmissions < kHandoffMaxRetransmissions) {
                    ++m_readyRetransmissions;
                    push(HandoffCommandType::SendReady, HandoffOp::Ready,
                         HandoffReason::None,
                         m_priorIntent.withoutScreenShare());
                }
                return;
            }
            reject(envelope, m_state == State::Paused
                                 ? HandoffReason::AlreadyMoved
                                 : HandoffReason::Busy);
            return;
        }
        if (envelope.authenticatedSender != envelope.targetDevice)
            return;
        if (envelope.sourceDevice != m_config.localDevice)
            return;
        if (envelope.sourceMember != m_config.localMember)
            return;
        if (!trusted(envelope.targetDevice) || !trusted(m_config.localDevice)) {
            reject(envelope, HandoffReason::Untrusted);
            return;
        }
        acceptRequest(envelope);
        return;
    }
    case HandoffOp::Complete: {
        if (!basicValid(envelope))
            return;
        if (envelope.authenticatedSender != envelope.targetDevice)
            return;
        if (m_state != State::Paused || !m_key || m_tombstoned)
            return;
        if (!sameActiveKey(envelope)
            || envelope.sourceEpoch != m_sourceEpoch) {
            return;
        }
        addTombstone();
        push(HandoffCommandType::TeardownLocalMedia, HandoffOp::Complete);
        m_state = State::Closed;
        m_key.reset();
        return;
    }
    case HandoffOp::Cancel: {
        if (!basicValid(envelope))
            return;
        if (!m_key || m_tombstoned || !sameActiveKey(envelope))
            return;
        if (envelope.authenticatedSender != envelope.sourceDevice
            && envelope.authenticatedSender != envelope.targetDevice) {
            return;
        }
        if (m_state == State::Quiescing) {
            restoreBeforeReady();
        } else if (m_state == State::Paused) {
            addTombstone();
            m_tombstoned = true;
        }
        return;
    }
    case HandoffOp::Ready:
    case HandoffOp::Reject:
        return;
    }
}

void CallHandoffSource::quiescenceConfirmed()
{
    if (m_state != State::Quiescing || !m_key || m_tombstoned)
        return;
    sendReady();
}

void CallHandoffSource::trustChanged()
{
    if (m_state == State::Quiescing && m_key && !m_tombstoned) {
        HandoffCommand command = makeSend(HandoffCommandType::SendReject,
                                          HandoffOp::Reject,
                                          HandoffReason::TrustChanged);
        command.key = *m_key;
        m_commands.append(command);
        restoreBeforeReady();
    } else if (m_state == State::Paused && !m_tombstoned) {
        addTombstone();
        m_tombstoned = true;
    }
}

void CallHandoffSource::transportLost()
{
    if (m_state == State::Quiescing)
        restoreBeforeReady();
}

void CallHandoffSource::transportRestored()
{
}

void CallHandoffSource::tick()
{
    if (m_state == State::Quiescing && m_key && !m_tombstoned
        && now() >= m_quiescenceDeadlineMs) {
        HandoffCommand command = makeSend(HandoffCommandType::SendReject,
                                          HandoffOp::Reject,
                                          HandoffReason::QuiescenceTimeout);
        command.key = *m_key;
        m_commands.append(command);
        restoreBeforeReady();
    } else if (m_state == State::Paused && !m_tombstoned
               && now() >= m_pausedDeadlineMs) {
        addTombstone();
        m_tombstoned = true;
    }
}

void CallHandoffSource::userLeave()
{
    if (m_key)
        addTombstone();
    push(HandoffCommandType::TeardownLocalMedia, HandoffOp::Complete);
    m_state = State::Closed;
    m_key.reset();
    m_localIntent = {};
}

void CallHandoffSource::microphoneMuted()
{
    m_priorIntent.microphone = false;
}

void CallHandoffSource::resetForRestart()
{
    m_state = State::Idle;
    m_key.reset();
    m_localIntent = {};
    m_priorIntent = {};
    m_sourceEpoch.clear();
    m_readyMayHaveBeenSent = false;
    m_tombstoned = false;
    m_readyRetransmissions = 0;
    m_commands.clear();
}

CallHandoffTarget::CallHandoffTarget(HandoffTargetConfig config)
    : m_config(std::move(config))
{
    if (!m_config.clock)
        m_config.clock = defaultClock();
    if (!m_config.newHandoffId)
        m_config.newHandoffId = randomHex128;
    if (!m_config.isTrusted)
        m_config.isTrusted = [](const QString &) { return false; };
    m_ownedTombstones = HandoffTombstones(m_config.clock);
    m_tombstones = m_config.tombstones ? m_config.tombstones
                                       : &m_ownedTombstones;
}

qint64 CallHandoffTarget::now() const
{
    return m_config.clock();
}

bool CallHandoffTarget::trusted(const QString &deviceId) const
{
    return !deviceId.isEmpty() && m_config.isTrusted(deviceId);
}

QString CallHandoffTarget::activeHandoffId() const
{
    return m_key ? m_key->handoffId : QString();
}

bool CallHandoffTarget::fenceHeld() const
{
    return m_state == State::Idle || m_state == State::JoiningMuted
        || m_state == State::WaitingForReady;
}

QVector<HandoffCommand> CallHandoffTarget::takeCommands()
{
    QVector<HandoffCommand> out;
    out.swap(m_commands);
    return out;
}

bool CallHandoffTarget::contextMatches(const HandoffEnvelope &envelope) const
{
    return envelope.accountGeneration == m_config.accountGeneration
        && envelope.callGeneration == m_config.callGeneration
        && envelope.authenticatedRecipient == m_config.localDevice;
}

bool CallHandoffTarget::basicValid(const HandoffEnvelope &envelope) const
{
    if (!commonValid(envelope))
        return false;
    if (!m_config.roomId.isEmpty() && envelope.roomId != m_config.roomId)
        return false;
    if (!m_config.slotId.isEmpty() && envelope.slotId != m_config.slotId)
        return false;
    return true;
}

bool CallHandoffTarget::matchingKey(const HandoffEnvelope &envelope) const
{
    return m_key && *m_key == envelope.key();
}

bool CallHandoffTarget::tombstoned(const HandoffEnvelope &envelope) const
{
    return m_tombstones->contains(envelope.key());
}

HandoffCommand CallHandoffTarget::makeSend(HandoffCommandType type,
                                           HandoffOp op,
                                           HandoffReason reason,
                                           HandoffIntent intent) const
{
    HandoffCommand command;
    command.type = type;
    command.op = op;
    command.reason = reason;
    command.intent = intent;
    command.sourceEpoch = m_sourceEpoch;
    command.accountGeneration = m_config.accountGeneration;
    command.callGeneration = m_config.callGeneration;
    if (m_key)
        command.key = *m_key;
    return command;
}

void CallHandoffTarget::push(const HandoffCommand &command)
{
    m_commands.append(command);
}

void CallHandoffTarget::addTombstone()
{
    if (m_key)
        m_tombstones->add(*m_key);
}

void CallHandoffTarget::fail(State next, HandoffReason reason,
                             bool stopPublication, bool sendCancel,
                             bool leaveMembership, bool tombstone)
{
    if (stopPublication)
        push(makeSend(HandoffCommandType::StopPublishing, HandoffOp::Cancel));
    if (sendCancel) {
        push(makeSend(HandoffCommandType::SendCancel, HandoffOp::Cancel,
                      reason));
    }
    if (leaveMembership) {
        push(makeSend(HandoffCommandType::LeaveTemporaryMembership,
                      HandoffOp::Cancel));
    }
    if (tombstone)
        addTombstone();
    m_state = next;
    m_localIntent = {};
    if (next == State::Idle)
        m_key.reset();
    push(makeSend(HandoffCommandType::Fail, HandoffOp::Cancel, reason));
}

void CallHandoffTarget::beginMove(const QString &sourceDevice,
                                  const HandoffMember &sourceMember)
{
    if (m_state != State::Idle)
        return;
    if (sourceDevice.isEmpty() || sourceDevice == m_config.localDevice
        || !sourceMember.valid()) {
        push(makeSend(HandoffCommandType::Fail, HandoffOp::Request,
                      HandoffReason::InvalidEnvelope));
        return;
    }
    if (!trusted(sourceDevice) || !trusted(m_config.localDevice)) {
        push(makeSend(HandoffCommandType::Fail, HandoffOp::Request,
                      HandoffReason::Untrusted));
        return;
    }
    HandoffOperationKey key;
    key.accountGeneration = m_config.accountGeneration;
    key.callGeneration = m_config.callGeneration;
    key.handoffId = m_config.newHandoffId();
    key.roomId = m_config.roomId;
    key.slotId = m_config.slotId;
    key.sourceDevice = sourceDevice;
    key.targetDevice = m_config.localDevice;
    key.sourceMember = sourceMember;
    m_key = key;
    m_sourceEpoch.clear();
    m_localIntent = {};
    m_joinDeadlineMs = now() + kHandoffJoinDeadlineMs;
    m_state = State::JoiningMuted;
    push(makeSend(HandoffCommandType::AcquirePublishingFence,
                  HandoffOp::Request));
    push(makeSend(HandoffCommandType::JoinTemporaryMembership,
                  HandoffOp::Request));
}

void CallHandoffTarget::membershipJoined(const HandoffMember &localMember)
{
    if (m_state != State::JoiningMuted || !m_key || !localMember.valid()) {
        if (m_state == State::JoiningMuted)
            membershipFailed();
        return;
    }
    m_key->targetMember = localMember;
    if (!trusted(m_key->sourceDevice) || !trusted(m_config.localDevice)) {
        fail(State::Failed, HandoffReason::Untrusted, false, false, true,
             true);
        return;
    }
    m_state = State::WaitingForReady;
    m_readyDeadlineMs = now() + kHandoffTargetDeadlineMs;
    push(makeSend(HandoffCommandType::SendRequest, HandoffOp::Request));
}

void CallHandoffTarget::membershipFailed()
{
    if (m_state != State::JoiningMuted)
        return;
    fail(State::Failed, HandoffReason::JoinFailed, false, false, true, true);
}

void CallHandoffTarget::publishingConfirmed()
{
    if (m_state != State::Activating)
        return;
    m_completeDelivered = false;
    m_completeRetransmissions = 0;
    m_state = State::Active;
    addTombstone();
    push(makeSend(HandoffCommandType::SendComplete, HandoffOp::Complete));
}

void CallHandoffTarget::publishingFailed()
{
    if (m_state != State::Activating)
        return;
    fail(State::Failed, HandoffReason::PublishFailed, true, true, true, true);
}

void CallHandoffTarget::receive(const HandoffEnvelope &envelope)
{
    if (!contextMatches(envelope))
        return;
    switch (envelope.op) {
    case HandoffOp::Ready: {
        if (m_state != State::WaitingForReady)
            return;
        if (!basicValid(envelope) || !matchingKey(envelope))
            return;
        if (envelope.authenticatedSender != m_key->sourceDevice)
            return;
        if (tombstoned(envelope))
            return;
        if (!trusted(m_key->sourceDevice)
            || !trusted(m_config.localDevice)) {
            fail(State::Failed, HandoffReason::TrustChanged, false, false,
                 true, true);
            return;
        }
        m_sourceEpoch = envelope.sourceEpoch;
        m_localIntent =
            envelope.previousIntent.intersection(m_config.allowedIntent);
        m_activationDeadlineMs = now() + kHandoffActivationDeadlineMs;
        m_state = State::Activating;
        push(makeSend(HandoffCommandType::SetPublishing, HandoffOp::Ready,
                      HandoffReason::None, m_localIntent));
        return;
    }
    case HandoffOp::Reject: {
        if (m_state != State::WaitingForReady
            && m_state != State::Activating) {
            return;
        }
        if (!basicValid(envelope) || !matchingKey(envelope))
            return;
        if (envelope.authenticatedSender != m_key->sourceDevice)
            return;
        fail(State::Failed, envelope.reason,
             m_state == State::Activating, false, true, true);
        return;
    }
    case HandoffOp::Cancel: {
        if (m_state != State::WaitingForReady
            && m_state != State::Activating) {
            return;
        }
        if (!basicValid(envelope) || !matchingKey(envelope))
            return;
        if (envelope.authenticatedSender != m_key->sourceDevice
            && envelope.authenticatedSender != m_key->targetDevice) {
            return;
        }
        fail(State::Failed, envelope.reason,
             m_state == State::Activating, false, true, true);
        return;
    }
    case HandoffOp::Request:
    case HandoffOp::Complete:
        return;
    }
}

void CallHandoffTarget::trustChanged()
{
    if (!m_key || m_state == State::Idle || m_state == State::Failed
        || m_state == State::Active) {
        return;
    }
    if (trusted(m_key->sourceDevice) && trusted(m_config.localDevice))
        return;
    if (m_state == State::JoiningMuted)
        fail(State::Failed, HandoffReason::TrustChanged, false, false, true,
             true);
    else if (m_state == State::WaitingForReady)
        fail(State::Failed, HandoffReason::TrustChanged, false, false, true,
             true);
    else if (m_state == State::Activating)
        fail(State::Failed, HandoffReason::TrustChanged, true, true, true,
             true);
}

void CallHandoffTarget::transportLost()
{
    if (m_state != State::Active || m_completeDelivered
        || m_completeRetransmissions >= kHandoffMaxRetransmissions) {
        return;
    }
    ++m_completeRetransmissions;
    push(makeSend(HandoffCommandType::SendComplete, HandoffOp::Complete));
}

void CallHandoffTarget::transportRestored()
{
    if (m_state != State::Active || m_completeDelivered
        || m_completeRetransmissions >= kHandoffMaxRetransmissions) {
        return;
    }
    ++m_completeRetransmissions;
    push(makeSend(HandoffCommandType::SendComplete, HandoffOp::Complete));
}

void CallHandoffTarget::completeDelivered()
{
    m_completeDelivered = true;
}

void CallHandoffTarget::tick()
{
    if (m_state == State::JoiningMuted && now() >= m_joinDeadlineMs) {
        fail(State::Failed, HandoffReason::JoinFailed, false, false, true,
             true);
    } else if (m_state == State::WaitingForReady
               && now() >= m_readyDeadlineMs) {
        fail(State::Failed, HandoffReason::Expired, false, false, true, true);
    } else if (m_state == State::Activating
               && now() >= m_activationDeadlineMs) {
        fail(State::Failed, HandoffReason::ActivationTimeout, true, true, true,
             true);
    }
}

void CallHandoffTarget::userCancel()
{
    switch (m_state) {
    case State::Idle:
        return;
    case State::JoiningMuted:
        fail(State::Failed, HandoffReason::Cancelled, false, false, true,
             true);
        return;
    case State::WaitingForReady:
        fail(State::Failed, HandoffReason::Cancelled, false, false, true,
             true);
        return;
    case State::Activating:
        fail(State::Failed, HandoffReason::Cancelled, true, true, true, true);
        return;
    case State::Active:
        m_localIntent = {};
        push(makeSend(HandoffCommandType::TeardownLocalMedia,
                      HandoffOp::Cancel));
        m_state = State::Idle;
        m_key.reset();
        return;
    case State::Failed:
        return;
    }
}

void CallHandoffTarget::userLeave()
{
    userCancel();
}

void CallHandoffTarget::resetForRestart()
{
    m_state = State::Idle;
    m_key.reset();
    m_sourceEpoch.clear();
    m_localIntent = {};
    m_completeRetransmissions = 0;
    m_completeDelivered = false;
    m_commands.clear();
}

HandoffJoinAnywayPlan CallHandoffTarget::joinAnywayPlan() const
{
    HandoffJoinAnywayPlan plan;
    plan.intent = {};
    plan.warned = true;
    HandoffCommand fence;
    fence.type = HandoffCommandType::AcquirePublishingFence;
    fence.accountGeneration = m_config.accountGeneration;
    fence.callGeneration = m_config.callGeneration;
    plan.commands.append(fence);
    HandoffCommand join;
    join.type = HandoffCommandType::JoinTemporaryMembership;
    join.accountGeneration = m_config.accountGeneration;
    join.callGeneration = m_config.callGeneration;
    plan.commands.append(join);
    HandoffCommand paused;
    paused.type = HandoffCommandType::SetPublishing;
    paused.intent = plan.intent;
    paused.accountGeneration = m_config.accountGeneration;
    paused.callGeneration = m_config.callGeneration;
    plan.commands.append(paused);
    return plan;
}

} // namespace lightning::calls
