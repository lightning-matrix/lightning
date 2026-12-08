#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>

class AccountActivityModel;

// Labs (live accounts): what the OTHER live accounts received that would have
// notified, newest first, for the Activity panel's "From your other accounts"
// list. Held in memory only, never persisted (§6).
//
// A child of the AccountActivityModel it is given, so it exists exactly while
// Labs is on. An account's rows go as soon as that account stops being a
// Running background account (switched to, paused, stopped, removed), and
// add() refuses an account that is not Running or whose host epoch is not the
// pool's current one, so a retired host's late event never lands here.
class UnifiedInboxModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("UnifiedInboxModel is exposed via app.unifiedInbox")
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Roles {
        AccountUserIdRole = Qt::UserRole + 1,
        AccountLabelRole,
        RoomIdRole,
        RoomNameRole,
        SenderIdRole,
        SenderNameRole,
        PreviewRole,
        UndecryptableRole,
        TimestampMsRole,
        EventIdRole,
        ThreadRootIdRole,
        HighlightRole,
    };

    struct Entry {
        QString accountUserId;
        QString accountLabel;
        QString roomId;
        QString roomName;
        QString senderId;
        QString senderName;
        QString preview;
        QString eventId;
        QString threadRootId;
        qint64 timestampMs = 0;
        bool highlight = false;
        bool undecryptable = false;
        // Older than the account's catch-up floor: kept only while its room is unread.
        bool backlog = false;
        QString editId;
    };

    static constexpr int kMaxEntries = 100;
    // Real invalidations outlive the bridge's pending-UTD window (2048), so an
    // ordinary row eviction cannot push one out. Cap-evicted rows have their
    // own set. All are per account and cleared when it leaves Running.
    static constexpr int kMaxInvalidatedPerAccount = 2048;
    static constexpr int kMaxEvictedPerAccount = 2048;

    explicit UnifiedInboxModel(AccountActivityModel *activity);

    // The pool's current epoch for an account; unset accepts any epoch.
    void setEpochSource(std::function<quint64(const QString &)> epochOf);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    int count() const { return int(m_entries.size()); }

    // A second copy of an event (its late decryption) replaces the first; an
    // edit updates its original's row only when the room and sender match.
    // A decryption whose id was invalidated while the host's UTD cache may
    // already have evicted it must not recreate the row.
    bool add(quint64 epoch, const Entry &entry, const QString &replaces = {},
             bool isDecryption = false);
    void dropAccount(const QString &uid);
    void dropRoom(const QString &uid, const QString &roomId);
    void dropRoomPlaceholder(const QString &uid, const QString &roomId, const QString &eventId);
    // invalidateEvenIfAbsent is for a redaction: the id stays invalid even
    // when no row was showing it. pendingDecryption puts it in the set that
    // survives unrelated churn until a decryption consumes it.
    void dropEvent(const QString &uid, const QString &eventId,
                   bool invalidateEvenIfAbsent = false,
                   bool pendingDecryption = false);
    // A decryption that has arrived cannot arrive again: finish its pending
    // suppression even when the event is rejected or skipped.
    void decryptionConsumed(const QString &uid, const QString &eventId);
    // The producer holds this UTD pending or in flight; its decryption can
    // still arrive. It stays until the producer retires the id or the
    // decryption is consumed.
    void pendingDecryptionArrived(const QString &uid, const QString &eventId);
    // Definitive retirement: the producer dropped the id, the decryption
    // arrived, or the host/account ends.
    void pendingDecryptionRetired(const QString &uid, const QString &eventId);
    // Remove the placeholder this decryption completed without turning that
    // removal into a suppression for a decryption that already arrived.
    void dropDecryptedEvent(const QString &uid, const QString &eventId);
    void dropBacklogOutside(const QString &uid, const QSet<QString> &unreadRooms);

    Q_INVOKABLE QVariantMap entryAt(int row) const;

Q_SIGNALS:
    void countChanged();

private:
    bool accepts(const QString &uid, quint64 epoch) const;
    void dropWhere(const std::function<bool(const Entry &)> &drop,
                   const std::function<void(const Entry &)> &removed = {});
    void rememberInvalidated(const QString &uid, const QString &eventId);
    bool wasInvalidated(const QString &uid, const QString &eventId) const;
    void rememberEvicted(const QString &uid, const QString &eventId);
    bool wasEvicted(const QString &uid, const QString &eventId) const;
    void rememberSuppressed(const QString &uid, const QString &eventId);
    bool wasSuppressed(const QString &uid, const QString &eventId) const;
    bool wasProducerPending(const QString &uid, const QString &eventId) const;

    AccountActivityModel *m_activity;
    std::function<quint64(const QString &)> m_epochOf;
    QList<Entry> m_entries;
    QHash<QString, QStringList> m_invalidated;
    QHash<QString, QStringList> m_evicted;
    QHash<QString, QSet<QString>> m_producerPending;
    QHash<QString, QSet<QString>> m_suppress;
};
