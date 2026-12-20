#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QObject>
#include <QSortFilterProxyModel>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>
#include <QtQmlIntegration/qqmlintegration.h>

// The active account's SDK send queue. Rows are keyed by the session
// generation plus (room, transaction), never by a row index, so a stale click
// after an account switch cannot address a different account.
class MatrixClient;

class OutboxModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("OutboxModel is exposed via app.outbox")
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(int pendingCount READ pendingCount NOTIFY countChanged)
    Q_PROPERTY(QString health READ health NOTIFY healthChanged)
    Q_PROPERTY(QAbstractItemModel *unsentItems READ unsentItems CONSTANT)

public:
    enum Roles {
        RoomIdRole = Qt::UserRole + 1,
        RoomNameRole,
        TransactionIdRole,
        ThreadRootRole,
        PreviewRole,
        AttachmentRole,
        StateRole,
        ProgressRole,
        ProgressRestartedRole,
        RetryableRole,
        CancelableRole,
        ErrorCategoryRole,
        RetryAfterRole,
    };
    Q_ENUM(Roles)

    explicit OutboxModel(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    // Drops every row and starts a new session generation; the active account
    // changed and the SDK queue belongs to the previous one.
    void clear();
    void refresh();

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return int(m_rows.size()); }
    int pendingCount() const;
    QString health() const { return m_health; }
    QAbstractItemModel *unsentItems() const { return m_unsentItems; }

    Q_INVOKABLE bool retry(const QString &roomId, const QString &transactionId);
    Q_INVOKABLE bool cancel(const QString &roomId, const QString &transactionId);
    Q_INVOKABLE void openConversation(const QString &roomId,
                                      const QString &threadRoot);

Q_SIGNALS:
    void countChanged();
    void healthChanged();
    void openConversationRequested(const QString &roomId,
                                   const QString &threadRoot);

private:
    struct Row {
        QString roomId;
        QString roomName;
        QString transactionId;
        QString threadRoot;
        QString preview;
        QVariantMap attachment;
        QString state;
        QVariantMap progress;
        bool progressRestarted = false;
        bool retryable = false;
        bool cancelable = false;
        QString errorCategory;
        qint64 retryAfterMs = 0;
    };
    struct PendingAction {
        enum Type { Retry, Cancel };
        Type type = Retry;
        QString key;
    };

    QString keyFor(const QString &roomId, const QString &transactionId) const;
    int indexOfKey(const QString &key) const;
    void replaceRows(const QVariantList &rows);
    void setRowState(int index, const QString &state);
    void applyRows(bool snapshot, quint64 revision, const QString &health,
                   const QVariantList &rows);

    MatrixClient *m_client = nullptr;
    QSortFilterProxyModel *m_unsentItems;
    QVector<Row> m_rows;
    QHash<quint64, PendingAction> m_pendingActions;
    QString m_health = QStringLiteral("unavailable");
    quint64 m_revision = 0;
    quint64 m_generation = 0;
    bool m_snapshotSeen = false;
};
