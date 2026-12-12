#pragma once

#include <QAbstractListModel>
#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <memory>

class ArchiveOpenController;

// The model's only window into an archive index. The production backend
// wraps ArchiveOpenController; tests substitute an in-memory one.
class ArchiveIndexBackend
{
public:
    virtual ~ArchiveIndexBackend() = default;
    virtual QString generation() const = 0;
    virtual QVariantList rooms() = 0;
    virtual QVariantMap coverage() = 0;
    virtual QVariantList page(qint64 roomOrdinal, qint64 offset, qint64 limit) = 0;
    virtual QVariantList search(const QString &query, qint64 offset, qint64 limit) = 0;
    virtual QByteArray media(qint64 ordinal) = 0;
    virtual qint64 mediaSize(qint64 ordinal) { Q_UNUSED(ordinal); return -1; }
    virtual bool hasMedia(qint64 ordinal) { return !media(ordinal).isEmpty(); }
};

// Read-only paged view over one archive index. It holds no Matrix client
// and exposes no send/edit/react/trust operation.
class ArchiveModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QString generation READ generation NOTIFY generationChanged)
    Q_PROPERTY(QVariantList rooms READ rooms NOTIFY roomsChanged)
    Q_PROPERTY(QVariantMap coverage READ coverage NOTIFY coverageChanged)
    Q_PROPERTY(qint64 currentRoom READ currentRoom NOTIFY currentRoomChanged)
    Q_PROPERTY(QString searchQuery READ searchQuery NOTIFY searchQueryChanged)
    Q_PROPERTY(bool searching READ searching NOTIFY searchQueryChanged)
public:
    enum Role {
        EventIdRole = Qt::UserRole + 1,
        SenderRole,
        DisplayNameRole,
        TimestampRole,
        BodyRole,
        MediaOrdinalRole,
        HasMediaRole,
        RedactedRole,
        UndecryptableRole,
    };
    Q_ENUM(Role)

    explicit ArchiveModel(QObject *parent = nullptr);

    void setBackend(std::unique_ptr<ArchiveIndexBackend> backend);
    void setController(ArchiveOpenController *controller);

    int rowCount(const QModelIndex &parent = {}) const override;
    bool canFetchMore(const QModelIndex &parent) const override;
    void fetchMore(const QModelIndex &parent) override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString generation() const { return m_generation; }
    QVariantList rooms() const { return m_rooms; }
    QVariantMap coverage() const { return m_coverage; }
    qint64 currentRoom() const { return m_currentRoom; }
    QString searchQuery() const { return m_searchQuery; }
    bool searching() const { return !m_searchQuery.isEmpty(); }
    qint64 total() const { return m_total; }

    Q_INVOKABLE void selectRoom(qint64 ordinal);
    Q_INVOKABLE void search(const QString &query);
    Q_INVOKABLE void clearSearch();
    Q_INVOKABLE QByteArray mediaBytes(qint64 ordinal) const;
    Q_INVOKABLE QString mediaDataUri(qint64 ordinal) const;
    Q_INVOKABLE QVariantMap roomCoverage(qint64 ordinal) const;
    QVariantList roomPage(qint64 ordinal, qint64 offset, qint64 limit) const;
    Q_INVOKABLE void fetchNextPage();

Q_SIGNALS:
    void generationChanged();
    void roomsChanged();
    void coverageChanged();
    void currentRoomChanged();
    void searchQueryChanged();

private:
    void reload();
    void syncGeneration();
    void fetchIntoModel();

    std::unique_ptr<ArchiveIndexBackend> m_backend;
    QPointer<ArchiveOpenController> m_controller;
    QString m_generation;
    QVariantList m_rooms;
    QVariantMap m_coverage;
    qint64 m_currentRoom = -1;
    QString m_searchQuery;
    QVariantList m_rows;
    qint64 m_total = 0;
    bool m_fetching = false;
    bool m_exhausted = false;
};
