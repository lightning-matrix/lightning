#pragma once

#include "matrix/PresentableName.h"

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QList>
#include <QMetaType>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <memory>

namespace matrix {

struct RosterMember {
    enum State : quint8 { Joined, Invited, Banned, Other };

    QString userId;
    QString displayName;
    QString avatarMxc;
    QString inviteEventId;
    qlonglong powerLevel = 0;
    // 0 when unknown.
    qint64 joinedAtMs = 0;
    State state = Other;
    // False: the member has the room's default level.
    bool powerKnown = false;
    // False: the person joined then or earlier.
    bool joinedExact = false;
    bool ambiguous = false;
    bool own = false;
};

// The members of one room. Never changed after it is built, because views and
// worker threads share it: a room of 50,000 is held once.
struct MemberRoster {
    // Ordered by userId.
    QList<RosterMember> members;
    // False when the member list was never fully loaded from the server.
    bool complete = true;

    int indexOf(const QString &userId) const
    {
        const auto it = std::lower_bound(
            members.cbegin(), members.cend(), userId,
            [](const RosterMember &member, const QString &id) {
                return member.userId < id;
            });
        return it != members.cend() && it->userId == userId
            ? int(it - members.cbegin()) : -1;
    }
};

using MemberRosterPtr = std::shared_ptr<const MemberRoster>;

inline RosterMember::State rosterState(const QString &membership)
{
    if (membership == QLatin1String("joined") || membership == QLatin1String("join"))
        return RosterMember::Joined;
    if (membership == QLatin1String("invited") || membership == QLatin1String("invite"))
        return RosterMember::Invited;
    if (membership == QLatin1String("banned") || membership == QLatin1String("ban"))
        return RosterMember::Banned;
    return RosterMember::Other;
}

inline QString rosterStateName(RosterMember::State state)
{
    switch (state) {
    case RosterMember::Joined: return QStringLiteral("joined");
    case RosterMember::Invited: return QStringLiteral("invited");
    case RosterMember::Banned: return QStringLiteral("banned");
    case RosterMember::Other: break;
    }
    return QStringLiteral("other");
}

inline QVariantMap rosterRow(const RosterMember &member)
{
    QVariantMap row{
        { QStringLiteral("userId"), member.userId },
        { QStringLiteral("displayName"), member.displayName },
        { QStringLiteral("avatarUrl"), member.avatarMxc },
        { QStringLiteral("inviteEventId"), member.inviteEventId },
        { QStringLiteral("membership"), rosterStateName(member.state) },
        { QStringLiteral("joinedAtMs"), double(member.joinedAtMs) },
        { QStringLiteral("joinedExact"), member.joinedExact },
        { QStringLiteral("ambiguous"), member.ambiguous },
        { QStringLiteral("isOwn"), member.own },
    };
    if (member.powerKnown)
        row.insert(QStringLiteral("powerLevel"), member.powerLevel);
    return row;
}

inline void sortRoster(QList<RosterMember> &members)
{
    std::stable_sort(members.begin(), members.end(),
                     [](const RosterMember &a, const RosterMember &b) {
                         return a.userId < b.userId;
                     });
    members.erase(std::unique(members.begin(), members.end(),
                              [](const RosterMember &a, const RosterMember &b) {
                                  return a.userId == b.userId;
                              }),
                  members.end());
}

// The rows of a member snapshot.
inline MemberRosterPtr rosterFromSnapshot(const QVariantList &rows, bool complete)
{
    auto roster = std::make_shared<MemberRoster>();
    roster->complete = complete;
    roster->members.reserve(rows.size());
    for (const QVariant &value : rows) {
        const QVariantMap row = value.toMap();
        RosterMember member;
        member.userId = row.value(QStringLiteral("userId")).toString();
        if (member.userId.isEmpty())
            continue;
        member.displayName = row.value(QStringLiteral("displayName")).toString();
        member.avatarMxc = row.value(QStringLiteral("avatarUrl")).toString();
        member.inviteEventId = row.value(QStringLiteral("inviteEventId")).toString();
        member.state = rosterState(row.value(QStringLiteral("membership")).toString());
        member.powerKnown = row.contains(QStringLiteral("powerLevel"));
        member.powerLevel = row.value(QStringLiteral("powerLevel")).toLongLong();
        member.joinedAtMs = qint64(row.value(QStringLiteral("joinedAtMs")).toDouble());
        member.joinedExact = row.value(QStringLiteral("joinedExact")).toBool();
        member.ambiguous = row.value(QStringLiteral("ambiguous")).toBool();
        member.own = row.value(QStringLiteral("isOwn")).toBool();
        roster->members.append(member);
    }
    sortRoster(roster->members);
    return roster;
}

// The payload of `room_roster`: one JSON array per line, see roster_line() in
// rust/src/roster.rs. Slow for a large room, so not for the GUI thread.
inline MemberRosterPtr rosterFromLines(const QByteArray &lines, const QString &ownUserId,
                                       bool complete)
{
    auto roster = std::make_shared<MemberRoster>();
    roster->complete = complete;
    roster->members.reserve(lines.count('\n'));
    qsizetype start = 0;
    while (start < lines.size()) {
        qsizetype end = lines.indexOf('\n', start);
        if (end < 0)
            end = lines.size();
        const QJsonArray row = QJsonDocument::fromJson(
            QByteArray::fromRawData(lines.constData() + start, end - start)).array();
        start = end + 1;
        RosterMember member;
        member.userId = row.at(0).toString();
        if (member.userId.isEmpty())
            continue;
        member.displayName = presentable_name::withoutDirectionalControls(
            row.at(1).toString().trimmed());
        member.avatarMxc = row.at(2).toString();
        member.state = rosterState(row.at(3).toString());
        member.powerKnown = true;
        member.powerLevel = row.at(4).toInteger();
        member.joinedAtMs = row.at(5).toInteger();
        member.joinedExact = row.at(6).toBool();
        member.ambiguous = row.at(7).toBool();
        member.inviteEventId = row.at(8).toString();
        member.own = member.userId == ownUserId;
        roster->members.append(member);
    }
    sortRoster(roster->members);
    return roster;
}

} // namespace matrix

Q_DECLARE_METATYPE(matrix::MemberRosterPtr)
