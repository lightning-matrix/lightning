#include "media/SharedPlaybackController.h"

#include <QRandomGenerator>
#include <QTimer>
#include <QVariantList>

#include <chrono>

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
    connect(m_timer, &QTimer::timeout, this, [this] { tick(now()); });
}

SharedPlaybackController::~SharedPlaybackController() = default;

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

qint64 SharedPlaybackController::now() const
{
    return m_clock ? m_clock() : steadyNowMs();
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
        else if (m_ended)
            next = State::Ended;
        else if (m_error)
            next = State::Error;
        else if (m_disconnected)
            next = State::Disconnected;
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
    Q_EMIT stateChanged();
}

void SharedPlaybackController::updatePlayback()
{
    const bool shouldPlay = m_state == State::Following && m_followArmed
        && m_leaseLive && m_remotePlaying && !m_localPaused && !m_ended;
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
    m_controls.clear();
    m_seen.clear();
    m_seenOrder.clear();
    m_usedNonces.clear();
    m_usedNonceOrder.clear();
    m_lastSampleSeq.reset();
    m_lastSampleEvent.clear();
    m_lastError.clear();
    m_viewGeneration = 0;
    m_syncClock = SharedPlaybackClock();
    if (m_timer)
        m_timer->stop();
}

quint64 SharedPlaybackController::join(const QString &roomId,
                                       const QString &sessionId,
                                       const QString &sourceEventId,
                                       const QString &sourceRevision,
                                       quint64 maxDurationMs)
{
    if (!roomId.startsWith(QLatin1Char('!')) || !isEventId(sessionId)
        || !isEventId(sourceEventId) || !isLowerHex(sourceRevision, 64)
        || maxDurationMs == 0 || maxDurationMs > quint64(kSessionMaxMs)) {
        return 0;
    }
    if (!m_sessionId.isEmpty()
        && (roomId != m_roomId || sessionId != m_sessionId)) {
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
    m_loading = true;
    m_ended = false;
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
    m_controls.clear();
    m_seen.clear();
    m_seenOrder.clear();
    m_usedNonces.clear();
    m_usedNonceOrder.clear();
    m_lastSampleSeq.reset();
    m_lastSampleEvent.clear();
    m_lastError.clear();
    m_viewGeneration = 0;
    m_syncClock = SharedPlaybackClock();
    m_syncClock.setDurationMs(qint64(m_maxDurationMs));
    startTimer();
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
        || !m_loading) {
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
    if (m_sessionId.isEmpty() || m_loading || m_ended || m_error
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
    if (!m_followArmed || m_sessionId.isEmpty() || m_loading || m_ended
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
    if (m_sessionId.isEmpty() || m_ended || m_error)
        return;
    m_localPaused = true;
    refreshState();
    updatePlayback();
}

bool SharedPlaybackController::resumeFollowing()
{
    expireDeadlines(now());
    if (!m_followArmed || m_sessionId.isEmpty() || m_loading || m_ended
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

void SharedPlaybackController::handleCallStarted()
{
    if (m_sessionId.isEmpty() || m_ended || m_error)
        return;
    revokeConsent();
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::handleCallEnded()
{
    refreshState();
}

void SharedPlaybackController::handleDisconnected()
{
    if (m_sessionId.isEmpty() || m_ended || m_error)
        return;
    m_disconnected = true;
    revokeConsent();
    refreshState();
    updatePlayback();
}

void SharedPlaybackController::handleReconnected()
{
    if (m_sessionId.isEmpty() || m_ended || m_error)
        return;
    m_disconnected = false;
    refreshState();
}

void SharedPlaybackController::handleMembershipLost()
{
    if (m_sessionId.isEmpty())
        return;
    m_ended = true;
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
    if (!m_loading && !m_ended && m_joinedAt > 0
        && nowMs - m_joinedAt >= qint64(m_maxDurationMs)) {
        m_ended = true;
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
    if (m_sessionId.isEmpty() || m_loading || m_ended || m_error || m_disconnected)
        return;
    issueRequest(nowMs);
    if (m_leaseLive && m_playing)
        applyCorrection(nowMs);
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
    return !(requester == m_accountId);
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
        const QString requestId = reply.value(QStringLiteral("request_id")).toString();
        const QString requester =
            reply.value(QStringLiteral("requester_user_id")).toString();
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
    if (!changed)
        return;

    clearLease();
    m_lastSampleSeq.reset();
    m_lastSampleEvent.clear();
    m_positionMs = m_syncClock.clampPositionMs(after->positionMs);
    m_remotePlaying = after->playing;
    Q_EMIT positionChanged();
    if (after->end) {
        m_ended = true;
        revokeConsent();
        refreshState();
        updatePlayback();
        return;
    }
    refreshState();
    updatePlayback();
    if (m_followArmed) {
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
        || sessionId != m_sessionId) {
        return;
    }
    if (!isEventId(eventId) || senderId.isEmpty())
        return;
    if (content.value(QStringLiteral("v")).toULongLong() != 1)
        return;
    if (content.value(QStringLiteral("source_revision")).toString()
        != m_sourceRevision) {
        return;
    }
    const QVariantMap relation =
        content.value(QStringLiteral("m.relates_to")).toMap();
    if (relation.value(QStringLiteral("event_id")).toString() != m_sessionId)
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
    if (!seenEvent(eventId))
        return;
    const qint64 nowMs = now();
    expireDeadlines(nowMs);
    if (m_ended || m_error)
        return;
    if (kind == QLatin1String("control")) {
        if (content.value(QStringLiteral("rate_milli")).toULongLong() != 1000)
            return;
        const QVariant playing = content.value(QStringLiteral("playing"));
        if (!playing.isValid() || playing.typeId() != QMetaType::Bool)
            return;
        const qint64 position =
            content.value(QStringLiteral("position_ms")).toLongLong();
        if (position < 0 || position > qint64(kSessionMaxMs))
            return;
        applyControl(stamp, eventId, position, playing.toBool(), false, nowMs);
    } else if (kind == QLatin1String("end")) {
        applyControl(stamp, eventId, 0, false, true, nowMs);
    } else if (kind == QLatin1String("sample")) {
        if (!content.value(QStringLiteral("sample_seq")).isValid())
            return;
        applySample(eventId, senderId, content, fromHistory, nowMs,
                    eventAgeMs);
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
    const quint64 clock = content.value(QStringLiteral("clock")).toULongLong();
    const QString controlId =
        content.value(QStringLiteral("control_id")).toString();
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
