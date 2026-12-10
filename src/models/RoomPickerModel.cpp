#include "RoomPickerModel.h"

#include <QAbstractItemModel>

RoomPickerModel::RoomPickerModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
}

void RoomPickerModel::setQuery(const QString &query)
{
    if (m_query == query)
        return;
    m_query = query;
    invalidateFilter();
    Q_EMIT queryChanged();
}

QHash<int, QByteArray> RoomPickerModel::roleNames() const
{
    // A proxy must answer its source's roles itself: a QQuickDelegateModel
    // refuses to build a delegate whose required property it cannot name.
    return sourceModel() ? sourceModel()->roleNames()
                         : QSortFilterProxyModel::roleNames();
}

void RoomPickerModel::setSourceModel(QAbstractItemModel *source)
{
    QSortFilterProxyModel::setSourceModel(source);
    const QHash<int, QByteArray> roles =
            source ? source->roleNames() : QHash<int, QByteArray>();
    m_nameRole = roles.key("name", -1);
    m_roomIdRole = roles.key("roomId", -1);
    m_isSpaceRole = roles.key("isSpace", -1);
    m_membershipRole = roles.key("membership", -1);
}

bool RoomPickerModel::filterAcceptsRow(int sourceRow,
                                       const QModelIndex &sourceParent) const
{
    const QAbstractItemModel *source = sourceModel();
    if (!source)
        return false;
    const QModelIndex index = source->index(sourceRow, 0, sourceParent);
    if (source->data(index, m_isSpaceRole).toBool())
        return false;
    if (source->data(index, m_membershipRole).toString()
        != QLatin1String("joined"))
        return false;
    const QString needle = m_query.trimmed();
    if (needle.isEmpty())
        return true;
    QString name = source->data(index, m_nameRole).toString();
    if (name.isEmpty())
        name = source->data(index, m_roomIdRole).toString();
    return name.contains(needle, Qt::CaseInsensitive);
}
