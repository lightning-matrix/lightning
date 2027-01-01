#pragma once

#include <QString>
#include <QStringList>
#include <QList>

#include <functional>

namespace lightning {

// Back/forward history of opened rooms, like a browser's tab history: pure
// navigation state, in memory only. Nothing here is ever written to settings
// or disk, and AppController clears it on sign-out and account switch.
//
// The list holds at most kMaxBackEntries rooms behind the open one. `visit()`
// records an opening (an empty id means "no room open": the lobby, Space
// Home, Settings-less views), `back()` / `forward()` move the cursor and hand
// back the room to open. A new visit after going back drops the forward list.
// Going back from a view without a room remembers it as the last step forward.
// Rooms the caller reports as unavailable (left, forgotten) are removed
// rather than offered.
class RoomHistory
{
public:
    static constexpr int kMaxBackEntries = 10;
    struct Place {
        enum Kind { Room, Thread, SearchResult, Home } kind = Room;
        QString roomId;
        QString rootEventId;
        QString eventId;
        QString spaceId;
        bool operator==(const Place &) const = default;
    };

    using Openable = std::function<bool(const QString &roomId)>;

    void visit(const QString &roomId);
    // Shows the current place again (a tab switch): records only a new room.
    void resume(const QString &roomId);
    void visitThread(const QString &roomId, const QString &rootEventId);
    void visitSearchResult(const QString &roomId, const QString &eventId);

    QString back(const Openable &openable);
    QString forward(const Openable &openable);
    // homeSpaceId: the Space whose home shows while no room is open.
    Place backPlace(const Openable &openable, const QString &homeSpaceId = {});
    Place forwardPlace(const Openable &openable);

    bool canGoBack(const Openable &openable) const;
    bool canGoForward(const Openable &openable) const;

    void clear();

    QStringList entries() const;
    QList<Place> places() const { return m_entries; }
    int cursor() const { return m_cursor; }
    bool detached() const { return m_detached; }

private:
    void prune(const Openable &openable);
    void trim();
    void visitPlace(const Place &place);
    int backTarget() const { return m_detached ? m_cursor : m_cursor - 1; }
    int forwardTarget() const { return m_cursor + 1; }

    QList<Place> m_entries;
    int m_cursor = -1;
    bool m_detached = false;
    bool m_homeAhead = false;
    QString m_homeSpaceId;
};

}
