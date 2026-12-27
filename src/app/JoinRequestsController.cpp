#include "app/JoinRequestsController.h"

#include "matrix/MatrixClient.h"
#include "matrix/PresentableName.h"

#include <QTimer>

#include <algorithm>

JoinRequestsController::JoinRequestsController(QObject *parent)
    : QObject(parent)
{
}

void JoinRequestsController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    clear();
    m_client = client;
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::roomMembersReceived, this,
            &JoinRequestsController::onSnapshot);
    connect(m_client, &MatrixClient::moderationFinished, this,
            &JoinRequestsController::settle);
    connect(m_client, &MatrixClient::loggedOut, this, &JoinRequestsController::clear);
}

void JoinRequestsController::clear()
{
    ++m_generation;
    if (m_client) {
        for (auto it = m_pending.cbegin(); it != m_pending.cend(); ++it)
            m_client->stopWithdrawingInvites(it.key());
    }
    m_rooms.clear();
    m_snapshotOps.clear();
    m_pending.clear();
    m_errors.clear();
    m_answered.clear();
    touch();
}

void JoinRequestsController::setLogoutPending(bool pending)
{
    m_logoutPending = pending;
    if (pending)
        clear();
}

void JoinRequestsController::touch()
{
    ++m_revision;
    Q_EMIT changed();
}

void JoinRequestsController::onSnapshot(quint64 opId, const QString &roomId,
                                        const QVariantMap &snapshot)
{
    if (!opId || roomId.isEmpty() || m_logoutPending
        || snapshot.value(QStringLiteral("partial")).toBool()
        || opId < m_snapshotOps.value(roomId))
        return;
    const bool known = m_rooms.contains(roomId);
    if (!snapshot.value(QStringLiteral("ok")).toBool()) {
        const QString own = snapshot.value(QStringLiteral("ownMembership")).toString();
        if (!own.isEmpty() && own != QLatin1String("joined")) {
            m_snapshotOps.insert(roomId, opId);
            if (known) {
                m_rooms.remove(roomId);
                touch();
            }
        }
        return;
    }
    m_snapshotOps.insert(roomId, opId);
    Room room;
    const QVariantList knocks = snapshot.value(QStringLiteral("knocks")).toList();
    QSet<QString> listed;
    for (const QVariant &value : knocks) {
        QVariantMap row = value.toMap();
        const QString userId = row.value(QStringLiteral("userId")).toString();
        const QString eventId = row.value(QStringLiteral("eventId")).toString();
        if (userId.isEmpty() || eventId.isEmpty())
            continue;
        listed.insert(eventId);
        row.insert(QStringLiteral("displayName"),
                   matrix::presentable_name::presentable(
                       userId, row.value(QStringLiteral("displayName")).toString()));
        row.insert(QStringLiteral("reason"),
                   matrix::presentable_name::withoutDirectionalControls(
                       row.value(QStringLiteral("reason")).toString()).trimmed());
        room.rows.append(row);
    }
    m_answered.removeIf([&](const auto &answered) {
        return answered.value() == roomId && !listed.contains(answered.key());
    });
    if (known) {
        for (const QVariant &value : m_rooms.value(roomId).rows) {
            const QString eventId = value.toMap().value(QStringLiteral("eventId")).toString();
            if (!listed.contains(eventId))
                m_errors.remove(eventId);
        }
    }
    if (room.rows.isEmpty()) {
        if (known) {
            m_rooms.remove(roomId);
            touch();
        }
        return;
    }
    room.total = qMax(int(room.rows.size()),
                      snapshot.value(QStringLiteral("knockCount")).toInt());
    room.canInvite = snapshot.value(QStringLiteral("canInvite")).toBool();
    room.canKick = snapshot.value(QStringLiteral("canKick")).toBool();
    room.ownLevel = snapshot.value(QStringLiteral("ownPowerLevel")).toLongLong();
    m_rooms.insert(roomId, room);
    touch();
}

bool JoinRequestsController::open(const QVariantMap &row) const
{
    return !m_answered.contains(row.value(QStringLiteral("eventId")).toString());
}

bool JoinRequestsController::busy(const QString &eventId) const
{
    return std::any_of(m_pending.cbegin(), m_pending.cend(), [&](const Pending &pending) {
        return pending.eventId == eventId && !pending.late;
    });
}

int JoinRequestsController::countFor(const QString &roomId) const
{
    const auto room = m_rooms.constFind(roomId);
    if (room == m_rooms.cend())
        return 0;
    const auto answered = std::count_if(
        room->rows.cbegin(), room->rows.cend(),
        [this](const QVariant &row) { return !open(row.toMap()); });
    return room->total - int(answered);
}

QVariantList JoinRequestsController::rowsFor(const QString &roomId) const
{
    QVariantList out;
    const auto room = m_rooms.constFind(roomId);
    if (room == m_rooms.cend())
        return out;
    for (const QVariant &value : room->rows) {
        QVariantMap row = value.toMap();
        if (!open(row))
            continue;
        const QString eventId = row.value(QStringLiteral("eventId")).toString();
        row.insert(QStringLiteral("canAccept"), room->canInvite);
        row.insert(QStringLiteral("canRefuse"),
                   room->canKick
                       && row.value(QStringLiteral("powerLevel")).toLongLong()
                              < room->ownLevel);
        row.insert(QStringLiteral("busy"), busy(eventId));
        row.insert(QStringLiteral("error"), m_errors.value(eventId));
        out.append(row);
    }
    return out;
}

void JoinRequestsController::answer(const QString &roomId, const QString &userId,
                                    const QString &eventId, bool accept)
{
    if (!m_client || m_logoutPending || eventId.isEmpty())
        return;
    const QVariantList rows = rowsFor(roomId);
    for (const QVariant &value : rows) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("userId")).toString() != userId
            || row.value(QStringLiteral("eventId")).toString() != eventId)
            continue;
        if (row.value(QStringLiteral("busy")).toBool()
            || !row.value(accept ? QStringLiteral("canAccept")
                                 : QStringLiteral("canRefuse")).toBool())
            return;
        const quint64 opId = accept
            ? m_client->acceptJoinRequest(roomId, userId, eventId)
            : m_client->refuseJoinRequest(roomId, userId, eventId);
        if (opId == 0) {
            m_errors.insert(eventId, tr("The answer could not be sent."));
        } else {
            m_errors.remove(eventId);
            m_pending.insert(opId, Pending{ roomId, userId, eventId, accept });
            QTimer::singleShot(m_answerMs, this, [this, opId, generation = m_generation] {
                if (generation == m_generation)
                    expire(opId);
            });
        }
        touch();
        return;
    }
}

void JoinRequestsController::settle(quint64 opId, const QString &roomId,
                                    const QString &userId, const QString &operation,
                                    bool ok, const QString &category)
{
    const auto it = m_pending.constFind(opId);
    if (opId == 0 || it == m_pending.cend() || it->roomId != roomId || it->userId != userId
        || operation != (it->accept ? QLatin1String("invite") : QLatin1String("kick")))
        return;
    const Pending done = *it;
    m_pending.erase(it);
    // "not_invited": somebody else answered it, or the person took it back.
    if (ok || category == QLatin1String("not_invited")) {
        m_errors.remove(done.eventId);
        m_answered.insert(done.eventId, done.roomId);
    } else {
        m_errors.insert(done.eventId,
            category == QLatin1String("forbidden")
                ? tr("You do not have permission to do that.")
            : category == QLatin1String("rate_limited")
                ? tr("The server is rate limiting this action. Try again shortly.")
            : category == QLatin1String("uncertain") || category == QLatin1String("timeout")
                || (done.late && category == QLatin1String("cancelled"))
                ? tr("The server has not confirmed this.")
                : tr("The action failed. Check your connection and retry."));
    }
    touch();
}

void JoinRequestsController::expire(quint64 opId)
{
    const auto it = m_pending.find(opId);
    if (it == m_pending.end())
        return;
    // Kept, so a late answer still removes the request.
    it->late = true;
    m_errors.insert(it->eventId, tr("The server has not confirmed this."));
    m_client->stopWithdrawingInvites(opId);
    touch();
}
