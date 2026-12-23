#pragma once

#include <QString>
#include <QVector>

#include <functional>
#include <optional>

namespace lightning::calls {

inline constexpr int kHandoffWireVersion = 1;
inline constexpr int kHandoffEnvelopeCap = 4096;
inline constexpr int kHandoffIdChars = 32;
inline constexpr int kHandoffScalarIdMax = 255;
inline constexpr qint64 kHandoffTargetDeadlineMs = 10000;
inline constexpr int kHandoffMaxTombstones = 256;
inline constexpr qint64 kHandoffTombstoneTtlMs = 600000;
inline constexpr int kHandoffMaxRetransmissions = 3;
inline constexpr qint64 kHandoffJoinDeadlineMs = 10000;
inline constexpr qint64 kHandoffQuiescenceDeadlineMs = 10000;
inline constexpr qint64 kHandoffActivationDeadlineMs = 10000;
inline constexpr qint64 kHandoffPausedDeadlineMs = 10000;

using HandoffClock = std::function<qint64()>;

enum class HandoffOp {
    Request,
    Ready,
    Complete,
    Cancel,
    Reject,
};

enum class HandoffReason {
    None,
    Busy,
    AlreadyMoved,
    Untrusted,
    InvalidEnvelope,
    QuiescenceTimeout,
    ActivationTimeout,
    PublishFailed,
    JoinFailed,
    TrustChanged,
    Expired,
    Cancelled,
    Rejected,
};

enum class HandoffCommandType {
    JoinTemporaryMembership,
    LeaveTemporaryMembership,
    AcquirePublishingFence,
    CommitPublishingFence,
    StopPublishing,
    SetPublishing,
    RestorePublishing,
    SendRequest,
    SendReady,
    SendComplete,
    SendCancel,
    SendReject,
    TeardownLocalMedia,
    Fail,
};

struct HandoffIntent {
    bool microphone = false;
    bool camera = false;
    bool screenShare = false;

    bool any() const { return microphone || camera || screenShare; }
    bool operator==(const HandoffIntent &other) const
    {
        return microphone == other.microphone && camera == other.camera
            && screenShare == other.screenShare;
    }
    bool operator!=(const HandoffIntent &other) const
    {
        return !(*this == other);
    }
    HandoffIntent intersection(const HandoffIntent &other) const
    {
        HandoffIntent out;
        out.microphone = microphone && other.microphone;
        out.camera = camera && other.camera;
        out.screenShare = screenShare && other.screenShare;
        return out;
    }
    HandoffIntent withoutScreenShare() const
    {
        HandoffIntent out = *this;
        out.screenShare = false;
        return out;
    }
};

struct HandoffMember {
    QString protocol;
    QString memberId;
    qint64 joinedAtMs = 0;

    bool valid() const;
    bool operator==(const HandoffMember &other) const;
    bool operator!=(const HandoffMember &other) const
    {
        return !(*this == other);
    }
};

struct HandoffOperationKey {
    quint64 accountGeneration = 0;
    quint64 callGeneration = 0;
    QString handoffId;
    QString roomId;
    QString slotId;
    QString sourceDevice;
    QString targetDevice;
    HandoffMember sourceMember;
    HandoffMember targetMember;

    bool operator==(const HandoffOperationKey &other) const;
    bool operator!=(const HandoffOperationKey &other) const
    {
        return !(*this == other);
    }
};

struct HandoffEnvelope {
    int version = 0;
    HandoffOp op = HandoffOp::Request;
    QString handoffId;
    QString roomId;
    QString slotId;
    QString sourceDevice;
    QString targetDevice;
    HandoffMember sourceMember;
    HandoffMember targetMember;
    QString sourceEpoch;
    HandoffIntent previousIntent;
    HandoffReason reason = HandoffReason::None;

    // Transport context, not wire fields. The authenticated sender and
    // recipient come from SDK decryption metadata for the to-device event.
    quint64 accountGeneration = 0;
    quint64 callGeneration = 0;
    QString authenticatedSender;
    QString authenticatedRecipient;
    int decodedBytes = 0;

    HandoffOperationKey key() const;
};

struct HandoffCommand {
    HandoffCommandType type = HandoffCommandType::Fail;
    HandoffOp op = HandoffOp::Request;
    HandoffOperationKey key;
    HandoffReason reason = HandoffReason::None;
    HandoffIntent intent;
    QString sourceEpoch;
    quint64 accountGeneration = 0;
    quint64 callGeneration = 0;
};

class HandoffTombstones
{
public:
    explicit HandoffTombstones(HandoffClock clock = {});

    void add(const HandoffOperationKey &key);
    bool contains(const HandoffOperationKey &key) const;
    void clear();
    int size() const;

private:
    void sweep() const;

    HandoffClock m_clock;
    mutable QVector<QPair<HandoffOperationKey, qint64>> m_entries;
};

struct HandoffSourceConfig {
    quint64 accountGeneration = 0;
    quint64 callGeneration = 0;
    QString roomId;
    QString slotId;
    QString localDevice;
    HandoffMember localMember;
    HandoffIntent localIntent;
    HandoffClock clock;
    std::function<bool(const QString &deviceId)> isTrusted;
    HandoffTombstones *tombstones = nullptr;
    std::function<QString()> newSourceEpoch;
};

class CallHandoffSource
{
public:
    enum class State { Idle, Quiescing, Paused, Closed };

    explicit CallHandoffSource(HandoffSourceConfig config = {});
    CallHandoffSource(const CallHandoffSource &) = delete;
    CallHandoffSource &operator=(const CallHandoffSource &) = delete;
    CallHandoffSource(CallHandoffSource &&) = delete;
    CallHandoffSource &operator=(CallHandoffSource &&) = delete;

    State state() const { return m_state; }
    bool tombstoned() const { return m_tombstoned; }
    bool readyMayHaveBeenSent() const { return m_readyMayHaveBeenSent; }
    HandoffIntent localIntent() const { return m_localIntent; }
    QString activeHandoffId() const;
    QString sourceEpoch() const { return m_sourceEpoch; }
    QVector<HandoffCommand> takeCommands();

    void receive(const HandoffEnvelope &envelope);
    void quiescenceConfirmed();
    void trustChanged();
    void transportLost();
    void transportRestored();
    void tick();
    void userLeave();
    /// The user muted during the move: the microphone is no longer part of
    /// what Ready hands over or a failed move restores.
    void microphoneMuted();
    void resetForRestart();

private:
    qint64 now() const;
    bool trusted(const QString &deviceId) const;
    bool contextMatches(const HandoffEnvelope &envelope) const;
    bool basicValid(const HandoffEnvelope &envelope) const;
    bool sameActiveKey(const HandoffEnvelope &envelope) const;
    bool tombstoned(const HandoffEnvelope &envelope) const;
    void acceptRequest(const HandoffEnvelope &envelope);
    void reject(const HandoffEnvelope &envelope, HandoffReason reason);
    void sendReady();
    void restoreBeforeReady();
    void addTombstone();
    void push(HandoffCommandType type, HandoffOp op,
              HandoffReason reason = HandoffReason::None,
              HandoffIntent intent = {});
    HandoffCommand makeSend(HandoffCommandType type, HandoffOp op,
                            HandoffReason reason = HandoffReason::None,
                            HandoffIntent intent = {}) const;

    HandoffSourceConfig m_config;
    HandoffTombstones m_ownedTombstones;
    HandoffTombstones *m_tombstones = nullptr;
    State m_state = State::Idle;
    std::optional<HandoffOperationKey> m_key;
    HandoffIntent m_priorIntent;
    HandoffIntent m_localIntent;
    QString m_sourceEpoch;
    bool m_readyMayHaveBeenSent = false;
    bool m_tombstoned = false;
    int m_readyRetransmissions = 0;
    qint64 m_quiescenceDeadlineMs = 0;
    qint64 m_pausedDeadlineMs = 0;
    QVector<HandoffCommand> m_commands;
};

struct HandoffTargetConfig {
    quint64 accountGeneration = 0;
    quint64 callGeneration = 0;
    QString roomId;
    QString slotId;
    QString localDevice;
    HandoffIntent allowedIntent;
    HandoffClock clock;
    std::function<bool(const QString &deviceId)> isTrusted;
    HandoffTombstones *tombstones = nullptr;
    std::function<QString()> newHandoffId;
};

struct HandoffJoinAnywayPlan {
    HandoffIntent intent;
    bool warned = true;
    QVector<HandoffCommand> commands;
};

class CallHandoffTarget
{
public:
    enum class State {
        Idle,
        JoiningMuted,
        WaitingForReady,
        Activating,
        Active,
        Failed,
    };

    explicit CallHandoffTarget(HandoffTargetConfig config = {});
    CallHandoffTarget(const CallHandoffTarget &) = delete;
    CallHandoffTarget &operator=(const CallHandoffTarget &) = delete;
    CallHandoffTarget(CallHandoffTarget &&) = delete;
    CallHandoffTarget &operator=(CallHandoffTarget &&) = delete;

    State state() const { return m_state; }
    HandoffIntent localIntent() const { return m_localIntent; }
    QString activeHandoffId() const;
    QString sourceEpoch() const { return m_sourceEpoch; }
    bool fenceHeld() const;
    QVector<HandoffCommand> takeCommands();

    void beginMove(const QString &sourceDevice,
                   const HandoffMember &sourceMember);
    void membershipJoined(const HandoffMember &localMember);
    void membershipFailed();
    void publishingConfirmed();
    void publishingFailed();
    void receive(const HandoffEnvelope &envelope);
    void trustChanged();
    void transportLost();
    void transportRestored();
    void completeDelivered();
    void tick();
    void userCancel();
    void userLeave();
    void resetForRestart();
    HandoffJoinAnywayPlan joinAnywayPlan() const;

private:
    qint64 now() const;
    bool trusted(const QString &deviceId) const;
    bool contextMatches(const HandoffEnvelope &envelope) const;
    bool basicValid(const HandoffEnvelope &envelope) const;
    bool matchingKey(const HandoffEnvelope &envelope) const;
    bool tombstoned(const HandoffEnvelope &envelope) const;
    void fail(State next, HandoffReason reason, bool stopPublication,
              bool sendCancel, bool leaveMembership, bool tombstone);
    void addTombstone();
    HandoffCommand makeSend(HandoffCommandType type, HandoffOp op,
                            HandoffReason reason = HandoffReason::None,
                            HandoffIntent intent = {}) const;
    void push(const HandoffCommand &command);

    HandoffTargetConfig m_config;
    HandoffTombstones m_ownedTombstones;
    HandoffTombstones *m_tombstones = nullptr;
    State m_state = State::Idle;
    std::optional<HandoffOperationKey> m_key;
    QString m_sourceEpoch;
    HandoffIntent m_localIntent;
    int m_completeRetransmissions = 0;
    bool m_completeDelivered = false;
    qint64 m_joinDeadlineMs = 0;
    qint64 m_readyDeadlineMs = 0;
    qint64 m_activationDeadlineMs = 0;
    QVector<HandoffCommand> m_commands;
};

} // namespace lightning::calls
