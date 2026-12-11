#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QVector>

struct DocumentVersionEntry {
    QString eventId;
    QString label;
    QString sender;
    qint64 timestampMs = -1;
    QStringList heads;
};

// Named checkpoints for the one document a DocumentController owns. The
// sender is the SDK-authenticated event sender; entries are deduplicated by
// server event id and capped so event floods cannot grow it without bound.
class DocumentVersionsModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Role {
        EventIdRole = Qt::UserRole + 1,
        LabelRole,
        SenderRole,
        TimestampMsRole,
        HeadsRole,
    };

    static constexpr int kMaxVersions = 512;

    explicit DocumentVersionsModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override
    {
        return {
            { EventIdRole, QByteArrayLiteral("eventId") },
            { LabelRole, QByteArrayLiteral("label") },
            { SenderRole, QByteArrayLiteral("sender") },
            { TimestampMsRole, QByteArrayLiteral("timestampMs") },
            { HeadsRole, QByteArrayLiteral("heads") },
        };
    }

    bool addVersion(const DocumentVersionEntry &entry);
    void upsertVersion(const DocumentVersionEntry &entry);
    bool removeVersion(const QString &eventId);
    void clear();

    int indexOfEventId(const QString &eventId) const;
    const DocumentVersionEntry *entryAt(int row) const;
    const DocumentVersionEntry *entryFor(const QString &eventId) const;

    Q_INVOKABLE QVariantMap get(int row) const;

Q_SIGNALS:
    void countChanged();

private:
    QVector<DocumentVersionEntry> m_entries;
    QHash<QString, int> m_index;
};
