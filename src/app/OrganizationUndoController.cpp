#include "app/OrganizationUndoController.h"

#include "models/RoomListModel.h"
#include "spaces/RailLayoutStore.h"

OrganizationUndoController::OrganizationUndoController(QObject *parent)
    : QObject(parent)
{
}

void OrganizationUndoController::setSources(RailLayoutStore *rail,
                                            RoomListModel *rooms)
{
    m_rail = rail;
    m_rooms = rooms;
    if (rail) {
        connect(rail, &RailLayoutStore::undoOffered, this,
                [this](const QString &label) { push(Source::Rail, label); });
        connect(rail, &RailLayoutStore::undoHistoryCleared, this,
                [this] { dropSource(Source::Rail); });
        connect(rail, &RailLayoutStore::undoChanged, this,
                &OrganizationUndoController::changed);
    }
    if (rooms) {
        connect(rooms, &RoomListModel::undoOffered, this,
                [this](const QString &label) { push(Source::RoomTags, label); });
        connect(rooms, &RoomListModel::undoHistoryCleared, this,
                [this] { dropSource(Source::RoomTags); });
        connect(rooms, &RoomListModel::undoChanged, this,
                &OrganizationUndoController::changed);
    }
}

QString OrganizationUndoController::label() const
{
    return m_order.isEmpty() ? QString() : m_order.last().label;
}

void OrganizationUndoController::push(Source source, const QString &label)
{
    if (m_order.size() >= kMaxEntries)
        m_order.removeFirst();
    m_order.append({ source, label });
    Q_EMIT undoOffered(label);
    Q_EMIT changed();
}

void OrganizationUndoController::dropSource(Source source)
{
    const bool had = !m_order.isEmpty();
    for (int i = m_order.size() - 1; i >= 0; --i) {
        if (m_order.at(i).source == source)
            m_order.removeAt(i);
    }
    Q_EMIT changed();
    if (had && m_order.isEmpty())
        Q_EMIT cleared();
}

bool OrganizationUndoController::undo()
{
    while (!m_order.isEmpty()) {
        const Entry entry = m_order.takeLast();
        bool undone = false;
        if (entry.source == Source::Rail && m_rail)
            undone = m_rail->undo();
        else if (entry.source == Source::RoomTags && m_rooms)
            undone = m_rooms->undoTagChange();
        if (undone) {
            Q_EMIT changed();
            if (m_order.isEmpty())
                Q_EMIT cleared();
            return true;
        }
    }
    Q_EMIT changed();
    return false;
}

void OrganizationUndoController::clear()
{
    const bool had = !m_order.isEmpty();
    m_order.clear();
    if (m_rail)
        m_rail->clearUndoHistory();
    if (m_rooms)
        m_rooms->clearTagUndoHistory();
    Q_EMIT changed();
    if (had)
        Q_EMIT cleared();
}
