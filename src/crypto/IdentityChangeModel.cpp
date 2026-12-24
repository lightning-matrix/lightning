#include "crypto/IdentityChangeModel.h"

#include "matrix/MatrixClient.h"

#include <QSet>

#include <algorithm>

IdentityChangeModel::IdentityChangeModel(QObject *parent)
    : QObject(parent)
{
}

void IdentityChangeModel::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    if (m_client) {
        connect(m_client, &MatrixClient::identityWarningsChanged,
                this, &IdentityChangeModel::applyEvent);
        connect(m_client, &MatrixClient::roomViewOpened,
                this, &IdentityChangeModel::roomViewOpened);
        connect(m_client, &MatrixClient::roomViewClosed,
                this, &IdentityChangeModel::roomViewClosed);
        connect(m_client, &MatrixClient::identityActionFinished, this,
                [this](quint64 opId, const QString &, const QString &, bool ok,
                       const QString &category, bool, bool, bool) {
                    finishAction(opId, ok, category);
                });
        connect(m_client, &MatrixClient::roomsChanged,
                this, &IdentityChangeModel::refreshBannerCounts);
        connect(m_client, &MatrixClient::loggedOut,
                this, &IdentityChangeModel::resetForAccount);
    }
    resetForAccount();
}

void IdentityChangeModel::resetForAccount()
{
    const QStringList rooms = m_rooms.keys();
    m_rooms.clear();
    m_pending.clear();
    ++m_pendingRevision;
    Q_EMIT pendingActionsChanged();
    m_lifecycle = 0;
    if (rooms.isEmpty())
        notifyWarningsChanged(QString());
    else
        for (const QString &roomId : rooms)
            notifyWarningsChanged(roomId);
}

void IdentityChangeModel::notifyWarningsChanged(const QString &roomId)
{
    ++m_warningsRevision;
    Q_EMIT warningsChanged(roomId);
    Q_EMIT warningsRevisionChanged();
    refreshBannerCounts();
}

void IdentityChangeModel::refreshBannerCounts()
{
    QHash<QString, int> counts;
    for (auto it = m_rooms.cbegin(); it != m_rooms.cend(); ++it) {
        if (!it->warnings.isEmpty())
            counts.insert(it.key(), bannerCount(it.key()));
    }
    if (counts == m_bannerCounts)
        return;
    m_bannerCounts = counts;
    ++m_bannerRevision;
    Q_EMIT bannerRevisionChanged();
}

void IdentityChangeModel::roomViewOpened(const QString &roomId,
                                         quint64 lifecycle,
                                         quint64 generation)
{
    if (roomId.isEmpty())
        return;
    if (lifecycle == 0 || generation == 0) {
        // Still loading, but with no subscription identity to accept yet.
        if (!m_rooms.contains(roomId)) {
            m_rooms.insert(roomId, Room{});
            notifyWarningsChanged(roomId);
        }
        return;
    }
    if (lifecycle < m_lifecycle)
        return;

    QStringList retired;
    if (lifecycle > m_lifecycle) {
        m_lifecycle = lifecycle;
        retired = m_rooms.keys();
        m_rooms.clear();
    }

    auto it = m_rooms.find(roomId);
    if (it == m_rooms.end())
        it = m_rooms.insert(roomId, Room{});
    else if (it->lifecycle == lifecycle && it->generation == generation) {
        // A duplicate pane repeats the same subscription binding.
        retired.removeAll(roomId);
        for (const QString &room : retired)
            notifyWarningsChanged(room);
        return;
    }

    Room &room = *it;
    room = Room{};
    room.lifecycle = lifecycle;
    room.generation = generation;
    room.state = Loading;
    notifyWarningsChanged(roomId);
    retired.removeAll(roomId);
    for (const QString &room : retired)
        notifyWarningsChanged(room);
}

void IdentityChangeModel::roomViewClosed(const QString &roomId)
{
    if (m_rooms.remove(roomId))
        notifyWarningsChanged(roomId);
}

int IdentityChangeModel::warningCount(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? 0 : it->warnings.size();
}

int IdentityChangeModel::bannerCount(const QString &roomId) const
{
    constexpr int kLargeRoomMembers = 50;
    const auto it = m_rooms.constFind(roomId);
    if (it == m_rooms.constEnd() || it->warnings.isEmpty())
        return 0;
    const int all = it->warnings.size();
    if (!m_client)
        return all;
    const QList<RoomInfo> rooms = m_client->rooms();
    const auto room = std::find_if(
        rooms.cbegin(), rooms.cend(),
        [&roomId](const RoomInfo &info) { return info.id == roomId; });
    if (room == rooms.cend() || room->joinedMemberCount <= kLargeRoomMembers)
        return all;
    QSet<QString> contacts;
    for (const RoomInfo &info : rooms) {
        if (!info.isDirect || info.membership != RoomInfo::Joined)
            continue;
        contacts.insert(info.directUserId);
        for (const QString &userId : info.directUserIds)
            contacts.insert(userId);
    }
    int count = 0;
    for (auto warning = it->warnings.cbegin(); warning != it->warnings.cend();
         ++warning) {
        if (warning.value() != QLatin1String("pin_violation")
            || contacts.contains(warning.key()))
            ++count;
    }
    return count;
}

int IdentityChangeModel::loadState(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? Idle : it->state;
}

QVariantList IdentityChangeModel::warnings(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    if (it == m_rooms.constEnd() || it->state != Ready)
        return {};
    QVariantList list;
    list.reserve(it->warnings.size());
    for (auto warning = it->warnings.cbegin(); warning != it->warnings.cend();
         ++warning) {
        QVariantMap entry;
        entry.insert(QStringLiteral("userId"), warning.key());
        entry.insert(QStringLiteral("kind"), warning.value());
        QString displayName;
        QString avatarUrl;
        if (m_client) {
            displayName = m_client->displayNameFor(roomId, warning.key());
            avatarUrl = m_client->avatarMxcFor(roomId, warning.key());
        }
        entry.insert(QStringLiteral("displayName"),
                     displayName.isEmpty() ? warning.key() : displayName);
        entry.insert(QStringLiteral("avatarUrl"), avatarUrl);
        entry.insert(QStringLiteral("fingerprint"),
                     it->fingerprints.value(warning.key()));
        list.append(entry);
    }
    return list;
}

QString IdentityChangeModel::warningKind(const QString &roomId,
                                         const QString &userId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? QString()
                                    : it->warnings.value(userId);
}

QString IdentityChangeModel::warningFingerprint(const QString &roomId,
                                               const QString &userId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? QString()
                                    : it->fingerprints.value(userId);
}

quint64 IdentityChangeModel::warningLifecycle(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? 0 : it->lifecycle;
}

quint64 IdentityChangeModel::warningRevision(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? 0 : it->revision;
}

QString IdentityChangeModel::failureCategory(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? QString() : it->failureCategory;
}

bool IdentityChangeModel::isActionPending(const QString &roomId,
                                          const QString &userId) const
{
    for (const PendingAction &pending : m_pending) {
        if (pending.roomId == roomId && pending.userId == userId)
            return true;
    }
    return false;
}

bool IdentityChangeModel::startAction(const QString &roomId,
                                      const QString &userId,
                                      const QString &expectedKind,
                                      const QString &fingerprint,
                                      quint64 lifecycle,
                                      const QString &action)
{
    if (!m_client || isActionPending(roomId, userId))
        return false;
    const auto it = m_rooms.constFind(roomId);
    if (it == m_rooms.constEnd() || it->lifecycle != lifecycle
        || lifecycle == 0
        || it->warnings.value(userId) != expectedKind
        || fingerprint.isEmpty()
        || it->fingerprints.value(userId) != fingerprint) {
        Q_EMIT identityActionFinished(roomId, userId, action, false,
                                      QStringLiteral("invalid"));
        return false;
    }
    // Keep model ids out of the client's small sequential operation range so
    // a generic identity envelope cannot be mistaken for display-name work.
    constexpr quint64 kOpIdBase = quint64(1) << 40;
    const quint64 opId = kOpIdBase + (++m_nextOpId);
    m_pending.insert(opId, PendingAction{roomId, userId, action});
    ++m_pendingRevision;
    Q_EMIT pendingActionChanged(roomId, userId);
    Q_EMIT pendingActionsChanged();
    const bool accepted = action == QLatin1String("pin")
        ? m_client->pinIdentity(userId, fingerprint, lifecycle, opId)
        : m_client->withdrawIdentityVerification(userId, fingerprint,
                                                 lifecycle, opId);
    if (!accepted) {
        m_pending.remove(opId);
        ++m_pendingRevision;
        Q_EMIT pendingActionChanged(roomId, userId);
        Q_EMIT pendingActionsChanged();
        Q_EMIT identityActionFinished(roomId, userId, action, false,
                                      QStringLiteral("unavailable"));
    }
    return accepted;
}

bool IdentityChangeModel::acknowledgePin(const QString &roomId,
                                         const QString &userId,
                                         const QString &fingerprint,
                                         quint64 lifecycle)
{
    return startAction(roomId, userId, QStringLiteral("pin_violation"),
                       fingerprint, lifecycle, QStringLiteral("pin"));
}

bool IdentityChangeModel::withdrawVerification(const QString &roomId,
                                               const QString &userId,
                                               const QString &fingerprint,
                                               quint64 lifecycle)
{
    return startAction(roomId, userId,
                       QStringLiteral("verification_violation"), fingerprint,
                       lifecycle, QStringLiteral("withdraw_verification"));
}

void IdentityChangeModel::finishAction(quint64 opId, bool ok,
                                       const QString &category)
{
    const auto it = m_pending.find(opId);
    if (it == m_pending.end())
        return;
    const PendingAction pending = *it;
    m_pending.erase(it);
    ++m_pendingRevision;
    Q_EMIT pendingActionChanged(pending.roomId, pending.userId);
    Q_EMIT pendingActionsChanged();
    Q_EMIT identityActionFinished(pending.roomId, pending.userId,
                                  pending.action, ok, category);
}

bool IdentityChangeModel::isWarningKind(const QString &kind)
{
    return kind == QLatin1String("pin_violation")
        || kind == QLatin1String("verification_violation");
}

bool IdentityChangeModel::isFailureCategory(const QString &category)
{
    return category == QLatin1String("room_unavailable")
        || category == QLatin1String("subscribe_failed");
}

void IdentityChangeModel::applyEvent(const QVariantMap &event)
{
    const QString roomId = event.value(QStringLiteral("room_id")).toString();
    auto it = m_rooms.find(roomId);
    if (it == m_rooms.end())
        return;

    const QString state = event.value(QStringLiteral("state")).toString();
    const bool ready = state == QLatin1String("ready");
    const bool update = state == QLatin1String("update");
    const bool failed = state == QLatin1String("failed");
    if (!ready && !update && !failed)
        return;

    const quint64 lifecycle = static_cast<quint64>(
        event.value(QStringLiteral("lifecycle")).toDouble());
    const quint64 generation = static_cast<quint64>(
        event.value(QStringLiteral("view_generation")).toDouble());
    const quint64 revision = static_cast<quint64>(
        event.value(QStringLiteral("revision")).toDouble());
    if (lifecycle == 0 || generation == 0 || revision == 0)
        return;

    Room &room = *it;
    // Only the subscription identity announced when the view opened may
    // deliver warnings, including before its first snapshot.
    if (room.lifecycle != lifecycle || room.generation != generation)
        return;
    if (revision <= room.revision)
        return;
    // An update before the initial snapshot has no baseline to update.
    if (update && room.state != Ready)
        return;
    room.revision = revision;

    if (failed) {
        const QString category =
            event.value(QStringLiteral("category")).toString();
        room.failureCategory =
            isFailureCategory(category) ? category : QString();
        room.warnings.clear();
        room.fingerprints.clear();
        room.state = Failed;
    } else {
        QMap<QString, QString> warnings;
        QMap<QString, QString> fingerprints;
        const QVariantList entries =
            event.value(QStringLiteral("warnings")).toList();
        for (const QVariant &entry : entries) {
            const QVariantMap map = entry.toMap();
            const QString userId =
                map.value(QStringLiteral("user_id")).toString();
            const QString kind = map.value(QStringLiteral("kind")).toString();
            if (userId.isEmpty() || !isWarningKind(kind))
                continue;
            warnings.insert(userId, kind);
            fingerprints.insert(
                userId,
                map.value(QStringLiteral("fingerprint")).toString());
        }
        room.warnings = warnings;
        room.fingerprints = fingerprints;
        room.failureCategory.clear();
        room.state = Ready;
    }
    notifyWarningsChanged(roomId);
}
