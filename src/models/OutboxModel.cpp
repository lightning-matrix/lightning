#include "models/OutboxModel.h"

#include "matrix/MatrixClient.h"

#include <QSet>
#include <utility>

namespace {

class UnsentItemsModel final : public QSortFilterProxyModel
{
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

    QHash<int, QByteArray> roleNames() const override
    {
        return sourceModel() ? sourceModel()->roleNames()
                             : QSortFilterProxyModel::roleNames();
    }

protected:
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override
    {
        const auto *source = sourceModel();
        if (!source)
            return false;
        return source->index(row, 0, parent).data(filterRole()).toString()
            != QLatin1String("sent");
    }
};

} // namespace

OutboxModel::OutboxModel(QObject *parent)
    : QAbstractListModel(parent)
    , m_unsentItems(new UnsentItemsModel(this))
{
    m_unsentItems->setDynamicSortFilter(true);
    m_unsentItems->setFilterRole(StateRole);
    m_unsentItems->setSourceModel(this);
}

void OutboxModel::setClient(MatrixClient *client)
{
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    clear();
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::outboxSnapshot, this,
            [this](quint64 revision, const QString &health,
                   const QVariantList &rows) {
                applyRows(true, revision, health, rows);
            });
    connect(m_client, &MatrixClient::outboxUpdated, this,
            [this](quint64, quint64 revision, const QString &health,
                   const QVariantList &rows) {
                applyRows(false, revision, health, rows);
            });
    connect(m_client, &MatrixClient::outboxActionResult, this,
            [this](quint64 opId, const QString &category) {
                const auto it = m_pendingActions.find(opId);
                if (it == m_pendingActions.end())
                    return;
                const PendingAction action = *it;
                m_pendingActions.erase(it);
                const int row = indexOfKey(action.key);
                if (row < 0)
                    return;
                if (action.type == PendingAction::Cancel) {
                    if (category == QLatin1String("removed")) {
                        beginRemoveRows(QModelIndex(), row, row);
                        m_rows.removeAt(row);
                        endRemoveRows();
                        Q_EMIT countChanged();
                    } else if (category == QLatin1String("too_late")) {
                        setRowState(row, QStringLiteral("sent"));
                    } else if (m_rows.at(row).state != QLatin1String("sent")) {
                        setRowState(row, QStringLiteral("unknown"));
                    }
                } else if (category == QLatin1String("too_late")) {
                    setRowState(row, QStringLiteral("sent"));
                } else if (category != QLatin1String("retried")
                           && m_rows.at(row).state != QLatin1String("sent")) {
                    setRowState(row, QStringLiteral("unknown"));
                }
            });
    connect(m_client, &MatrixClient::connectionStateChanged, this,
            [this](MatrixClient::ConnectionState state) {
                if (state == MatrixClient::Syncing)
                    refresh();
            });
    refresh();
}

void OutboxModel::clear()
{
    ++m_generation;
    m_pendingActions.clear();
    m_revision = 0;
    m_snapshotSeen = false;
    const int before = int(m_rows.size());
    if (!m_rows.isEmpty()) {
        beginResetModel();
        m_rows.clear();
        endResetModel();
    }
    if (before != 0)
        Q_EMIT countChanged();
    if (m_health != QLatin1String("unavailable")) {
        m_health = QStringLiteral("unavailable");
        Q_EMIT healthChanged();
    }
}

void OutboxModel::refresh()
{
    if (m_client)
        m_client->requestOutboxSnapshot();
}

int OutboxModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_rows.size());
}

QVariant OutboxModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const Row &row = m_rows.at(index.row());
    switch (role) {
    case RoomIdRole:
        return row.roomId;
    case RoomNameRole:
        return row.roomName;
    case TransactionIdRole:
        return row.transactionId;
    case ThreadRootRole:
        return row.threadRoot;
    case PreviewRole:
        return row.preview;
    case AttachmentRole:
        return row.attachment.isEmpty() ? QVariant() : row.attachment;
    case StateRole:
        return row.state;
    case ProgressRole:
        return row.progress.isEmpty() ? QVariant() : row.progress;
    case ProgressRestartedRole:
        return row.progressRestarted;
    case RetryableRole:
        return row.retryable;
    case CancelableRole:
        return row.cancelable;
    case ErrorCategoryRole:
        return row.errorCategory;
    case RetryAfterRole:
        return row.retryAfterMs;
    default:
        return {};
    }
}

QHash<int, QByteArray> OutboxModel::roleNames() const
{
    return {
        { RoomIdRole, "roomId" },
        { RoomNameRole, "roomName" },
        { TransactionIdRole, "transactionId" },
        { ThreadRootRole, "threadRoot" },
        { PreviewRole, "preview" },
        { AttachmentRole, "attachment" },
        { StateRole, "state" },
        { ProgressRole, "progress" },
        { ProgressRestartedRole, "progressRestarted" },
        { RetryableRole, "retryable" },
        { CancelableRole, "cancelable" },
        { ErrorCategoryRole, "errorCategory" },
        { RetryAfterRole, "retryAfterMs" },
    };
}

int OutboxModel::pendingCount() const
{
    int pending = 0;
    for (const Row &row : m_rows) {
        if (row.state != QLatin1String("sent")
            && row.state != QLatin1String("unknown")) {
            ++pending;
        }
    }
    return pending;
}

QString OutboxModel::keyFor(const QString &roomId,
                            const QString &transactionId) const
{
    return QStringLiteral("%1\x1f%2\x1f%3")
        .arg(m_generation)
        .arg(roomId, transactionId);
}

int OutboxModel::indexOfKey(const QString &key) const
{
    for (int i = 0; i < m_rows.size(); ++i) {
        if (keyFor(m_rows.at(i).roomId, m_rows.at(i).transactionId) == key)
            return i;
    }
    return -1;
}

void OutboxModel::setRowState(int index, const QString &state)
{
    if (index < 0 || index >= m_rows.size())
        return;
    Row &row = m_rows[index];
    row.state = state;
    row.progress.clear();
    row.progressRestarted = false;
    row.retryable = false;
    row.cancelable = false;
    row.errorCategory.clear();
    row.retryAfterMs = 0;
    const QModelIndex idx = this->index(index, 0);
    Q_EMIT dataChanged(idx, idx);
    Q_EMIT countChanged();
}

void OutboxModel::replaceRows(const QVariantList &rows)
{
    QVector<Row> fresh;
    fresh.reserve(rows.size());
    QSet<QString> seen;
    QSet<QString> cancelling;
    for (const PendingAction &action : m_pendingActions) {
        if (action.type == PendingAction::Cancel)
            cancelling.insert(action.key);
    }
    for (const QVariant &value : rows) {
        const QVariantMap map = value.toMap();
        Row row;
        row.roomId = map.value(QStringLiteral("roomId")).toString();
        row.transactionId =
            map.value(QStringLiteral("transactionId")).toString();
        if (row.roomId.isEmpty() || row.transactionId.isEmpty())
            continue;
        const QString key = keyFor(row.roomId, row.transactionId);
        if (seen.contains(key))
            continue;
        seen.insert(key);
        row.roomName = m_client ? m_client->roomInfo(row.roomId).name
                                : QString();
        row.threadRoot = map.value(QStringLiteral("threadRoot")).toString();
        row.preview = map.value(QStringLiteral("preview")).toString();
        row.attachment = map.value(QStringLiteral("attachment")).toMap();
        row.state = map.value(QStringLiteral("state")).toString();
        row.progress = map.value(QStringLiteral("progress")).toMap();
        row.progressRestarted =
            map.value(QStringLiteral("progressRestarted")).toBool();
        row.retryable = map.value(QStringLiteral("retryable")).toBool();
        row.cancelable = map.value(QStringLiteral("cancelable")).toBool();
        row.errorCategory =
            map.value(QStringLiteral("errorCategory")).toString();
        row.retryAfterMs =
            map.value(QStringLiteral("retryAfterMs")).toLongLong();
        if (cancelling.contains(key) && row.state != QLatin1String("sent")) {
            // A progress update sent before the cancel must not show sending again.
            row.state = QStringLiteral("cancelling");
            row.progress.clear();
            row.progressRestarted = false;
            row.retryable = false;
            row.cancelable = false;
            row.errorCategory.clear();
            row.retryAfterMs = 0;
        }
        fresh.append(row);
    }
    const int before = int(m_rows.size());
    const int pendingBefore = pendingCount();
    beginResetModel();
    m_rows = std::move(fresh);
    endResetModel();
    if (before != int(m_rows.size()) || pendingBefore != pendingCount())
        Q_EMIT countChanged();
}

void OutboxModel::applyRows(bool snapshot, quint64 revision,
                            const QString &health, const QVariantList &rows)
{
    if (revision < m_revision)
        return;
    // Until the new session's snapshot arrives, updates still belong to the
    // previous account and must not repopulate the cleared view.
    if (!snapshot && !m_snapshotSeen)
        return;
    if (snapshot)
        m_snapshotSeen = true;
    m_revision = revision;
    if (health != m_health) {
        m_health = health;
        Q_EMIT healthChanged();
    }
    // An unreadable store leaves the last known rows in place; it is not an
    // empty queue.
    if (health == QLatin1String("unavailable"))
        return;
    replaceRows(rows);
}

bool OutboxModel::retry(const QString &roomId, const QString &transactionId)
{
    if (!m_client)
        return false;
    const int row = indexOfKey(keyFor(roomId, transactionId));
    if (row < 0 || !m_rows.at(row).retryable)
        return false;
    const quint64 op = m_client->retryOutboxItem(roomId, transactionId);
    if (op == 0)
        return false;
    m_pendingActions.insert(
        op, PendingAction{ PendingAction::Retry,
                           keyFor(roomId, transactionId) });
    return true;
}

bool OutboxModel::cancel(const QString &roomId, const QString &transactionId)
{
    if (!m_client)
        return false;
    const int row = indexOfKey(keyFor(roomId, transactionId));
    if (row < 0 || !m_rows.at(row).cancelable)
        return false;
    const quint64 op = m_client->cancelOutboxItem(roomId, transactionId);
    if (op == 0)
        return false;
    m_pendingActions.insert(
        op, PendingAction{ PendingAction::Cancel,
                           keyFor(roomId, transactionId) });
    setRowState(row, QStringLiteral("cancelling"));
    return true;
}

void OutboxModel::openConversation(const QString &roomId,
                                   const QString &threadRoot)
{
    if (roomId.isEmpty())
        return;
    Q_EMIT openConversationRequested(roomId, threadRoot);
}
