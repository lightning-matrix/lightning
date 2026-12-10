#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <utility>

class QEvent;
class SettingsManager;

// A local presentation lock, not encryption: it hides the window and keeps
// message previews private, while the store and files on disk stay readable
// to the OS.
class AppLockController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled NOTIFY stateChanged)
    Q_PROPERTY(bool locked READ locked NOTIFY stateChanged)
    Q_PROPERTY(int timeoutMinutes READ timeoutMinutes
                   WRITE setTimeoutMinutes NOTIFY stateChanged)
    Q_PROPERTY(bool lockWhenHidden READ lockWhenHidden
                   WRITE setLockWhenHidden NOTIFY stateChanged)
    Q_PROPERTY(bool clearClipboard READ clearClipboard
                   WRITE setClearClipboard NOTIFY stateChanged)
    Q_PROPERTY(int accountCount READ accountCount NOTIFY accountCountChanged)
    Q_PROPERTY(int failedAttempts READ failedAttempts NOTIFY stateChanged)
    Q_PROPERTY(int retryAfterSeconds READ retryAfterSeconds
                   NOTIFY retryAfterSecondsChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY stateChanged)
    Q_PROPERTY(bool verifying READ verifying NOTIFY verifyingChanged)
    Q_PROPERTY(bool resetInProgress READ resetInProgress NOTIFY stateChanged)
    Q_PROPERTY(QString resetError READ resetError NOTIFY stateChanged)

public:
    struct PendingActivation {
        QString accountUserId;
        QString roomId;
        QString eventId;
        QString threadRootId;
        bool valid() const
        { return !accountUserId.isEmpty() && !roomId.isEmpty(); }
    };

    explicit AppLockController(SettingsManager *settings,
                               QObject *parent = nullptr);
    ~AppLockController() override;

    static constexpr int kMinPasscodeLength = 6;
    static constexpr int kMaxPasscodeLength = 128;
    static constexpr int kDefaultTimeoutMinutes = 5;
    static constexpr int kDefaultLogN = 17;
    static constexpr int kMinLogN = 10;
    static constexpr int kMaxLogN = 22;
    static constexpr qint64 kThrottleBaseMs = 30 * 1000;
    static constexpr qint64 kThrottleCapMs = 15 * 60 * 1000;
    static constexpr int kUnthrottledFailures = 4;

    bool enabled() const;
    bool locked() const { return m_locked; }
    int timeoutMinutes() const { return m_timeoutMinutes; }
    bool lockWhenHidden() const { return m_lockWhenHidden; }
    bool clearClipboard() const { return m_clearClipboard; }
    int accountCount() const { return m_accountCount; }
    int failedAttempts() const { return m_failedAttempts; }
    int retryAfterSeconds() const;
    QString lastError() const { return m_lastError; }
    bool verifying() const { return m_verifying; }
    bool resetInProgress() const { return m_resetInProgress; }
    QString resetError() const { return m_resetError; }

    static QStringList timeoutChoices();
    static int normalizedTimeout(int minutes);
    static qint64 retryDelayMsForFailures(int failures);

    Q_INVOKABLE QString passcodeProblem(const QString &passcode) const;
    Q_INVOKABLE void setPasscode(const QString &passcode);
    Q_INVOKABLE void changePasscode(const QString &current,
                                    const QString &next);
    Q_INVOKABLE void disable(const QString &passcode);
    Q_INVOKABLE void lockNow();
    Q_INVOKABLE void unlock(const QString &passcode);
    Q_INVOKABLE void resetForForgottenPasscode(const QString &confirmation);
    Q_INVOKABLE void accountRemovalFinished(const QString &userId, bool ok,
                                            bool cleanupIncomplete = false);
    Q_INVOKABLE void noteActivity();

    void setTimeoutMinutes(int minutes);
    void setLockWhenHidden(bool on);
    void setClearClipboard(bool on);
    Q_INVOKABLE void setWindowHidden(bool hidden);
    void setAccountSource(std::function<QStringList()> source);
    void setAccountRemover(std::function<void(const QString &)> remover);
    void setCleanupRetrier(
        std::function<bool(const QString &)> retrier);
    void refreshAccountCount();
    bool hasPendingCleanup(const QString &userId) const
    { return m_pendingCleanup.contains(userId); }
    void setShortcutAllowedCheck(std::function<bool(const QString &)> check)
    { m_shortcutAllowed = std::move(check); }
    void rememberClipboardHash(const QByteArray &hash);
    bool shouldClearClipboard(const QByteArray &hash) const;
    void forgetClipboardHashes();
    void setPendingActivation(const QString &accountUserId,
                              const QString &roomId, const QString &eventId,
                              const QString &threadRootId = QString());
    bool hasPendingActivation() const { return m_pending.valid(); }
    PendingActivation takePendingActivation();

    void setScryptLogNForTest(int logN)
    { m_logNForTest = qBound(kMinLogN, logN, kMaxLogN); }
    void setIdleTimeoutMsForTest(int ms) { m_testIdleMs = ms; }
    void setResetTimeoutMsForTest(int ms) { m_resetTimeoutMs = ms; }
    void setKdfDelayMsForTest(int ms) { m_kdfDelayMs = ms; }
    void setNowMsForTest(qint64 epochMs) { m_testNowMs = epochMs; }
    void invalidatePendingOperationForTest();

Q_SIGNALS:
    void stateChanged();
    void lockedChanged();
    void accountCountChanged();
    void retryAfterSecondsChanged();
    void verifyingChanged();
    void operationFinished(const QString &op, bool ok, const QString &error);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    enum class Operation { Unlock, Enable, Change, Disable };
    struct ParsedVerifier {
        bool valid = false;
        int logN = 0;
        int r = 0;
        int p = 0;
        QByteArray salt;
        QByteArray hash;
    };

    static ParsedVerifier parseVerifier(const QString &verifier);
    static QString makeVerifier(int logN, int r, int p,
                                const QByteArray &salt,
                                const QByteArray &hash);
    static QByteArray scrypt(const QByteArray &passcode,
                             const QByteArray &salt, int logN, int r, int p);
    static QString operationName(Operation op);
    void startOperation(Operation op, const QString &current,
                        const QString &next);
    void finishOperation(quint64 serial, Operation op, bool ok,
                         const QString &error, const QString &newVerifier);
    void setLastError(const QString &error);
    void recordFailure();
    void clearFailures();
    bool throttled() const;
    qint64 nowMs() const;
    QString normalized(const QString &passcode) const;

    void setLocked(bool locked);
    void lockNow(const QString &reason);
    void startIdleTimer();
    void stopIdleTimer();
    void startRetryTimer();
    void stopRetryTimer();
    int idleIntervalMs() const;
    void storeVerifier(const QString &verifier);
    void clearLockMaterial();
    void advanceReset();
    void finishReset();
    void failReset();
    void persistPendingCleanup();

    SettingsManager *m_settings = nullptr;
    bool m_locked = false;
    bool m_filterInstalled = false;
    int m_timeoutMinutes = kDefaultTimeoutMinutes;
    bool m_lockWhenHidden = true;
    bool m_clearClipboard = true;
    int m_accountCount = 0;
    int m_failedAttempts = 0;
    QString m_lastError;
    quint64 m_operationSerial = 1;
    quint64 m_activeOperation = 0;
    bool m_verifying = false;
    int m_logNForTest = 0;
    int m_kdfDelayMs = 0;
    int m_testIdleMs = -1;
    qint64 m_testNowMs = 0;
    QTimer m_idleTimer;
    QTimer m_retryTimer;
    std::function<QStringList()> m_accountSource;
    std::function<void(const QString &)> m_accountRemover;
    std::function<bool(const QString &)> m_cleanupRetrier;
    std::function<bool(const QString &)> m_shortcutAllowed;
    QList<QByteArray> m_clipboardHashes;
    PendingActivation m_pending;

    bool m_resetInProgress = false;
    bool m_resetCleanupIncomplete = false;
    QStringList m_pendingCleanup;
    QString m_resetError;
    QString m_resetPendingId;
    int m_resetRemoved = 0;
    QElapsedTimer m_resetElapsed;
    int m_resetTimeoutMs = 60000;
    QTimer m_resetTimer;
};
