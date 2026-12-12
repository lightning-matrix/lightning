#pragma once

#include <QString>
#include <QStringList>
#include <QVector>
#include <QtGlobal>

#include <functional>

class QJsonObject;

struct ExpiryJob {
    enum class State {
        Scheduled,
        WaitingAccount,
        WaitingConnection,
        Requesting,
        RetryWait,
        Confirmed,
        Failed,
        Cancelled,
        OutcomeUnknown,
    };

    int schemaVersion = 1;
    QString jobId;
    QString accountUserId;
    QString roomId;
    QString eventId;
    QString threadRootId;
    qint64 dueUtcMs = 0;
    State state = State::Scheduled;
    qint64 nextRetryUtcMs = 0;
    int attempts = 0;
    QString lastCategory;
    quint64 requestOpId = 0;
};

enum class ScheduleResult { Ok, Duplicate, Full, Invalid, PersistFailed };

struct ScheduleBatchOutcome {
    int accepted = 0;
    int duplicates = 0;
    int invalid = 0;
    int full = 0;
    bool persistFailed = false;
};

enum class StoreRemoval { Deleted, Absent, Refused, Failed };

enum class ExpiryOpenStatus {
    NotOpened,
    Ok,
    NotFound,
    UnsupportedVersion,
    Corrupt,
    PathRejected,
    Unbound,
};

class MessageExpiryStore
{
public:
    static constexpr int kMaxJobs = 1000;
    // Confirmed/cancelled history is bounded so the file cannot grow forever.
    static constexpr int kMaxTerminalHistory = 200;
    static constexpr int kSchemaVersion = 1;
    static constexpr qint64 kMaxDueUtcMs = 253402300799999;
    static constexpr qint64 kMaxStoreBytes = 4 * 1024 * 1024;

    MessageExpiryStore() = default;
    ~MessageExpiryStore();
    MessageExpiryStore(const MessageExpiryStore &) = delete;
    MessageExpiryStore &operator=(const MessageExpiryStore &) = delete;

    bool open(const QString &filePath);
    void close();
    QVector<ExpiryJob> jobs() const { return m_jobs; }

    ScheduleResult schedule(const ExpiryJob &job);
    // One atomic write for the accepted subset; a failure adds nothing.
    ScheduleBatchOutcome scheduleBatch(const QVector<ExpiryJob> &jobs);
    bool update(const ExpiryJob &job);
    bool remove(const QString &jobId);
    // Deletes only this account root's expiry file; Absent and Deleted are
    // separate outcomes.
    static StoreRemoval removeStore(const QString &accountRootDir,
                                    const QString &filePath);

    // open() requires the recorded account user id and root; both must be set,
    // and neither can change while the store is open.
    bool setAccountUserId(const QString &userId);
    bool setAccountRoot(const QString &accountRootDir);

    // lastCategory is persisted only from this closed set; anything else
    // becomes "other".
    static QString sanitizedCategory(const QString &category);

    // Every native prefix of an absolute path, preserving a Windows drive or
    // UNC share; empty for a relative path or one containing "..".
    static QStringList boundaryPrefixes(const QString &path);

    ExpiryOpenStatus openStatus() const { return m_openStatus; }
    int droppedRecords() const { return m_droppedRecords; }
    QString filePath() const { return m_path; }

    void setWriteFailureForTest(bool fail) { m_writeFailureForTest = fail; }
    void setCommitFailureForTest(bool fail) { m_commitFailureForTest = fail; }
    void setMaxJobsForTest(int max)
    {
        m_maxJobs = max > 0 ? max : kMaxJobs;
        m_maxJobsForTest = max;
    }
    // Runs after the directory is validated and again checked before the
    // atomic replacement, so a race can be exercised deterministically.
    void setBeforeWriteForTest(std::function<void()> hook)
    {
        m_beforeWriteForTest = std::move(hook);
    }
    // Runs before the first directory-chain bind.
    void setBeforeBindForTest(std::function<void()> hook)
    {
        m_beforeBindForTest = std::move(hook);
    }
    // Runs after the directory chain is bound and before the startup read.
    void setBeforeReadForTest(std::function<void()> hook)
    {
        m_beforeReadForTest = std::move(hook);
    }
    // Static removal has no store instance; the test sets and clears this.
    static void setBeforeRemovalForTest(std::function<void()> hook);
    void setWriteFailureAfterForTest(int writes)
    { m_writeFailureAfterForTest = writes; }

private:
    bool pathAllowed(const QString &cleanPath) const;
    bool validateForSchedule(const ExpiryJob &job) const;
    bool decodeJob(const QJsonObject &object, ExpiryJob *job) const;
    bool write();
    bool bindDirectory(bool create = false);
    bool directoryMatchesPath();

    QVector<ExpiryJob> m_jobs;
    QString m_path;
    QString m_accountUserId;
    QString m_accountRoot;
    QString m_resolvedRoot;
    bool m_enforceAccountRoot = false;
    bool m_writeFailureForTest = false;
    bool m_commitFailureForTest = false;
    int m_maxJobsForTest = 0;
    int m_writeFailureAfterForTest = -1;
    ExpiryOpenStatus m_openStatus = ExpiryOpenStatus::NotOpened;
    int m_droppedRecords = 0;
    int m_maxJobs = kMaxJobs;
    int m_dirFd = -1;
    quint64 m_tempCounter = 0;
    std::function<void()> m_beforeWriteForTest;
    std::function<void()> m_beforeBindForTest;
    std::function<void()> m_beforeReadForTest;
    static std::function<void()> s_beforeRemovalForTest;
};
