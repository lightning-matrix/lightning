#include "RoomPickerModel.h"

#include <QAbstractItemModel>

#include <algorithm>

#include "TextFold.h"

RoomPickerModel::RoomPickerModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
}

void RoomPickerModel::setQuery(const QString &query)
{
    if (m_query == query)
        return;
    m_query = query;
    m_queryTokens = textfold::fold(query).split(QLatin1Char(' '), Qt::SkipEmptyParts);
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
    const QHash<int, QByteArray> roles =
            source ? source->roleNames() : QHash<int, QByteArray>();
    m_nameRole = roles.key("name", -1);
    m_aliasRole = roles.key("canonicalAlias", -1);
    m_roomIdRole = roles.key("roomId", -1);
    m_isSpaceRole = roles.key("isSpace", -1);
    m_membershipRole = roles.key("membership", -1);
    QSortFilterProxyModel::setSourceModel(source);
}

QString RoomPickerModel::roomIdAt(int row) const
{
    const auto sourceIndex = mapToSource(index(row, 0));
    return isJoinedRoom(sourceIndex) ? sourceIndex.data(m_roomIdRole).toString()
                                     : QString();
}

bool RoomPickerModel::canForwardTo(const QString &roomId) const
{
    const auto *source = sourceModel();
    if (!source || roomId.isEmpty())
        return false;
    for (int row = 0; row < source->rowCount(); ++row) {
        const auto idx = source->index(row, 0);
        if (idx.data(m_roomIdRole).toString() == roomId)
            return isJoinedRoom(idx);
    }
    return false;
}

bool RoomPickerModel::isJoinedRoom(const QModelIndex &index) const
{
    return index.isValid() && !index.data(m_isSpaceRole).toBool()
        && index.data(m_membershipRole).toString() == QLatin1String("joined");
}

bool RoomPickerModel::filterAcceptsRow(int sourceRow,
                                       const QModelIndex &sourceParent) const
{
    const auto *source = sourceModel();
    if (!source)
        return false;
    const auto idx = source->index(sourceRow, 0, sourceParent);
    if (!isJoinedRoom(idx))
        return false;
    if (m_queryTokens.isEmpty())
        return true;
    const QString haystack = textfold::fold(idx.data(m_nameRole).toString()
        + QLatin1Char(' ') + idx.data(m_aliasRole).toString()
        + QLatin1Char(' ') + idx.data(m_roomIdRole).toString());
    return std::all_of(m_queryTokens.cbegin(), m_queryTokens.cend(),
                       [&haystack](const QString &token) { return haystack.contains(token); });
}
