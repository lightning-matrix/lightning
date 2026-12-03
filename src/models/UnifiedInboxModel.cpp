#include "models/UnifiedInboxModel.h"

#include "models/AccountActivityModel.h"

namespace {

void rememberId(QHash<QString, QStringList> &ids, int cap, const QString &uid,
                const QString &eventId)
{
    if (uid.isEmpty() || eventId.isEmpty())
        return;
    QStringList &list = ids[uid];
    if (list.contains(eventId))
        return;
    list.append(eventId);
    while (list.size() > cap)
        list.removeFirst();
}

bool hasId(const QHash<QString, QStringList> &ids, const QString &uid,
           const QString &eventId)
{
    if (eventId.isEmpty())
        return false;
    const auto it = ids.constFind(uid);
    return it != ids.cend() && it.value().contains(eventId);
}

}

UnifiedInboxModel::UnifiedInboxModel(AccountActivityModel *activity)
    : QAbstractListModel(activity)
    , m_activity(activity)
{
    if (m_activity) {
        connect(m_activity, &AccountActivityModel::liveStateChanged, this,
                [this](const QString &uid) {
            if (m_activity->liveStateOf(uid) != AccountActivityModel::Running)
                dropAccount(uid);
        });
    }
}

void UnifiedInboxModel::setEpochSource(std::function<quint64(const QString &)> epochOf)
{
    m_epochOf = std::move(epochOf);
}

int UnifiedInboxModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_entries.size());
}

QVariant UnifiedInboxModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const Entry &e = m_entries.at(index.row());
    switch (role) {
    case AccountUserIdRole: return e.accountUserId;
    case AccountLabelRole: return e.accountLabel;
    case RoomIdRole: return e.roomId;
    case RoomNameRole: return e.roomName;
    case SenderIdRole: return e.senderId;
    case SenderNameRole: return e.senderName;
    case PreviewRole: return e.preview;
    case UndecryptableRole: return e.undecryptable;
    case TimestampMsRole: return e.timestampMs;
    case EventIdRole: return e.eventId;
    case ThreadRootIdRole: return e.threadRootId;
    case HighlightRole: return e.highlight;
    default: return {};
    }
}

QHash<int, QByteArray> UnifiedInboxModel::roleNames() const
{
    return {
        { AccountUserIdRole, "accountUserId" },
        { AccountLabelRole, "accountLabel" },
        { RoomIdRole, "roomId" },
        { RoomNameRole, "roomName" },
        { SenderIdRole, "senderId" },
        { SenderNameRole, "senderName" },
        { PreviewRole, "preview" },
        { UndecryptableRole, "undecryptable" },
        { TimestampMsRole, "timestampMs" },
        { EventIdRole, "eventId" },
        { ThreadRootIdRole, "threadRootId" },
        { HighlightRole, "highlight" },
    };
}

bool UnifiedInboxModel::accepts(const QString &uid, quint64 epoch) const
{
    if (uid.isEmpty() || !m_activity || m_activity->isRemoved(uid)
        || uid == m_activity->activeUserId()
        || m_activity->liveStateOf(uid) != AccountActivityModel::Running)
        return false;
    return !m_epochOf || m_epochOf(uid) == epoch;
}

bool UnifiedInboxModel::add(quint64 epoch, const Entry &entry, const QString &replaces,
                            bool isDecryption)
{
    if (entry.roomId.isEmpty() || entry.eventId.isEmpty()
        || !accepts(entry.accountUserId, epoch))
        return false;
    // A redacted or already-dropped event cannot come back as a decryption.
    // A pending placeholder suppression survives unrelated redaction churn
    // until this decryption consumes it.
    if (isDecryption) {
        const bool blocked =
            wasSuppressed(entry.accountUserId, entry.eventId)
            || wasInvalidated(entry.accountUserId, entry.eventId)
            || wasEvicted(entry.accountUserId, entry.eventId)
            || (!replaces.isEmpty()
                && (wasSuppressed(entry.accountUserId, replaces)
                    || wasInvalidated(entry.accountUserId, replaces)
                    || wasEvicted(entry.accountUserId, replaces)));
        pendingDecryptionRetired(entry.accountUserId, entry.eventId);
        if (blocked)
            return false;
    }
    for (int i = 0; !replaces.isEmpty() && i < m_entries.size(); ++i) {
        Entry &old = m_entries[i];
        if (old.accountUserId != entry.accountUserId || old.eventId != replaces)
            continue;
        if (old.roomId != entry.roomId || old.senderId.isEmpty() || old.senderId != entry.senderId)
            return false;
        old.editId = entry.eventId;
        old.preview = entry.preview;
        old.highlight = entry.highlight;
        old.undecryptable = entry.undecryptable;
        const QModelIndex idx = index(i, 0);
        Q_EMIT dataChanged(idx, idx);
        return true;
    }
    // An edit of an unknown original keeps its own identity.
    for (int i = 0; i < m_entries.size(); ++i) {
        Entry &old = m_entries[i];
        if (old.accountUserId != entry.accountUserId || old.eventId != entry.eventId)
            continue;
        if (!old.editId.isEmpty())
            return false;
        old = entry;
        const QModelIndex idx = index(i, 0);
        Q_EMIT dataChanged(idx, idx);
        return true;
    }
    int at = 0;
    while (at < m_entries.size() && m_entries.at(at).timestampMs >= entry.timestampMs)
        ++at;
    if (at >= kMaxEntries)
        return false;
    beginInsertRows(QModelIndex(), at, at);
    m_entries.insert(at, entry);
    endInsertRows();
    if (m_entries.size() > kMaxEntries) {
        const int last = int(m_entries.size()) - 1;
        const Entry evicted = m_entries.at(last);
        if (evicted.undecryptable)
            rememberSuppressed(evicted.accountUserId, evicted.eventId);
        else
            rememberEvicted(evicted.accountUserId, evicted.eventId);
        beginRemoveRows(QModelIndex(), last, last);
        m_entries.removeLast();
        endRemoveRows();
    }
    Q_EMIT countChanged();
    return true;
}

void UnifiedInboxModel::dropWhere(const std::function<bool(const Entry &)> &drop,
                                  const std::function<void(const Entry &)> &removed)
{
    bool didRemove = false;
    for (int i = int(m_entries.size()) - 1; i >= 0; --i) {
        if (!drop(m_entries.at(i)))
            continue;
        if (removed)
            removed(m_entries.at(i));
        beginRemoveRows(QModelIndex(), i, i);
        m_entries.removeAt(i);
        endRemoveRows();
        didRemove = true;
    }
    if (didRemove)
        Q_EMIT countChanged();
}

void UnifiedInboxModel::rememberInvalidated(const QString &uid, const QString &eventId)
{
    rememberId(m_invalidated, kMaxInvalidatedPerAccount, uid, eventId);
}

bool UnifiedInboxModel::wasInvalidated(const QString &uid, const QString &eventId) const
{
    return hasId(m_invalidated, uid, eventId);
}

void UnifiedInboxModel::rememberEvicted(const QString &uid, const QString &eventId)
{
    rememberId(m_evicted, kMaxEvictedPerAccount, uid, eventId);
}

bool UnifiedInboxModel::wasEvicted(const QString &uid, const QString &eventId) const
{
    return hasId(m_evicted, uid, eventId);
}

void UnifiedInboxModel::rememberSuppressed(const QString &uid, const QString &eventId)
{
    if (uid.isEmpty() || eventId.isEmpty() || !wasProducerPending(uid, eventId))
        return;
    m_suppress[uid].insert(eventId);
}

bool UnifiedInboxModel::wasSuppressed(const QString &uid, const QString &eventId) const
{
    if (eventId.isEmpty())
        return false;
    const auto it = m_suppress.constFind(uid);
    return it != m_suppress.cend() && it.value().contains(eventId);
}

bool UnifiedInboxModel::wasProducerPending(const QString &uid, const QString &eventId) const
{
    if (eventId.isEmpty())
        return false;
    const auto it = m_producerPending.constFind(uid);
    return it != m_producerPending.cend() && it.value().contains(eventId);
}

void UnifiedInboxModel::pendingDecryptionArrived(const QString &uid, const QString &eventId)
{
    if (!m_activity || uid.isEmpty() || eventId.isEmpty()
        || m_activity->isRemoved(uid)
        || m_activity->liveStateOf(uid) != AccountActivityModel::Running)
        return;
    m_producerPending[uid].insert(eventId);
}

void UnifiedInboxModel::pendingDecryptionRetired(const QString &uid, const QString &eventId)
{
    if (uid.isEmpty() || eventId.isEmpty())
        return;
    if (auto it = m_producerPending.find(uid); it != m_producerPending.end()) {
        it.value().remove(eventId);
        if (it.value().isEmpty())
            m_producerPending.erase(it);
    }
    if (auto it = m_suppress.find(uid); it != m_suppress.end()) {
        it.value().remove(eventId);
        if (it.value().isEmpty())
            m_suppress.erase(it);
    }
}

void UnifiedInboxModel::dropAccount(const QString &uid)
{
    dropWhere([&uid](const Entry &e) { return e.accountUserId == uid; });
    // A re-admitted account starts a new host epoch with no invalidation memory.
    m_invalidated.remove(uid);
    m_evicted.remove(uid);
    m_producerPending.remove(uid);
    m_suppress.remove(uid);
}

void UnifiedInboxModel::dropRoom(const QString &uid, const QString &roomId)
{
    dropWhere(
        [&](const Entry &e) { return e.accountUserId == uid && e.roomId == roomId; },
        [this, &uid](const Entry &e) {
            if (e.undecryptable)
                rememberSuppressed(uid, e.eventId);
            else
                rememberInvalidated(uid, e.eventId);
        });
}

void UnifiedInboxModel::dropRoomPlaceholder(const QString &uid, const QString &roomId,
                                           const QString &eventId)
{
    dropWhere([&](const Entry &e) {
        return e.undecryptable && e.accountUserId == uid && e.roomId == roomId && e.eventId == eventId;
    });
}

void UnifiedInboxModel::dropEvent(const QString &uid, const QString &eventId,
                                  bool invalidateEvenIfAbsent, bool pendingDecryption)
{
    if (pendingDecryption && wasProducerPending(uid, eventId))
        rememberSuppressed(uid, eventId);
    else if (invalidateEvenIfAbsent)
        rememberInvalidated(uid, eventId);
    dropWhere(
        [&](const Entry &e) {
            return e.accountUserId == uid && (e.eventId == eventId || e.editId == eventId);
        },
        [this, &uid](const Entry &e) {
            if (e.undecryptable)
                rememberSuppressed(uid, e.eventId);
            else
                rememberInvalidated(uid, e.eventId);
        });
}

void UnifiedInboxModel::decryptionConsumed(const QString &uid, const QString &eventId)
{
    pendingDecryptionRetired(uid, eventId);
}

void UnifiedInboxModel::dropDecryptedEvent(const QString &uid, const QString &eventId)
{
    dropWhere(
        [&](const Entry &e) {
            return e.accountUserId == uid && (e.eventId == eventId || e.editId == eventId);
        },
        [this, &uid](const Entry &e) {
            if (!e.undecryptable)
                rememberInvalidated(uid, e.eventId);
        });
}

void UnifiedInboxModel::dropBacklogOutside(const QString &uid, const QSet<QString> &unreadRooms)
{
    dropWhere(
        [&](const Entry &e) {
            return e.backlog && e.accountUserId == uid && !unreadRooms.contains(e.roomId);
        },
        [this, &uid](const Entry &e) {
            if (e.undecryptable)
                rememberSuppressed(uid, e.eventId);
            else
                rememberInvalidated(uid, e.eventId);
        });
}

QVariantMap UnifiedInboxModel::entryAt(int row) const
{
    QVariantMap m;
    if (row < 0 || row >= m_entries.size())
        return m;
    const QHash<int, QByteArray> names = roleNames();
    const QModelIndex idx = index(row, 0);
    for (auto it = names.cbegin(); it != names.cend(); ++it)
        m.insert(QString::fromLatin1(it.value()), data(idx, it.key()));
    return m;
}
