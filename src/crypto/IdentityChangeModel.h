#pragma once

#include <QHash>
#include <QMap>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;

// Room-scoped SDK identity warnings. Only PinViolation and
// VerificationViolation are warnings; Pinned, Verified and membership removal
// remove an entry and never become a trust value here.
class IdentityChangeModel : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int pendingRevision READ pendingRevision NOTIFY pendingActionsChanged)
    // QML bindings that call warningCount()/warnings() refresh on each change.
    Q_PROPERTY(int warningsRevision READ warningsRevision NOTIFY warningsRevisionChanged)
    // As above for bannerCount(), which also follows room sizes and direct chats.
    Q_PROPERTY(int bannerRevision READ bannerRevision NOTIFY bannerRevisionChanged)

public:
    enum LoadState {
        Idle = 0,
        Loading = 1,
        Ready = 2,
        Failed = 3,
    };
    Q_ENUM(LoadState)

    explicit IdentityChangeModel(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    MatrixClient *client() const { return m_client; }

    // Account/session lifetime changed: drop every room record.
    void resetForAccount();

    Q_INVOKABLE void roomViewOpened(const QString &roomId, quint64 lifecycle,
                                    quint64 generation);
    Q_INVOKABLE void roomViewClosed(const QString &roomId);

    Q_INVOKABLE int warningCount(const QString &roomId) const;
    /// The warnings worth a banner. In a large room a changed identity of
    /// someone the user never verified and has no direct chat with is left to
    /// warnings() and the member list; a broken verification always counts,
    /// and so does everyone while the size of the room is not known.
    Q_INVOKABLE int bannerCount(const QString &roomId) const;
    Q_INVOKABLE int loadState(const QString &roomId) const;
    Q_INVOKABLE QVariantList warnings(const QString &roomId) const;
    Q_INVOKABLE QString warningKind(const QString &roomId,
                                    const QString &userId) const;
    Q_INVOKABLE QString warningFingerprint(const QString &roomId,
                                           const QString &userId) const;
    Q_INVOKABLE quint64 warningLifecycle(const QString &roomId) const;
    Q_INVOKABLE quint64 warningRevision(const QString &roomId) const;
    Q_INVOKABLE QString failureCategory(const QString &roomId) const;
    Q_INVOKABLE bool isActionPending(const QString &roomId,
                                     const QString &userId) const;
    // Both bind to the reviewed fingerprint and lifecycle; a changed identity
    // is refused locally before any SDK write.
    Q_INVOKABLE bool acknowledgePin(const QString &roomId, const QString &userId,
                                    const QString &fingerprint,
                                    quint64 lifecycle);
    Q_INVOKABLE bool withdrawVerification(const QString &roomId,
                                          const QString &userId,
                                          const QString &fingerprint,
                                          quint64 lifecycle);

    int pendingRevision() const { return m_pendingRevision; }
    int warningsRevision() const { return m_warningsRevision; }
    int bannerRevision() const { return m_bannerRevision; }

Q_SIGNALS:
    void warningsChanged(const QString &roomId);
    void warningsRevisionChanged();
    void bannerRevisionChanged();
    void pendingActionChanged(const QString &roomId, const QString &userId);
    void pendingActionsChanged();
    void identityActionFinished(const QString &roomId, const QString &userId,
                                const QString &action, bool ok,
                                const QString &category);

private:
    struct Room {
        quint64 lifecycle = 0;
        quint64 generation = 0;
        quint64 revision = 0;
        LoadState state = Loading;
        QString failureCategory;
        QMap<QString, QString> warnings;
        QMap<QString, QString> fingerprints;
    };
    struct PendingAction {
        QString roomId;
        QString userId;
        QString action;
    };

    bool startAction(const QString &roomId, const QString &userId,
                     const QString &expectedKind, const QString &fingerprint,
                     quint64 lifecycle, const QString &action);
    void finishAction(quint64 opId, bool ok, const QString &category);
    void applyEvent(const QVariantMap &event);
    void notifyWarningsChanged(const QString &roomId);
    void refreshBannerCounts();
    static bool isWarningKind(const QString &kind);
    static bool isFailureCategory(const QString &category);

    MatrixClient *m_client = nullptr;
    quint64 m_lifecycle = 0;
    quint64 m_nextOpId = 0;
    int m_pendingRevision = 0;
    int m_warningsRevision = 0;
    int m_bannerRevision = 0;
    QHash<QString, int> m_bannerCounts;
    QHash<QString, Room> m_rooms;
    QHash<quint64, PendingAction> m_pending;
};
