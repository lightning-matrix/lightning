#include "app/InviteWithdrawController.h"

#include "app/RoomInfoController.h"
#include "matrix/MatrixClient.h"

#include <QDateTime>

#include <utility>

InviteWithdrawController::InviteWithdrawController(RoomInfoController *roomInfo,
                                                   QObject *parent)
    : QObject(parent)
    , m_roomInfo(roomInfo)
{
    connect(m_roomInfo, &RoomInfoController::memberRowsReplaced, this,
            &InviteWithdrawController::onRowsReplaced);
    connect(m_roomInfo, &RoomInfoController::moderationContextChanged, this,
            &InviteWithdrawController::reset);
}

void InviteWithdrawController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    const auto generation = ++m_clientGeneration;
    reset();
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::inviteWithdrawProgress, this,
            [this, generation](quint64 op, const QString &room, int done, int total) {
        if (generation == m_clientGeneration)
            onProgress(op, room, done, total);
    });
    connect(m_client, &MatrixClient::inviteWithdrawFinished, this,
            [this, generation](quint64 op, const QString &room, const QVariantMap &result) {
        if (generation == m_clientGeneration)
            onFinished(op, room, result);
    });
    connect(m_client, &MatrixClient::loggedOut, this, [this, generation] {
        if (generation == m_clientGeneration)
            reset();
    });
}

void InviteWithdrawController::resetForAccountChange()
{
    reset();
}

void InviteWithdrawController::reset()
{
    if (m_op != 0) {
        if (m_client)
            m_client->stopWithdrawingInvites(m_op);
        m_roomInfo->setRosterHeld(false);
    }
    m_op = 0;
    m_stopping = false;
    m_done = m_total = m_withdrawn = m_skipped = 0;
    m_outcome.clear();
    m_failed.clear();
    m_uncertain.clear();
    m_untried.clear();
    m_retryable.clear();
    m_targets.clear();
    m_gone.clear();
    m_selected.clear();
    m_rows.clear();
    m_withdrawable.clear();
    ++m_revision;
    ++m_selectionRevision;
    Q_EMIT rowsChanged();
    Q_EMIT selectionChanged();
    Q_EMIT runChanged();
}

void InviteWithdrawController::onRowsReplaced()
{
    m_rows.clear();
    m_withdrawable.clear();
    QHash<QString, QString> stillGone;
    for (const QVariant &value : m_roomInfo->invites()) {
        QVariantMap row = value.toMap();
        const QString userId = row.value(QStringLiteral("userId")).toString();
        if (userId.isEmpty())
            continue;
        const QString eventId = row.value(QStringLiteral("inviteEventId")).toString();
        const auto gone = m_gone.constFind(userId);
        if (gone != m_gone.cend() && eventId == *gone) {
            stillGone.insert(userId, *gone);
            continue;
        }
        const bool canWithdraw = !eventId.isEmpty() && m_client && m_roomInfo->canWithdrawInvite(row);
        row.insert(QStringLiteral("canWithdraw"), canWithdraw);
        if (canWithdraw)
            m_withdrawable.insert(userId, eventId);
        m_rows.append(row);
    }
    m_gone = std::move(stillGone);
    const auto selectedBefore = m_selected.size();
    m_selected.removeIf([this](auto it) {
        return m_withdrawable.value(it.key()) != it.value();
    });
    const auto previousRetryable = std::exchange(m_retryable, {});
    for (const QString &userId : m_failed + m_uncertain + m_untried) {
        if (m_withdrawable.contains(userId) && m_withdrawable.value(userId) == m_targets.value(userId))
            m_retryable.append(userId);
    }
    ++m_revision;
    Q_EMIT rowsChanged();
    if (m_selected.size() != selectedBefore) {
        ++m_selectionRevision;
        Q_EMIT selectionChanged();
    }
    if (previousRetryable != m_retryable)
        Q_EMIT runChanged();
}

QVariantList InviteWithdrawController::rows(const QString &needle) const
{
    const QString lc = needle.trimmed().toLower();
    if (lc.isEmpty())
        return m_rows;
    QVariantList out;
    for (const QVariant &value : m_rows) {
        const QVariantMap row = value.toMap();
        if (needle.trimmed().startsWith(QLatin1Char('@')) && needle.contains(QLatin1Char(':'))) {
            if (row.value(QStringLiteral("userId")).toString() == needle.trimmed()
                || row.value(QStringLiteral("invitedBy")).toString() == needle.trimmed())
                out.append(value);
            continue;
        }
        for (const QString &key : { QStringLiteral("displayName"),
                                    QStringLiteral("userId"),
                                    QStringLiteral("invitedByName"),
                                    QStringLiteral("invitedBy") }) {
            if (row.value(key).toString().toLower().contains(lc)) {
                out.append(value);
                break;
            }
        }
    }
    return out;
}

void InviteWithdrawController::toggle(const QString &userId)
{
    if (running() || !m_withdrawable.contains(userId))
        return;
    if (!m_selected.remove(userId))
        m_selected.insert(userId, m_withdrawable.value(userId));
    ++m_selectionRevision;
    Q_EMIT selectionChanged();
}

bool InviteWithdrawController::allSelected(const QString &needle) const
{
    const QVariantList shown = rows(needle);
    bool found = false;
    for (const QVariant &value : shown) {
        const QString userId = value.toMap().value(QStringLiteral("userId")).toString();
        if (!m_withdrawable.contains(userId))
            continue;
        if (!isSelected(userId))
            return false;
        found = true;
    }
    return found;
}

void InviteWithdrawController::selectAll(const QString &needle, bool selected)
{
    if (running())
        return;
    const auto before = m_selected.size();
    const QVariantList shown = rows(needle);
    for (const QVariant &value : shown) {
        const QString userId =
            value.toMap().value(QStringLiteral("userId")).toString();
        if (!m_withdrawable.contains(userId))
            continue;
        if (selected)
            m_selected.insert(userId, m_withdrawable.value(userId));
        else
            m_selected.remove(userId);
    }
    if (m_selected.size() == before)
        return;
    ++m_selectionRevision;
    Q_EMIT selectionChanged();
}

QStringList InviteWithdrawController::olderThan(const QString &needle, int days) const
{
    const double before = double(QDateTime::currentMSecsSinceEpoch())
        - double(days) * 24 * 60 * 60 * 1000;
    QStringList out;
    const QVariantList shown = rows(needle);
    for (const QVariant &value : shown) {
        const QVariantMap row = value.toMap();
        const QString userId = row.value(QStringLiteral("userId")).toString();
        const double at = row.value(QStringLiteral("invitedAtMs")).toDouble();
        if (at > 0 && at <= before && m_withdrawable.contains(userId))
            out.append(userId);
    }
    return out;
}

void InviteWithdrawController::selectOlder(const QString &needle, int days)
{
    if (running())
        return;
    m_selected.clear();
    const QStringList users = olderThan(needle, days);
    for (const QString &userId : users)
        m_selected.insert(userId, m_withdrawable.value(userId));
    ++m_selectionRevision;
    Q_EMIT selectionChanged();
}

void InviteWithdrawController::withdrawSelected()
{
    QStringList userIds;
    for (const QVariant &value : std::as_const(m_rows)) {
        const QString userId =
            value.toMap().value(QStringLiteral("userId")).toString();
        if (m_selected.contains(userId))
            userIds.append(userId);
    }
    start(userIds);
}

void InviteWithdrawController::retryFailed()
{
    start(m_retryable);
}

void InviteWithdrawController::start(const QStringList &userIds)
{
    if (running() || !m_client || userIds.isEmpty() || !m_roomInfo->canStartWithdrawal())
        return;
    QVariantList targets;
    m_targets.clear();
    for (const QString &user : userIds) {
        const auto event = m_withdrawable.value(user);
        m_targets.insert(user, event);
        targets.append(QVariantMap{ { QStringLiteral("user_id"), user },
                                    { QStringLiteral("event_id"), event } });
    }
    const quint64 op = m_client->withdrawInvites(m_roomInfo->roomId(), targets);
    m_done = m_withdrawn = m_skipped = 0;
    m_failed.clear();
    m_uncertain.clear();
    m_untried.clear();
    m_total = int(userIds.size());
    m_stopping = false;
    if (op == 0) {
        m_outcome = QStringLiteral("done");
        m_untried = userIds;
        m_retryable = userIds;
    } else {
        m_op = op;
        m_outcome.clear();
        m_retryable.clear();
        m_roomInfo->setRosterHeld(true);
    }
    Q_EMIT runChanged();
}

void InviteWithdrawController::stop()
{
    if (!running() || m_stopping)
        return;
    m_stopping = true;
    m_client->stopWithdrawingInvites(m_op);
    Q_EMIT runChanged();
}

void InviteWithdrawController::onProgress(quint64 opId, const QString &roomId,
                                          int done, int total)
{
    if (opId == 0 || opId != m_op || roomId != m_roomInfo->roomId())
        return;
    m_done = done;
    m_total = total;
    Q_EMIT runChanged();
}

void InviteWithdrawController::onFinished(quint64 opId, const QString &roomId,
                                          const QVariantMap &result)
{
    if (opId == 0 || opId != m_op || roomId != m_roomInfo->roomId())
        return;
    const QStringList withdrawn =
        result.value(QStringLiteral("withdrawn")).toStringList();
    const QStringList skipped =
        result.value(QStringLiteral("skipped")).toStringList();
    m_failed = result.value(QStringLiteral("failed")).toStringList();
    m_uncertain = result.value(QStringLiteral("uncertain")).toStringList();
    m_untried = result.value(QStringLiteral("untried")).toStringList();
    m_withdrawn = int(withdrawn.size());
    m_skipped = int(skipped.size());
    m_done = m_withdrawn + m_skipped + failedCount() + uncertainCount();
    m_outcome = result.value(QStringLiteral("unknown")).toBool()
        ? QStringLiteral("unknown")
        : result.value(QStringLiteral("stopped")).toBool()
            ? QStringLiteral("stopped")
            : QStringLiteral("done");
    if (m_outcome == QLatin1String("unknown"))
        m_client->stopWithdrawingInvites(m_op);
    m_stopping = false;
    for (const auto &user : withdrawn + skipped)
        m_gone.insert(user, m_targets.value(user));
    onRowsReplaced();
    m_op = 0;
    m_roomInfo->setRosterHeld(false);
    if (!m_roomInfo->loading())
        m_roomInfo->refreshMembers();
    Q_EMIT runChanged();
}
