#pragma once

#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

class RailLayoutStore;
class RoomListModel;

// The last local organisation change across the two surfaces that make one:
// the Spaces arrangement and a room's organisation tags. Protocol actions
// never reach this stack.
class OrganizationUndoController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY changed)
    Q_PROPERTY(QString label READ label NOTIFY changed)

public:
    explicit OrganizationUndoController(QObject *parent = nullptr);

    void setSources(RailLayoutStore *rail, RoomListModel *rooms);

    bool canUndo() const { return !m_order.isEmpty(); }
    QString label() const;

    Q_INVOKABLE bool undo();
    void clear();

    static constexpr int kMaxEntries = 20;

Q_SIGNALS:
    void changed();
    void undoOffered(const QString &label);
    void cleared();

private:
    enum class Source { Rail, RoomTags };
    struct Entry {
        Source source;
        QString label;
    };

    void push(Source source, const QString &label);
    void dropSource(Source source);

    QPointer<RailLayoutStore> m_rail;
    QPointer<RoomListModel> m_rooms;
    QList<Entry> m_order;
};
