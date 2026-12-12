#pragma once

#include "accounts/SessionScheduler.h"
#include "storage/MessageExpiryStore.h"

#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;
struct TimelineEvent;

// "Remove later" for this account's own already-sent events. One request in
// flight; every state transition is persisted before the next dispatch.
class MessageExpiryController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(QVariantList pending READ pending NOTIFY changed)
    Q_PROPERTY(QVariantList removals READ removals NOTIFY changed)
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY enabledChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY changed)
    Q_PROPERTY(QString accountUserId READ accountUserId NOTIFY changed)
    Q_PROPERTY(QString limitationText READ limitationText CONSTANT)
public:
    explicit MessageExpiryController(QObject *parent = nullptr);
    ~MessageExpiryController() override;

    void setClient(MatrixClient *client);
    bool openFor(const QString &accountUserId, const QString &filePath);
    void close();
    bool isOpen() const { return !m_accountUserId.isEmpty(); }
    QString accountUserId() const { return m_accountUserId; }
    QString filePath() const { return m_filePath; }

    bool enabled() const { return m_enabled; }
    void setEnabled(bool on);
    int revision() const { return m_revision; }
    QVariantList pending() const;
    QVariantList removals() const;
    QString lastError() const { return m_lastError; }
    QString limitationText() const;

    Q_INVOKABLE QVariantMap schedule(const QString &roomId,
                                     const QStringList &eventIds,
                                     const QString &threadRootId,
                                     qint64 dueUtcMs);
    Q_INVOKABLE bool canSchedule(const QString &roomId, const QString &eventId,
                                 const QString &threadRootId = QString()) const;
    Q_INVOKABLE int cancelAllPending();
    Q_INVOKABLE bool cancel(const QString &jobId);
    Q_INVOKABLE bool retry(const QString &jobId);
    // Re-checks wall-clock work after a resume or an external wake.
    Q_INVOKABLE void recheck();

    static constexpr int kMaxAutomaticRetries = 5;

    void setNowForTest(qint64 ms) { m_nowForTest = ms; }
    void runDueForTest() { processDue(); }
    void simulateTimerTimeoutForTest();
    int timerWakeCountForTest() const { return m_timerWakeCount; }
    int armedDelayForTest() const { return m_armedDelayMs; }
    void fireDispatchTimeoutForTest() { onDispatchTimeout(); }
    void setDispatchTimeoutForTest(int ms) { m_dispatchTimeoutMs = ms; }
    void setWriteFailureForTest(bool fail)
    { m_store.setWriteFailureForTest(fail); }
    void setCommitFailureForTest(bool fail)
    { m_store.setCommitFailureForTest(fail); }
    void setMaxJobsForTest(int max) { m_store.setMaxJobsForTest(max); }
    void setStoreMaxJobsForTest(int max) { m_store.setMaxJobsForTest(max); }
    void setWriteFailureAfterForTest(int writes)
    { m_store.setWriteFailureAfterForTest(writes); }
    ExpiryJob::State jobStateForTest(const QString &jobId) const;
    qint64 nextRetryForTest(const QString &jobId) const;
    lightning::accounts::SessionScheduler *wakeSchedulerForTest()
    { return &m_wake; }

Q_SIGNALS:
    void changed();
    void enabledChanged();

private:
    qint64 nowMs() const;
    void arm();
    void processDue();
    void dispatch(const ExpiryJob &job);
    void onScheduledRedactionFinished(quint64 opId, const QString &roomId,
                                      const QString &eventId, bool ok,
                                      const QString &category,
                                      qint64 retryAfterMs);
    void onDispatchTimeout();
    void onConnectionStateChanged();
    void finishJob(ExpiryJob job, ExpiryJob::State state,
                   const QString &category, qint64 nextRetryUtcMs);
    bool findJob(const QString &jobId, ExpiryJob *job) const;
    bool eventRow(const QString &roomId, const QString &eventId,
                  const QString &threadRootId, TimelineEvent *row) const;
    bool persist(const ExpiryJob &job);
    void setError(const QString &message);
    void syncWakeProbe();
    void bump();

    MatrixClient *m_client = nullptr;
    MessageExpiryStore m_store;
    QString m_accountUserId;
    QString m_filePath;
    lightning::accounts::SessionScheduler m_wake;
    QTimer m_timer;
    QTimer m_dispatchTimer;
    qint64 m_nowForTest = -1;
    int m_dispatchTimeoutMs = 60 * 1000;
    quint64 m_generation = 0;
    quint64 m_inFlightOp = 0;
    quint64 m_inFlightGeneration = 0;
    quint64 m_settlingOp = 0;
    quint64 m_settlingGeneration = 0;
    bool m_enabled = false;
    bool m_dispatchBlocked = false;
    int m_timerWakeCount = 0;
    int m_armedDelayMs = -1;
    int m_revision = 0;
    QString m_lastError;
};
