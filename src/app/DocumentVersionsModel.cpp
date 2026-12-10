#include "app/DocumentVersionsModel.h"

#include <utility>

DocumentVersionsModel::DocumentVersionsModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int DocumentVersionsModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_entries.size());
}

QVariant DocumentVersionsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const DocumentVersionEntry &entry = m_entries.at(index.row());
    switch (role) {
    case EventIdRole:
        return entry.eventId;
    case LabelRole:
        return entry.label;
    case SenderRole:
        return entry.sender;
    case TimestampMsRole:
        return entry.timestampMs;
    case HeadsRole:
        return entry.heads;
    default:
        return {};
    }
}

bool DocumentVersionsModel::addVersion(const DocumentVersionEntry &entry)
{
    if (entry.eventId.isEmpty() || m_index.contains(entry.eventId)
        || m_entries.size() >= kMaxVersions)
        return false;
    const int row = int(m_entries.size());
    beginInsertRows(QModelIndex(), row, row);
    m_entries.append(entry);
    m_index.insert(entry.eventId, row);
    endInsertRows();
    return true;
}

void DocumentVersionsModel::upsertVersion(const DocumentVersionEntry &entry)
{
    const auto it = m_index.constFind(entry.eventId);
    if (it == m_index.constEnd()) {
        addVersion(entry);
        return;
    }
    const int row = it.value();
    DocumentVersionEntry &current = m_entries[row];
    if (current.label == entry.label && current.sender == entry.sender
        && current.timestampMs == entry.timestampMs && current.heads == entry.heads)
        return;
    current = entry;
    Q_EMIT dataChanged(index(row), index(row));
}

void DocumentVersionsModel::setVersions(const QVector<DocumentVersionEntry> &entries)
{
    beginResetModel();
    m_entries.clear();
    m_index.clear();
    for (const DocumentVersionEntry &entry : std::as_const(entries)) {
        if (entry.eventId.isEmpty() || m_index.contains(entry.eventId)
            || m_entries.size() >= kMaxVersions)
            continue;
        m_index.insert(entry.eventId, int(m_entries.size()));
        m_entries.append(entry);
    }
    endResetModel();
}

void DocumentVersionsModel::clear()
{
    if (m_entries.isEmpty())
        return;
    beginResetModel();
    m_entries.clear();
    m_index.clear();
    endResetModel();
}

int DocumentVersionsModel::indexOfEventId(const QString &eventId) const
{
    return m_index.value(eventId, -1);
}

const DocumentVersionEntry *DocumentVersionsModel::entryAt(int row) const
{
    if (row < 0 || row >= m_entries.size())
        return nullptr;
    return &m_entries.at(row);
}

const DocumentVersionEntry *DocumentVersionsModel::entryFor(
    const QString &eventId) const
{
    const int row = indexOfEventId(eventId);
    return row < 0 ? nullptr : &m_entries.at(row);
}
