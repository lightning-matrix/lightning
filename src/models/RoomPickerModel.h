#pragma once

#include <QSortFilterProxyModel>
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

public:
    explicit RoomPickerModel(QObject *parent = nullptr);

    QString query() const { return m_query; }
    void setQuery(const QString &query);

    QHash<int, QByteArray> roleNames() const override;
    void setSourceModel(QAbstractItemModel *source) override;

Q_SIGNALS:
    void queryChanged();

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;

private:
    QString m_query;
    int m_nameRole = -1;
    int m_roomIdRole = -1;
    int m_isSpaceRole = -1;
    int m_membershipRole = -1;
};
