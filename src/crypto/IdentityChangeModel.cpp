#include "crypto/IdentityChangeModel.h"

#include "matrix/MatrixClient.h"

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
        connect(m_client, &MatrixClient::loggedOut,
                this, &IdentityChangeModel::resetForAccount);
    }
    resetForAccount();
}

void IdentityChangeModel::resetForAccount()
{
    const QStringList rooms = m_rooms.keys();
    m_rooms.clear();
    m_lastGenerations.clear();
    m_lifecycle = 0;
    for (const QString &roomId : rooms)
        Q_EMIT warningsChanged(roomId);
}

void IdentityChangeModel::roomViewOpened(const QString &roomId)
{
    if (roomId.isEmpty() || m_rooms.contains(roomId))
        return;
    m_rooms.insert(roomId, Room{});
    Q_EMIT warningsChanged(roomId);
}

void IdentityChangeModel::roomViewClosed(const QString &roomId)
{
    // The generation floor stays so the closed subscription's queued events
    // cannot seed the record if the same room opens again.
    if (m_rooms.remove(roomId))
        Q_EMIT warningsChanged(roomId);
}

int IdentityChangeModel::warningCount(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? 0 : it->warnings.size();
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

QString IdentityChangeModel::failureCategory(const QString &roomId) const
{
    const auto it = m_rooms.constFind(roomId);
    return it == m_rooms.constEnd() ? QString() : it->failureCategory;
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
    if (lifecycle < m_lifecycle)
        return;

    QStringList resetRooms;
    if (lifecycle > m_lifecycle) {
        m_lifecycle = lifecycle;
        resetRooms = m_rooms.keys();
        m_lastGenerations.clear();
        for (auto &room : m_rooms)
            room = Room{};
    }

    Room &room = *it;
    bool accept = false;
    if (generation == room.generation && room.generation != 0) {
        accept = true;
    } else if (room.generation == 0
               && generation > m_lastGenerations.value(roomId)) {
        // A queued event from the previous subscription at or below the floor
        // is not this view's baseline.
        if (!update) {
            room = Room{};
            room.generation = generation;
            m_lastGenerations.insert(roomId, generation);
            accept = true;
        }
    } else if (generation > room.generation) {
        // The backend started a new subscription for a still-open room.
        if (!update) {
            room = Room{};
            room.generation = generation;
            m_lastGenerations.insert(roomId, generation);
            accept = true;
        }
    }
    // An update before the initial snapshot has no baseline to update.
    if (update && room.state != Ready)
        accept = false;
    if (revision <= room.revision)
        accept = false;

    if (accept) {
        room.revision = revision;
        if (failed) {
            const QString category =
                event.value(QStringLiteral("category")).toString();
            room.failureCategory =
                isFailureCategory(category) ? category : QString();
            room.warnings.clear();
            room.state = Failed;
        } else {
            QMap<QString, QString> warnings;
            const QVariantList entries =
                event.value(QStringLiteral("warnings")).toList();
            for (const QVariant &entry : entries) {
                const QVariantMap map = entry.toMap();
                const QString userId =
                    map.value(QStringLiteral("user_id")).toString();
                const QString kind =
                    map.value(QStringLiteral("kind")).toString();
                if (userId.isEmpty() || !isWarningKind(kind))
                    continue;
                warnings.insert(userId, kind);
            }
            room.warnings = warnings;
            room.failureCategory.clear();
            room.state = Ready;
        }
        Q_EMIT warningsChanged(roomId);
        resetRooms.removeAll(roomId);
    }
    for (const QString &reset : resetRooms)
        Q_EMIT warningsChanged(reset);
}
