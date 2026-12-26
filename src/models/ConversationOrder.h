#pragma once

// The recency comparator shared by conversation lists.
//
// Classic (RoomListModel) and Channels (SpaceChannelModel) must order rooms
// identically, or rooms swap places when the layout changes.
//
// What counts as activity is decided upstream: RoomInfo::lastActivity is
// written only through the monotonic raiseActivity(), whose writers exclude
// state changes, call rows and virtual events; on Rust the key is the SDK's
// LatestEventValue (message-like, including local echoes). A room that moves
// for something nobody said is a lastActivity writer bug, not this file's.
//
// Header-only so the many test targets linking the models need no new source.

#include <QCollator>
#include <QDateTime>
#include <QHash>
#include <QSet>
#include <QString>

namespace conversation {

inline bool moreRecent(const QDateTime &aWhen, const QString &aName,
                       const QString &aId, const QDateTime &bWhen,
                       const QString &bName, const QString &bId)
{
    if (aWhen != bWhen) {
        if (!aWhen.isValid())
            return false;
        if (!bWhen.isValid())
            return true;
        return aWhen > bWhen;
    }
    const int byName = aName.compare(bName, Qt::CaseInsensitive);
    if (byName != 0)
        return byName < 0;
    return aId < bId;
}

enum SortMode {
    SortByActivity = 0,
    SortByName = 1,
    SortBySpaceOrder = 2,
    SortByUnread = 3,
};

inline int normalizedSortMode(int mode)
{
    return mode == SortByName || mode == SortBySpaceOrder
                   || mode == SortByUnread
               ? mode
               : SortByActivity;
}

enum RailSort {
    RailSortManual = 0,
    RailSortName = 1,
    RailSortActivity = 2,
};

inline int normalizedRailSort(int mode)
{
    return mode == RailSortName || mode == RailSortActivity ? mode
                                                            : RailSortManual;
}

inline QCollator makeNameCollator()
{
    QCollator collator;
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    return collator;
}

inline bool byName(const QCollator &collator, const QString &aName,
                   const QString &aId, const QString &bName,
                   const QString &bId)
{
    const int byCollation = collator.compare(aName, bName);
    if (byCollation != 0)
        return byCollation < 0;
    return aId < bId;
}

class RecencyHold
{
public:
    static constexpr int kOpenSkewSecs = 120;

    bool enabled() const { return m_enabled; }
    void setEnabled(bool on)
    {
        if (m_enabled == on)
            return;
        m_enabled = on;
        release();
    }

    bool hasHeldChanges() const { return m_hasHeldChanges; }
    void release()
    {
        m_held.clear();
        m_hasHeldChanges = false;
    }

    void retainOnly(const QSet<QString> &liveIds)
    {
        for (auto it = m_held.begin(); it != m_held.end();) {
            if (liveIds.contains(it.key()))
                ++it;
            else
                it = m_held.erase(it);
        }
    }

    // The first room an account opens is the one restored at start. What came
    // in while the app was closed reaches it only afterwards, so it is not held.
    void setOpenRoom(const QString &roomId, const QDateTime &liveNow,
                     const QString &account,
                     const QDateTime &now = QDateTime::currentDateTimeUtc())
    {
        if (roomId == m_openId)
            return;
        if (account != m_openAccount) {
            m_openAccount = account;
            m_anyOpened = false;
        }
        m_openHolds = m_anyOpened;
        if (!roomId.isEmpty())
            m_anyOpened = true;
        m_openId = roomId;
        m_openBaseline = roomId.isEmpty() ? QDateTime() : liveNow;
        m_openedAt = now;
    }
    QString openRoomId() const { return m_openId; }

    QDateTime target(const QString &id, const QDateTime &live) const
    {
        if (m_openHolds && !m_openId.isEmpty() && id == m_openId
            && live.isValid()
            && (!m_openBaseline.isValid() || live > m_openBaseline)
            && live < m_openedAt.addSecs(-kOpenSkewSecs)) {
            return m_openBaseline;
        }
        return live;
    }

    QDateTime keyFor(const QString &id, const QDateTime &live)
    {
        const QDateTime wanted = target(id, live);
        if (!m_enabled)
            return wanted;
        const auto it = m_held.find(id);
        if (it == m_held.end()) {
            m_held.insert(id, wanted);
            m_hasHeldChanges |= wanted != live;
            return wanted;
        }
        if (!it.value().isValid() && wanted.isValid())
            it.value() = wanted;
        m_hasHeldChanges |= it.value() != live;
        return it.value();
    }

private:
    bool m_enabled = false;
    bool m_hasHeldChanges = false;
    QHash<QString, QDateTime> m_held;
    QString m_openId;
    QString m_openAccount;
    bool m_anyOpened = false;
    bool m_openHolds = false;
    QDateTime m_openBaseline;
    QDateTime m_openedAt;
};

}
