#pragma once

#include <QHash>
#include <QSortFilterProxyModel>
#include <QStringList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

// The forward pickers' room list: joined rooms only, narrowed by a search
// query. Filtering here rather than by hiding delegates keeps every row the
// view lays out at one height; a delegate that collapses to height 0 leaves
// the rows below it positioned from the height it had before the filter ran.
class RoomPickerModel : public QSortFilterProxyModel
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
    // Read this in a binding that calls room() or roomsNamedLike().
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)

public:
    explicit RoomPickerModel(QObject *parent = nullptr);

    QString query() const { return m_query; }
    void setQuery(const QString &query);
    Q_INVOKABLE QString roomIdAt(int row) const;
    Q_INVOKABLE bool canForwardTo(const QString &roomId) const;
    int revision() const { return m_revision; }
    // The row roles a chip needs, for a joined room the query may be hiding;
    // empty when the room is not one that can be picked.
    Q_INVOKABLE QVariantMap room(const QString &roomId) const;
    // Other joined rooms a reader could mistake for this one by name.
    Q_INVOKABLE QStringList roomsNamedLike(const QString &roomId) const;

    QHash<int, QByteArray> roleNames() const override;
    void setSourceModel(QAbstractItemModel *source) override;

Q_SIGNALS:
    void queryChanged();
    void revisionChanged();

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;

private:
    bool isJoinedRoom(const QModelIndex &index) const;
    // The name the reader sees, which a personal name can change.
    QString shownNameOf(const QModelIndex &index) const;
    QModelIndex sourceIndexOf(const QString &roomId) const;
    void onSourceDataChanged(const QModelIndex &topLeft, const QModelIndex &bottomRight,
                             const QList<int> &roles);
    void noteRoomsChanged();
    QString m_query;
    QStringList m_queryTokens;
    QString m_roomIdQuery;
    int m_nameRole = -1;
    int m_shownNameRole = -1;
    int m_aliasRole = -1;
    int m_roomIdRole = -1;
    int m_isSpaceRole = -1;
    int m_membershipRole = -1;
    int m_isDirectRole = -1;
    int m_directUserIdRole = -1;
    QList<QMetaObject::Connection> m_sourceConnections;
    int m_revision = 0;
    bool m_revisionPending = false;
    mutable bool m_namesStale = true;
    mutable QHash<QString, QString> m_foldedNames;
    mutable QHash<QString, QStringList> m_roomsByName;
};
