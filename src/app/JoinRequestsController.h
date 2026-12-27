#pragma once

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;

// Requests to join (knocks) of the rooms whose member snapshot was read, for a
// viewer who may accept or refuse them.
class JoinRequestsController : public QObject
{
    Q_OBJECT
    // Read in a binding beside the calls below: a call alone does not re-run.
    Q_PROPERTY(int revision READ revision NOTIFY changed)

public:
    explicit JoinRequestsController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setLogoutPending(bool pending);
    void resetForAccountChange() { clear(); }

    int revision() const { return m_revision; }
    Q_INVOKABLE int countFor(const QString &roomId) const;
    // Newest first, each with canAccept, canRefuse, busy and error.
    Q_INVOKABLE QVariantList rowsFor(const QString &roomId) const;
    Q_INVOKABLE void accept(const QString &roomId, const QString &userId,
                            const QString &eventId)
    { answer(roomId, userId, eventId, true); }
    Q_INVOKABLE void refuse(const QString &roomId, const QString &userId,
                            const QString &eventId)
    { answer(roomId, userId, eventId, false); }

    static constexpr int kAnswerMs = 90000;
    void setAnswerMsForTest(int ms) { m_answerMs = ms; }

Q_SIGNALS:
    void changed();

private:
    struct Room {
        QVariantList rows;
        int total = 0;
        bool canInvite = false;
        bool canKick = false;
        qlonglong ownLevel = 0;
    };
    struct Pending {
        QString roomId;
        QString userId;
        QString eventId;
        bool accept;
        bool late = false;
    };

    void clear();
    void touch();
    void onSnapshot(quint64 opId, const QString &roomId, const QVariantMap &snapshot);
    void answer(const QString &roomId, const QString &userId, const QString &eventId,
                bool accept);
    void settle(quint64 opId, const QString &roomId, const QString &userId,
                const QString &operation, bool ok, const QString &category);
    void expire(quint64 opId);
    bool open(const QVariantMap &row) const;
    bool busy(const QString &eventId) const;

    MatrixClient *m_client = nullptr;
    QHash<QString, Room> m_rooms;
    QHash<QString, quint64> m_snapshotOps;
    QHash<quint64, Pending> m_pending;
    QHash<QString, QString> m_errors;
    // Answered requests, by event id, until a snapshot no longer lists them.
    QHash<QString, QString> m_answered;
    int m_revision = 0;
    quint64 m_generation = 0;
    bool m_logoutPending = false;
    int m_answerMs = kAnswerMs;
};
