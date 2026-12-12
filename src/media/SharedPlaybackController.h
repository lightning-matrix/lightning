#pragma once

#include "media/SharedPlaybackClock.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <functional>
#include <map>
#include <optional>

class QTimer;

// One account-owned shared-playback join. This owns the explicit Join and
// Follow consent, the nonce-bound freshness challenge and the monotonic
// lease; media loading and the player belong to the caller.
class SharedPlaybackController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString stateName READ stateName NOTIFY stateChanged)
    Q_PROPERTY(QString roomId READ roomId NOTIFY sessionChanged)
    Q_PROPERTY(QString sessionId READ sessionId NOTIFY sessionChanged)
    Q_PROPERTY(QString sourceEventId READ sourceEventId NOTIFY sessionChanged)
    Q_PROPERTY(QString sourceRevision READ sourceRevision NOTIFY sessionChanged)
    Q_PROPERTY(QString accountId READ accountId NOTIFY sessionChanged)
    Q_PROPERTY(bool followArmed READ followArmed NOTIFY consentChanged)
    Q_PROPERTY(bool leaseLive READ leaseLive NOTIFY leaseChanged)
    Q_PROPERTY(qint64 synchronizationUncertaintyMs READ synchronizationUncertaintyMs NOTIFY synchronizationChanged)
    Q_PROPERTY(bool sourceSeekable READ sourceSeekable NOTIFY synchronizationChanged)
    Q_PROPERTY(bool disconnected READ disconnected NOTIFY stateChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY playbackChanged)
    Q_PROPERTY(qint64 positionMs READ positionMs NOTIFY positionChanged)
    Q_PROPERTY(int bootstrapAttempts READ bootstrapAttempts NOTIFY consentChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY stateChanged)
    Q_PROPERTY(QString controllerUserId READ controllerUserId
               NOTIFY controllerChanged)

public:
    enum State {
        Idle,
        Loading,
        JoinedPaused,
        Following,
        PausedLocally,
        Disconnected,
        Ended,
        Error,
    };
    Q_ENUM(State)

    static constexpr qint64 kChallengeTimeoutMs = 10'000;
    static constexpr qint64 kLeaseMs = 20'000;
    static constexpr qint64 kRequestIntervalMs = 5'000;
    static constexpr qint64 kSessionMaxMs = 4 * 60 * 60 * 1000;
    static constexpr int kMaxBootstrapAttempts = 3;
    static constexpr int kMaxCandidates = 64;
    static constexpr int kMaxSeenEvents = 4096;
    static constexpr int kMaxReplies = 8;
    static constexpr int kMaxUsedNonces = 128;
    static constexpr int kMaxChallenges = 32;
    static constexpr int kMaxChallengesPerUser = 4;
    static constexpr int kMaxChallengeNonces = 256;
    static constexpr int kMaxChallengeBuckets = 64;
    static constexpr qint64 kChallengeTtlMs = 10'000;
    static constexpr qint64 kSampleIntervalMs = 1'000;
    static constexpr qint64 kHeartbeatIntervalMs = 5'000;
    static constexpr int kMaxBaseSampleBytes = 1024;
    static constexpr int kMaxReplyBytes = 352;
    static constexpr int kMaxSampleBytes = 4096;
    static constexpr int kMaxInboundSenders = 64;
    static constexpr int kInboundBurst = 16;
    static constexpr qint64 kInboundRefillMs = 250;
    static constexpr int kInboundGlobalBurst = 64;
    static constexpr qint64 kInboundGlobalRefillMs = 125;

    explicit SharedPlaybackController(QObject *parent = nullptr);
    ~SharedPlaybackController() override;

    State state() const { return m_state; }
    QString stateName() const;
    QString roomId() const { return m_roomId; }
    QString sessionId() const { return m_sessionId; }
    QString sourceEventId() const { return m_sourceEventId; }
    QString sourceRevision() const { return m_sourceRevision; }
    QString accountId() const { return m_accountId; }
    bool followArmed() const { return m_followArmed; }
    bool leaseLive() const { return m_leaseLive; }
    qint64 synchronizationUncertaintyMs() const;
    bool sourceSeekable() const { return m_syncClock.seekable(); }
    bool disconnected() const { return m_disconnected; }
    bool playing() const { return m_playing; }
    qint64 positionMs() const { return m_positionMs; }
    int bootstrapAttempts() const { return m_bootstrapAttempts; }
    QString lastError() const { return m_lastError; }
    QString controllerUserId() const;
    QString pendingNonce() const;
    quint64 viewGeneration() const { return m_viewGeneration; }
    quint64 sessionGeneration() const { return m_sessionGeneration; }
    QString localControlId() const { return m_localControlId; }
    quint64 nextLocalClock() const;
    int pendingChallengeCount() const;
    int candidateCount() const { return int(m_controls.size()); }
    int seenEventCount() const { return int(m_seen.size()); }
    int droppedInboundCount() const { return m_droppedInbound; }

    // Starts a paused join and returns its load generation, or 0 when the
    // arguments are invalid or another session is still active.
    Q_INVOKABLE quint64 join(const QString &roomId, const QString &sessionId,
                             const QString &sourceEventId,
                             const QString &sourceRevision,
                             quint64 maxDurationMs);
    void sourceReady(quint64 joinGeneration);
    void sourceFailed(quint64 joinGeneration, const QString &category);
    Q_INVOKABLE void setSourceDuration(qint64 durationMs);
    Q_INVOKABLE void setSourceSeekable(bool seekable);
    void reportSeekResult(bool ok);
    Q_INVOKABLE void leave();
    Q_INVOKABLE bool armFollow();
    Q_INVOKABLE void resync();
    Q_INVOKABLE void pauseLocally();
    Q_INVOKABLE bool resumeFollowing();
    Q_INVOKABLE bool publishPlay();
    Q_INVOKABLE bool publishPause();
    Q_INVOKABLE bool publishSeek(qint64 positionMs);
    Q_INVOKABLE bool publishEnd();

    void handleCallStarted();
    void handleCallEnded();
    void handleDisconnected();
    void handleReconnected();
    void handleMembershipLost();
    void handleSessionInvalidated();
    void setAccount(const QString &userId, quint64 generation);
    void setViewGeneration(quint64 generation);
    void handlePlaybackEvent(const QString &roomId, const QString &sessionId,
                             const QString &eventId, const QString &senderId,
                             const QVariantMap &content, bool encrypted,
                             bool fromHistory, quint64 viewGeneration,
                             std::optional<qint64> eventAgeMs = std::nullopt);

    // Test seam: production uses steady_clock milliseconds.
    void setMonotonicClockForTest(std::function<qint64()> clock);
    bool timerActiveForTest() const;
    void tick(qint64 nowMs);

Q_SIGNALS:
    void stateChanged();
    void sessionChanged();
    void consentChanged();
    void leaseChanged();
    void synchronizationChanged();
    void playbackChanged();
    void positionChanged();
    void controllerChanged();
    void startRequested(qint64 positionMs);
    void pauseRequested();
    void seekRequested(qint64 positionMs);
    void subscriptionRequested(const QString &roomId,
                               const QString &sessionId);
    void subscriptionReleased(quint64 viewGeneration);
    void sampleRequested(const QString &roomId, const QString &sessionId,
                         const QString &sourceRevision, quint64 clock,
                         const QString &controlId, const QString &nonce,
                         const QString &transactionId);
    void controlPublished(const QString &roomId, const QString &sessionId,
                          const QString &sourceRevision, quint64 clock,
                          const QString &controlId, qint64 positionMs,
                          bool playing, bool end,
                          const QString &transactionId);
    void samplePublished(const QString &roomId, const QString &sessionId,
                         const QString &sourceRevision, quint64 clock,
                         const QString &controlId, quint64 sampleSeq,
                         qint64 positionMs, bool playing,
                         const QVariantList &replies,
                         const QString &transactionId);

private:
    struct Stamp {
        quint64 clock = 0;
        QString sender;
        QString controlId;
        bool operator<(const Stamp &other) const;
        bool operator==(const Stamp &other) const;
    };
    struct Control {
        Stamp stamp;
        QString eventId;
        qint64 positionMs = 0;
        bool playing = false;
        bool end = false;
    };
    struct Outstanding {
        QString nonce;
        Stamp stamp;
        QString account;
        quint64 accountGeneration = 0;
        quint64 consentGeneration = 0;
        qint64 sentAt = 0;
    };
    struct Challenge {
        QString nonce;
        QString requester;
        qint64 receivedAt = 0;
    };
    struct Bucket {
        int tokens = 0;
        qint64 updatedAt = 0;
    };

    qint64 now() const;
    bool isEnded() const;
    void startTimer();
    void refreshState();
    void updatePlayback();
    void expireDeadlines(qint64 nowMs);
    void revokeConsent();
    void clearSession();
    void clearLease();
    bool issueRequest(qint64 nowMs);
    bool acceptReply(const QString &requestId, const QString &requester,
                     const Stamp &stamp, bool fromHistory, qint64 nowMs,
                     bool *renewed);
    bool parseStamp(const QVariantMap &content, Stamp *stamp) const;
    bool seenEvent(const QString &eventId);
    void noteUsedNonce(const QString &nonce);
    const Control *winningControl() const;
    void applyControl(const Stamp &stamp, const QString &eventId,
                      qint64 positionMs, bool playing, bool end, qint64 nowMs);
    void applySample(const QString &eventId, const QString &senderId,
                     const QVariantMap &content, bool fromHistory, qint64 nowMs,
                     std::optional<qint64> eventAgeMs);
    void applyCorrection(qint64 nowMs);
    bool publishControl(qint64 positionMs, bool playing, bool end);
    bool localWinnerPlaying() const;
    bool admitChallenge(const QString &nonce, const QString &requester,
                        qint64 nowMs);
    void expireChallenges(qint64 nowMs);
    void clearChallenges();
    QVariantList takeReplyBatch(qint64 nowMs, const QVariantMap &base);
    void maybePublishSample(qint64 nowMs);
    bool admitInbound(const QString &senderId, qint64 nowMs);
    static int serializedSize(const QVariantMap &content);
    static QString randomHex32();
    static bool isLowerHex(const QString &value, int length);
    static bool isEventId(const QString &value);

    State m_state = State::Idle;
    QString m_roomId;
    QString m_sessionId;
    QString m_sourceEventId;
    QString m_sourceRevision;
    QString m_accountId;
    quint64 m_accountGeneration = 0;
    quint64 m_sessionAccountGeneration = 0;
    quint64 m_viewGeneration = 0;
    quint64 m_sessionGeneration = 0;
    quint64 m_consentGeneration = 0;
    quint64 m_maxDurationMs = 0;
    qint64 m_joinedAt = 0;
    bool m_loading = false;
    bool m_ended = false;
    bool m_terminalEnded = false;
    bool m_error = false;
    bool m_disconnected = false;
    bool m_localPaused = false;
    bool m_followArmed = false;
    bool m_leaseLive = false;
    bool m_playing = false;
    bool m_remotePlaying = false;
    qint64 m_leaseUntil = 0;
    qint64 m_lastRequestAt = -1;
    int m_bootstrapAttempts = 0;
    qint64 m_positionMs = 0;
    std::optional<quint64> m_lastSampleSeq;
    QString m_lastSampleEvent;
    QString m_lastError;
    std::optional<Outstanding> m_outstanding;
    std::map<Stamp, Control> m_controls;
    QSet<QString> m_seen;
    QStringList m_seenOrder;
    QSet<QString> m_usedNonces;
    QStringList m_usedNonceOrder;
    quint64 m_maxObservedClock = 0;
    QString m_localControlId;
    quint64 m_sampleSeq = 0;
    qint64 m_lastSampleAt = -1;
    qint64 m_lastHeartbeatAt = -1;
    QHash<QString, QList<Challenge>> m_challenges;
    QStringList m_challengeUsers;
    int m_roundRobinCursor = 0;
    QHash<QString, Bucket> m_challengeBuckets;
    QStringList m_challengeBucketUsers;
    QSet<QString> m_challengeNonces;
    QStringList m_challengeNonceOrder;
    QHash<QString, Bucket> m_inboundBuckets;
    QStringList m_inboundUsers;
    Bucket m_inboundGlobal;
    int m_droppedInbound = 0;
    SharedPlaybackClock m_syncClock;
    std::function<qint64()> m_clock;
    QTimer *m_timer = nullptr;
};
