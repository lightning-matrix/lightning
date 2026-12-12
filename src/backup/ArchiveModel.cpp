#include "backup/ArchiveModel.h"

#include "backup/ArchiveOpenController.h"

#include <QPointer>
#include <QVariantMap>

namespace {

constexpr qint64 kPageSize = 50;
constexpr qint64 kMaxMediaBytes = 16 * 1024 * 1024;

class ControllerBackend final : public ArchiveIndexBackend
{
public:
    explicit ControllerBackend(ArchiveOpenController *controller) : m_controller(controller) {}
    QString generation() const override { return m_controller ? m_controller->generation() : QString{}; }
    QVariantList rooms() override { return m_controller ? m_controller->rooms() : QVariantList{}; }
    QVariantMap coverage() override { return m_controller ? m_controller->coverage() : QVariantMap{}; }
    QVariantList page(qint64 roomOrdinal, qint64 offset, qint64 limit) override
    {
        return m_controller ? m_controller->page(roomOrdinal, offset, limit) : QVariantList{};
    }
    QVariantList search(const QString &query, qint64 offset, qint64 limit) override
    {
        return m_controller ? m_controller->search(query, offset, limit) : QVariantList{};
    }
    QByteArray media(qint64 ordinal) override { return m_controller ? m_controller->media(ordinal) : QByteArray{}; }
    qint64 mediaSize(qint64 ordinal) override { return m_controller ? m_controller->mediaSize(ordinal) : -1; }
    bool hasMedia(qint64 ordinal) override { return m_controller && m_controller->hasMedia(ordinal); }

private:
    QPointer<ArchiveOpenController> m_controller;
};

QVariant field(const QVariantMap &row, const char *key, const QVariant &fallback = {})
{
    const QVariant value = row.value(QString::fromLatin1(key));
    return value.isValid() ? value : fallback;
}

} // namespace

ArchiveModel::ArchiveModel(QObject *parent) : QAbstractListModel(parent) {}

void ArchiveModel::setBackend(std::unique_ptr<ArchiveIndexBackend> backend)
{
    if (m_controller)
        disconnect(m_controller, &ArchiveOpenController::changed, this,
                   &ArchiveModel::syncGeneration);
    m_controller = nullptr;
    m_backend = std::move(backend);
    reload();
}

void ArchiveModel::setController(ArchiveOpenController *controller)
{
    if (m_controller)
        disconnect(m_controller, &ArchiveOpenController::changed, this,
                   &ArchiveModel::syncGeneration);
    m_controller = controller;
    m_backend = controller ? std::make_unique<ControllerBackend>(controller) : nullptr;
    if (m_controller) {
        connect(m_controller, &ArchiveOpenController::changed, this,
                &ArchiveModel::syncGeneration);
    }
    reload();
}

void ArchiveModel::reload()
{
    const bool hadSearch = !m_searchQuery.isEmpty();
    m_searchQuery.clear();
    beginResetModel();
    m_rows.clear();
    m_total = 0;
    m_exhausted = false;
    m_generation = m_backend ? m_backend->generation() : QString{};
    m_rooms = m_backend ? m_backend->rooms() : QVariantList{};
    m_coverage = m_backend ? m_backend->coverage() : QVariantMap{};
    m_currentRoom = m_rooms.isEmpty() ? -1 : m_rooms.constFirst().toMap().value(QStringLiteral("ordinal"), -1).toLongLong();
    endResetModel();
    Q_EMIT generationChanged();
    Q_EMIT roomsChanged();
    Q_EMIT coverageChanged();
    Q_EMIT currentRoomChanged();
    if (hadSearch)
        Q_EMIT searchQueryChanged();
    if (m_currentRoom >= 0 && m_backend)
        fetchIntoModel();
}

void ArchiveModel::syncGeneration()
{
    const QString now = m_backend ? m_backend->generation() : QString{};
    if (now == m_generation)
        return;
    reload();
}

void ArchiveModel::selectRoom(qint64 ordinal)
{
    syncGeneration();
    if (ordinal == m_currentRoom && m_searchQuery.isEmpty())
        return;
    m_currentRoom = ordinal;
    m_searchQuery.clear();
    Q_EMIT currentRoomChanged();
    Q_EMIT searchQueryChanged();
    beginResetModel();
    m_rows.clear();
    m_total = 0;
    m_exhausted = false;
    endResetModel();
    fetchIntoModel();
}

void ArchiveModel::search(const QString &query)
{
    syncGeneration();
    m_searchQuery = query.trimmed();
    Q_EMIT searchQueryChanged();
    beginResetModel();
    m_rows.clear();
    m_total = 0;
    m_exhausted = false;
    endResetModel();
    fetchIntoModel();
}

void ArchiveModel::clearSearch()
{
    if (m_searchQuery.isEmpty())
        return;
    search(QString{});
}

void ArchiveModel::fetchIntoModel()
{
    if (!m_backend || m_fetching)
        return;
    const QString generation = m_backend->generation();
    if (generation != m_generation) {
        reload();
        return;
    }
    m_fetching = true;
    const qint64 offset = static_cast<qint64>(m_rows.size());
    QVariantList fetched = m_searchQuery.isEmpty()
        ? m_backend->page(m_currentRoom, offset, kPageSize)
        : m_backend->search(m_searchQuery, offset, kPageSize);
    m_fetching = false;
    if (m_backend->generation() != generation) {
        // The archive was closed/replaced underneath this fetch: drop the
        // stale rows instead of presenting them under the new generation.
        reload();
        return;
    }
    if (fetched.size() < kPageSize)
        m_exhausted = true;
    if (fetched.isEmpty()) {
        m_total = offset;
        return;
    }
    beginInsertRows({}, static_cast<int>(offset), static_cast<int>(offset + fetched.size()) - 1);
    m_rows.append(fetched);
    endInsertRows();
    m_total = m_rows.size();
}

int ArchiveModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

bool ArchiveModel::canFetchMore(const QModelIndex &parent) const
{
    if (parent.isValid() || !m_backend)
        return false;
    return !m_exhausted && !m_rows.isEmpty();
}

void ArchiveModel::fetchNextPage()
{
    fetchIntoModel();
}

void ArchiveModel::fetchMore(const QModelIndex &parent)
{
    if (parent.isValid())
        return;
    fetchIntoModel();
}

QVariant ArchiveModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const QVariantMap row = m_rows.at(index.row()).toMap();
    switch (role) {
    case EventIdRole:
        return field(row, "event_id", field(row, "eventId", QString{}));
    case SenderRole:
        return field(row, "sender", QString{});
    case DisplayNameRole:
        return field(row, "display_name", field(row, "displayName", QString{}));
    case TimestampRole:
        return field(row, "timestamp", 0);
    case BodyRole:
        return field(row, "body", QString{});
    case MediaOrdinalRole:
        return field(row, "media_ordinal", -1);
    case HasMediaRole: {
        const qint64 ordinal = field(row, "media_ordinal", -1).toLongLong();
        return ordinal >= 0 && m_backend && m_backend->hasMedia(ordinal);
    }
    case RedactedRole:
        return field(row, "redacted", false);
    case UndecryptableRole:
        return field(row, "undecryptable", false);
    default:
        return {};
    }
}

QHash<int, QByteArray> ArchiveModel::roleNames() const
{
    return {
        { EventIdRole, "eventId" },
        { SenderRole, "sender" },
        { DisplayNameRole, "displayName" },
        { TimestampRole, "timestamp" },
        { BodyRole, "body" },
        { MediaOrdinalRole, "mediaOrdinal" },
        { HasMediaRole, "hasMedia" },
        { RedactedRole, "redacted" },
        { UndecryptableRole, "undecryptable" },
    };
}

QByteArray ArchiveModel::mediaBytes(qint64 ordinal) const
{
    if (!m_backend || ordinal < 0)
        return {};
    if (m_backend->mediaSize(ordinal) > kMaxMediaBytes)
        return {};
    QByteArray bytes = m_backend->media(ordinal);
    if (bytes.size() > kMaxMediaBytes)
        return {};
    return bytes;
}

QVariantList ArchiveModel::roomPage(qint64 ordinal, qint64 offset,
                                    qint64 limit) const
{
    if (!m_backend || ordinal < 0 || offset < 0 || limit <= 0)
        return {};
    if (m_backend->generation() != m_generation)
        return {};
    QVariantList rows = m_backend->page(ordinal, offset, limit);
    if (m_backend->generation() != m_generation)
        return {};
    return rows;
}

QVariantMap ArchiveModel::roomCoverage(qint64 ordinal) const
{
    for (const QVariant &room : m_rooms) {
        const QVariantMap map = room.toMap();
        if (map.value(QStringLiteral("ordinal")).toLongLong() == ordinal)
            return map.value(QStringLiteral("coverage")).toMap();
    }
    return {};
}

QString ArchiveModel::mediaDataUri(qint64 ordinal) const
{
    const QByteArray bytes = mediaBytes(ordinal);
    QString mime;
    if (bytes.startsWith("\x89PNG\r\n\x1a\n"))
        mime = QStringLiteral("image/png");
    else if (bytes.startsWith("\xff\xd8\xff"))
        mime = QStringLiteral("image/jpeg");
    else if (bytes.startsWith("GIF8"))
        mime = QStringLiteral("image/gif");
    else if (bytes.size() >= 12 && bytes.startsWith("RIFF") && bytes.mid(8, 4) == "WEBP")
        mime = QStringLiteral("image/webp");
    else
        return {};
    return QStringLiteral("data:%1;base64,%2").arg(mime, QString::fromLatin1(bytes.toBase64()));
}
