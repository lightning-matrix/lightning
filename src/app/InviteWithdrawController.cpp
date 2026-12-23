#include "app/InviteWithdrawController.h"

#include "app/RoomInfoController.h"
#include "matrix/MatrixClient.h"

InviteWithdrawController::InviteWithdrawController(RoomInfoController *roomInfo,
                                                   QObject *parent)
    : QObject(parent)
    , m_roomInfo(roomInfo)
{
    connect(m_roomInfo, &RoomInfoController::memberRowsReplaced, this,
            &InviteWithdrawController::onRowsReplaced);
    connect(m_roomInfo, &RoomInfoController::roomIdChanged, this,
            &InviteWithdrawController::reset);
}

void InviteWithdrawController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    reset();
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::inviteWithdrawProgress, this,
            &InviteWithdrawController::onProgress);
    connect(m_client, &MatrixClient::inviteWithdrawFinished, this,
            &InviteWithdrawController::onFinished);
    connect(m_client, &MatrixClient::loggedOut, this,
            &InviteWithdrawController::reset);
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
    m_gone.clear();
    m_selected.clear();
    ++m_selectionRevision;
    onRowsReplaced();
    Q_EMIT selectionChanged();
    Q_EMIT runChanged();
}

void InviteWithdrawController::onRowsReplaced()
{
    if (!m_roomInfo->loading() && m_op == 0)
        m_gone.clear();
    m_rows.clear();
    QSet<QString> present;
    for (const QVariant &value : m_roomInfo->invites()) {
        const QVariantMap row = value.toMap();
        const QString userId = row.value(QStringLiteral("userId")).toString();
        if (m_gone.contains(userId) || !m_roomInfo->canWithdrawInvite(row))
            continue;
        present.insert(userId);
        m_rows.append(value);
    }
    m_available = !m_rows.isEmpty();
    ++m_revision;
    Q_EMIT rowsChanged();
    const auto before = m_selected.size();
    m_selected.intersect(present);
    if (m_selected.size() != before) {
        ++m_selectionRevision;
        Q_EMIT selectionChanged();
    }
}

QVariantList InviteWithdrawController::rows(const QString &needle) const
{
    const QString lc = needle.trimmed().toLower();
    if (lc.isEmpty())
        return m_rows;
    QVariantList out;
    for (const QVariant &value : m_rows) {
        const QVariantMap row = value.toMap();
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
    if (running())
        return;
    if (!m_selected.remove(userId)) {
        for (const QVariant &value : std::as_const(m_rows)) {
            if (value.toMap().value(QStringLiteral("userId")).toString() == userId) {
                m_selected.insert(userId);
                break;
            }
        }
    }
    ++m_selectionRevision;
    Q_EMIT selectionChanged();
}

bool InviteWithdrawController::allSelected(const QString &needle) const
{
    const QVariantList shown = rows(needle);
    for (const QVariant &value : shown) {
        if (!isSelected(value.toMap().value(QStringLiteral("userId")).toString()))
            return false;
    }
    return !shown.isEmpty();
}

void InviteWithdrawController::selectAll(const QString &needle, bool selected)
{
    if (running())
        return;
    const QVariantList shown = rows(needle);
    for (const QVariant &value : shown) {
        const QString userId =
            value.toMap().value(QStringLiteral("userId")).toString();
        if (selected)
            m_selected.insert(userId);
        else
            m_selected.remove(userId);
    }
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
    start(m_failed);
}

void InviteWithdrawController::start(const QStringList &userIds)
{
    if (running() || !m_client || userIds.isEmpty())
        return;
    const quint64 op = m_client->withdrawInvites(m_roomInfo->roomId(), userIds);
    m_done = m_withdrawn = m_skipped = 0;
    m_total = int(userIds.size());
    m_stopping = false;
    if (op == 0) {
        m_outcome = QStringLiteral("done");
        m_failed = userIds;
    } else {
        m_op = op;
        m_outcome.clear();
        m_failed.clear();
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
    m_withdrawn = int(withdrawn.size());
    m_skipped = int(skipped.size());
    m_done = m_withdrawn + m_skipped + int(m_failed.size());
    m_outcome = result.value(QStringLiteral("unknown")).toBool()
        ? QStringLiteral("unknown")
        : result.value(QStringLiteral("stopped")).toBool()
            ? QStringLiteral("stopped")
            : QStringLiteral("done");
    m_stopping = false;
    for (const QString &userId : withdrawn + skipped)
        m_gone.insert(userId);
    // Before the run is over, so that the rows drop out while they are gone.
    onRowsReplaced();
    m_op = 0;
    m_roomInfo->setRosterHeld(false);
    if (!m_roomInfo->loading())
        m_roomInfo->refreshMembers();
    Q_EMIT runChanged();
}
