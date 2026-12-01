#include "app/MessageExpiryController.h"

#include "matrix/MatrixClient.h"

MessageExpiryController::MessageExpiryController(QObject *parent)
    : QObject(parent)
{
}

MessageExpiryController::~MessageExpiryController() = default;

void MessageExpiryController::setClient(MatrixClient *client)
{
    m_client = client;
}

bool MessageExpiryController::openFor(const QString &accountUserId,
                                      const QString &filePath)
{
    Q_UNUSED(accountUserId);
    Q_UNUSED(filePath);
    return false;
}

void MessageExpiryController::close() {}

void MessageExpiryController::setEnabled(bool on)
{
    if (m_enabled == on)
        return;
    m_enabled = on;
    Q_EMIT enabledChanged();
}

QVariantList MessageExpiryController::pending() const { return {}; }

QVariantMap MessageExpiryController::schedule(const QString &roomId,
                                              const QStringList &eventIds,
                                              const QString &threadRootId,
                                              qint64 dueUtcMs)
{
    Q_UNUSED(roomId);
    Q_UNUSED(eventIds);
    Q_UNUSED(threadRootId);
    Q_UNUSED(dueUtcMs);
    return { { QStringLiteral("status"), QStringLiteral("invalid") } };
}

bool MessageExpiryController::cancel(const QString &jobId)
{
    Q_UNUSED(jobId);
    return false;
}

bool MessageExpiryController::retry(const QString &jobId)
{
    Q_UNUSED(jobId);
    return false;
}

void MessageExpiryController::recheck() {}

void MessageExpiryController::simulateTimerTimeoutForTest() {}

ExpiryJob::State MessageExpiryController::jobStateForTest(
    const QString &jobId) const
{
    Q_UNUSED(jobId);
    return ExpiryJob::State::Scheduled;
}

qint64 MessageExpiryController::nextRetryForTest(const QString &jobId) const
{
    Q_UNUSED(jobId);
    return 0;
}

qint64 MessageExpiryController::nowMs() const { return 0; }
void MessageExpiryController::arm() {}
void MessageExpiryController::processDue() {}
void MessageExpiryController::dispatch(const ExpiryJob &job) { Q_UNUSED(job); }
void MessageExpiryController::onScheduledRedactionFinished(
    quint64 opId, const QString &roomId, const QString &eventId, bool ok,
    const QString &category, qint64 retryAfterMs)
{
    Q_UNUSED(opId);
    Q_UNUSED(roomId);
    Q_UNUSED(eventId);
    Q_UNUSED(ok);
    Q_UNUSED(category);
    Q_UNUSED(retryAfterMs);
}
void MessageExpiryController::onDispatchTimeout() {}
void MessageExpiryController::onConnectionStateChanged() {}
void MessageExpiryController::finishJob(ExpiryJob job, ExpiryJob::State state,
                                        const QString &category,
                                        qint64 nextRetryUtcMs)
{
    Q_UNUSED(job);
    Q_UNUSED(state);
    Q_UNUSED(category);
    Q_UNUSED(nextRetryUtcMs);
}
bool MessageExpiryController::findJob(const QString &jobId, ExpiryJob *job) const
{
    Q_UNUSED(jobId);
    Q_UNUSED(job);
    return false;
}
bool MessageExpiryController::persist(const ExpiryJob &job)
{
    Q_UNUSED(job);
    return false;
}
void MessageExpiryController::setError(const QString &message)
{
    Q_UNUSED(message);
}
void MessageExpiryController::bump() {}
