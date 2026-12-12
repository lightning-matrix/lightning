#include "media/SharedPlaybackController.h"

#include <QJsonDocument>
#include <QRandomGenerator>
#include <QTimer>
#include <QVariantList>


#include <chrono>
#include <cmath>
#include <limits>

namespace {
qint64 steadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool validUser(const QString &user)
{
    return !user.isEmpty() && user.toUtf8().size() <= 255;
}

bool unsignedFieldValue(const QVariant &value, quint64 *out)
{
    switch (value.typeId()) {
    case QMetaType::UChar:
    case QMetaType::UShort:
    case QMetaType::UInt:
    case QMetaType::ULongLong:
        *out = value.toULongLong();
        return true;
    case QMetaType::Char:
    case QMetaType::SChar:
    case QMetaType::Short:
    case QMetaType::Int:
    case QMetaType::LongLong: {
        const qint64 signedValue = value.toLongLong();
        if (signedValue < 0)
            return false;
        *out = quint64(signedValue);
        return true;
    }
    case QMetaType::Float:
    case QMetaType::Double: {
        const double doubleValue = value.toDouble();
        if (!std::isfinite(doubleValue) || doubleValue < 0
            || doubleValue > double(std::numeric_limits<qint64>::max())
            || std::floor(doubleValue) != doubleValue)
            return false;
        *out = quint64(doubleValue);
        return true;
    }
    default:
        return false;
    }
}

bool signedFieldValue(const QVariant &value, qint64 *out)
{
    switch (value.typeId()) {
    case QMetaType::Char:
    case QMetaType::SChar:
    case QMetaType::Short:
    case QMetaType::Int:
    case QMetaType::LongLong:
        *out = value.toLongLong();
        return true;
    case QMetaType::UChar:
    case QMetaType::UShort:
    case QMetaType::UInt: {
        const quint64 unsignedValue = value.toULongLong();
        if (unsignedValue > quint64(std::numeric_limits<qint64>::max()))
            return false;
        *out = qint64(unsignedValue);
        return true;
    }
    case QMetaType::ULongLong: {
        const quint64 unsignedValue = value.toULongLong();
        if (unsignedValue > quint64(std::numeric_limits<qint64>::max()))
            return false;
        *out = qint64(unsignedValue);
        return true;
    }
    case QMetaType::Float:
    case QMetaType::Double: {
        const double doubleValue = value.toDouble();
        if (!std::isfinite(doubleValue)
            || doubleValue < double(std::numeric_limits<qint64>::min())
            || doubleValue > double(std::numeric_limits<qint64>::max())
            || std::floor(doubleValue) != doubleValue)
            return false;
        *out = qint64(doubleValue);
        return true;
    }
    default:
        return false;
    }
}
} // namespace

bool SharedPlaybackController::Stamp::operator<(const Stamp &other) const
{
    if (clock != other.clock)
        return clock < other.clock;
    const int senderOrder = sender.compare(other.sender);
    if (senderOrder != 0)
        return senderOrder < 0;
    return controlId.compare(other.controlId) < 0;
}

bool SharedPlaybackController::Stamp::operator==(const Stamp &other) const
{
    return clock == other.clock && sender == other.sender
        && controlId == other.controlId;
}

SharedPlaybackController::SharedPlaybackController(QObject *parent)
    : QObject(parent)
{
    m_timer = new QTimer(this);
    m_timer->setInterval(1000);
    m_inboundGlobal = Bucket{kInboundGlobalBurst, -1};
    connect(m_timer, &QTimer::timeout, this, [this] { tick(now()); });
}

SharedPlaybackController::~SharedPlaybackController() = default;

bool SharedPlaybackController::timerActiveForTest() const
{
    return m_timer && m_timer->isActive();
}

QString SharedPlaybackController::stateName() const
{
    switch (m_state) {
    case State::Idle:
        return QStringLiteral("idle");
    case State::Loading:
        return QStringLiteral("loading");
    case State::JoinedPaused:
        return QStringLiteral("joined-paused");
    case State::Following:
        return QStringLiteral("following");
    case State::PausedLocally:
        return QStringLiteral("paused-locally");
    case State::Disconnected:
        return QStringLiteral("disconnected");
    case State::Ended:
        return QStringLiteral("ended");
    case State::Error:
        return QStringLiteral("error");
    }
    return QStringLiteral("idle");
}

QString SharedPlaybackController::pendingNonce() const
{
    return m_outstanding ? m_outstanding->nonce : QString();
}

QString SharedPlaybackController::controllerUserId() const
{
    const Control *winner = winningControl();
    return winner ? winner->stamp.sender : QString();
}

qint64 SharedPlaybackController::now() const
{
    return m_clock ? m_clock() : steadyNowMs();
}

bool SharedPlaybackController::isEnded() const
{
    return m_terminalEnded || m_ended;
}

void SharedPlaybackController::startTimer()
{
    if (!m_timer->isActive())
        m_timer->start();
}

void SharedPlaybackController::refreshState()
{
    State next = State::Idle;
    if (!m_sessionId.isEmpty()) {
        if (m_loading)
            next = State::Loading;
        else if (isEnded())
            next = State::Ended;
        else if (m_error)
            next = State::Error;
        else if (m_disconnected)
            next = State::Disconnected;
        else if (localWinnerPlaying())
            next = m_localPaused ? State::PausedLocally : State::Following;
        else if (!m_localControlId.isEmpty() && winningControl()
                 && winningControl()->stamp.sender == m_accountId
                 && winningControl()->stamp.controlId == m_localControlId
                 && !winningControl()->end)
            next = State::PausedLocally;
        else if (m_followArmed && m_leaseLive && m_remotePlaying
                 && !m_localPaused)
            next = State::Following;
        else if (m_followArmed && m_leaseLive)
            next = State::PausedLocally;
        else
            next = State::JoinedPaused;
    }
    if (next == m_state)
        return;
    m_state = next;
    if ((next == State::Ended || next == State::Error) && m_timer)
        m_timer->stop();
    Q_EMIT stateChanged();
}

void SharedPlaybackController::updatePlayback()
{
    const bool shouldPlay = m_state == State::Following && !isEnded()
        && !m_localPaused
        && (localWinnerPlaying()
            || (m_followArmed && m_leaseLive && m_remotePlaying));
    const qint64 at = now();
    if (shouldPlay && !m_playing) {
        m_playing = true;
        m_syncClock.setLocalPosition(m_positionMs, true, at);
        Q_EMIT playbackChanged();
        Q_EMIT startRequested(m_positionMs);
    } else if (!shouldPlay && m_playing) {
        m_playing = false;
        m_syncClock.setLocalPlaying(false, at);
        Q_EMIT playbackChanged();
        Q_EMIT pauseRequested();
    }
}

void SharedPlaybackController::revokeConsent()
{
    const bool wasArmed = m_followArmed;
    m_followArmed = false;
    m_localPaused = false;
    ++m_consentGeneration;
    const bool hadChallenge = m_outstanding.has_value();
    m_outstanding.reset();
    const bool hadLease = m_leaseLive;
    m_leaseLive = false;
    m_leaseUntil = 0;
    m_syncClock.reset();
    if (wasArmed || hadChallenge)
        Q_EMIT consentChanged();
    if (hadLease)
        Q_EMIT leaseChanged();
    Q_EMIT synchronizationChanged();
}

void SharedPlaybackController::clearLease()
{
    const bool hadLease = m_leaseLive;
    m_leaseLive = false;
    m_leaseUntil = 0;
    m_outstanding.reset();
    m_syncClock.reset();
    if (hadLease)
        Q_EMIT leaseChanged();
    Q_EMIT synchronizationChanged();
}

void SharedPlaybackController::clearSession()
{
    if (!m_sessionId.isEmpty() && m_viewGeneration != 0)
        Q_EMIT subscriptionReleased(m_viewGeneration);
    m_roomId.clear();
    m_sessionId.clear();
    m_sourceEventId.clear();
    m_sourceRevision.clear();
    m_maxDurationMs = 0;
    m_joinedAt = 0;
    m_loading = false;
    m_ended = false;
    m_terminalEnded = false;
    m_error = false;
    m_disconnected = false;
    m_localPaused = false;
    m_followArmed = false;
    m_leaseLive = false;
    m_leaseUntil = 0;
    m_remotePlaying = false;
    m_positionMs = 0;
    m_lastRequestAt = -1;
    m_bootstrapAttempts = 0;
    m_outstanding.reset();
    const bool hadController = winningControl() != nullptr;
    m_controls.clear();
    m_seen.clear();
    m_seenOrder.clear();
    m_usedNonces.clear();
    m_usedNonceOrder.clear();
    m_lastSampleSeq.reset();
    m_lastSampleEvent.clear();
    m_lastError.clear();
    m_viewGeneration = 0;
    m_maxObservedClock = 0;
    m_localControlId.clear();
    m_sampleSeq = 0;
    m_lastSampleAt = -1;
    m_lastHeartbeatAt = -1;
    clearChallenges();
    m_inboundBuckets.clear();
    m_inboundUsers.clear();
    m_inboundGlobal = Bucket{kInboundGlobalBurst, -1};
    m_droppedInbound = 0;
    m_syncClock = SharedPlaybackClock();
    if (m_timer)
        m_timer->stop();
    if (hadController)
        Q_EMIT controllerChanged();
}

quint64 SharedPlaybackController::join(const QString &roomId,
                                       const QString &sessionId,
                                       const QString &sourceEventId,
                                       const QString &sourceRevision,
                                       quint64 maxDurationMs)
{
    if (m_accountId.isEmpty() || !roomId.startsWith(QLatin1Char('!'))
        || !isEventId(sessionId) || !isEventId(sourceEventId)
        || !isLowerHex(sourceRevision, 64) || maxDurationMs == 0
        || maxDurationMs > quint64(kSessionMaxMs)) {
        return 0;
    }
    if (!m_sessionId.isEmpty()
        && (roomId != m_roomId || sessionId != m_sessionId
            || sourceEventId != m_sourceEventId
            || sourceRevision != m_sourceRevision)) {
        m_lastError = QStringLiteral("session-active");
        Q_EMIT stateChanged();
        return 0;
    }

    if (!m_sessionId.isEmpty()) {
        if (m_playing) {
            m_playing = false;
            Q_EMIT playbackChanged();
            Q_EMIT pauseRequested();
        }
        if (m_viewGeneration != 0)
            Q_EMIT subscriptionReleased(m_viewGeneration);
    }

    ++m_sessionGeneration;
    ++m_consentGeneration;
    m_roomId = roomId;
    m_sessionId = sessionId;
    m_sourceEventId = sourceEventId;
    m_sourceRevision = sourceRevision;
    m_maxDurationMs = maxDurationMs;
    m_joinedAt = now();
    m_sessionAccountGeneration = m_accountGeneration;
    m_loading = true;
    m_ended = false;
    m_terminalEnded = false;
    m_error = false;
    m_disconnected = false;
    m_localPaused = false;
    m_followArmed = false;
    m_leaseLive = false;
    m_leaseUntil = 0;
    m_remotePlaying = false;
    m_positionMs = 0;
    m_lastRequestAt = -1;
    m_bootstrapAttempts = 0;
    m_outstanding.reset();
    const bool hadController = winningControl() != nullptr;
    m_controls.clear();
    m_seen.clear();
    m_seenOrder.clear();
    m_usedNonces.clear();
    m_usedNonceOrder.clear();
    m_lastSampleSeq.reset();
    m_lastSampleEvent.clear();
    m_lastError.clear();
    m_viewGeneration = 0;
    m_maxObservedClock = 0;
    m_localControlId.clear();
    m_sampleSeq = 0;
    m_lastSampleAt = -1;
    m_lastHeartbeatAt = -1;
    clearChallenges();
    m_syncClock = SharedPlaybackClock();
    m_syncClock.setDurationMs(qint64(m_maxDurationMs));
    startTimer();
    if (hadController)
        Q_EMIT controllerChanged();
    Q_EMIT sessionChanged();
    Q_EMIT consentChanged();
    Q_EMIT leaseChanged();
    Q_EMIT subscriptionRequested(m_roomId, m_sessionId);
    refreshState();
    return m_sessionGeneration;
}

void SharedPlaybackController::sourceReady(quint64 joinGeneration)
{
    if (joinGeneration == 0 || joinGeneration != m_sessionGeneration
        || m_accountGeneration != m_sessionAccountGeneration || !m_loading) {
        return;
    }
    m_loading = false;
    expireDeadlines(now());
    refreshState();
}

void SharedPlaybackController::sourceFailed(quint64 joinGeneration,
                                            const QString &category)
{
    if (joinGeneration == 0 || joinGeneration != m_sessionGeneration
        || m_accountGeneration != m_sessionAccountGeneration
        || m_sessionId.isEmpty()) {
        return;
    }
    m_loading = false;
    m_error = true;
    m_lastError = category.isEmpty() ? QStringLiteral("source") : category;
    revokeConsent();
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::leave()
{
    if (m_sessionId.isEmpty())
        return;
    clearSession();
    ++m_sessionGeneration;
    ++m_consentGeneration;
    Q_EMIT sessionChanged();
    Q_EMIT consentChanged();
    Q_EMIT leaseChanged();
    refreshState();
    updatePlayback();
}

bool SharedPlaybackController::armFollow()
{
    expireDeadlines(now());
    if (m_sessionId.isEmpty() || m_loading || isEnded() || m_error
        || m_disconnected) {
        return false;
    }
    if (!m_syncClock.seekable()) {
        m_lastError = QStringLiteral("nonseekable");
        Q_EMIT synchronizationChanged();
        return false;
    }
    if (m_followArmed)
        return true;
    m_followArmed = true;
    ++m_consentGeneration;
    m_localPaused = false;
    m_outstanding.reset();
    m_leaseLive = false;
    m_leaseUntil = 0;
    m_bootstrapAttempts = 0;
    m_lastRequestAt = -1;
    m_syncClock.reset();
    Q_EMIT consentChanged();
    Q_EMIT leaseChanged();
    Q_EMIT synchronizationChanged();
    refreshState();
    issueRequest(now());
    return true;
}

void SharedPlaybackController::resync()
{
    expireDeadlines(now());
    if (!m_followArmed || m_sessionId.isEmpty() || m_loading || isEnded()
        || m_error || m_disconnected) {
        return;
    }
    m_outstanding.reset();
    m_leaseLive = false;
    m_leaseUntil = 0;
    m_bootstrapAttempts = 0;
    m_lastRequestAt = -1;
    m_syncClock.reset();
    Q_EMIT leaseChanged();
    Q_EMIT synchronizationChanged();
    refreshState();
    updatePlayback();
    issueRequest(now());
}

void SharedPlaybackController::pauseLocally()
{
    if (m_sessionId.isEmpty() || isEnded() || m_error)
        return;
    m_localPaused = true;
    refreshState();
    updatePlayback();
}

bool SharedPlaybackController::resumeFollowing()
{
    expireDeadlines(now());
    if (!m_followArmed || m_sessionId.isEmpty() || m_loading || isEnded()
        || m_error || m_disconnected) {
        return false;
    }
    m_localPaused = false;
    refreshState();
    updatePlayback();
    if (!m_leaseLive && !m_outstanding)
        issueRequest(now());
    return true;
}

bool SharedPlaybackController::publishPlay()
{
    if (m_sessionId.isEmpty() || m_loading || isEnded() || m_error
        || m_disconnected) {
        return false;
    }
    const bool wasPlaying = m_playing;
    const qint64 position =
        m_playing ? m_syncClock.interpolatedPositionMs(now()) : m_positionMs;
    if (!publishControl(position, true, false))
        return false;
    if (wasPlaying)
        m_syncClock.setLocalPosition(m_positionMs, true, now());
    return true;
}

bool SharedPlaybackController::publishPause()
{
    if (m_sessionId.isEmpty() || m_loading || isEnded() || m_error
        || m_disconnected) {
        return false;
    }
    const qint64 position =
        m_playing ? m_syncClock.interpolatedPositionMs(now()) : m_positionMs;
    return publishControl(position, false, false);
}

bool SharedPlaybackController::publishSeek(qint64 positionMs)
{
    if (m_sessionId.isEmpty() || m_loading || isEnded() || m_error
        || m_disconnected || positionMs < 0) {
        return false;
    }
    const Control *winner = winningControl();
    const bool playing = winner && !winner->end ? winner->playing : m_playing;
    const bool wasPlaying = m_playing;
    if (!publishControl(positionMs, playing, false))
        return false;
    if (wasPlaying && playing) {
        m_syncClock.setLocalPosition(m_positionMs, true, now());
        Q_EMIT seekRequested(m_positionMs);
    }
    return true;
}

bool SharedPlaybackController::publishEnd()
{
    if (m_sessionId.isEmpty() || m_loading || isEnded() || m_error
        || m_disconnected)
        return false;
    return publishControl(0, false, true);
}

bool SharedPlaybackController::publishControl(qint64 positionMs, bool playing,
                                              bool end)
{
    const quint64 clock = nextLocalClock();
    if (clock == 0) {
        m_lastError = QStringLiteral("clock-exhausted");
        Q_EMIT stateChanged();
        return false;
    }
    const QString controlId = randomHex32();
    const QString transactionId = randomHex32();
    const qint64 position = m_syncClock.clampPositionMs(positionMs);
    const qint64 at = now();
    m_maxObservedClock = clock;
    m_localControlId = controlId;
    m_localPaused = false;
    applyControl(Stamp{clock, m_accountId, controlId},
                 QStringLiteral("$local:") + transactionId, position, playing,
                 end, at);
    Q_EMIT controlPublished(m_roomId, m_sessionId, m_sourceRevision, clock,
                            controlId, position, playing, end, transactionId);
    return true;
}

bool SharedPlaybackController::localWinnerPlaying() const
{
    const Control *winner = winningControl();
    return winner && !winner->end && winner->playing && !isEnded()
        && !m_localControlId.isEmpty() && winner->stamp.sender == m_accountId
        && winner->stamp.controlId == m_localControlId;
}

quint64 SharedPlaybackController::nextLocalClock() const
{
    return m_maxObservedClock < 1'000'000 ? m_maxObservedClock + 1 : 0;
}

int SharedPlaybackController::pendingChallengeCount() const
{
    int count = 0;
    for (auto it = m_challenges.cbegin(); it != m_challenges.cend(); ++it)
        count += int(it->size());
    return count;
}

void SharedPlaybackController::handleCallStarted()
{
    if (m_sessionId.isEmpty() || isEnded() || m_error)
        return;
    revokeConsent();
    m_localPaused = true;
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::handleCallEnded()
{
    refreshState();
}

void SharedPlaybackController::handleDisconnected()
{
    if (m_sessionId.isEmpty() || isEnded() || m_error)
        return;
    m_disconnected = true;
    revokeConsent();
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::handleReconnected()
{
    if (!m_disconnected || m_sessionId.isEmpty() || isEnded() || m_error)
        return;
    m_disconnected = false;
    m_localPaused = true;
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::handleMembershipLost()
{
    if (m_sessionId.isEmpty())
        return;
    m_loading = false;
    m_terminalEnded = true;
    revokeConsent();
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::handleSessionInvalidated()
{
    if (m_sessionId.isEmpty())
        return;
    m_loading = false;
    m_terminalEnded = true;
    m_lastError = QStringLiteral("session-redacted");
    revokeConsent();
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::setAccount(const QString &userId,
                                          quint64 generation)
{
    if (userId == m_accountId && generation == m_accountGeneration)
        return;
    const bool hadSession = !m_sessionId.isEmpty();
    if (hadSession) {
        clearSession();
        ++m_sessionGeneration;
        ++m_consentGeneration;
    }
    m_accountId = userId;
    m_accountGeneration = generation;
    if (hadSession) {
        Q_EMIT sessionChanged();
        Q_EMIT consentChanged();
        Q_EMIT leaseChanged();
    }
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::setViewGeneration(quint64 generation)
{
    m_viewGeneration = generation;
}

bool SharedPlaybackController::admitInbound(const QString &senderId,
                                              qint64 nowMs)
{
    auto consume = [](Bucket &bucket, int burst, qint64 interval,
                      qint64 now) {
        if (now > bucket.updatedAt && interval > 0) {
            const qint64 gained = (now - bucket.updatedAt) / interval;
            if (gained > 0) {
                bucket.tokens = qMin(burst, bucket.tokens + int(gained));
                bucket.updatedAt += gained * interval;
            }
        }
        if (bucket.tokens <= 0)
            return false;
        --bucket.tokens;
        return true;
    };
    if (!consume(m_inboundGlobal, kInboundGlobalBurst,
                 kInboundGlobalRefillMs, nowMs)) {
        ++m_droppedInbound;
        return false;
    }
    auto it = m_inboundBuckets.find(senderId);
    if (it == m_inboundBuckets.end()) {
        if (m_inboundBuckets.size() >= kMaxInboundSenders
            && !m_inboundUsers.isEmpty()) {
            m_inboundBuckets.remove(m_inboundUsers.takeFirst());
        }
        it = m_inboundBuckets.insert(
            senderId, Bucket{kInboundBurst, nowMs});
        m_inboundUsers.append(senderId);
    }
    if (!consume(*it, kInboundBurst, kInboundRefillMs, nowMs)) {
        ++m_droppedInbound;
        return false;
    }
    return true;
}

bool SharedPlaybackController::admitChallenge(const QString &nonce,
                                              const QString &requester,
                                              qint64 nowMs)
{
    expireChallenges(nowMs);
    if (!isLowerHex(nonce, 32) || !validUser(requester))
        return false;
    QVariantMap encodedReply;
    encodedReply.insert(QStringLiteral("request_id"), nonce);
    encodedReply.insert(QStringLiteral("requester_user_id"), requester);
    if (serializedSize(encodedReply) > kMaxReplyBytes)
        return false;
    const QString requestKey = nonce + QLatin1Char(':') + requester;
    if (m_challengeNonces.contains(requestKey))
        return false;
    if (pendingChallengeCount() >= kMaxChallenges)
        return false;
    const int perUser = int(m_challenges.value(requester).size());
    if (perUser >= kMaxChallengesPerUser)
        return false;

    auto it = m_challengeBuckets.find(requester);
    if (it == m_challengeBuckets.end()) {
        if (m_challengeBuckets.size() >= kMaxChallengeBuckets
            && !m_challengeBucketUsers.isEmpty()) {
            m_challengeBuckets.remove(m_challengeBucketUsers.takeFirst());
        }
        it = m_challengeBuckets.insert(
            requester, Bucket{kMaxChallengesPerUser, nowMs});
        m_challengeBucketUsers.append(requester);
    }
    Bucket &bucket = *it;
    if (nowMs > bucket.updatedAt) {
        const qint64 gained = (nowMs - bucket.updatedAt) / 1'000;
        if (gained > 0) {
            bucket.tokens = qMin(kMaxChallengesPerUser,
                                 bucket.tokens + int(gained));
            bucket.updatedAt += gained * 1'000;
        }
    }
    if (bucket.tokens <= 0)
        return false;
    --bucket.tokens;

    if (!m_challenges.contains(requester))
        m_challengeUsers.append(requester);
    m_challenges[requester].append(Challenge{nonce, requester, nowMs});
    m_challengeNonces.insert(requestKey);
    m_challengeNonceOrder.append(requestKey);
    while (m_challengeNonceOrder.size() > kMaxChallengeNonces)
        m_challengeNonces.remove(m_challengeNonceOrder.takeFirst());
    return true;
}

void SharedPlaybackController::expireChallenges(qint64 nowMs)
{
    QStringList empty;
    for (auto it = m_challenges.begin(); it != m_challenges.end(); ++it) {
        QList<Challenge> &queue = it.value();
        while (!queue.isEmpty()
               && nowMs >= queue.first().receivedAt + kChallengeTtlMs) {
            queue.removeFirst();
        }
        if (queue.isEmpty())
            empty.append(it.key());
    }
    for (const QString &user : empty) {
        m_challenges.remove(user);
        m_challengeUsers.removeAll(user);
    }
    QStringList staleBuckets;
    for (auto it = m_challengeBuckets.cbegin();
         it != m_challengeBuckets.cend(); ++it) {
        if (nowMs - it->updatedAt >= kChallengeTtlMs)
            staleBuckets.append(it.key());
    }
    for (const QString &user : staleBuckets) {
        m_challengeBuckets.remove(user);
        m_challengeBucketUsers.removeAll(user);
    }
}

void SharedPlaybackController::clearChallenges()
{
    m_challenges.clear();
    m_challengeUsers.clear();
    m_roundRobinCursor = 0;
    m_challengeBuckets.clear();
    m_challengeBucketUsers.clear();
    m_challengeNonces.clear();
    m_challengeNonceOrder.clear();
}

QVariantList SharedPlaybackController::takeReplyBatch(qint64 nowMs,
                                                    const QVariantMap &base)
{
    expireChallenges(nowMs);
    QVariantList replies;
    if (m_challengeUsers.isEmpty())
        return replies;
    const QStringList users = m_challengeUsers;
    const int count = int(users.size());
    const int offset = m_roundRobinCursor % count;
    bool progressed = true;
    bool fits = true;
    while (fits && replies.size() < kMaxReplies && progressed) {
        progressed = false;
        for (int index = 0; index < count && replies.size() < kMaxReplies;
             ++index) {
            const QString &user = users.at((offset + index) % count);
            auto it = m_challenges.find(user);
            if (it == m_challenges.end() || it->isEmpty())
                continue;
            const Challenge &challenge = it->first();
            QVariantMap reply;
            reply.insert(QStringLiteral("request_id"), challenge.nonce);
            reply.insert(QStringLiteral("requester_user_id"),
                         challenge.requester);
            QVariantList candidate = replies;
            candidate.append(reply);
            QVariantMap probe = base;
            probe.insert(QStringLiteral("replies"), candidate);
            if (serializedSize(probe) > kMaxSampleBytes) {
                fits = false;
                break;
            }
            replies = candidate;
            it->removeFirst();
            progressed = true;
        }
    }
    for (auto it = m_challenges.begin(); it != m_challenges.end();) {
        if (it->isEmpty())
            it = m_challenges.erase(it);
        else
            ++it;
    }
    QStringList remaining;
    for (const QString &user : users) {
        if (m_challenges.contains(user))
            remaining.append(user);
    }
    m_challengeUsers = remaining;
    m_roundRobinCursor = m_challengeUsers.isEmpty()
        ? 0
        : (offset + 1) % int(m_challengeUsers.size());
    return replies;
}

void SharedPlaybackController::maybePublishSample(qint64 nowMs)
{
    const Control *winner = winningControl();
    if (!winner || winner->end || isEnded() || m_localControlId.isEmpty()
        || winner->stamp.sender != m_accountId
        || winner->stamp.controlId != m_localControlId) {
        return;
    }
    if (m_lastSampleAt >= 0
        && nowMs - m_lastSampleAt < kSampleIntervalMs) {
        return;
    }
    expireChallenges(nowMs);
    const bool heartbeatDue = winner->playing
        && (m_lastHeartbeatAt < 0
            || nowMs - m_lastHeartbeatAt >= kHeartbeatIntervalMs);
    const qint64 position = m_syncClock.clampPositionMs(
        m_playing ? m_syncClock.interpolatedPositionMs(nowMs) : m_positionMs);
    const quint64 sampleSeq = m_sampleSeq + 1;
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("sample"));
    content.insert(QStringLiteral("clock"), winner->stamp.clock);
    content.insert(QStringLiteral("control_id"), winner->stamp.controlId);
    content.insert(QStringLiteral("source_revision"), m_sourceRevision);
    content.insert(QStringLiteral("position_ms"), position);
    content.insert(QStringLiteral("sample_seq"), sampleSeq);
    content.insert(QStringLiteral("playing"), winner->playing);
    QVariantMap relation;
    relation.insert(QStringLiteral("rel_type"), QStringLiteral("m.reference"));
    relation.insert(QStringLiteral("event_id"), m_sessionId);
    content.insert(QStringLiteral("m.relates_to"), relation);
    if (serializedSize(content) > kMaxBaseSampleBytes)
        return;
    const QVariantList replies = takeReplyBatch(nowMs, content);
    if (replies.isEmpty() && !heartbeatDue)
        return;
    if (!replies.isEmpty())
        content.insert(QStringLiteral("replies"), replies);
    if (serializedSize(content) > kMaxSampleBytes)
        return;
    m_sampleSeq = sampleSeq;
    m_lastSampleAt = nowMs;
    m_lastHeartbeatAt = nowMs;
    Q_EMIT samplePublished(m_roomId, m_sessionId, m_sourceRevision,
                           winner->stamp.clock, winner->stamp.controlId,
                           m_sampleSeq, position, winner->playing, replies,
                           randomHex32());
}

int SharedPlaybackController::serializedSize(const QVariantMap &content)
{
    return int(QJsonDocument::fromVariant(content).toJson(
                   QJsonDocument::Compact).size());
}

bool SharedPlaybackController::issueRequest(qint64 nowMs)
{
    if (!m_followArmed || m_sessionId.isEmpty() || m_outstanding
        || (!m_leaseLive && m_bootstrapAttempts >= kMaxBootstrapAttempts)) {
        return false;
    }
    if (m_lastRequestAt >= 0
        && nowMs - m_lastRequestAt < kRequestIntervalMs) {
        return false;
    }
    const Control *winner = winningControl();
    if (!winner || winner->end)
        return false;
    Outstanding outstanding;
    outstanding.nonce = randomHex32();
    outstanding.stamp = winner->stamp;
    outstanding.account = m_accountId;
    outstanding.accountGeneration = m_accountGeneration;
    outstanding.consentGeneration = m_consentGeneration;
    outstanding.sentAt = nowMs;
    m_outstanding = outstanding;
    if (!m_leaseLive)
        ++m_bootstrapAttempts;
    m_lastRequestAt = nowMs;
    Q_EMIT consentChanged();
    Q_EMIT sampleRequested(m_roomId, m_sessionId, m_sourceRevision,
                           winner->stamp.clock, winner->stamp.controlId,
                           outstanding.nonce, randomHex32());
    return true;
}

void SharedPlaybackController::expireDeadlines(qint64 nowMs)
{
    if (m_sessionId.isEmpty())
        return;
    if (!m_loading && !isEnded() && m_joinedAt > 0
        && nowMs - m_joinedAt >= qint64(m_maxDurationMs)) {
        m_terminalEnded = true;
        revokeConsent();
        refreshState();
        updatePlayback();
        return;
    }
    if (m_leaseLive && nowMs >= m_leaseUntil) {
        revokeConsent();
        refreshState();
        updatePlayback();
        return;
    }
    if (m_outstanding
        && nowMs > m_outstanding->sentAt + kChallengeTimeoutMs) {
        m_outstanding.reset();
        Q_EMIT consentChanged();
    }
}

void SharedPlaybackController::tick(qint64 nowMs)
{
    expireDeadlines(nowMs);
    if (m_sessionId.isEmpty() || m_loading || isEnded() || m_error || m_disconnected)
        return;
    issueRequest(nowMs);
    if (m_leaseLive && m_playing)
        applyCorrection(nowMs);
    if (!isEnded())
        maybePublishSample(nowMs);
    if (m_leaseLive)
        Q_EMIT synchronizationChanged();
}

bool SharedPlaybackController::acceptReply(const QString &requestId,
                                           const QString &requester,
                                           const Stamp &stamp, bool fromHistory,
                                           qint64 nowMs, bool *renewed)
{
    if (m_outstanding && requestId == m_outstanding->nonce) {
        if (requester != m_accountId)
            return false;
        if (m_outstanding->account != m_accountId
            || m_outstanding->accountGeneration != m_accountGeneration) {
            return false;
        }
        if (m_outstanding->consentGeneration != m_consentGeneration
            || !m_followArmed) {
            return false;
        }
        if (!(m_outstanding->stamp == stamp))
            return false;
        if (fromHistory)
            return true;
        if (nowMs > m_outstanding->sentAt + kChallengeTimeoutMs) {
            m_outstanding.reset();
            return false;
        }
        noteUsedNonce(m_outstanding->nonce);
        m_outstanding.reset();
        m_leaseUntil = nowMs + kLeaseMs;
        m_leaseLive = true;
        m_bootstrapAttempts = 0;
        *renewed = true;
        Q_EMIT leaseChanged();
        Q_EMIT synchronizationChanged();
        return true;
    }
    // An earlier attempt from our account must not mask the current batch reply.
    return true;
}

void SharedPlaybackController::applySample(const QString &eventId,
                                           const QString &senderId,
                                           const QVariantMap &content,
                                           bool fromHistory, qint64 nowMs,
                                           std::optional<qint64> eventAgeMs)
{
    const Control *winner = winningControl();
    if (!winner || winner->end)
        return;
    Stamp stamp;
    if (!parseStamp(content, &stamp))
        return;
    stamp.sender = senderId;
    if (senderId != winner->stamp.sender || !(stamp == winner->stamp))
        return;
    if (m_leaseLive && nowMs >= m_leaseUntil) {
        revokeConsent();
        refreshState();
        updatePlayback();
        return;
    }

    const QVariantList replies = content.value(QStringLiteral("replies")).toList();
    if (replies.size() > kMaxReplies)
        return;
    bool renewed = false;
    for (const QVariant &entry : replies) {
        const QVariantMap reply = entry.toMap();
        const QVariant requestIdValue =
            reply.value(QStringLiteral("request_id"));
        const QVariant requesterValue =
            reply.value(QStringLiteral("requester_user_id"));
        if (requestIdValue.typeId() != QMetaType::QString
            || requesterValue.typeId() != QMetaType::QString)
            return;
        const QString requestId = requestIdValue.toString();
        const QString requester = requesterValue.toString();
        if (!isLowerHex(requestId, 32) || !validUser(requester))
            return;
        if (!acceptReply(requestId, requester, stamp, fromHistory, nowMs,
                         &renewed)) {
            return;
        }
        if (renewed)
            break;
    }

    if (renewed || m_leaseLive) {
        if (fromHistory) {
            refreshState();
            updatePlayback();
            return;
        }
        const quint64 seq = content.value(QStringLiteral("sample_seq")).toULongLong();
        bool apply = !m_lastSampleSeq.has_value() || seq > *m_lastSampleSeq;
        if (m_lastSampleSeq && seq == *m_lastSampleSeq) {
            apply = m_lastSampleEvent.isEmpty() || eventId < m_lastSampleEvent;
        }
        if (apply) {
            const qint64 position =
                content.value(QStringLiteral("position_ms")).toLongLong();
            const bool playing =
                content.value(QStringLiteral("playing")).toBool();
            m_syncClock.observe(position, playing, eventAgeMs, nowMs);
            const qint64 current =
                m_syncClock.interpolatedPositionMs(nowMs);
            if (current != m_positionMs) {
                m_positionMs = current;
                Q_EMIT positionChanged();
            }
            m_remotePlaying = playing;
            m_lastSampleSeq = seq;
            m_lastSampleEvent = eventId;
            applyCorrection(nowMs);
        }
    }
    refreshState();
    updatePlayback();
    applyCorrection(nowMs);
    Q_EMIT synchronizationChanged();
}

void SharedPlaybackController::applyControl(const Stamp &stamp,
                                            const QString &eventId,
                                            qint64 positionMs, bool playing,
                                            bool end, qint64 nowMs)
{
    const auto existing = m_controls.find(stamp);
    if (existing != m_controls.end() && existing->second.eventId <= eventId)
        return;
    m_maxObservedClock = qMax(m_maxObservedClock, stamp.clock);
    const Control *before = winningControl();
    const bool hadWinner = before != nullptr;
    const Stamp beforeStamp = hadWinner ? before->stamp : Stamp{};
    const QString beforeEvent = hadWinner ? before->eventId : QString{};

    m_controls[stamp] = Control{stamp, eventId, positionMs, playing, end};
    while (int(m_controls.size()) > kMaxCandidates)
        m_controls.erase(m_controls.begin());

    const Control *after = winningControl();
    const bool changed = !hadWinner || !(beforeStamp == after->stamp)
        || beforeEvent != after->eventId;
    if (m_loading) {
        while (int(m_controls.size()) > 1)
            m_controls.erase(m_controls.begin());
        after = winningControl();
    }
    if (!changed)
        return;
    Q_EMIT controllerChanged();

    clearLease();
    clearChallenges();
    m_lastSampleSeq.reset();
    m_lastSampleEvent.clear();
    m_sampleSeq = 0;
    m_lastHeartbeatAt = -1;
    m_positionMs = m_syncClock.clampPositionMs(after->positionMs);
    m_remotePlaying = after->playing;
    const bool local = !m_localControlId.isEmpty()
        && after->stamp.sender == m_accountId
        && after->stamp.controlId == m_localControlId;
    if (local && after->playing)
        m_lastHeartbeatAt = nowMs;

    if (m_loading) {
        while (int(m_controls.size()) > 1)
            m_controls.erase(m_controls.begin());
        after = winningControl();
        m_positionMs = m_syncClock.clampPositionMs(after->positionMs);
        m_remotePlaying = after->playing;
        m_ended = after->end;
        if (after->end) {
            m_loading = false;
            revokeConsent();
        }
        Q_EMIT positionChanged();
        refreshState();
        updatePlayback();
        return;
    }

    Q_EMIT positionChanged();
    m_ended = after->end;
    if (after->end) {
        revokeConsent();
        refreshState();
        updatePlayback();
        return;
    }
    startTimer();
    refreshState();
    updatePlayback();
    if (m_followArmed && !local) {
        m_bootstrapAttempts = 0;
        issueRequest(nowMs);
    }
}

void SharedPlaybackController::handlePlaybackEvent(
    const QString &roomId, const QString &sessionId, const QString &eventId,
    const QString &senderId, const QVariantMap &content, bool encrypted,
    bool fromHistory, quint64 viewGeneration,
    std::optional<qint64> eventAgeMs)
{
    Q_UNUSED(encrypted)
    if (viewGeneration != m_viewGeneration)
        return;
    if (m_sessionId.isEmpty() || roomId != m_roomId
        || sessionId != m_sessionId
        || m_accountGeneration != m_sessionAccountGeneration) {
        return;
    }
    if (!isEventId(eventId) || !validUser(senderId))
        return;
    quint64 version = 0;
    if (!unsignedFieldValue(content.value(QStringLiteral("v")), &version)
        || version != 1)
        return;
    if (content.value(QStringLiteral("source_revision")).toString()
        != m_sourceRevision) {
        return;
    }
    const QVariantMap relation =
        content.value(QStringLiteral("m.relates_to")).toMap();
    if (relation.value(QStringLiteral("rel_type")).toString()
            != QStringLiteral("m.reference")
        || relation.value(QStringLiteral("event_id")).toString()
            != m_sessionId)
        return;
    const QString kind = content.value(QStringLiteral("kind")).toString();
    if (kind != QLatin1String("control") && kind != QLatin1String("sample")
        && kind != QLatin1String("end")
        && kind != QLatin1String("request_sample")) {
        return;
    }
    Stamp stamp;
    if (!parseStamp(content, &stamp))
        return;
    stamp.sender = senderId;
    const qint64 nowMs = now();
    if (!admitInbound(senderId, nowMs))
        return;
    if (!seenEvent(eventId))
        return;
    expireDeadlines(nowMs);
    if (m_terminalEnded || m_error)
        return;
    m_maxObservedClock = qMax(m_maxObservedClock, stamp.clock);
    if (kind == QLatin1String("control")) {
        quint64 rate = 0;
        if (!unsignedFieldValue(content.value(QStringLiteral("rate_milli")), &rate)
            || rate != 1000)
            return;
        const QVariant playing = content.value(QStringLiteral("playing"));
        if (!playing.isValid() || playing.typeId() != QMetaType::Bool)
            return;
        qint64 position = 0;
        if (!signedFieldValue(content.value(QStringLiteral("position_ms")),
                              &position)
            || position < 0 || position > qint64(kSessionMaxMs))
            return;
        applyControl(stamp, eventId, position, playing.toBool(), false, nowMs);
    } else if (kind == QLatin1String("end")) {
        applyControl(stamp, eventId, 0, false, true, nowMs);
    } else if (kind == QLatin1String("sample")) {
        quint64 seq = 0;
        qint64 position = 0;
        const QVariant playing = content.value(QStringLiteral("playing"));
        if (!unsignedFieldValue(content.value(QStringLiteral("sample_seq")),
                                &seq)
            || !signedFieldValue(content.value(QStringLiteral("position_ms")),
                                 &position)
            || position < 0 || position > qint64(kSessionMaxMs)
            || !playing.isValid() || playing.typeId() != QMetaType::Bool)
            return;
        applySample(eventId, senderId, content, fromHistory, nowMs,
                    eventAgeMs);
    } else if (kind == QLatin1String("request_sample")) {
        const Control *winner = winningControl();
        if (!winner || winner->end || m_localControlId.isEmpty()
            || winner->stamp.sender != m_accountId
            || winner->stamp.controlId != m_localControlId) {
            return;
        }
        if (stamp.clock != winner->stamp.clock
            || stamp.controlId != winner->stamp.controlId) {
            return;
        }
        const QVariant nonce =
            content.value(QStringLiteral("nonce"));
        if (nonce.typeId() != QMetaType::QString)
            return;
        admitChallenge(nonce.toString(), senderId, nowMs);
    }
}

void SharedPlaybackController::applyCorrection(qint64 nowMs)
{
    if (!m_leaseLive || !m_playing)
        return;
    const std::optional<qint64> target = m_syncClock.correctionTarget(nowMs);
    if (!target) {
        const qint64 position = m_syncClock.interpolatedPositionMs(nowMs);
        if (position != m_positionMs) {
            m_positionMs = position;
            Q_EMIT positionChanged();
        }
        return;
    }
    m_syncClock.noteCorrection(*target, nowMs);
    if (*target != m_positionMs) {
        m_positionMs = *target;
        Q_EMIT positionChanged();
    }
    Q_EMIT seekRequested(*target);
}

void SharedPlaybackController::setSourceDuration(qint64 durationMs)
{
    const qint64 at = now();
    const qint64 before = m_positionMs;
    const qint64 cap = m_maxDurationMs > 0
        ? qint64(m_maxDurationMs)
        : SharedPlaybackClock::kMaxPositionMs;
    m_syncClock.setDurationMs(durationMs > 0 ? qMin(durationMs, cap) : cap);
    const qint64 clamped = m_syncClock.clampPositionMs(before);
    if (clamped != before) {
        m_positionMs = clamped;
        if (m_playing) {
            m_syncClock.noteCorrection(clamped, at);
            Q_EMIT seekRequested(clamped);
        } else {
            m_syncClock.setLocalPosition(clamped, false, at);
        }
        Q_EMIT positionChanged();
    }
    applyCorrection(at);
    Q_EMIT synchronizationChanged();
}

void SharedPlaybackController::setSourceSeekable(bool seekable)
{
    if (seekable == m_syncClock.seekable())
        return;
    m_syncClock.setSeekable(seekable);
    if (!seekable && (m_followArmed || m_leaseLive)) {
        m_lastError = QStringLiteral("nonseekable");
        revokeConsent();
        refreshState();
        updatePlayback();
    }
    Q_EMIT synchronizationChanged();
}

void SharedPlaybackController::reportSeekResult(bool ok)
{
    m_syncClock.noteCorrectionResult(ok);
    if (!ok && m_syncClock.followingStopped()) {
        m_lastError = QStringLiteral("synchronization-failed");
        revokeConsent();
        refreshState();
        updatePlayback();
    }
    Q_EMIT synchronizationChanged();
}

qint64 SharedPlaybackController::synchronizationUncertaintyMs() const
{
    return m_syncClock.uncertaintyMs(now());
}

bool SharedPlaybackController::parseStamp(const QVariantMap &content,
                                          Stamp *stamp) const
{
    quint64 clock = 0;
    const QVariant controlIdValue =
        content.value(QStringLiteral("control_id"));
    if (!unsignedFieldValue(content.value(QStringLiteral("clock")), &clock)
        || controlIdValue.typeId() != QMetaType::QString)
        return false;
    const QString controlId = controlIdValue.toString();
    if (clock == 0 || clock > 1'000'000 || !isLowerHex(controlId, 32))
        return false;
    stamp->clock = clock;
    stamp->controlId = controlId;
    return true;
}

bool SharedPlaybackController::seenEvent(const QString &eventId)
{
    if (m_seen.contains(eventId))
        return false;
    m_seen.insert(eventId);
    m_seenOrder.append(eventId);
    while (m_seenOrder.size() > kMaxSeenEvents) {
        const QString oldest = m_seenOrder.takeFirst();
        m_seen.remove(oldest);
    }
    return true;
}

void SharedPlaybackController::noteUsedNonce(const QString &nonce)
{
    if (nonce.isEmpty() || m_usedNonces.contains(nonce))
        return;
    m_usedNonces.insert(nonce);
    m_usedNonceOrder.append(nonce);
    while (m_usedNonceOrder.size() > kMaxUsedNonces)
        m_usedNonces.remove(m_usedNonceOrder.takeFirst());
}

const SharedPlaybackController::Control *
SharedPlaybackController::winningControl() const
{
    if (m_controls.empty())
        return nullptr;
    return &m_controls.rbegin()->second;
}

QString SharedPlaybackController::randomHex32()
{
    const quint64 first = QRandomGenerator::system()->generate64();
    const quint64 second = QRandomGenerator::system()->generate64();
    return QString::number(first, 16).rightJustified(16, QLatin1Char('0'))
        + QString::number(second, 16).rightJustified(16, QLatin1Char('0'));
}

bool SharedPlaybackController::isLowerHex(const QString &value, int length)
{
    if (value.size() != length)
        return false;
    for (const QChar ch : value) {
        const ushort code = ch.unicode();
        if (!((code >= '0' && code <= '9') || (code >= 'a' && code <= 'f')))
            return false;
    }
    return true;
}

bool SharedPlaybackController::isEventId(const QString &value)
{
    return value.size() > 1 && value.startsWith(QLatin1Char('$'))
        && value.toUtf8().size() <= 255;
}

void SharedPlaybackController::setMonotonicClockForTest(
    std::function<qint64()> clock)
{
    m_clock = std::move(clock);
}
