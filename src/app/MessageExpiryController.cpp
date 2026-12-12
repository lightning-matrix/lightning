#include "app/MessageExpiryController.h"

#include "app/MessageExpiryPolicy.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"

#include <QDateTime>
#include <QFileInfo>
#include <QUuid>

#include <algorithm>
#include <limits>
#include <utility>

namespace {

qint64 backoffForAttempt(int attempts)
{
    static const qint64 kBackoff[] = { 30'000, 2 * 60'000, 10 * 60'000,
                                       60 * 60'000, 60 * 60'000 };
    const int index = std::clamp(attempts - 1, 0, 4);
    return kBackoff[index];
}

bool transientCategory(const QString &category)
{
    static const QStringList kTransient{
        QStringLiteral("network"),      QStringLiteral("timeout"),
        QStringLiteral("server_error"), QStringLiteral("overloaded"),
        QStringLiteral("unknown"),
    };
    return kTransient.contains(category);
}

QString stateName(ExpiryJob::State state)
{
    switch (state) {
    case ExpiryJob::State::Scheduled:
        return QStringLiteral("scheduled");
    case ExpiryJob::State::WaitingAccount:
        return QStringLiteral("waitingAccount");
    case ExpiryJob::State::WaitingConnection:
        return QStringLiteral("waitingConnection");
    case ExpiryJob::State::Requesting:
        return QStringLiteral("requesting");
    case ExpiryJob::State::RetryWait:
        return QStringLiteral("retryWait");
    case ExpiryJob::State::Confirmed:
        return QStringLiteral("confirmed");
    case ExpiryJob::State::Failed:
        return QStringLiteral("failed");
    case ExpiryJob::State::Cancelled:
        return QStringLiteral("cancelled");
    case ExpiryJob::State::OutcomeUnknown:
        return QStringLiteral("outcomeUnknown");
    }
    return QStringLiteral("unknown");
}

bool closableQueueState(ExpiryJob::State state)
{
    return state == ExpiryJob::State::Scheduled
        || state == ExpiryJob::State::WaitingAccount
        || state == ExpiryJob::State::WaitingConnection;
}

} // namespace

MessageExpiryController::MessageExpiryController(QObject *parent)
    : QObject(parent)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        ++m_timerWakeCount;
        processDue();
    });
    m_dispatchTimer.setSingleShot(true);
    connect(&m_dispatchTimer, &QTimer::timeout, this,
            &MessageExpiryController::onDispatchTimeout);
    connect(&m_wake,
            &lightning::accounts::SessionScheduler::resumeDetected, this,
            &MessageExpiryController::recheck);
}

MessageExpiryController::~MessageExpiryController() = default;

void MessageExpiryController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    if (m_client) {
        connect(m_client, &MatrixClient::connectionStateChanged, this,
                &MessageExpiryController::onConnectionStateChanged);
        connect(m_client, &MatrixClient::scheduledRedactionFinished, this,
                &MessageExpiryController::onScheduledRedactionFinished);
    }
}

bool MessageExpiryController::openFor(const QString &accountUserId,
                                      const QString &filePath)
{
    if (accountUserId.isEmpty() || filePath.isEmpty())
        return false;
    close();
    m_accountUserId = accountUserId;
    m_filePath = filePath;
    m_store.setAccountUserId(accountUserId);
    m_store.setAccountRoot(QFileInfo(filePath).absolutePath());
    if (!m_store.open(filePath)) {
        m_accountUserId.clear();
        m_filePath.clear();
        m_store.close();
        m_lastError = tr("The remove-later schedule could not be opened.");
        ++m_generation;
        bump();
        return false;
    }
    // A queue closed by a previous session resumes when this account returns.
    bool normalizeFailed = false;
    for (const ExpiryJob &stored : m_store.jobs()) {
        if (stored.state != ExpiryJob::State::WaitingAccount)
            continue;
        ExpiryJob resumed = stored;
        resumed.state = ExpiryJob::State::Scheduled;
        if (!m_store.update(resumed))
            normalizeFailed = true;
    }
    m_lastError.clear();
    if (normalizeFailed)
        m_lastError = tr("The remove-later schedule could not be saved.");
    ++m_generation;
    bump();
    processDue();
    return true;
}

void MessageExpiryController::close()
{
    m_timer.stop();
    m_dispatchTimer.stop();
    m_wake.stopProbe();
    m_armedDelayMs = -1;
    bool writeFailed = false;
    if (isOpen()) {
        for (const ExpiryJob &stored : m_store.jobs()) {
            if (!closableQueueState(stored.state))
                continue;
            ExpiryJob waiting = stored;
            waiting.state = ExpiryJob::State::WaitingAccount;
            if (!m_store.update(waiting))
                writeFailed = true;
        }
    }
    if (writeFailed)
        m_lastError = tr("The remove-later schedule could not be saved.");
    m_store.close();
    m_accountUserId.clear();
    m_filePath.clear();
    m_inFlightOp = 0;
    m_inFlightGeneration = 0;
    m_settlingOp = 0;
    m_settlingGeneration = 0;
    m_dispatchBlocked = false;
    ++m_generation;
    bump();
}

void MessageExpiryController::setEnabled(bool on)
{
    if (m_enabled == on)
        return;
    m_enabled = on;
    Q_EMIT enabledChanged();
    if (m_enabled) {
        processDue();
    } else {
        m_timer.stop();
        m_armedDelayMs = -1;
        m_wake.stopProbe();
    }
    syncWakeProbe();
}

namespace {

QVariantMap jobMap(const ExpiryJob &job)
{
    return QVariantMap{
        { QStringLiteral("jobId"), job.jobId },
        { QStringLiteral("roomId"), job.roomId },
        { QStringLiteral("eventId"), job.eventId },
        { QStringLiteral("threadRootId"), job.threadRootId },
        { QStringLiteral("dueUtcMs"), job.dueUtcMs },
        { QStringLiteral("nextRetryUtcMs"), job.nextRetryUtcMs },
        { QStringLiteral("attempts"), job.attempts },
        { QStringLiteral("state"), stateName(job.state) },
        { QStringLiteral("category"), job.lastCategory },
    };
}

} // namespace

QVariantList MessageExpiryController::pending() const
{
    QVariantList out;
    for (const ExpiryJob &job : m_store.jobs()) {
        if (job.state == ExpiryJob::State::Confirmed
            || job.state == ExpiryJob::State::Cancelled)
            continue;
        out.append(jobMap(job));
    }
    return out;
}

// Confirmed jobs stay visible so the user sees the result; cancelled ones do
// not.
QVariantList MessageExpiryController::removals() const
{
    QVariantList out;
    for (const ExpiryJob &job : m_store.jobs()) {
        if (job.state == ExpiryJob::State::Cancelled)
            continue;
        out.append(jobMap(job));
    }
    return out;
}

QString MessageExpiryController::limitationText() const
{
    return ::limitationText();
}

bool MessageExpiryController::eventRow(const QString &roomId,
                                       const QString &eventId,
                                       const QString &threadRootId,
                                       TimelineEvent *row) const
{
    if (!m_client || !row)
        return false;
    QList<TimelineEvent> rows = m_client->timeline(roomId);
    if (!threadRootId.isEmpty())
        rows += m_client->timeline(
            MatrixClient::threadTimelineId(roomId, threadRootId));
    for (const TimelineEvent &candidate : std::as_const(rows)) {
        if (candidate.eventId == eventId) {
            *row = candidate;
            return true;
        }
    }
    return false;
}

bool MessageExpiryController::canSchedule(const QString &roomId,
                                          const QString &eventId,
                                          const QString &threadRootId) const
{
    if (!m_enabled || !isOpen() || !m_client
        || !m_client->supportsScheduledRedaction())
        return false;
    if (!roomId.startsWith(QLatin1Char('!')) || eventId.isEmpty()
        || (!threadRootId.isEmpty()
            && !threadRootId.startsWith(QLatin1Char('$'))))
        return false;
    const QString ownUserId = m_client->currentUserId();
    if (ownUserId.isEmpty() || ownUserId != m_accountUserId)
        return false;
    TimelineEvent row;
    if (!eventRow(roomId, eventId, threadRootId, &row) || row.isLocalEcho)
        return false;
    ExpiryCandidate candidate;
    candidate.ownUserId = ownUserId;
    candidate.senderUserId = row.sender;
    candidate.eventId = eventId;
    candidate.isStateEvent = row.type == TimelineEvent::StateChange;
    candidate.isRedacted = row.redacted;
    candidate.backendSupportsScheduledRedaction = true;
    return expiryEligibility(candidate) == ExpiryEligibility::Eligible;
}

int MessageExpiryController::cancelAllPending()
{
    bool requesting = false;
    bool failedUpdate = false;
    int cancelled = 0;
    for (const ExpiryJob &stored : m_store.jobs()) {
        if (stored.state == ExpiryJob::State::Confirmed
            || stored.state == ExpiryJob::State::Cancelled)
            continue;
        if (stored.state == ExpiryJob::State::Requesting) {
            requesting = true;
            continue;
        }
        ExpiryJob job = stored;
        job.state = ExpiryJob::State::Cancelled;
        job.nextRetryUtcMs = 0;
        if (m_store.update(job))
            ++cancelled;
        else
            failedUpdate = true;
    }
    if (failedUpdate)
        m_lastError = tr("Some removals could not be cancelled and are still "
                         "listed.");
    else if (requesting)
        m_lastError = tr("A removal request already on its way cannot be "
                         "stopped.");
    else
        m_lastError.clear();
    bump();
    arm();
    return cancelled;
}

QVariantMap MessageExpiryController::schedule(const QString &roomId,
                                              const QStringList &eventIds,
                                              const QString &threadRootId,
                                              qint64 dueUtcMs)
{
    QVariantMap result{
        { QStringLiteral("status"), QStringLiteral("invalid") },
        { QStringLiteral("scheduled"), 0 },
        { QStringLiteral("refused"), 0 },
    };
    if (!m_enabled) {
        result[QStringLiteral("status")] = QStringLiteral("featureOff");
        return result;
    }
    if (!isOpen() || !m_client || !m_client->supportsScheduledRedaction())
        return result;
    if (!roomId.startsWith(QLatin1Char('!')) || eventIds.isEmpty()
        || dueUtcMs < nowMs())
        return result;
    const QString ownUserId = m_client->currentUserId();
    if (ownUserId.isEmpty() || ownUserId != m_accountUserId)
        return result;
    if (!threadRootId.isEmpty()
        && !threadRootId.startsWith(QLatin1Char('$')))
        return result;

    QList<TimelineEvent> rows = m_client->timeline(roomId);
    if (!threadRootId.isEmpty())
        rows += m_client->timeline(
            MatrixClient::threadTimelineId(roomId, threadRootId));

    QVector<ExpiryJob> eligible;
    eligible.reserve(eventIds.size());
    int refused = 0;
    for (const QString &eventId : eventIds) {
        const TimelineEvent *row = nullptr;
        for (const TimelineEvent &candidate : std::as_const(rows)) {
            if (candidate.eventId == eventId) {
                row = &candidate;
                break;
            }
        }
        ExpiryCandidate eligibility;
        eligibility.ownUserId = ownUserId;
        eligibility.eventId = eventId;
        eligibility.backendSupportsScheduledRedaction = true;
        if (row) {
            eligibility.senderUserId = row->sender;
            eligibility.isStateEvent = row->type == TimelineEvent::StateChange;
            eligibility.isRedacted = row->redacted;
            eligibility.isLocalEcho =
                row->isLocalEcho || row->status != TimelineEvent::Sent;
        }
        if (!row
            || expiryEligibility(eligibility) != ExpiryEligibility::Eligible) {
            ++refused;
            continue;
        }

        ExpiryJob job;
        job.jobId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        job.accountUserId = m_accountUserId;
        job.roomId = roomId;
        job.eventId = eventId;
        job.threadRootId = threadRootId.isEmpty() ? row->threadRootId
                                                  : threadRootId;
        job.dueUtcMs = dueUtcMs;
        job.state = ExpiryJob::State::Scheduled;
        eligible.append(job);
    }

    ScheduleBatchOutcome batch;
    for (const ExpiryJob &job : eligible) {
        switch (m_store.schedule(job)) {
        case ScheduleResult::Ok:
            ++batch.accepted;
            break;
        case ScheduleResult::Duplicate:
            ++batch.duplicates;
            break;
        case ScheduleResult::Full:
            ++batch.full;
            break;
        case ScheduleResult::Invalid:
            ++batch.invalid;
            break;
        case ScheduleResult::PersistFailed:
            batch.persistFailed = true;
            break;
        }
        if (batch.persistFailed)
            break;
    }
    const int scheduled = batch.accepted;
    refused += batch.duplicates + batch.invalid + batch.full;
    result[QStringLiteral("scheduled")] = scheduled;
    result[QStringLiteral("refused")] = refused;
    if (batch.persistFailed) {
        m_lastError = tr("The remove-later schedule could not be saved.");
        result[QStringLiteral("status")] = QStringLiteral("persistFailed");
        bump();
        return result;
    }
    if (batch.full > 0) {
        result[QStringLiteral("status")] = QStringLiteral("full");
    } else if (scheduled > 0 && refused == 0) {
        result[QStringLiteral("status")] = QStringLiteral("ok");
    } else if (scheduled > 0) {
        result[QStringLiteral("status")] = QStringLiteral("partial");
    } else {
        result[QStringLiteral("status")] = QStringLiteral("invalid");
    }
    if (scheduled > 0) {
        m_lastError.clear();
        bump();
        arm();
    }
    return result;
}

bool MessageExpiryController::cancel(const QString &jobId)
{
    ExpiryJob job;
    if (!findJob(jobId, &job))
        return false;
    if (job.state == ExpiryJob::State::Requesting) {
        m_lastError = tr("The removal request is already on its way; it "
                         "cannot be undone when it was sent.");
        bump();
        return false;
    }
    if (job.state == ExpiryJob::State::Confirmed
        || job.state == ExpiryJob::State::Cancelled)
        return false;
    job.state = ExpiryJob::State::Cancelled;
    job.nextRetryUtcMs = 0;
    if (!m_store.update(job)) {
        m_lastError = tr("The remove-later schedule could not be saved.");
        bump();
        return false;
    }
    m_lastError.clear();
    bump();
    arm();
    return true;
}

bool MessageExpiryController::retry(const QString &jobId)
{
    ExpiryJob job;
    if (!findJob(jobId, &job))
        return false;
    if (job.state != ExpiryJob::State::Failed
        && job.state != ExpiryJob::State::OutcomeUnknown)
        return false;
    const quint64 settlingOp = job.requestOpId;
    job.state = ExpiryJob::State::Scheduled;
    job.attempts = 0;
    job.dueUtcMs = nowMs();
    job.nextRetryUtcMs = 0;
    job.requestOpId = 0;
    job.lastCategory.clear();
    if (!m_store.update(job)) {
        m_lastError = tr("The remove-later schedule could not be saved.");
        bump();
        return false;
    }
    if (m_settlingOp != 0 && m_settlingGeneration == m_generation
        && settlingOp == m_settlingOp) {
        m_settlingOp = 0;
        m_settlingGeneration = 0;
    }
    m_dispatchBlocked = false;
    m_lastError.clear();
    bump();
    if (m_inFlightOp == 0)
        processDue();
    else
        arm();
    return true;
}

void MessageExpiryController::recheck()
{
    processDue();
}

void MessageExpiryController::simulateTimerTimeoutForTest()
{
    ++m_timerWakeCount;
    processDue();
}

ExpiryJob::State MessageExpiryController::jobStateForTest(
    const QString &jobId) const
{
    ExpiryJob job;
    return findJob(jobId, &job) ? job.state : ExpiryJob::State::Cancelled;
}

qint64 MessageExpiryController::nextRetryForTest(const QString &jobId) const
{
    ExpiryJob job;
    return findJob(jobId, &job) ? job.nextRetryUtcMs : 0;
}

qint64 MessageExpiryController::nowMs() const
{
    return m_nowForTest >= 0 ? m_nowForTest
                             : QDateTime::currentMSecsSinceEpoch();
}

void MessageExpiryController::arm()
{
    if (!m_enabled || !isOpen() || m_dispatchBlocked || m_inFlightOp != 0
        || m_settlingOp != 0) {
        m_timer.stop();
        m_armedDelayMs = -1;
        return;
    }
    const bool connected =
        m_client && m_client->connectionState() == MatrixClient::Syncing;
    const qint64 now = nowMs();
    qint64 next = -1;
    const auto consider = [&next](qint64 when) {
        if (when > 0 && (next < 0 || when < next))
            next = when;
    };
    for (const ExpiryJob &job : m_store.jobs()) {
        if (job.state == ExpiryJob::State::Scheduled
            || job.state == ExpiryJob::State::WaitingAccount) {
            consider(job.dueUtcMs);
        } else if (job.state == ExpiryJob::State::WaitingConnection) {
            if (connected)
                consider(job.dueUtcMs);
        } else if (job.state == ExpiryJob::State::RetryWait && connected) {
            consider(job.nextRetryUtcMs > 0 ? job.nextRetryUtcMs : now);
        }
    }
    if (next < 0) {
        m_timer.stop();
        m_armedDelayMs = -1;
        return;
    }
    qint64 delay = std::max<qint64>(0, next - now);
    delay = std::min<qint64>(delay, std::numeric_limits<int>::max());
    m_armedDelayMs = int(delay);
    m_timer.start(m_armedDelayMs);
}

void MessageExpiryController::processDue()
{
    if (!m_enabled || !isOpen() || m_dispatchBlocked) {
        arm();
        return;
    }
    if (m_inFlightOp != 0 || m_settlingOp != 0)
        return;
    if (!m_client || m_client->currentUserId() != m_accountUserId) {
        m_lastError = tr("The signed-in account changed; the remove-later "
                         "schedule is paused.");
        m_dispatchBlocked = true;
        bump();
        arm();
        return;
    }
    const qint64 now = nowMs();
    const bool connected =
        m_client->connectionState() == MatrixClient::Syncing;

    if (!connected) {
        bool changed = false;
        for (const ExpiryJob &stored : m_store.jobs()) {
            if ((stored.state != ExpiryJob::State::Scheduled
                 && stored.state != ExpiryJob::State::WaitingAccount)
                || stored.dueUtcMs > now)
                continue;
            ExpiryJob waiting = stored;
            waiting.state = ExpiryJob::State::WaitingConnection;
            if (!m_store.update(waiting)) {
                m_lastError = tr("The remove-later schedule could not be "
                                 "saved.");
                m_dispatchBlocked = true;
                bump();
                arm();
                return;
            }
            changed = true;
        }
        if (changed)
            bump();
        arm();
        return;
    }

    ExpiryJob best;
    bool found = false;
    qint64 bestWhen = 0;
    for (const ExpiryJob &job : m_store.jobs()) {
        bool due = false;
        qint64 when = 0;
        if (job.state == ExpiryJob::State::Scheduled
            || job.state == ExpiryJob::State::WaitingAccount) {
            due = job.dueUtcMs <= now;
            when = job.dueUtcMs;
        } else if (job.state == ExpiryJob::State::WaitingConnection) {
            due = connected && job.dueUtcMs <= now;
            when = job.dueUtcMs;
        } else if (job.state == ExpiryJob::State::RetryWait) {
            due = connected && job.nextRetryUtcMs <= now;
            when = job.nextRetryUtcMs;
        }
        if (!due)
            continue;
        if (!found || when < bestWhen) {
            best = job;
            bestWhen = when;
            found = true;
        }
    }
    if (found) {
        dispatch(best);
        return;
    }
    arm();
}

void MessageExpiryController::dispatch(const ExpiryJob &job)
{
    if (!m_client || m_client->currentUserId() != m_accountUserId
        || m_client->connectionState() != MatrixClient::Syncing) {
        m_lastError = tr("The signed-in account changed; the remove-later "
                         "schedule is paused.");
        m_dispatchBlocked = true;
        bump();
        arm();
        return;
    }
    ExpiryJob attempt = job;
    attempt.attempts += 1;
    attempt.state = ExpiryJob::State::Requesting;
    attempt.lastCategory.clear();
    attempt.requestOpId = 0;
    if (!persist(attempt))
        return;
    m_timer.stop();
    m_armedDelayMs = -1;
    if (!m_client || !m_client->supportsScheduledRedaction()) {
        finishJob(attempt, ExpiryJob::State::Failed,
                  QStringLiteral("rejected"), 0);
        return;
    }
    const quint64 opId =
        m_client->requestScheduledOwnRedaction(attempt.roomId, attempt.eventId);
    if (opId == 0) {
        finishJob(attempt, ExpiryJob::State::Failed,
                  QStringLiteral("rejected"), 0);
        return;
    }
    m_inFlightOp = opId;
    m_inFlightGeneration = m_generation;
    m_dispatchTimer.start(m_dispatchTimeoutMs);
    attempt.requestOpId = opId;
    // The request is already on the wire; a failed op-id write only loses the
    // correlation, so the watchdog still bounds it.
    if (!persist(attempt))
        return;
    bump();
}

void MessageExpiryController::onScheduledRedactionFinished(
    quint64 opId, const QString &roomId, const QString &eventId, bool ok,
    const QString &category, qint64 retryAfterMs)
{
    if (m_settlingOp != 0 && opId == m_settlingOp
        && m_settlingGeneration == m_generation) {
        m_settlingOp = 0;
        m_settlingGeneration = 0;
        processDue();
        return;
    }
    if (opId == 0 || opId != m_inFlightOp
        || m_inFlightGeneration != m_generation)
        return;
    ExpiryJob job;
    bool found = false;
    for (const ExpiryJob &candidate : m_store.jobs()) {
        if (candidate.requestOpId == opId
            || (candidate.roomId == roomId && candidate.eventId == eventId
                && candidate.state == ExpiryJob::State::Requesting)) {
            job = candidate;
            found = true;
            break;
        }
    }
    if (!found)
        return;
    m_dispatchTimer.stop();
    m_inFlightOp = 0;
    m_inFlightGeneration = 0;

    if (ok || category == QLatin1String("already_redacted")) {
        finishJob(job, ExpiryJob::State::Confirmed, category, 0);
    } else if (category == QLatin1String("rate_limited")) {
        if (job.attempts > kMaxAutomaticRetries) {
            finishJob(job, ExpiryJob::State::Failed, category, 0);
        } else {
            const qint64 wait = retryAfterMs > 0
                ? retryAfterMs
                : backoffForAttempt(job.attempts);
            finishJob(job, ExpiryJob::State::RetryWait, category,
                      nowMs() + wait);
        }
    } else if (transientCategory(category)) {
        if (job.attempts > kMaxAutomaticRetries) {
            finishJob(job, ExpiryJob::State::Failed, category, 0);
        } else {
            finishJob(job, ExpiryJob::State::RetryWait, category,
                      nowMs() + backoffForAttempt(job.attempts));
        }
    } else {
        finishJob(job, ExpiryJob::State::Failed, category, 0);
    }
    processDue();
}

void MessageExpiryController::onDispatchTimeout()
{
    if (m_inFlightOp == 0)
        return;
    ExpiryJob job;
    bool found = false;
    for (const ExpiryJob &candidate : m_store.jobs()) {
        if (candidate.requestOpId == m_inFlightOp
            || candidate.state == ExpiryJob::State::Requesting) {
            job = candidate;
            found = true;
            break;
        }
    }
    m_dispatchTimer.stop();
    if (!found) {
        m_inFlightOp = 0;
        m_inFlightGeneration = 0;
        return;
    }
    m_settlingOp = m_inFlightOp;
    m_settlingGeneration = m_inFlightGeneration;
    m_inFlightOp = 0;
    m_inFlightGeneration = 0;
    // No answer is never success, even on the last automatic attempt.
    finishJob(job, ExpiryJob::State::OutcomeUnknown,
              QStringLiteral("timeout"), 0);
    arm();
}

void MessageExpiryController::onConnectionStateChanged()
{
    processDue();
}

void MessageExpiryController::finishJob(ExpiryJob job, ExpiryJob::State state,
                                        const QString &category,
                                        qint64 nextRetryUtcMs)
{
    job.state = state;
    job.lastCategory = category;
    job.nextRetryUtcMs = nextRetryUtcMs;
    if (!persist(job))
        return;
    bump();
}

bool MessageExpiryController::findJob(const QString &jobId,
                                      ExpiryJob *job) const
{
    if (jobId.isEmpty())
        return false;
    for (const ExpiryJob &candidate : m_store.jobs()) {
        if (candidate.jobId == jobId) {
            if (job)
                *job = candidate;
            return true;
        }
    }
    return false;
}

bool MessageExpiryController::persist(const ExpiryJob &job)
{
    if (m_store.update(job))
        return true;
    m_lastError = tr("The remove-later schedule could not be saved.");
    m_dispatchBlocked = true;
    bump();
    return false;
}

void MessageExpiryController::setError(const QString &message)
{
    m_lastError = message;
    bump();
}

void MessageExpiryController::syncWakeProbe()
{
    bool pending = false;
    if (m_enabled && isOpen()) {
        for (const ExpiryJob &job : m_store.jobs()) {
            const ExpiryJob::State state = job.state;
            if (state == ExpiryJob::State::Scheduled
                || state == ExpiryJob::State::WaitingAccount
                || state == ExpiryJob::State::WaitingConnection
                || state == ExpiryJob::State::RetryWait
                || state == ExpiryJob::State::Requesting) {
                pending = true;
                break;
            }
        }
    }
    if (pending) {
        if (!m_wake.probeRunning())
            m_wake.startProbe();
    } else if (m_wake.probeRunning()) {
        m_wake.stopProbe();
    }
}

void MessageExpiryController::bump()
{
    ++m_revision;
    syncWakeProbe();
    Q_EMIT changed();
}
