#include "RoomPickerModel.h"

#include <QAbstractItemModel>

#include <algorithm>
#include <utility>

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
    const QString folded = textfold::fold(query).trimmed();
    m_queryTokens = folded.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    // The pickers never show a room id, so only a query written as one may match it.
    m_roomIdQuery = folded.size() > 1 && folded.startsWith(QLatin1Char('!'))
        ? folded : QString();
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
    m_shownNameRole = roles.key("shownName", -1);
    m_aliasRole = roles.key("canonicalAlias", -1);
    m_roomIdRole = roles.key("roomId", -1);
    m_isSpaceRole = roles.key("isSpace", -1);
    m_membershipRole = roles.key("membership", -1);
    m_isDirectRole = roles.key("isDirect", -1);
    m_directUserIdRole = roles.key("directUserId", -1);
    for (const auto &connection : std::as_const(m_sourceConnections))
        disconnect(connection);
    m_sourceConnections.clear();
    QSortFilterProxyModel::setSourceModel(source);
    if (source) {
        m_sourceConnections = {
            connect(source, &QAbstractItemModel::dataChanged,
                    this, &RoomPickerModel::onSourceDataChanged),
            connect(source, &QAbstractItemModel::rowsInserted,
                    this, &RoomPickerModel::noteRoomsChanged),
            connect(source, &QAbstractItemModel::rowsRemoved,
                    this, &RoomPickerModel::noteRoomsChanged),
            connect(source, &QAbstractItemModel::modelReset,
                    this, &RoomPickerModel::noteRoomsChanged),
        };
    }
    noteRoomsChanged();
}

void RoomPickerModel::onSourceDataChanged(const QModelIndex &, const QModelIndex &,
                                          const QList<int> &roles)
{
    static const QList<QByteArray> shown = {
        "name", "shownName", "avatarUrl", "canonicalAlias", "directUserId",
        "isDirect", "identityColorKey", "isSpace", "membership",
    };
    const auto names = roleNames();
    if (roles.isEmpty()
        || std::any_of(roles.cbegin(), roles.cend(), [&names](int role) {
               return shown.contains(names.value(role));
           }))
        noteRoomsChanged();
}

void RoomPickerModel::noteRoomsChanged()
{
    m_namesStale = true;
    // One sync can touch every room; the rows on screen re-read once.
    if (m_revisionPending)
        return;
    m_revisionPending = true;
    QMetaObject::invokeMethod(this, [this] {
        m_revisionPending = false;
        ++m_revision;
        Q_EMIT revisionChanged();
    }, Qt::QueuedConnection);
}

QVariantMap RoomPickerModel::room(const QString &roomId) const
{
    const auto idx = sourceIndexOf(roomId);
    if (!isJoinedRoom(idx))
        return {};
    static const QList<QByteArray> wanted = {
        "roomId", "name", "avatarUrl", "canonicalAlias", "directUserId",
        "isDirect", "identityColorKey",
    };
    QVariantMap out;
    const auto names = roleNames();
    for (auto it = names.cbegin(); it != names.cend(); ++it) {
        if (wanted.contains(it.value()))
            out.insert(QString::fromLatin1(it.value()), idx.data(it.key()));
    }
    return out;
}

QStringList RoomPickerModel::roomsNamedLike(const QString &roomId) const
{
    if (m_namesStale) {
        m_namesStale = false;
        m_foldedNames.clear();
        m_roomsByName.clear();
        const auto *source = sourceModel();
        const int rows = source ? source->rowCount() : 0;
        for (int row = 0; row < rows; ++row) {
            const auto idx = source->index(row, 0);
            if (!isJoinedRoom(idx))
                continue;
            const QString id = idx.data(m_roomIdRole).toString();
            const QString name =
                textfold::fold(shownNameOf(idx)).simplified();
            m_foldedNames.insert(id, name);
            m_roomsByName[name].append(id);
        }
    }
    const auto name = m_foldedNames.constFind(roomId);
    if (name == m_foldedNames.cend())
        return {};
    QStringList others = m_roomsByName.value(*name);
    others.removeAll(roomId);
    return others;
}

QString RoomPickerModel::roomIdAt(int row) const
{
    const auto sourceIndex = mapToSource(index(row, 0));
    return isJoinedRoom(sourceIndex) ? sourceIndex.data(m_roomIdRole).toString()
                                     : QString();
}

bool RoomPickerModel::canForwardTo(const QString &roomId) const
{
    return isJoinedRoom(sourceIndexOf(roomId));
}

QModelIndex RoomPickerModel::sourceIndexOf(const QString &roomId) const
{
    const auto *source = sourceModel();
    if (!source || roomId.isEmpty())
        return {};
    for (int row = 0; row < source->rowCount(); ++row) {
        const auto idx = source->index(row, 0);
        if (idx.data(m_roomIdRole).toString() == roomId)
            return idx;
    }
    return {};
}

bool RoomPickerModel::isJoinedRoom(const QModelIndex &index) const
{
    return index.isValid() && !index.data(m_isSpaceRole).toBool()
        && index.data(m_membershipRole).toString() == QLatin1String("joined");
}

QString RoomPickerModel::shownNameOf(const QModelIndex &index) const
{
    return index.data(m_shownNameRole < 0 ? m_nameRole : m_shownNameRole).toString();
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
    if (!m_roomIdQuery.isEmpty()
        && textfold::fold(idx.data(m_roomIdRole).toString()).startsWith(m_roomIdQuery))
        return true;
    QString shown = idx.data(m_nameRole).toString()
        + QLatin1Char(' ') + shownNameOf(idx)
        + QLatin1Char(' ') + idx.data(m_aliasRole).toString();
    if (idx.data(m_isDirectRole).toBool())
        shown += QLatin1Char(' ') + idx.data(m_directUserIdRole).toString();
    const QString haystack = textfold::fold(shown);
    return std::all_of(m_queryTokens.cbegin(), m_queryTokens.cend(),
                       [&haystack](const QString &token) { return haystack.contains(token); });
}
