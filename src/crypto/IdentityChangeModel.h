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

    Q_INVOKABLE void roomViewOpened(const QString &roomId);
    Q_INVOKABLE void roomViewClosed(const QString &roomId);

    Q_INVOKABLE int warningCount(const QString &roomId) const;
    Q_INVOKABLE int loadState(const QString &roomId) const;
    Q_INVOKABLE QVariantList warnings(const QString &roomId) const;
    Q_INVOKABLE QString warningKind(const QString &roomId,
                                    const QString &userId) const;
    Q_INVOKABLE QString failureCategory(const QString &roomId) const;

Q_SIGNALS:
    void warningsChanged(const QString &roomId);

private:
    struct Room {
        quint64 generation = 0;
        quint64 revision = 0;
        LoadState state = Loading;
        QString failureCategory;
        QMap<QString, QString> warnings;
    };

    void applyEvent(const QVariantMap &event);
    static bool isWarningKind(const QString &kind);
    static bool isFailureCategory(const QString &category);

    MatrixClient *m_client = nullptr;
    quint64 m_lifecycle = 0;
    QHash<QString, Room> m_rooms;
    // Survives close so a queued snapshot from the previous subscription
    // cannot become the new one's baseline.
    QHash<QString, quint64> m_lastGenerations;
};
