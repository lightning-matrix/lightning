#include "app/RoomDiscoveryController.h"

#include "app/JoinErrorText.h"
#include "matrix/MatrixClient.h"

#include <QCoreApplication>
#include <QSet>
#include <utility>

namespace {
constexpr int kRoomWaitTimeoutMs = 10000;
}

RoomDiscoveryController::RoomDiscoveryController(QObject *parent)
    : QObject(parent)
    , m_directory(new RoomDirectorySearchModel(this))
{
    m_roomWaitTimeout.setSingleShot(true);
    m_roomWaitTimeout.setInterval(kRoomWaitTimeoutMs);
    connect(&m_roomWaitTimeout, &QTimer::timeout, this, [this]() {
        if (m_waitingForRoom)
            finishWaitForRoom();
    });
}

void RoomDiscoveryController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    m_directory->setClient(client);
    onLoggedOut();
    if (m_client) {
        connect(m_client, &MatrixClient::roomTargetResolved, this,
                &RoomDiscoveryController::onTargetResolved);
        connect(m_client, &MatrixClient::roomJoinFinished, this,
                &RoomDiscoveryController::onJoinFinished);
        connect(m_client, &MatrixClient::roomKnockFinished, this,
                &RoomDiscoveryController::onKnockFinished);
        connect(m_client, &MatrixClient::knockCancelFinished, this,
                &RoomDiscoveryController::onKnockCancelFinished);
        connect(m_client, &MatrixClient::spaceChildrenReceived, this,
                &RoomDiscoveryController::onSpaceChildren);
        connect(m_client, &MatrixClient::roomsChanged, this,
                &RoomDiscoveryController::onRoomsChanged);
        connect(m_client, &MatrixClient::loggedOut, this,
                &RoomDiscoveryController::onLoggedOut);
    }
    Q_EMIT supportedChanged();
}

bool RoomDiscoveryController::supported() const
{
    return m_client && m_client->supportsRoomDiscovery();
}

void RoomDiscoveryController::resolve(const QString &input)
{
    resolveInternal(input, {});
}

bool RoomDiscoveryController::resolveForLink(const QString &input,
                                             const QString &request)
{
    return !request.isEmpty() && resolveInternal(input, request);
}

bool RoomDiscoveryController::resolveInternal(const QString &input,
                                               const QString &request)
{
    if (!supported())
        return false;
    m_resolved.clear();
    m_resolveLinkRequest = request;
    const quint64 opId = m_client->resolveRoomTarget(input);
    if (opId == 0) {
        m_resolveOp = 0;
        m_resolveState = QStringLiteral("failed");
        m_resolved.insert(QStringLiteral("category"),
                          QStringLiteral("invalid"));
        Q_EMIT resolveChanged();
        return true;
    }
    m_resolveOp = opId;
    m_resolveState = QStringLiteral("resolving");
    Q_EMIT resolveChanged();
    return true;
}

void RoomDiscoveryController::cancelLinkResolution(const QString &request)
{
    if (!request.isEmpty() && request == m_resolveLinkRequest)
        clearResolved();
}

void RoomDiscoveryController::clearResolved()
{
    m_resolveOp = 0;
    m_resolveState = QStringLiteral("idle");
    m_resolved.clear();
    m_resolveLinkRequest.clear();
    Q_EMIT resolveChanged();
}

void RoomDiscoveryController::join(const QString &target,
                                   const QStringList &via, bool isSpace)
{
    if (!supported() || busy())
        return;
    m_keepRoomOnJoin = false;
    joinInternal(target, via, isSpace);
}

void RoomDiscoveryController::joinSpaceKeepingRoom(const QString &target,
                                                   const QStringList &via)
{
    if (!supported() || busy())
        return;
    joinInternal(target, via, true);
    m_keepRoomOnJoin = m_joinOp != 0;
}

bool RoomDiscoveryController::joinForLink(const QString &request,
                                          const QString &target,
                                          const QStringList &via, bool isSpace)
{
    if (!supported() || busy() || request.isEmpty()
        || request != m_resolveLinkRequest
        || m_resolveState != QLatin1String("resolved"))
        return false;
    m_keepRoomOnJoin = false;
    return joinInternal(target, via, isSpace, request);
}

bool RoomDiscoveryController::joinInternal(const QString &target,
                                           const QStringList &via,
                                           bool isSpace, const QString &request)
{
    const quint64 opId = m_client->joinRoomByIdOrAlias(target, via);
    if (opId == 0) {
        const QString message = describeJoinCategory(QStringLiteral("network"));
        setError(message);
        if (request.isEmpty())
            Q_EMIT joinFailed(target, message);
        return false;
    }
    m_joinOp = opId;
    m_joinLinkRequest = request;
    m_joinTarget = target;
    m_awaitedIsSpace = isSpace;
    m_errorMessage.clear();
    Q_EMIT errorMessageChanged();
    Q_EMIT busyChanged();
    return true;
}

void RoomDiscoveryController::knock(const QString &target,
                                    const QStringList &via,
                                    const QString &reason)
{
    knockInternal(target, via, reason, {});
}

bool RoomDiscoveryController::knockForLink(const QString &request,
                                           const QString &target,
                                           const QStringList &via,
                                           const QString &reason)
{
    return !request.isEmpty() && request == m_resolveLinkRequest
        && m_resolveState == QLatin1String("resolved")
        && knockInternal(target, via, reason, request);
}

bool RoomDiscoveryController::knockInternal(const QString &target,
                                             const QStringList &via,
                                             const QString &reason,
                                             const QString &request)
{
    if (!supported() || busy() || m_knockOp != 0)
        return false;
    const quint64 opId = m_client->knockRoom(target, via, reason);
    if (opId == 0) {
        setError(describeJoinCategory(QStringLiteral("network")));
        return false;
    }
    m_knockOp = opId;
    m_knockLinkRequest = request;
    m_errorMessage.clear();
    Q_EMIT errorMessageChanged();
    return true;
}

void RoomDiscoveryController::cancelKnock(const QString &roomId)
{
    if (!supported() || m_cancelKnockOp != 0)
        return;
    const quint64 opId = m_client->cancelKnock(roomId);
    if (opId == 0)
        return;
    m_cancelKnockOp = opId;
}

void RoomDiscoveryController::refreshSpaceChildren(const QString &spaceId)
{
    if (!supported() || spaceId.isEmpty())
        return;
    SpaceChildrenEntry &entry = m_spaceChildren[spaceId];
    if (entry.pendingOp != 0)
        return;
    const quint64 opId = m_client->requestSpaceChildren(spaceId);
    if (opId == 0) {
        entry.state = entry.rows.isEmpty() ? QStringLiteral("failed") : QStringLiteral("ready");
        entry.coverage = QStringLiteral("stale");
        Q_EMIT spaceChildrenChanged(spaceId);
        return;
    }
    entry.pendingOp = opId;
    entry.state = QStringLiteral("loading");
    Q_EMIT spaceChildrenChanged(spaceId);
}

void RoomDiscoveryController::cancelSpaceChildren(const QString &spaceId)
{
    auto it = m_spaceChildren.find(spaceId);
    if (!m_client || it == m_spaceChildren.end() || !it->pendingOp)
        return;
    const auto op = it->pendingOp;
    it->pendingOp = 0;
    it->state = QStringLiteral("ready");
    it->coverage = QStringLiteral("cancelled");
    m_client->cancelSpaceChildren(op);
    Q_EMIT spaceChildrenChanged(spaceId);
}

QVariantList RoomDiscoveryController::spaceChildren(const QString &spaceId) const
{
    return m_spaceChildren.value(spaceId).rows;
}

QString RoomDiscoveryController::spaceChildrenState(const QString &spaceId) const
{
    return m_spaceChildren.value(spaceId).state;
}

QString RoomDiscoveryController::spaceChildrenCoverage(const QString &spaceId) const
{
    return m_spaceChildren.value(spaceId).coverage;
}

void RoomDiscoveryController::clearError()
{
    if (m_errorMessage.isEmpty())
        return;
    m_errorMessage.clear();
    Q_EMIT errorMessageChanged();
}

void RoomDiscoveryController::onTargetResolved(quint64 opId,
                                               const QVariantMap &result)
{
    if (opId == 0 || opId != m_resolveOp)
        return;
    m_resolveOp = 0;
    m_resolved = result;
    m_resolveState = result.value(QStringLiteral("ok")).toBool()
                         ? QStringLiteral("resolved")
                         : QStringLiteral("failed");
    Q_EMIT resolveChanged();
}

void RoomDiscoveryController::onJoinFinished(quint64 opId, bool ok,
                                             const QString &roomId,
                                             const QString &category)
{
    if (opId == 0 || opId != m_joinOp)
        return;
    m_joinOp = 0;
    if (!ok) {
        m_awaitedIsSpace = false;
        m_keepRoomOnJoin = false;
        const QString target = std::exchange(m_joinTarget, {});
        const QString request = std::exchange(m_joinLinkRequest, {});
        if (!request.isEmpty() && request != m_resolveLinkRequest) {
            Q_EMIT busyChanged();
            return;
        }
        const QString message = describeJoinCategory(category);
        if (category == QLatin1String("not_found")
            && request == m_resolveLinkRequest
            && m_resolveState == QLatin1String("resolved")) {
            clearResolved();
        }
        setError(message);
        // Emitted before busyChanged, so a consumer that releases ownership on
        // the busy edge still knows which join failed.
        if (request.isEmpty())
            Q_EMIT joinFailed(target, message);
        Q_EMIT busyChanged();
        return;
    }
    m_joinTarget.clear();
    beginWaitForRoom(roomId, m_awaitedIsSpace);
}

void RoomDiscoveryController::onKnockFinished(quint64 opId, bool ok,
                                              const QString &roomId,
                                              const QString &category)
{
    if (opId == 0 || opId != m_knockOp)
        return;
    m_knockOp = 0;
    const QString request = std::exchange(m_knockLinkRequest, {});
    if (!request.isEmpty() && request != m_resolveLinkRequest)
        return;
    if (!ok) {
        setError(describeJoinCategory(category));
        return;
    }
    Q_EMIT knockSent(roomId);
}

void RoomDiscoveryController::onKnockCancelFinished(quint64 opId, bool ok,
                                                    const QString &roomId,
                                                    const QString &category)
{
    if (opId == 0 || opId != m_cancelKnockOp)
        return;
    m_cancelKnockOp = 0;
    if (!ok) {
        setError(describeJoinCategory(category));
        return;
    }
    Q_EMIT knockCancelled(roomId);
}

void RoomDiscoveryController::onSpaceChildren(quint64 opId,
                                              const QString &spaceId, bool ok,
                                              const QVariantList &rooms,
                                              bool truncated,
                                              const QString &category)
{
    auto it = m_spaceChildren.find(spaceId);
    if (it == m_spaceChildren.end() || opId == 0 || it->pendingOp != opId)
        return;
    it->pendingOp = 0;
    if (!ok) {
        it->state = it->rows.isEmpty() ? QStringLiteral("failed")
                                       : QStringLiteral("ready");
        if (!it->rows.isEmpty())
            it->coverage = QStringLiteral("stale");
        Q_EMIT spaceChildrenChanged(spaceId);
        return;
    }
    QVariantList next = rooms;
    if (truncated) {
        QSet<QString> seen;
        for (const auto &row : rooms)
            seen.insert(row.toMap().value(QStringLiteral("roomId")).toString());
        for (const auto &row : std::as_const(it->rows)) {
            if (next.size() >= 200)
                break;
            if (!seen.contains(row.toMap().value(QStringLiteral("roomId")).toString()))
                next.append(row);
        }
    }
    it->rows = std::move(next);
    it->state = QStringLiteral("ready");
    it->coverage = !truncated ? QString()
        : category.isEmpty() ? QStringLiteral("limit") : category;
    Q_EMIT spaceChildrenChanged(spaceId);
}

void RoomDiscoveryController::onRoomsChanged()
{
    if (!m_waitingForRoom || !m_client)
        return;
    const auto rooms = m_client->rooms();
    for (const auto &room : rooms) {
        if (room.id == m_awaitedRoomId) {
            finishWaitForRoom();
            return;
        }
    }
}

void RoomDiscoveryController::onLoggedOut()
{
    m_resolveOp = 0;
    m_resolveState = QStringLiteral("idle");
    m_resolved.clear();
    m_resolveLinkRequest.clear();
    m_joinOp = 0;
    m_joinLinkRequest.clear();
    m_joinTarget.clear();
    m_knockOp = 0;
    m_knockLinkRequest.clear();
    m_cancelKnockOp = 0;
    m_waitingForRoom = false;
    m_awaitedIsSpace = false;
    m_keepRoomOnJoin = false;
    m_awaitedRoomId.clear();
    m_roomWaitTimeout.stop();
    m_errorMessage.clear();
    m_spaceChildren.clear();
    Q_EMIT resolveChanged();
    Q_EMIT busyChanged();
    Q_EMIT errorMessageChanged();
}

void RoomDiscoveryController::setError(const QString &message)
{
    m_errorMessage = message;
    Q_EMIT errorMessageChanged();
}

void RoomDiscoveryController::beginWaitForRoom(const QString &roomId,
                                               bool isSpace)
{
    m_waitingForRoom = true;
    m_awaitedRoomId = roomId;
    m_awaitedIsSpace = isSpace;
    m_roomWaitTimeout.start();
    Q_EMIT busyChanged();
    onRoomsChanged();
}

void RoomDiscoveryController::finishWaitForRoom()
{
    if (!m_waitingForRoom)
        return;
    const QString roomId = m_awaitedRoomId;
    const bool isSpace = m_awaitedIsSpace;
    m_waitingForRoom = false;
    m_awaitedRoomId.clear();
    m_awaitedIsSpace = false;
    const bool keepRoom = m_keepRoomOnJoin;
    m_keepRoomOnJoin = false;
    m_roomWaitTimeout.stop();
    const QString request = std::exchange(m_joinLinkRequest, {});
    Q_EMIT busyChanged();
    // A cancelled link's join may still succeed, but it is never ordinary navigation.
    if (!request.isEmpty())
        Q_EMIT matrixLinkJoined(request, roomId, isSpace);
    else if (isSpace && keepRoom)
        Q_EMIT spaceJoinedInPlace(roomId);
    else if (isSpace)
        Q_EMIT spaceJoined(roomId);
    else
        Q_EMIT roomJoined(roomId);
}

QString RoomDiscoveryController::describeJoinCategory(const QString &category)
{
    return joinerror::describe(category);
}
