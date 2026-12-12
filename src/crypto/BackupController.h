#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;

class BackupController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QString lastAction READ lastAction NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    Q_PROPERTY(QString errorCategory READ errorCategory NOTIFY stateChanged)
    Q_PROPERTY(bool passwordRequired READ passwordRequired NOTIFY stateChanged)
    Q_PROPERTY(bool wrongPassword READ wrongPassword NOTIFY stateChanged)
    Q_PROPERTY(QString approvalUrl READ approvalUrl NOTIFY stateChanged)
    Q_PROPERTY(bool cancelling READ cancelling NOTIFY stateChanged)
    Q_PROPERTY(QString notice READ notice NOTIFY stateChanged)
    // One-time: the new recovery key after "enable" / "reset_key" or a
    // cross-signing action that minted one. Shown, then dismissed.
    Q_PROPERTY(QString recoveryKey READ recoveryKey NOTIFY stateChanged)
    Q_PROPERTY(bool savedRecoveryKeyPending READ savedRecoveryKeyPending
                   NOTIFY stateChanged)
    Q_PROPERTY(QString backupState READ backupState NOTIFY progressChanged)
    Q_PROPERTY(QString uploadState READ uploadState NOTIFY progressChanged)
    Q_PROPERTY(qint64 backedUp READ backedUp NOTIFY progressChanged)
    Q_PROPERTY(qint64 total READ total NOTIFY progressChanged)
    Q_PROPERTY(bool progressAnswered READ progressAnswered NOTIFY progressChanged)
    Q_PROPERTY(bool setupInterrupted READ setupInterrupted
                   NOTIFY setupInterruptedChanged)
    Q_PROPERTY(bool progressCountsObserved READ progressCountsObserved
                   NOTIFY progressChanged)

public:
    explicit BackupController(QObject *parent = nullptr);
    void setClient(MatrixClient *client);

    bool busy() const { return m_op != 0; }
    QString lastAction() const { return m_lastAction; }
    QString error() const { return m_error; }
    QString errorCategory() const { return m_errorCategory; }
    bool passwordRequired() const { return m_passwordRequired; }
    bool wrongPassword() const { return m_wrongPassword; }
    QString approvalUrl() const { return m_approvalUrl; }
    bool cancelling() const { return m_cancelling; }
    QString notice() const;
    QString recoveryKey() const { return m_recoveryKey; }
    bool hasDisplayedRecoveryKey() const { return !m_recoveryKey.isEmpty(); }
    bool savedRecoveryKeyPending() const { return m_savedRecoveryKeyPending; }
    QString accountUserId() const { return m_accountUserId; }
    quint64 sessionGeneration() const { return m_sessionGeneration; }
    QString backupState() const { return m_backupState; }
    QString uploadState() const { return m_uploadState; }
    qint64 backedUp() const { return m_backedUp; }
    qint64 total() const { return m_total; }
    bool progressAnswered() const { return m_progressAnswered; }
    bool setupInterrupted() const { return m_setupInterrupted; }
    // The translated guidance for an interrupted setup, or an empty string.
    QString setupInterruptedGuidance() const;
    bool progressCountsObserved() const { return m_progressCountsObserved; }

    // The only approval pages Lightning opens: https, or http on a loopback
    // host (a local test server). Anything else from the server is refused.
    static bool isSafeApprovalUrl(const QString &url);

    static QString recoveryFailureText(const QString &category,
                                       bool sessionVerified = false,
                                       bool becameVerified = false);

    Q_INVOKABLE void runAction(const QString &action);
    Q_INVOKABLE void runCrossSigning(const QString &action,
                                     const QString &currentRecoveryKey,
                                     bool replaceRecoveryKey);
    Q_INVOKABLE void submitPassword(const QString &password);
    Q_INVOKABLE void cancelAuth();
    Q_INVOKABLE void requestProgress();
    Q_INVOKABLE QVariantMap signOutKeyRisk(const QString &recoveryState,
                                           int backupOnServer,
                                           const QVariantList &devices) const;
    Q_INVOKABLE void dismissRecoveryKey();
    Q_INVOKABLE void acknowledgeSavedRecoveryKey();

Q_SIGNALS:
    void stateChanged();
    void progressChanged();
    void cryptoHealthStale();
    void setupInterruptedChanged();

private:
    void resetSession(const QString &userId);
    bool clientContextCurrent() const;
    void clearAuth();
    void setSetupInterrupted(bool interrupted);
    void requestCancel(const QString &reason);
    QString failureText(const QString &category) const;
    QString reconciliationText(const QString &category) const;
    void showReconciliation(const QString &category);
    MatrixClient *m_client = nullptr;
    QString m_accountUserId;
    quint64 m_sessionGeneration = 0;
    quint64 m_op = 0;
    QString m_lastAction;
    QString m_error;
    QString m_errorCategory;
    bool m_passwordRequired = false;
    bool m_wrongPassword = false;
    QString m_approvalUrl;
    bool m_cancelling = false;
    QString m_cancelReason;
    QString m_notice;
    QString m_recoveryKey;
    bool m_savedRecoveryKeyPending = false;
    quint64 m_savedKeyAttempt = 0;
    bool m_setupInterrupted = false;
    QString m_recoveryKeyId;
    QString m_reconciliation;
    QString m_pendingReconciliation;
    bool m_reconciliationInNotice = false;
    QString m_backupState;
    QString m_uploadState;
    qint64 m_backedUp = 0;
    qint64 m_total = 0;
    bool m_progressAnswered = false;
    bool m_progressCountsObserved = false;
    quint64 m_progressRequest = 0;
};
