#include "models/MentionSuggestionModel.h"

#include "matrix/MatrixClient.h"
#include "models/UserLookup.h"

#include <QFutureWatcher>
#include <QPromise>
#include <QSet>
#include <QThreadPool>

#include <algorithm>
#include <utility>

namespace {

// A busy large room changes all the time; its full list is not read again
// sooner than this.
constexpr int kRosterGapMs = 30000;

QString localpartOf(const QString &userId)
{
    QString lp = userId;
    if (lp.startsWith(QLatin1Char('@')))
        lp = lp.mid(1);
    const int colon = lp.indexOf(QLatin1Char(':'));
    if (colon >= 0)
        lp = lp.left(colon);
    return lp;
}

}

MentionSuggestionModel::MentionSuggestionModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_rosterRefresh.setSingleShot(true);
    connect(&m_rosterRefresh, &QTimer::timeout, this, &MentionSuggestionModel::requestRoster);
}

void MentionSuggestionModel::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    clearRoster();
    m_all.clear();
    m_membersOp = 0;
    m_membersRequestOwed = false;
    setMembersLoaded(false);
    setRoomMentionAllowed(true);
    rebuild();
    m_client = client;
    if (m_client) {
        connect(m_client, &MatrixClient::roomMembersReceived, this,
                &MentionSuggestionModel::onRoomMembersReceived);
        connect(m_client, &MatrixClient::roomRosterReceived, this,
                &MentionSuggestionModel::onRosterReceived);
        connect(m_client, &MatrixClient::roomMemberEventSeen, this,
                &MentionSuggestionModel::onMembersChanged);
        connect(m_client, &MatrixClient::loggedOut, this,
                &MentionSuggestionModel::onLoggedOut);
        requestMembers();
    }
}

void MentionSuggestionModel::setPersonalNames(PersonalNameLookup lookup)
{
    m_personalNames = std::move(lookup);
    personalNamesChanged();
}

void MentionSuggestionModel::personalNamesChanged()
{
    for (Member &member : m_all)
        applyPersonalName(member);
    readRosterNames();
    if (!m_all.isEmpty())
        rebuild();
}

void MentionSuggestionModel::applyPersonalName(Member &member) const
{
    member.personalName = personalNameOr(m_personalNames, member.userId, QString());
    member.foldedPersonalName = member.personalName.toCaseFolded();
}

void MentionSuggestionModel::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId)
        return;
    m_roomId = roomId;
    m_membersOp = 0;
    m_membersRequestOwed = false;
    clearRoster();
    m_all.clear();
    setMembersLoaded(false);
    setRoomMentionAllowed(true);
    clearResults();
    Q_EMIT roomIdChanged();
    if (!m_roomId.isEmpty())
        requestMembers();
}

void MentionSuggestionModel::setQuery(const QString &query)
{
    if (m_query == query)
        return;
    m_query = query;
    Q_EMIT queryChanged();
    rebuild();
}

void MentionSuggestionModel::setMembersLoaded(bool loaded)
{
    if (m_membersLoaded == loaded)
        return;
    m_membersLoaded = loaded;
    Q_EMIT membersLoadedChanged();
}

void MentionSuggestionModel::requestMembers()
{
    if (!m_client || m_roomId.isEmpty())
        return;
    const quint64 op = m_client->requestRoomMembers(m_roomId);
    if (op != 0)
        m_membersOp = op;
}

void MentionSuggestionModel::onRoomMembersReceived(quint64 opId,
                                                   const QString &roomId,
                                                   const QVariantMap &snapshot)
{
    if (opId != m_membersOp || roomId != m_roomId)
        return; // stale (old room / superseded request)
    if (!snapshot.value(QStringLiteral("partial")).toBool())
        m_membersOp = 0;
    if (!snapshot.value(QStringLiteral("partial")).toBool()
        && m_membersRequestOwed) {
        m_membersRequestOwed = false;
        QMetaObject::invokeMethod(
            this,
            [this, roomId]() {
                if (roomId == m_roomId && m_membersOp == 0)
                    requestMembers();
            },
            Qt::QueuedConnection);
    }
    if (!snapshot.value(QStringLiteral("ok")).toBool()) {
        const QString own = snapshot.value(QStringLiteral("ownMembership")).toString();
        if (!own.isEmpty() && own != QLatin1String("joined")) {
            clearRoster();
            m_all.clear();
            setMembersLoaded(false);
            setRoomMentionAllowed(false);
            rebuild();
        }
        return;
    }

    if (snapshot.contains(QStringLiteral("canNotifyRoom")))
        setRoomMentionAllowed(
            snapshot.value(QStringLiteral("canNotifyRoom")).toBool());

    const QString ownId = m_client ? m_client->currentUserId() : QString();
    QList<Member> members;
    QSet<QString> seen;
    const QVariantList rows =
        snapshot.value(QStringLiteral("members")).toList();
    for (const QVariant &value : rows) {
        const QVariantMap row = value.toMap();
        const QString uid = row.value(QStringLiteral("userId")).toString();
        if (uid.isEmpty())
            continue;
        if (row.value(QStringLiteral("isOwn")).toBool() || uid == ownId)
            continue;
        const QString membership =
            row.value(QStringLiteral("membership")).toString();
        // Allow-list: only joined or invited members are suggestable, and any
        // other label fails closed (the snapshot also carries banned members).
        // Rust says "joined"/"invited"; the mock uses raw "join"/"invite".
        if (membership != QLatin1String("joined")
            && membership != QLatin1String("join")
            && membership != QLatin1String("invited")
            && membership != QLatin1String("invite"))
            continue;
        if (seen.contains(uid))
            continue;
        seen.insert(uid);

        Member mem;
        mem.userId = uid;
        mem.rawDisplayName = row.value(QStringLiteral("displayName")).toString();
        mem.displayName = mem.rawDisplayName.isEmpty()
            ? matrix::user_lookup::localpartOrUserId(uid)
            : mem.rawDisplayName;
        mem.avatarMxc = row.value(QStringLiteral("avatarUrl")).toString();
        mem.role = row.value(QStringLiteral("role")).toString();
        mem.ambiguous = row.value(QStringLiteral("ambiguous")).toBool();
        mem.foldedName = mem.displayName.toCaseFolded();
        mem.foldedLocalpart = localpartOf(uid).toCaseFolded();
        mem.foldedUserId = uid.toCaseFolded();
        applyPersonalName(mem);
        members.append(mem);
    }
    m_all = members;
    m_cut = snapshot.value(QStringLiteral("cut")).toBool()
        || snapshot.value(QStringLiteral("truncated")).toBool();
    if (!m_cut)
        clearRoster();
    else if (!snapshot.value(QStringLiteral("partial")).toBool())
        m_rosterOwed = true;
    rebuild();
    setMembersLoaded(true);
}

void MentionSuggestionModel::clearRoster()
{
    ++m_rosterRevision;
    m_cut = false;
    m_roster.reset();
    m_rosterResultsFor.clear();
    m_rosterNames.clear();
    m_rosterOwed = false;
    m_rosterOp = 0;
    m_rosterRefresh.stop();
}

void MentionSuggestionModel::readRosterNames()
{
    ++m_rosterRevision;
    m_rosterNames.clear();
    if (!m_roster || !m_personalNames)
        return;
    for (const matrix::RosterMember &member : m_roster->members) {
        const QString own = m_personalNames(member.userId);
        if (!own.isEmpty())
            m_rosterNames.insert(member.userId, own);
    }
}

void MentionSuggestionModel::requestRoster()
{
    if (!m_client || !m_cut || !m_rosterOwed || m_rosterOp != 0
        || m_query.trimmed().isEmpty())
        return;
    const qint64 remaining = m_rosterAge.isValid() ? kRosterGapMs - m_rosterAge.elapsed() : 0;
    if (m_roster && remaining > 0) {
        if (!m_rosterRefresh.isActive())
            m_rosterRefresh.start(int(remaining));
        return;
    }
    m_rosterOwed = false;
    m_rosterOp = m_client->requestRoomRoster(m_roomId);
    m_rosterOwed = m_rosterOp == 0;
}

void MentionSuggestionModel::onRosterReceived(quint64 opId, const QString &roomId,
                                              const matrix::MemberRosterPtr &roster)
{
    if (roomId != m_roomId || !m_cut)
        return;
    const bool asked = opId != 0 && opId == m_rosterOp;
    if (asked)
        m_rosterOp = 0;
    if (asked && !roster)
        m_rosterOwed = true;
    // A newer copy another view asked for replaces ours, so only one is held.
    if (!roster || (!asked && !m_roster))
        return;
    m_rosterAge.start();
    if (m_roster != roster) {
        m_roster = roster;
        readRosterNames();
    }
    searchRoster();
    requestRoster();
}

void MentionSuggestionModel::onMembersChanged(const QString &roomId)
{
    if (roomId != m_roomId || m_roomId.isEmpty())
        return;
    if (m_membersOp == 0)
        requestMembers();
    else
        m_membersRequestOwed = true;
}

void MentionSuggestionModel::onLoggedOut()
{
    m_roomId.clear();
    m_query.clear();
    clearRoster();
    m_all.clear();
    m_membersOp = 0;
    m_membersRequestOwed = false;
    setMembersLoaded(false);
    clearResults();
}

namespace {

int scoreFoldedHaystack(const QString &q, const QString &hay,
                        int prefixScore, int subScore)
{
    if (hay.isEmpty())
        return -1;
    if (hay.startsWith(q))
        return prefixScore;
    // Word-start scan over space-separated segments, no allocations.
    const QStringView sv(hay);
    const QStringView qv(q);
    int at = 0;
    while (at < hay.size()) {
        const int space = hay.indexOf(QLatin1Char(' '), at);
        const int end = space < 0 ? hay.size() : space;
        if (end - at >= q.size() && sv.mid(at, q.size()) == qv)
            return prefixScore - 10;
        if (space < 0)
            break;
        at = space + 1;
    }
    return hay.contains(q) ? subScore : -1;
}

int scoreMemberFolded(const QString &q, const QString &foldedName,
                      const QString &foldedLocalpart,
                      const QString &foldedUserId)
{
    int best = -1;
    best = qMax(best, scoreFoldedHaystack(q, foldedName, 100, 40));
    best = qMax(best, scoreFoldedHaystack(q, foldedLocalpart, 90, 30));
    best = qMax(best, scoreFoldedHaystack(q, foldedUserId, 80, 20));
    return best;
}

} // namespace

int MentionSuggestionModel::matchScore(const QString &query,
                                       const QString &displayName,
                                       const QString &userId)
{
    const QString q = query.trimmed().toCaseFolded();
    if (q.isEmpty())
        return 1;
    return scoreMemberFolded(q, displayName.toCaseFolded(),
                             localpartOf(userId).toCaseFolded(),
                             userId.toCaseFolded());
}

QList<MentionSuggestionModel::Member> MentionSuggestionModel::bestInRoster(
    const matrix::MemberRoster &roster,
    const QHash<QString, QString> &personalNames, const QString &foldedQuery)
{
    struct Scored {
        int index;
        int score;
        QString name;
    };
    QList<Scored> scored;
    for (int i = 0; i < roster.members.size(); ++i) {
        const matrix::RosterMember &row = roster.members.at(i);
        if (row.own || (row.state != matrix::RosterMember::Joined
                        && row.state != matrix::RosterMember::Invited))
            continue;
        const QString name = row.displayName.isEmpty()
            ? matrix::user_lookup::localpartOrUserId(row.userId) : row.displayName;
        int score = scoreMemberFolded(foldedQuery, name.toCaseFolded(),
                                      localpartOf(row.userId).toCaseFolded(),
                                      row.userId.toCaseFolded());
        if (!personalNames.isEmpty()) {
            score = qMax(score, scoreFoldedHaystack(
                foldedQuery, personalNames.value(row.userId).toCaseFolded(), 100, 40));
        }
        if (score >= 0)
            scored.append(Scored{ i, score, name });
    }
    const qsizetype wanted = qMin(scored.size(), qsizetype(kMaxResults));
    std::partial_sort(scored.begin(), scored.begin() + wanted, scored.end(),
                      [](const Scored &a, const Scored &b) {
                          if (a.score != b.score)
                              return a.score > b.score;
                          const int order = a.name.localeAwareCompare(b.name);
                          return order != 0 ? order < 0 : a.index < b.index;
                      });
    QList<Member> out;
    for (qsizetype i = 0; i < wanted; ++i) {
        const Scored &match = scored.at(i);
        const matrix::RosterMember &row = roster.members.at(match.index);
        Member member;
        member.userId = row.userId;
        member.rawDisplayName = row.displayName;
        member.displayName = match.name;
        member.avatarMxc = row.avatarMxc;
        // The thresholds matrix-sdk suggests roles by; a creator is at 2^53.
        member.role = row.powerLevel >= (qlonglong(1) << 53) ? QStringLiteral("creator")
            : row.powerLevel >= 100 ? QStringLiteral("administrator")
            : row.powerLevel >= 50 ? QStringLiteral("moderator")
                                   : QStringLiteral("user");
        member.ambiguous = row.ambiguous;
        member.personalName = personalNames.value(row.userId);
        out.append(member);
    }
    return out;
}

void MentionSuggestionModel::searchRoster()
{
    const QString folded = m_query.trimmed().toCaseFolded();
    if (!m_roster || folded.isEmpty() || m_searching)
        return;
    m_searching = true;
    auto *watcher = new QFutureWatcher<QList<Member>>(this);
    connect(watcher, &QFutureWatcher<QList<Member>>::finished, this,
            [this, watcher, revision = m_rosterRevision, folded] {
        watcher->deleteLater();
        m_searching = false;
        if (revision == m_rosterRevision && m_query.trimmed().toCaseFolded() == folded) {
            showResults(watcher->result());
            m_rosterResultsFor = folded;
        } else {
            searchRoster();
        }
    });
    QPromise<QList<Member>> promise;
    watcher->setFuture(promise.future());
    QThreadPool::globalInstance()->start(
        [roster = m_roster, names = m_rosterNames, folded,
         promise = std::move(promise)]() mutable {
            promise.start();
            promise.addResult(bestInRoster(*roster, names, folded));
            promise.finish();
        });
}

static bool matchesRoomMention(const QString &query)
{
    const QString q = query.trimmed().toLower();
    if (q.isEmpty())
        return true;
    return QStringLiteral("room").startsWith(q);
}

void MentionSuggestionModel::setRoomMentionAllowed(bool allowed)
{
    if (m_roomMentionAllowed == allowed)
        return;
    m_roomMentionAllowed = allowed;
    Q_EMIT roomMentionAllowedChanged();
    rebuild();
}

void MentionSuggestionModel::rebuild()
{
    const QString q = m_query.trimmed().toCaseFolded();
    if (m_roster && !q.isEmpty() && m_rosterResultsFor == q) {
        // Already showing matches from the whole room: keep them until the
        // worker has the new ones, or the choice moves to somebody else.
        requestRoster();
        searchRoster();
        return;
    }
    struct Scored {
        const Member *member;
        int score;
    };
    QList<Scored> scored;
    scored.reserve(m_all.size());
    for (const Member &m : m_all) {
        int s = q.isEmpty() ? 1 : scoreMemberFolded(
            q, m.foldedName, m.foldedLocalpart, m.foldedUserId);
        if (!q.isEmpty())
            s = qMax(s, scoreFoldedHaystack(q, m.foldedPersonalName, 100, 40));
        if (s >= 0)
            scored.append({&m, s});
    }
    std::stable_sort(scored.begin(), scored.end(),
                     [](const Scored &a, const Scored &b) {
                         if (a.score != b.score)
                             return a.score > b.score;
                         return a.member->displayName.localeAwareCompare(
                                    b.member->displayName)
                             < 0;
                     });

    QList<Member> found;
    for (int i = 0; i < scored.size() && i < kMaxResults; ++i)
        found.append(*scored.at(i).member);
    showResults(found);
    m_rosterResultsFor.clear();

    // The first members answer at once; everyone else follows from the worker.
    if (!q.isEmpty()) {
        requestRoster();
        searchRoster();
    }
}

void MentionSuggestionModel::showResults(const QList<Member> &found)
{
    QList<Member> next;
    next.reserve(found.size() + 1);
    if (m_roomMentionAllowed && matchesRoomMention(m_query)) {
        Member room;
        room.userId = QStringLiteral("@room");
        room.displayName = QStringLiteral("room");
        room.rawDisplayName = room.displayName;
        room.isRoom = true;
        next.append(room);
    }
    next.append(found);

    bool unchanged = next.size() == m_results.size();
    for (int i = 0; unchanged && i < next.size(); ++i) {
        const Member &a = next.at(i);
        const Member &b = m_results.at(i);
        unchanged = a.userId == b.userId
            && a.displayName == b.displayName
            && a.avatarMxc == b.avatarMxc && a.role == b.role
            && a.ambiguous == b.ambiguous && a.isRoom == b.isRoom
            && a.personalName == b.personalName;
    }
    if (unchanged)
        return;
    beginResetModel();
    m_results = next;
    endResetModel();
    Q_EMIT countChanged();
}

void MentionSuggestionModel::clearResults()
{
    if (m_results.isEmpty())
        return;
    beginResetModel();
    m_results.clear();
    endResetModel();
    Q_EMIT countChanged();
}

int MentionSuggestionModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid())
        return 0;
    return int(m_results.size());
}

QVariant MentionSuggestionModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_results.size())
        return {};
    const Member &m = m_results.at(index.row());
    switch (role) {
    case UserIdRole:
        return m.userId;
    case DisplayNameRole:
        return m.displayName;
    case AvatarMxcRole:
        return m.avatarMxc;
    case AmbiguousRole:
        return m.ambiguous;
    case RoleRole:
        return m.role;
    case IsRoomRole:
        return m.isRoom;
    case ShownNameRole:
        return m.personalName.isEmpty() ? m.displayName : m.personalName;
    default:
        return {};
    }
}

QHash<int, QByteArray> MentionSuggestionModel::roleNames() const
{
    return {
        { UserIdRole, "userId" },
        { DisplayNameRole, "displayName" },
        { AvatarMxcRole, "avatarMxc" },
        { AmbiguousRole, "ambiguous" },
        { RoleRole, "role" },
        { IsRoomRole, "isRoom" },
        { ShownNameRole, "shownName" },
    };
}

QVariantMap MentionSuggestionModel::get(int row) const
{
    QVariantMap out;
    if (row < 0 || row >= m_results.size())
        return out;
    const Member &m = m_results.at(row);
    out.insert(QStringLiteral("userId"), m.userId);
    out.insert(QStringLiteral("displayName"), m.displayName);
    out.insert(QStringLiteral("avatarMxc"), m.avatarMxc);
    out.insert(QStringLiteral("ambiguous"), m.ambiguous);
    out.insert(QStringLiteral("role"), m.role);
    out.insert(QStringLiteral("isRoom"), m.isRoom);
    return out;
}
