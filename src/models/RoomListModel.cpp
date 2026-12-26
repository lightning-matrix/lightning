#include "models/RoomListModel.h"

#include "matrix/Permalink.h"
#include <QSettings>

#include "matrix/RoomUnreadRule.h"

#include "models/ConversationOrder.h"
#include "models/TextFold.h"

#include "matrix/BridgeNetwork.h"
#include "matrix/MatrixClient.h"
#include "matrix/PresentableName.h"
#include "spaces/SpaceManager.h"

#include <algorithm>
#include <QScopedValueRollback>
#include <QSet>
#include <QUrl>

namespace {
/// setSortMode()'s "the user has never chosen a sort" (SettingsManager passes
/// it while the stored value is absent). Behaves as Space order inside a real
/// Space and as Activity everywhere else; any explicit mode replaces it.
constexpr int kSortUnset = -1;
}

RoomListModel::RoomListModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_searchDebounce.setSingleShot(true);
    m_searchDebounce.setInterval(200);
    connect(&m_searchDebounce, &QTimer::timeout, this, [this] {
        if (m_searchQuery == m_pendingSearchQuery) return;
        m_searchQuery = m_pendingSearchQuery;
        ++m_filterGeneration;
        Q_EMIT searchQueryChanged();
        Q_EMIT filterGenerationChanged();
        Q_EMIT filterScopeChanged();
        m_hold.release();
        reconcileRooms();
    });
    m_reconcileCoalesce.setSingleShot(true);
    m_reconcileCoalesce.setInterval(0);
    connect(&m_reconcileCoalesce, &QTimer::timeout,
            this, &RoomListModel::reconcileRooms);

    setDirectAvatarResolver(nullptr);

    m_holdCap.setSingleShot(true);
    m_holdCap.setInterval(kHoldCapMs);
    connect(&m_holdCap, &QTimer::timeout, this, &RoomListModel::releaseOrder);

    const auto boundary = [this] {
        if (m_reconciling)
            return;
        updateFavouritesBoundary();
        updateUnreadTotals();
    };
    connect(this, &QAbstractItemModel::modelReset, this, boundary);
    connect(this, &QAbstractItemModel::rowsInserted, this, boundary);
    connect(this, &QAbstractItemModel::rowsRemoved, this, boundary);
    connect(this, &QAbstractItemModel::rowsMoved, this, boundary);
    connect(this, &QAbstractItemModel::layoutChanged, this, boundary);
    // A favourite can change without the row moving (the tag lands before the
    // re-sort), so data changes count too.
    connect(this, &QAbstractItemModel::dataChanged, this, boundary);
}

void RoomListModel::setDirectAvatarResolver(DirectAvatarResolver *resolver)
{
    DirectAvatarResolver *next = resolver ? resolver : &m_ownDirectAvatars;
    if (m_directAvatarsConn && m_directAvatars == next)
        return;
    disconnect(m_directAvatarsConn);
    m_directAvatars = next;
    if (m_client)
        m_directAvatars->setClient(m_client);
    m_directAvatarsConn = connect(m_directAvatars,
        &DirectAvatarResolver::avatarResolved, this, &RoomListModel::onDirectAvatarResolved);
}

void RoomListModel::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    m_hold.release();
    m_directAvatars->setClient(m_client);
    clearAdvertisedBridges();
    clearTagUndoHistory();
    if (m_client) {
        connect(m_client, &MatrixClient::roomsChanged,
                this, &RoomListModel::refresh);
        connect(m_client, &MatrixClient::roomUpdated,
                this, &RoomListModel::refreshRoom);
        connect(m_client, &MatrixClient::membersChanged,
                this, &RoomListModel::refreshRoom);
        connect(m_client, &MatrixClient::loginSucceeded,
                this, [this](const QString &) { refresh(); });
        connect(m_client, &MatrixClient::loggedOut,
                this, &RoomListModel::clearProfileCaches);
        // The client object outlives an account switch and the retired
        // handle is no longer polled, so its answer never comes: a stale
        // entry would let the next account's own receipt for the same room
        // clear that room's bell.
        connect(m_client, &MatrixClient::loggedOut,
                this, [this] {
            m_pendingMarkRead.clear();
            m_unreadBaseline.clear();
            m_unarchiveRequested.clear();
            m_archivedMarks.clear();
            m_archivedMarksLoaded = false;
            clearTagUndoHistory();
        });
        // Only a mark-as-read WE asked for announces itself: the event carries
        // the room alone (not the event it landed on), and the same event also
        // follows ordinary in-room receipts.
        connect(m_client, &MatrixClient::readMarkerAdvanced, this,
                [this](const QString &roomId) {
            if (m_pendingMarkRead.remove(roomId))
                Q_EMIT roomMarkedRead(roomId);
        });
        connect(m_client, &MatrixClient::markRoomReadFailed, this,
                [this](const QString &roomId) { m_pendingMarkRead.remove(roomId); });
        connect(m_client, &MatrixClient::roomActionFailed, this,
                [this](const QString &action, const QString &roomId) {
            if (action == QLatin1String("archive"))
                m_unarchiveRequested.remove(roomId);
        });
    }
    m_pendingMarkRead.clear();
    m_unreadBaseline.clear();
    m_unarchiveRequested.clear();
    m_archivedMarks.clear();
    m_archivedMarksLoaded = false;
    Q_EMIT roomFavouritesSupportedChanged();
    refresh();
}

void RoomListModel::clearProfileCaches()
{
    m_directAvatars->clear();
    clearAdvertisedBridges();
    m_hold.release();
    refresh();
}

void RoomListModel::setSpaceManager(SpaceManager *spaces)
{
    if (m_spaces == spaces)
        return;
    if (m_spaces)
        m_spaces->disconnect(this);
    m_spaces = spaces;
    if (m_spaces) {
        connect(m_spaces, &SpaceManager::activeSpaceIdChanged, this, [this] {
            ++m_filterGeneration;
            Q_EMIT filterGenerationChanged();
            Q_EMIT filterScopeChanged();
            m_hold.release();
            reconcileRooms();
        });
        connect(m_spaces, &SpaceManager::spacesChanged,
                this, &RoomListModel::refresh);
        connect(m_spaces, &SpaceManager::spaceRosterChanged, this,
                [this](const QString &spaceId) {
            if (!m_spaces || spaceId != m_spaces->activeSpaceId())
                return;
            ++m_filterGeneration;
            Q_EMIT filterGenerationChanged();
            reconcileRooms();
        });
    }
    refresh();
}

int RoomListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid())
        return 0;
    return static_cast<int>(m_rooms.size());
}

namespace {
QString membershipName(RoomInfo::Membership membership)
{
    switch (membership) {
    case RoomInfo::Invited: return QStringLiteral("invited");
    case RoomInfo::Knocked: return QStringLiteral("knocked");
    case RoomInfo::Left: return QStringLiteral("left");
    case RoomInfo::Banned: return QStringLiteral("banned");
    case RoomInfo::Joined: return QStringLiteral("joined");
    }
    return QStringLiteral("joined");
}
}

QVariant RoomListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rooms.size())
        return {};
    const auto &r = m_rooms.at(index.row());
    switch (role) {
    case RoomIdRole:             return r.id;
    case NameRole: {
        if (r.isDirect && !r.directUserId.isEmpty()) {
            const auto dm =
                matrix::bridge::presentableDmName(r.name, r.directUserId);
            if (!dm.name.isEmpty())
                return dm.name;
            if (!dm.networkLabel.isEmpty())
                //: A bridged chat partner with no usable name yet;
                //: %1 is the network, e.g. "WhatsApp contact".
                return tr("%1 contact").arg(dm.networkLabel);
        }
        return r.name;
    }
    case ShownNameRole:
        return personalNameOr(m_personalNames, r.namePeerId,
                              data(index, NameRole).toString());
    case TopicRole:              return r.topic;
    case AvatarUrlRole:          return effectiveAvatarUrl(r);
    case LastMessagePreviewRole: return r.lastMessagePreview;
    case LastActivityRole:       return r.lastActivity;
    case UnreadCountRole:        return shownUnread(r);
    case EncryptedRole:          return r.encrypted;
    case IsSpaceRole:            return r.isSpace;
    case MemberCountRole:        return static_cast<int>(r.members.size());
    case CategoryRole:           return sortRankOf(r) < 0
                                        ? QStringLiteral("call") : categoryOf(r);
    case HighlightCountRole:     return r.highlightCount;
    case MarkedUnreadRole:       return r.markedUnread;
    case RawUnreadRole:          return roomunread::rawUnread(r);
    case JoinRuleRole:           return r.joinRule;
    case HasUnreadRole:
        return r.membership == RoomInfo::Joined
            ? roomunread::showsActivityDot(r, notificationModeOf(r.id))
            : r.hasUnreadMessages;
    case ThreadUnreadKindRole:
        return r.membership == RoomInfo::Joined
            ? roomunread::threadUnreadKind(r, notificationModeOf(r.id)) : 0;
    case MembershipRole:         return membershipName(r.membership);
    case IsDirectRole:           return r.isDirect;
    case IsFavouriteRole:        return r.isFavourite;
    case IsLowPriorityRole:      return r.lowPriority;
    case DirectUserIdRole:       return r.directUserId;
    case InviterRole:            return inviterName(r);
    case InviterUserIdRole:      return r.inviterUserId;
    case InvitePendingRole:      return r.invitePending;
    case InviteErrorRole:        return r.inviteError;
    case CanonicalAliasRole:     return r.canonicalAlias;
    case IdentityColorKeyRole:   return identityColorKey(r);
    case SuccessorRoomIdRole:    return r.successorRoomId;
    case SupersededByAccessibleSuccessorRole:
        return m_supersededRoomIds.contains(r.id);
    case NetworkRole:            return badgeFor(r).networkId;
    case NetworkLabelRole:       return badgeFor(r).label;
    default:                     return {};
    }
}

QHash<int, QByteArray> RoomListModel::roleNames() const
{
    return {
        { RoomIdRole,             "roomId" },
        { NameRole,               "name" },
        { ShownNameRole,          "shownName" },
        { TopicRole,              "topic" },
        { AvatarUrlRole,          "avatarUrl" },
        { LastMessagePreviewRole, "lastMessagePreview" },
        { LastActivityRole,       "lastActivity" },
        { UnreadCountRole,        "unreadCount" },
        { EncryptedRole,          "encrypted" },
        { IsSpaceRole,            "isSpace" },
        { MemberCountRole,        "memberCount" },
        { CategoryRole,           "category" },
        { HighlightCountRole,     "highlightCount" },
        { MarkedUnreadRole,       "markedUnread" },
        { HasUnreadRole,          "hasUnread" },
        { ThreadUnreadKindRole,   "threadUnreadKind" },
        { RawUnreadRole,          "rawUnread" },
        { JoinRuleRole,           "joinRule" },
        { MembershipRole,         "membership" },
        { IsDirectRole,           "isDirect" },
        { IsFavouriteRole,        "isFavourite" },
        { IsLowPriorityRole,      "isLowPriority" },
        { DirectUserIdRole,       "directUserId" },
        { InviterRole,            "inviter" },
        { InviterUserIdRole,      "inviterUserId" },
        { InvitePendingRole,      "invitePending" },
        { InviteErrorRole,        "inviteError" },
        { CanonicalAliasRole,     "canonicalAlias" },
        { IdentityColorKeyRole,   "identityColorKey" },
        { SuccessorRoomIdRole,    "successorRoomId" },
        { SupersededByAccessibleSuccessorRole,
          "supersededByAccessibleSuccessor" },
        { NetworkRole,            "network" },
        { NetworkLabelRole,       "networkLabel" },
    };
}

QStringList RoomListModel::roomIdsBetween(int first, int last) const
{
    QStringList ids;
    if (first < 0 || last < 0) return ids;
    for (int row = qMin(first, last); row <= qMin(qMax(first, last), rowCount() - 1); ++row) {
        const auto id = data(index(row), RoomIdRole).toString();
        if (!id.isEmpty()) ids.append(id);
    }
    return ids;
}

QVariantMap RoomListModel::findRoom(const QString &roomId) const
{
    if (!m_client)
        return {};
    for (const auto &r : m_client->rooms()) {
        if (r.id == roomId) {
            const BridgeBadge badge = badgeFor(r);
            QVariantMap found {
                { QStringLiteral("id"),        r.id },
                { QStringLiteral("name"),      r.name },
                { QStringLiteral("topic"),     r.topic },
                { QStringLiteral("avatarUrl"), effectiveAvatarUrl(r) },
                { QStringLiteral("encrypted"), r.encrypted },
                { QStringLiteral("encryptionKnown"), r.encryptionKnown },
                { QStringLiteral("unreadCount"), shownUnread(r) },
                { QStringLiteral("isSpace"),   r.isSpace },
                { QStringLiteral("canonicalAlias"), r.canonicalAlias },
                { QStringLiteral("isDirect"),  r.isDirect },
                { QStringLiteral("directUserIds"), r.directUserIds },
                { QStringLiteral("identityColorKey"), identityColorKey(r) },
                { QStringLiteral("bridgeNetwork"), badge.networkId },
                { QStringLiteral("bridgeLabel"),   badge.label },
                { QStringLiteral("membership"), membershipName(r.membership) },
                { QStringLiteral("inviter"), inviterName(r) },
                { QStringLiteral("inviterUserId"), r.inviterUserId },
                { QStringLiteral("invitePending"), r.invitePending },
                { QStringLiteral("inviteError"),   r.inviteError },
            };
            if (r.joinedMemberCount > 0) {
                found.insert(QStringLiteral("joinedMemberCount"), r.joinedMemberCount);
                if (r.activeMemberCount >= r.joinedMemberCount)
                    found.insert(QStringLiteral("invitedCount"),
                                 r.activeMemberCount - r.joinedMemberCount);
            }
            if (!r.joinRule.isEmpty())
                found.insert(QStringLiteral("joinRule"), r.joinRule);
            return found;
        }
    }
    return {};
}

QVariantList RoomListModel::recentRooms(int max) const
{
    QList<RoomInfo> pool;
    if (m_client) {
        for (const auto &r : m_client->rooms()) {
            if (r.isSpace || r.membership != RoomInfo::Joined || r.isArchived)
                continue;
            if (!passesScopeFilter(r))
                continue;
            pool.append(r);
        }
    }
    std::stable_sort(pool.begin(), pool.end(),
                     [](const RoomInfo &a, const RoomInfo &b) {
                         return conversation::moreRecent(
                             a.lastActivity, a.name, a.id,
                             b.lastActivity, b.name, b.id);
                     });
    QVariantList out;
    for (const auto &r : pool) {
        if (out.size() >= max)
            break;
        out.append(QVariantMap{
            { QStringLiteral("roomId"),      r.id },
            { QStringLiteral("name"),        r.name },
            { QStringLiteral("avatarUrl"),   effectiveAvatarUrl(r) },
            { QStringLiteral("isDirect"),    r.isDirect },
            { QStringLiteral("hasUnread"),
              roomunread::countsAsUnread(r, notificationModeOf(r.id)) },
            { QStringLiteral("unreadCount"), shownUnread(r) },
            { QStringLiteral("lastActivity"), r.lastActivity },
            { QStringLiteral("highlightCount"), r.membership == RoomInfo::Joined
                  ? roomunread::mentionCount(r, notificationModeOf(r.id))
                  : r.highlightCount },
            { QStringLiteral("identityColorKey"), identityColorKey(r) },
        });
    }
    return out;
}

QVariantList RoomListModel::spacesSummary(int max) const
{
    QVariantList out;
    if (!m_client)
        return out;
    for (const auto &r : m_client->rooms()) {
        if (out.size() >= max)
            break;
        if (!r.isSpace || r.membership != RoomInfo::Joined)
            continue;
        out.append(QVariantMap{
            { QStringLiteral("roomId"),    r.id },
            { QStringLiteral("name"),      r.name },
            { QStringLiteral("avatarUrl"), r.avatarUrl },
        });
    }
    return out;
}

QString RoomListModel::effectiveAvatarUrl(const RoomInfo &room) const
{
    return m_directAvatars->avatarFor(room);
}

bool RoomListModel::matchesSearch(const RoomInfo &r) const
{
    if (m_searchQuery.isEmpty())
        return true;
    const QString needle = textfold::fold(m_searchQuery);
    return textfold::fold(r.name).contains(needle)
        || textfold::fold(shownTitle(r)).contains(needle)
        || textfold::fold(r.canonicalAlias).contains(needle);
}

bool RoomListModel::matchesSpace(const RoomInfo &r) const
{
    if (!m_spaces)
        return true;
    const QString active = m_spaces->activeSpaceId();
    if (active.isEmpty())
        return true;
    if (r.isDirect) {
        if (!SpaceManager::isRealSpaceId(active))
            return true;
        QStringList peers = r.directUserIds;
        if (peers.isEmpty() && !r.directUserId.isEmpty())
            peers.append(r.directUserId);
        return m_spaces->directScope(active, peers) != 0;
    }
    return m_spaces->includesRoom(active, r.id);
}

bool RoomListModel::matchesCategory(const RoomInfo &r) const
{
    if (r.isArchived != (m_filterMode == kArchivedFilter))
        return false;
    if (m_filterMode == 0 || r.membership == RoomInfo::Invited)
        return true;
    switch (m_filterMode) {
    case 1:
        return r.isDirect;
    case 2:
        return !r.isDirect;
    case 4:
        return r.isFavourite;
    case 3:
        return roomunread::listsAsUnread(r, notificationModeOf(r.id))
            || r.id == m_unreadKeepId;
    default:
        return true;
    }
}

bool RoomListModel::passesScopeFilter(const RoomInfo &r) const
{
    if (r.isSpace && r.membership == RoomInfo::Joined) return false;
    return matchesSearch(r) && matchesSpace(r);
}

bool RoomListModel::passesFilter(const RoomInfo &r) const
{
    return passesScopeFilter(r) && matchesCategory(r);
}

QString RoomListModel::filterModeLabel(int mode)
{
    switch (mode) {
    case 1: return tr("People");
    case 2: return tr("Rooms");
    case 3: return tr("Unread");
    case 4: return tr("Favourites");
    case 5: return tr("Archived");
    default: return tr("All rooms");
    }
}

QVariantList RoomListModel::scopeFilters() const
{
    const QString active = m_spaces ? m_spaces->activeSpaceId() : QString();
    const bool narrowed = !active.isEmpty() || m_filterMode != 0
        || !m_searchQuery.isEmpty();
    if (!narrowed)
        return {};
    QVariantList out;
    const QString account = m_client ? m_client->currentUserId() : QString();
    if (!account.isEmpty())
        out.append(QVariantMap{
            { QStringLiteral("kind"), QStringLiteral("account") },
            { QStringLiteral("label"), tr("Account: %1").arg(account) },
        });
    if (!active.isEmpty()) {
        const bool orphans = active == SpaceManager::orphansId();
        const QString name = m_spaces ? m_spaces->spaceName(active) : QString();
        out.append(QVariantMap{
            { QStringLiteral("kind"), QStringLiteral("space") },
            { QStringLiteral("label"), orphans ? tr("Not in a Space")
                : name.isEmpty() ? tr("Space") : tr("Space: %1").arg(name) },
        });
    }
    if (m_filterMode != 0) {
        out.append(QVariantMap{
            { QStringLiteral("kind"), QStringLiteral("category") },
            { QStringLiteral("label"), filterModeLabel(m_filterMode) },
        });
    }
    if (!m_searchQuery.isEmpty()) {
        out.append(QVariantMap{
            { QStringLiteral("kind"), QStringLiteral("query") },
            { QStringLiteral("label"), tr("Search: %1").arg(m_searchQuery) },
        });
    }
    return out;
}

QString RoomListModel::scopeSummary() const
{
    QStringList parts;
    const QVariantList filters = scopeFilters();
    for (const QVariant &entry : filters)
        parts.append(entry.toMap().value(QStringLiteral("label")).toString());
    return parts.join(QStringLiteral(" \u2192 "));
}

void RoomListModel::updateOpenRoomHiddenReason()
{
    QString reason = m_pinnedRoomId.isEmpty()
        ? QString() : filterReasonFor(m_pinnedRoomId);
    // The lit People or Rooms tab already says why the other kind is missing.
    if (reason == tr("It is not a direct message.")
        || reason == tr("It is a direct message."))
        reason.clear();
    if (reason == m_openRoomHiddenReason)
        return;
    m_openRoomHiddenReason = reason;
    Q_EMIT openRoomHiddenReasonChanged();
}

QString RoomListModel::filterReasonFor(const QString &roomId) const
{
    if (!m_client || roomId.isEmpty())
        return {};
    for (const RoomInfo &r : m_client->rooms()) {
        if (r.id != roomId)
            continue;
        if (passesFilter(r))
            return {};
        if (r.isSpace && r.membership == RoomInfo::Joined)
            return tr("Spaces are shown on the Space rail.");
        if (!matchesSearch(r))
            return tr("Its name does not match the search.");
        if (!matchesSpace(r))
            return tr("It is not in the Space you are viewing.");
        if (r.isArchived != (m_filterMode == kArchivedFilter))
            return r.isArchived ? tr("It is archived.") : tr("It is not archived.");
        switch (m_filterMode) {
        case 1:
            return tr("It is not a direct message.");
        case 2:
            return tr("It is a direct message.");
        case 3:
            return tr("It has no unread messages.");
        case 4:
            return tr("It is not a favourite.");
        default:
            return tr("It is hidden by the current filters.");
        }
    }
    return {};
}

bool RoomListModel::revealRoom(const QString &roomId)
{
    if (!m_client || roomId.isEmpty())
        return false;
    RoomInfo found;
    bool haveFound = false;
    for (const RoomInfo &r : m_client->rooms()) {
        if (r.id == roomId) {
            found = r;
            haveFound = true;
            break;
        }
    }
    if (!haveFound || passesFilter(found))
        return false;
    if (found.isSpace && found.membership == RoomInfo::Joined)
        return false;
    bool changed = false;
    if (!matchesSearch(found)) {
        m_searchDebounce.stop();
        m_pendingSearchQuery.clear();
        m_searchQuery.clear();
        ++m_filterGeneration;
        Q_EMIT searchQueryChanged();
        Q_EMIT filterGenerationChanged();
        changed = true;
    }
    if (!matchesSpace(found) && m_spaces)
        m_spaces->setActiveSpaceId(QString());
    if (found.isArchived != (m_filterMode == kArchivedFilter))
        setFilterMode(found.isArchived ? kArchivedFilter : 0);
    else if (!matchesCategory(found))
        setFilterMode(0);
    if (changed) {
        Q_EMIT filterScopeChanged();
        m_hold.release();
        reconcileRooms();
    }
    return passesFilter(found);
}

void RoomListModel::accountBoundaryChanged()
{
    const QString account = m_client ? m_client->currentUserId() : QString();
    if (account == m_queryAccount)
        return;
    m_queryAccount = account;
    m_searchDebounce.stop();
    const bool hadQuery = !m_searchQuery.isEmpty() || !m_pendingSearchQuery.isEmpty();
    m_pendingSearchQuery.clear();
    if (!m_searchQuery.isEmpty()) {
        m_searchQuery.clear();
        ++m_filterGeneration;
        Q_EMIT filterGenerationChanged();
        m_hold.release();
        reconcileRooms();
    }
    if (hadQuery)
        Q_EMIT searchQueryChanged();
    // The account is part of the scope even when nothing else narrowed.
    Q_EMIT filterScopeChanged();
}

void RoomListModel::clearViewFilters()
{
    if (m_spaces && !m_spaces->activeSpaceId().isEmpty())
        m_spaces->setActiveSpaceId(QString());
    if (m_filterMode != 0)
        setFilterMode(0);
    if (m_searchQuery.isEmpty() && m_pendingSearchQuery.isEmpty())
        return;
    const bool hadPending = !m_pendingSearchQuery.isEmpty();
    m_searchDebounce.stop();
    m_pendingSearchQuery.clear();
    if (m_searchQuery.isEmpty()) {
        if (!hadPending)
            return;
        Q_EMIT searchQueryChanged();
        Q_EMIT filterScopeChanged();
        return;
    }
    m_searchQuery.clear();
    ++m_filterGeneration;
    Q_EMIT searchQueryChanged();
    Q_EMIT filterGenerationChanged();
    Q_EMIT filterScopeChanged();
    m_hold.release();
    reconcileRooms();
}

void RoomListModel::setFilterMode(int mode)
{
    const int clamped = (mode < 0 || mode > kArchivedFilter) ? 0 : mode;
    if (clamped == m_filterMode)
        return;
    m_filterMode = clamped;
    // Unreads keeps the open room once read, but must not pull in one that was read before the tab was entered.
    m_unreadKeepId = (clamped == 3 && openRoomListsAsUnread()) ? m_pinnedRoomId : QString();
    ++m_filterGeneration;
    Q_EMIT filterGenerationChanged();
    m_hold.release();
    reconcileRooms();
    Q_EMIT filterModeChanged();
    Q_EMIT filterScopeChanged();
}

bool RoomListModel::openRoomListsAsUnread() const
{
    if (!m_client)
        return false;
    for (const RoomInfo &r : m_client->rooms()) {
        if (r.id == m_pinnedRoomId)
            return roomunread::listsAsUnread(r, notificationModeOf(r.id));
    }
    return false;
}

void RoomListModel::setPinnedRoomId(const QString &roomId)
{
    if (roomId == m_pinnedRoomId)
        return;
    m_pinnedRoomId = roomId;
    m_unreadKeepId = m_filterMode == 3 ? roomId : QString();
    const QDateTime liveNow = m_client && !roomId.isEmpty()
        ? m_client->roomInfo(roomId).lastActivity : QDateTime();
    const bool hadHold = m_hold.hasHeldChanges();
    if (hadHold)
        m_hold.release();
    m_hold.setOpenRoom(roomId, liveNow,
                       m_client ? m_client->currentUserId() : QString());
    if (m_filterMode == 3) {
        ++m_filterGeneration;
        Q_EMIT filterGenerationChanged();
    }
    if (hadHold || m_filterMode == 3)
        reconcileRooms();
    updateOpenRoomHiddenReason();
}

void RoomListModel::setDeferReordering(bool defer)
{
    if (m_hold.enabled() == defer)
        return;
    m_hold.setEnabled(defer);
    Q_EMIT deferReorderingChanged();
    reconcileRooms();
}

void RoomListModel::setSortMode(int mode)
{
    const int valid = mode == kSortUnset ? kSortUnset
                                         : conversation::normalizedSortMode(mode);
    if (valid == m_sortMode)
        return;
    m_sortMode = valid;
    m_hold.release();
    reconcileRooms();
    Q_EMIT sortModeChanged();
}

void RoomListModel::releaseOrder()
{
    m_hold.release();
    reconcileRooms();
}

void RoomListModel::setHoldCapMs(int ms)
{
    m_holdCap.setInterval(ms);
}

void RoomListModel::setOrderHeld(bool held)
{
    if (held) {
        if (m_holdCap.interval() > 0 && !m_holdCap.isActive())
            m_holdCap.start();
    } else {
        m_holdCap.stop();
    }
    if (m_orderHeld == held)
        return;
    m_orderHeld = held;
    Q_EMIT orderHeldChanged();
}

void RoomListModel::setSearchQuery(const QString &query)
{
    if (query == m_pendingSearchQuery) return;
    m_pendingSearchQuery = query;
    m_searchDebounce.start();
}

QSet<QString> RoomListModel::computeSupersededRoomIds(const QList<RoomInfo> &rooms) const
{
    QSet<QString> superseded;
    QHash<QString, const RoomInfo *> byId;
    byId.reserve(rooms.size());
    for (const RoomInfo &room : rooms)
        byId.insert(room.id, &room);
    for (const RoomInfo &room : rooms) {
        if (room.successorRoomId.isEmpty())
            continue;
        const RoomInfo *successor = byId.value(room.successorRoomId, nullptr);
        if (!successor)
            continue;
        if (successor->membership != RoomInfo::Joined
            && successor->membership != RoomInfo::Invited) {
            continue;
        }
        if (successor->predecessorRoomId != room.id)
            continue;
        superseded.insert(room.id);
    }
    return superseded;
}

QList<RoomInfo> RoomListModel::desiredRooms(const QList<RoomInfo> &all,
                                            const QSet<QString> &superseded)
{
    QList<RoomInfo> desired;
    m_sortPending = false;
    if (m_client) {
        QSet<QString> everyId;
        everyId.reserve(all.size());
        for (const auto &r : all) {
            everyId.insert(r.id);
            if (passesFilter(r))
                desired.append(r);
        }
        m_hold.retainOnly(everyId);
        if (m_sortMode == conversation::SortByName) {
            const QCollator collator = conversation::makeNameCollator();
            std::stable_sort(
                desired.begin(), desired.end(),
                [this, &superseded, &collator](const RoomInfo &a, const RoomInfo &b) {
                    const int aRank = sortRankOf(a);
                    const int bRank = sortRankOf(b);
                    if (aRank != bRank)
                        return aRank < bRank;
                    const bool aOld = superseded.contains(a.id);
                    const bool bOld = superseded.contains(b.id);
                    if (aOld != bOld)
                        return bOld;
                    return conversation::byName(collator, shownTitle(a), a.id,
                                                shownTitle(b), b.id);
                });
            return desired;
        }
        QHash<QString, QDateTime> key;
        QHash<QString, QDateTime> target;
        key.reserve(desired.size());
        target.reserve(desired.size());
        for (const auto &r : desired) {
            key.insert(r.id, m_hold.keyFor(r.id, r.lastActivity));
            target.insert(r.id, m_hold.target(r.id, r.lastActivity));
        }
        const QHash<QString, int> spaceOrder =
            m_spaces && (m_sortMode == conversation::SortBySpaceOrder
                         || m_sortMode == kSortUnset)
                ? m_spaces->childOrder(m_spaces->activeSpaceId())
                : QHash<QString, int>();
        QSet<QString> unreadIds;
        if (m_sortMode == conversation::SortByUnread) {
            for (const auto &r : desired) {
                if (r.membership != RoomInfo::Invited
                    && roomunread::countsAsUnread(r, notificationModeOf(r.id)))
                    unreadIds.insert(r.id);
            }
        }
        const bool unreadFirst = m_sortMode == conversation::SortByUnread;
        const auto order = [this, &superseded, &spaceOrder, &unreadIds, unreadFirst](const QHash<QString, QDateTime> &stamps) {
            return [this, &superseded, &spaceOrder, &unreadIds, unreadFirst, p = &stamps](const RoomInfo &a, const RoomInfo &b) {
                const int aRank = sortRankOf(a);
                const int bRank = sortRankOf(b);
                if (aRank != bRank)
                    return aRank < bRank;
                const bool aOld = superseded.contains(a.id);
                const bool bOld = superseded.contains(b.id);
                if (aOld != bOld)
                    return bOld;
                if (unreadFirst) {
                    const bool aUnread = unreadIds.contains(a.id);
                    const bool bUnread = unreadIds.contains(b.id);
                    if (aUnread != bUnread)
                        return aUnread;
                }
                if (!spaceOrder.isEmpty()) {
                    const int aPos = spaceOrder.value(a.id, -1);
                    const int bPos = spaceOrder.value(b.id, -1);
                    if (aPos >= 0 && bPos >= 0)
                        return aPos < bPos;
                    if ((aPos >= 0) != (bPos >= 0))
                        return aPos >= 0;
                }
                return conversation::moreRecent(
                    p->value(a.id), a.name, a.id,
                    p->value(b.id), b.name, b.id);
            };
        };
        std::stable_sort(desired.begin(), desired.end(), order(key));
        m_sortPending =
            !std::is_sorted(desired.begin(), desired.end(), order(target));
    }
    return desired;
}

void RoomListModel::refresh()
{
    accountBoundaryChanged();
    reconcileRooms();
}

void RoomListModel::refreshRoom(const QString &roomId)
{
    Q_UNUSED(roomId);
    m_reconcileCoalesce.start();
}

void RoomListModel::onDirectAvatarResolved(const QString &userId)
{
    for (int row = 0; row < m_rooms.size(); ++row) {
        if (m_rooms.at(row).isDirect && m_rooms.at(row).directUserId == userId)
            Q_EMIT dataChanged(index(row), index(row), {AvatarUrlRole});
    }
}

void RoomListModel::resolveMissingDirectAvatars()
{
    m_directAvatars->resolveMissing(m_rooms);
}

RoomListModel::BridgeBadge RoomListModel::badgeFor(const RoomInfo &r) const
{
    const auto it = m_advertisedBridges.constFind(r.id);
    if (it != m_advertisedBridges.constEnd() && !it->label.isEmpty())
        return *it;
    const QString inferred =
        matrix::bridge::networkIdForRoom(r.directUserId, r.canonicalAlias);
    return { inferred, matrix::bridge::labelForNetworkId(inferred) };
}

void RoomListModel::setAdvertisedBridge(const QString &roomId,
                                        const QString &networkId,
                                        const QString &label)
{
    if (roomId.isEmpty())
        return;
    const auto existing = m_advertisedBridges.constFind(roomId);
    const bool had = existing != m_advertisedBridges.constEnd();
    if (label.isEmpty()) {
        if (!had)
            return;
        m_advertisedBridges.remove(roomId);
    } else {
        if (had && existing->networkId == networkId && existing->label == label)
            return;
        m_advertisedBridges.insert(roomId, { networkId, label });
    }
    for (int row = 0; row < m_rooms.size(); ++row) {
        if (m_rooms.at(row).id != roomId)
            continue;
        Q_EMIT dataChanged(index(row), index(row),
                           { NetworkRole, NetworkLabelRole });
        break;
    }
}

void RoomListModel::clearAdvertisedBridges()
{
    if (m_advertisedBridges.isEmpty())
        return;
    m_advertisedBridges.clear();
    if (!m_rooms.isEmpty()) {
        Q_EMIT dataChanged(index(0), index(m_rooms.size() - 1),
                           { NetworkRole, NetworkLabelRole });
    }
}

void RoomListModel::reconcileRooms()
{
    m_reconcileCoalesce.stop();
    ++m_reconcileCount;
    // The per-row model signals below must not each rescan the account; the
    // totals are recomputed once at the end from the same snapshot.
    const QScopedValueRollback<bool> batch(m_reconciling, true);
    const QList<RoomInfo> all = m_client ? m_client->rooms() : QList<RoomInfo>();
    // Recomputed before the rows are written so replaceRoom's dataChanged
    // carries the new value; data() reads this cache to stay linear.
    const QSet<QString> previousSuperseded = m_supersededRoomIds;
    m_supersededRoomIds = computeSupersededRoomIds(all);
    const auto desired = desiredRooms(all, m_supersededRoomIds);
    QSet<QString> wanted;
    for (const auto &room : desired) wanted.insert(room.id);

    QSet<QString> present;
    for (int end = m_rooms.size(); end > 0;) {
        if (wanted.contains(m_rooms.at(end - 1).id)) {
            present.insert(m_rooms.at(--end).id);
            continue;
        }
        int first = end - 1;
        while (first > 0 && !wanted.contains(m_rooms.at(first - 1).id))
            --first;
        removeRange(first, end - first);
        end = first;
    }

    for (int target = 0; target < desired.size();) {
        const QString &id = desired.at(target).id;
        if (!present.contains(id)) {
            int end = target;
            while (end < desired.size() && !desired.at(end).id.isEmpty()
                   && !present.contains(desired.at(end).id)) {
                present.insert(desired.at(end).id);
                ++end;
            }
            if (end > target) {
                beginInsertRows({}, target, end - 1);
                if (target == m_rooms.size()) {
                    m_rooms.append(desired.mid(target, end - target));
                } else {
                    for (int row = target; row < end; ++row)
                        m_rooms.insert(row, desired.at(row));
                }
                endInsertRows();
            }
            target = std::max(target + 1, end);
            continue;
        }
        int current = target;
        while (current < m_rooms.size() && m_rooms.at(current).id != id)
            ++current;
        if (current == m_rooms.size()) {
            ++target;
            continue;
        }
        if (current != target) {
            beginMoveRows({}, current, current, {}, target);
            m_rooms.move(current, target);
            endMoveRows();
        }
        replaceRoom(target, desired.at(target));
        ++target;
    }
    truncate(desired.size());

    if (previousSuperseded != m_supersededRoomIds) {
        for (int i = 0; i < m_rooms.size(); ++i) {
            const QString &id = m_rooms.at(i).id;
            if (previousSuperseded.contains(id) == m_supersededRoomIds.contains(id))
                continue;
            const QModelIndex idx = index(i, 0);
            Q_EMIT dataChanged(idx, idx, { SupersededByAccessibleSuccessorRole });
        }
    }

    setOrderHeld(m_sortPending);
    resolveMissingDirectAvatars();
    updateFavouritesBoundary();
    // The account-wide totals (window title) must not depend on the scope: a
    // room the scope filter drops emits no model signal, so it would never
    // reach the model-signal trigger. updateUnreadTotals() is a no-op when
    // nothing moved.
    updateUnreadTotals(all);
    updateOpenRoomHiddenReason();
    if (desired.size() < all.size())
        Q_EMIT unlistedRoomsRefreshed();
}

void RoomListModel::resetRooms(const QList<RoomInfo> &rooms)
{
    beginResetModel(); m_rooms = rooms; endResetModel();
}

bool RoomListModel::appendRooms(const QList<RoomInfo> &rooms)
{
    if (rooms.isEmpty()) return true;
    const int first = m_rooms.size();
    beginInsertRows({}, first, first + rooms.size() - 1);
    m_rooms.append(rooms); endInsertRows(); return true;
}

bool RoomListModel::prependRooms(const QList<RoomInfo> &rooms)
{
    if (rooms.isEmpty()) return true;
    beginInsertRows({}, 0, rooms.size() - 1);
    for (int i = rooms.size() - 1; i >= 0; --i) m_rooms.prepend(rooms.at(i));
    endInsertRows(); return true;
}

bool RoomListModel::insertRoom(int row, const RoomInfo &room)
{
    if (row < 0 || row > m_rooms.size() || room.id.isEmpty()) return false;
    for (const auto &existing : m_rooms) if (existing.id == room.id) return false;
    beginInsertRows({}, row, row); m_rooms.insert(row, room); endInsertRows(); return true;
}

bool RoomListModel::replaceRoom(int row, const RoomInfo &room)
{
    if (row < 0 || row >= m_rooms.size() || room.id.isEmpty()) return false;
    if (m_rooms.at(row).id != room.id) return false;
    if (m_rooms.at(row) == room) return true;
    m_rooms[row] = room; Q_EMIT dataChanged(index(row), index(row)); return true;
}

bool RoomListModel::removeRoom(int row)
{
    return removeRange(row, 1);
}

bool RoomListModel::removeRange(int row, int count)
{
    if (row < 0 || count < 0 || row + count > m_rooms.size()) return false;
    if (count == 0) return true;
    beginRemoveRows({}, row, row + count - 1);
    m_rooms.remove(row, count); endRemoveRows(); return true;
}

bool RoomListModel::truncate(int length)
{
    if (length < 0 || length > m_rooms.size()) return false;
    return removeRange(length, m_rooms.size() - length);
}

void RoomListModel::clearRooms()
{
    removeRange(0, m_rooms.size());
}

void RoomListModel::acceptInvite(const QString &roomId)
{
    if (m_client) m_client->acceptInvite(roomId);
}

void RoomListModel::rejectInvite(const QString &roomId)
{
    if (m_client) m_client->rejectInvite(roomId);
}

int RoomListModel::markAllRoomsRead()
{
    const QStringList targets = roomsToMarkRead();
    for (const QString &roomId : targets)
        markRoomRead(roomId);
    return targets.size();
}

namespace {
bool needsMarkRead(const RoomInfo &room)
{
    if (room.membership != RoomInfo::Joined || room.isSpace || room.markedUnread)
        return false;
    return room.unreadCount > 0 || room.highlightCount > 0 || room.hasUnreadMessages;
}
}

QStringList RoomListModel::roomsToMarkRead() const
{
    QStringList targets;
    if (!m_client)
        return targets;
    for (const RoomInfo &room : m_client->rooms()) {
        if (needsMarkRead(room))
            targets.append(room.id);
    }
    return targets;
}

bool RoomListModel::roomNeedsMarkRead(const QString &roomId) const
{
    if (!m_client || roomId.isEmpty())
        return false;
    const RoomInfo room = m_client->roomInfo(roomId);
    return room.id == roomId && needsMarkRead(room);
}

void RoomListModel::markRoomRead(const QString &roomId)
{
    if (!m_client || roomId.isEmpty()) return;
    if (m_client->supportsMarkRoomRead()) {
        // Asynchronous, and the FFI can reject it: announce only once the
        // server accepted (onReadMarkerAdvanced), never on the request.
        m_pendingMarkRead.insert(roomId);
        m_client->markRoomRead(roomId);
        return;
    }
    for (const auto &room : m_client->rooms()) {
        if (room.id != roomId) continue;
        const auto events = m_client->timeline(roomId);
        for (auto it = events.crbegin(); it != events.crend(); ++it) {
            if (!it->eventId.isEmpty() && !it->eventId.startsWith(QLatin1String("local:"))) {
                m_client->sendReadReceipt(roomId, it->eventId);
                Q_EMIT roomMarkedRead(roomId);
                break;
            }
        }
        return;
    }
}

void RoomListModel::markRoomUnread(const QString &roomId)
{
    if (m_client) m_client->setRoomMarkedUnread(roomId, true);
}

int RoomListModel::orderRankOf(const RoomInfo &room)
{
    if (room.membership == RoomInfo::Invited)
        return 0;
    if (room.isFavourite)
        return 1;
    if (room.lowPriority)
        return 3;
    return 2;
}

bool RoomListModel::isCallRoom(const QString &roomId) const
{
    return !m_callRoomId.isEmpty() && roomId == m_callRoomId;
}

int RoomListModel::sortRankOf(const RoomInfo &room) const
{
    if (isCallRoom(room.id) && room.membership == RoomInfo::Joined)
        return -1;
    return orderRankOf(room);
}

void RoomListModel::setCallRoomId(const QString &roomId)
{
    if (roomId == m_callRoomId)
        return;
    const QString previous = m_callRoomId;
    m_callRoomId = roomId;
    reconcileRooms();
    for (int i = 0; i < m_rooms.size(); ++i) {
        const QString &id = m_rooms.at(i).id;
        if (id == previous || id == roomId) {
            const QModelIndex idx = index(i, 0);
            Q_EMIT dataChanged(idx, idx, { CategoryRole });
        }
    }
    Q_EMIT callRoomIdChanged();
}

QString RoomListModel::categoryOf(const RoomInfo &room)
{
    switch (orderRankOf(room)) {
    case 0: return QStringLiteral("invite");
    case 1: return QStringLiteral("favourite");
    case 3: return QStringLiteral("lowpriority");
    default: return QStringLiteral("conversation");
    }
}

void RoomListModel::setInviterNameSource(
    std::function<QString(const QString &)> nameOf)
{
    m_inviterNameOf = std::move(nameOf);
}

void RoomListModel::inviterNameChanged(const QString &userId)
{
    for (int row = 0; row < m_rooms.size(); ++row) {
        if (m_rooms.at(row).inviterUserId == userId)
            Q_EMIT dataChanged(index(row), index(row), {InviterRole});
    }
}

void RoomListModel::setPersonalNames(PersonalNameLookup lookup)
{
    m_personalNames = std::move(lookup);
    personalNameChanged({});
}

void RoomListModel::personalNameChanged(const QString &userId)
{
    for (int row = 0; row < m_rooms.size(); ++row) {
        const QString &peer = m_rooms.at(row).namePeerId;
        if (!peer.isEmpty() && (userId.isEmpty() || peer == userId))
            Q_EMIT dataChanged(index(row), index(row), {ShownNameRole});
    }
    if (!m_searchQuery.isEmpty() || m_sortMode == conversation::SortByName)
        m_reconcileCoalesce.start();
}

QString RoomListModel::shownTitle(const RoomInfo &room) const
{
    return personalNameOr(m_personalNames, room.namePeerId, room.name);
}

QString RoomListModel::inviterName(const RoomInfo &room) const
{
    if (m_inviterNameOf && room.membership == RoomInfo::Invited
        && !room.inviterUserId.isEmpty()) {
        const QString current =
            matrix::presentable_name::withoutDirectionalControls(
                m_inviterNameOf(room.inviterUserId)).trimmed();
        if (!current.isEmpty())
            return current;
    }
    return room.inviterDisplayName.isEmpty() ? room.inviterUserId
                                             : room.inviterDisplayName;
}

void RoomListModel::setNotificationModeSource(
    std::function<int(const QString &)> modeOf)
{
    m_modeOf = std::move(modeOf);
    notificationModeChanged();
}

int RoomListModel::attentionRowFrom(int fromRow, int step,
                                    bool mentionsOnly) const
{
    if (step == 0)
        return -1;
    step = step > 0 ? 1 : -1;
    const int rows = int(m_rooms.size());
    for (int row = fromRow; row >= 0 && row < rows; row += step) {
        const RoomInfo &r = m_rooms.at(row);
        if (r.membership != RoomInfo::Joined || r.isSpace)
            continue;
        const int mode = notificationModeOf(r.id);
        if (mentionsOnly ? roomunread::mentionCount(r, mode) > 0
                         : roomunread::countsAsUnread(r, mode))
            return row;
    }
    return -1;
}

int RoomListModel::shownUnread(const RoomInfo &r) const
{
    return r.membership == RoomInfo::Joined
        ? roomunread::visibleUnreadCount(r, notificationModeOf(r.id))
        : r.unreadCount;
}

int RoomListModel::notificationModeOf(const QString &roomId) const
{
    return m_modeOf ? m_modeOf(roomId) : roomunread::kModeAllMessages;
}

void RoomListModel::notificationModeChanged()
{
    updateUnreadTotals();
    if (!m_rooms.isEmpty())
        Q_EMIT dataChanged(index(0, 0), index(int(m_rooms.size()) - 1, 0),
                           { UnreadCountRole, ThreadUnreadKindRole, HasUnreadRole });
    if (m_filterMode == 3)
        reconcileRooms();
}

void RoomListModel::updateUnreadTotals()
{
    updateUnreadTotals(m_client ? m_client->rooms() : QList<RoomInfo>());
}

void RoomListModel::updateUnreadTotals(const QList<RoomInfo> &rooms)
{
    int unread = 0;
    int highlight = 0;
    int archived = 0;
    int archivedUnread = 0;
    if (m_client) {
        for (const RoomInfo &room : rooms) {
            if (room.membership == RoomInfo::Joined && !room.isSpace)
                unarchiveOnNewUnread(room, roomunread::countsAsUnread(
                                               room, notificationModeOf(room.id)));
            if (room.isArchived) {
                if (room.membership == RoomInfo::Joined && !room.isSpace
                    && passesScopeFilter(room)) {
                    ++archived;
                    if (roomunread::countsAsUnread(room, notificationModeOf(room.id)))
                        ++archivedUnread;
                }
                continue;
            }
            if (room.membership == RoomInfo::Invited) {
                ++unread;
                ++highlight;
                continue;
            }
            if (room.isSpace || room.membership != RoomInfo::Joined)
                continue;
            if (!roomunread::rawUnread(room))
                continue;
            const int mode = notificationModeOf(room.id);
            if (!roomunread::countsAsUnread(room, mode))
                continue;
            ++unread;
            if (roomunread::mentionCount(room, mode) > 0)
                ++highlight;
        }
    }
    pruneArchivedMarks(rooms);
    if (unread == m_unreadRoomCount && highlight == m_highlightRoomCount
        && archived == m_archivedCount && archivedUnread == m_archivedUnreadCount)
        return;
    m_unreadRoomCount = unread;
    m_highlightRoomCount = highlight;
    m_archivedCount = archived;
    m_archivedUnreadCount = archivedUnread;
    Q_EMIT unreadTotalsChanged();
}

bool RoomListModel::marksReady() const
{
    return m_client && m_client->initialSyncDone()
           && m_client->connectionState() == MatrixClient::Syncing;
}

void RoomListModel::storeArchivedMark(const QString &roomId, int unread, int highlight)
{
    const QString value = QStringLiteral("%1,%2").arg(unread).arg(highlight);
    if (m_archivedMarks.value(roomId).toString() == value)
        return;
    m_archivedMarks.insert(roomId, value);
    QSettings().setValue(QStringLiteral("archivedUnreadMarks/") + m_client->currentUserId(),
                         m_archivedMarks);
}

void RoomListModel::pruneArchivedMarks(const QList<RoomInfo> &rooms)
{
    if (!m_archivedMarksLoaded || !marksReady() || m_archivedMarks.isEmpty())
        return;
    QSet<QString> joined;
    for (const RoomInfo &room : rooms)
        if (room.membership == RoomInfo::Joined)
            joined.insert(room.id);
    bool changed = false;
    for (auto it = m_archivedMarks.begin(); it != m_archivedMarks.end();) {
        if (joined.contains(it.key())) {
            ++it;
        } else {
            it = m_archivedMarks.erase(it);
            changed = true;
        }
    }
    if (changed)
        QSettings().setValue(QStringLiteral("archivedUnreadMarks/") + m_client->currentUserId(),
                             m_archivedMarks);
}

void RoomListModel::unarchiveOnNewUnread(const RoomInfo &room, bool counts)
{
    const auto prev = m_unreadBaseline.value(room.id, UnreadBaseline{});
    const bool known = m_unreadBaseline.contains(room.id);
    m_unreadBaseline.insert(room.id, { counts, room.unreadCount, room.highlightCount });
    if (!room.isArchived) {
        m_unarchiveRequested.remove(room.id);
        if (marksReady() && m_archivedMarksLoaded && m_archivedMarks.contains(room.id)) {
            m_archivedMarks.remove(room.id);
            QSettings().setValue(QStringLiteral("archivedUnreadMarks/")
                                     + m_client->currentUserId(), m_archivedMarks);
        }
        return;
    }
    if (!marksReady())
        return;
    if (!m_archivedMarksLoaded) {
        m_archivedMarks = QSettings().value(QStringLiteral("archivedUnreadMarks/")
                                                + m_client->currentUserId()).toMap();
        m_archivedMarksLoaded = true;
    }
    // The mark survives restarts, so a message that arrived while the app was
    // closed shows as a rise over it. A room with no mark (archived on another
    // device) is a baseline: its unreads cannot be told from older ones.
    const QString mark = m_archivedMarks.value(room.id).toString();
    UnreadBaseline from = prev;
    bool haveFrom = known;
    if (!mark.isEmpty()) {
        const QStringList parts = mark.split(QLatin1Char(','));
        from = { false, parts.value(0).toInt(), parts.value(1).toInt() };
        haveFrom = true;
    }
    const bool fresh = haveFrom && counts && !m_unarchiveRequested.contains(room.id)
                       && (room.unreadCount > from.unread || room.highlightCount > from.highlight
                           || (known && !prev.counts && !room.markedUnread));
    storeArchivedMark(room.id, room.unreadCount, room.highlightCount);
    if (!fresh)
        return;
    m_unarchiveRequested.insert(room.id);
    QMetaObject::invokeMethod(this, [this, id = room.id, uid = m_client->currentUserId()] {
        if (!m_client || m_client->currentUserId() != uid || !m_unarchiveRequested.contains(id))
            return;
        for (const RoomInfo &r : m_client->rooms()) {
            if (r.id == id && r.isArchived && r.membership == RoomInfo::Joined) {
                m_client->setRoomArchived(id, false);
                return;
            }
        }
        m_unarchiveRequested.remove(id);
    }, Qt::QueuedConnection);
}

void RoomListModel::updateFavouritesBoundary()
{
    if (m_favouritesBoundaryRoomId.isEmpty())
        return;
    m_favouritesBoundaryRoomId.clear();
    Q_EMIT favouritesBoundaryRoomIdChanged();
}

bool RoomListModel::roomFavouritesSupported() const
{
    return m_client && m_client->supportsRoomFavourites();
}

bool RoomListModel::isRoomFavourite(const QString &roomId) const
{
    if (!m_client)
        return false;
    for (const auto &r : m_client->rooms()) {
        if (r.id == roomId)
            return r.isFavourite;
    }
    return false;
}

void RoomListModel::setRoomFavourite(const QString &roomId, bool favourite)
{
    if (!m_client) return;
    TagSnapshot current;
    if (m_client->supportsRoomFavourites()
        && tagSnapshotFor(roomId, current) && current.favourite != favourite) {
        recordTagUndo(roomId, tr("Favourites changed"),
                      FavouriteField | LowPriorityField);
    }
    m_client->setRoomFavourite(roomId, favourite);
}

void RoomListModel::setRoomLowPriority(const QString &roomId, bool lowPriority)
{
    if (!m_client) return;
    TagSnapshot current;
    if (m_client->supportsRoomFavourites()
        && tagSnapshotFor(roomId, current) && current.lowPriority != lowPriority) {
        recordTagUndo(roomId, tr("Low priority changed"),
                      LowPriorityField | FavouriteField);
    }
    m_client->setRoomLowPriority(roomId, lowPriority);
}

bool RoomListModel::isRoomArchived(const QString &roomId) const
{
    if (!m_client)
        return false;
    for (const auto &r : m_client->rooms()) {
        if (r.id == roomId)
            return r.isArchived;
    }
    return false;
}

void RoomListModel::setRoomArchived(const QString &roomId, bool archived)
{
    if (!m_client) return;
    TagSnapshot current;
    if (m_client->supportsRoomFavourites()
        && tagSnapshotFor(roomId, current) && current.archived != archived) {
        recordTagUndo(roomId, tr("Archive changed"), ArchiveField);
    }
    m_client->setRoomArchived(roomId, archived);
}

bool RoomListModel::tagSnapshotFor(const QString &roomId, TagSnapshot &out) const
{
    if (!m_client || roomId.isEmpty())
        return false;
    for (const RoomInfo &room : m_client->rooms()) {
        if (room.id != roomId)
            continue;
        out.roomId = roomId;
        out.favourite = room.isFavourite;
        out.lowPriority = room.lowPriority;
        out.archived = room.isArchived;
        return true;
    }
    return false;
}

void RoomListModel::recordTagUndo(const QString &roomId, const QString &label,
                                  int fields)
{
    TagSnapshot before;
    if (!tagSnapshotFor(roomId, before))
        return;
    if (m_tagBatchOpen) {
        if (!m_tagBatch.contains(roomId))
            m_tagBatch.insert(roomId, before);
        if (m_tagBatchLabel.isEmpty())
            m_tagBatchLabel = label;
        m_tagBatchFields |= fields;
        return;
    }
    TagUndoStep step;
    step.rooms.append(before);
    step.label = label;
    step.fields = fields;
    m_tagUndo.append(step);
    while (m_tagUndo.size() > kMaxTagUndoEntries)
        m_tagUndo.removeFirst();
    Q_EMIT undoOffered(label);
    Q_EMIT undoChanged();
}

void RoomListModel::beginTagUndoBatch()
{
    m_tagBatchOpen = true;
    m_tagBatch.clear();
    m_tagBatchLabel.clear();
    m_tagBatchFields = 0;
}

void RoomListModel::endTagUndoBatch()
{
    if (!m_tagBatchOpen)
        return;
    m_tagBatchOpen = false;
    if (m_tagBatch.isEmpty()) {
        m_tagBatchLabel.clear();
        m_tagBatchFields = 0;
        return;
    }
    TagUndoStep step;
    step.rooms = m_tagBatch.values();
    step.label = m_tagBatchLabel.isEmpty() ? tr("Room tags changed")
                                           : m_tagBatchLabel;
    step.fields = m_tagBatchFields;
    m_tagBatch.clear();
    m_tagBatchLabel.clear();
    m_tagBatchFields = 0;
    m_tagUndo.append(step);
    while (m_tagUndo.size() > kMaxTagUndoEntries)
        m_tagUndo.removeFirst();
    Q_EMIT undoOffered(step.label);
    Q_EMIT undoChanged();
}

void RoomListModel::discardTagUndoBatch()
{
    m_tagBatchOpen = false;
    m_tagBatch.clear();
    m_tagBatchLabel.clear();
    m_tagBatchFields = 0;
}

void RoomListModel::applyTagUndo(const TagUndoStep &step)
{
    if (!m_client || !m_client->supportsRoomFavourites())
        return;
    for (const TagSnapshot &before : step.rooms) {
        TagSnapshot current;
        if (!tagSnapshotFor(before.roomId, current))
            continue;
        // Write the previous value even if the local row already shows it:
        // the first write may still be in flight, and the server must end
        // on the value the user asked to restore.
        if (step.fields & FavouriteField)
            m_client->setRoomFavourite(before.roomId, before.favourite);
        if (step.fields & LowPriorityField)
            m_client->setRoomLowPriority(before.roomId, before.lowPriority);
        if (step.fields & ArchiveField)
            m_client->setRoomArchived(before.roomId, before.archived);
    }
}

bool RoomListModel::undoTagChange()
{
    if (!m_client || m_tagUndo.isEmpty())
        return false;
    const TagUndoStep step = m_tagUndo.takeLast();
    applyTagUndo(step);
    Q_EMIT undoChanged();
    return true;
}

void RoomListModel::clearTagUndoHistory()
{
    const bool hadHistory = !m_tagUndo.isEmpty();
    const bool hadBatch = m_tagBatchOpen || !m_tagBatch.isEmpty();
    m_tagUndo.clear();
    discardTagUndoBatch();
    if (hadHistory) {
        Q_EMIT undoHistoryCleared();
        Q_EMIT undoChanged();
    } else if (hadBatch) {
        Q_EMIT undoChanged();
    }
}

QString RoomListModel::roomPermalink(const QString &roomId,
                                     const QString &canonicalAlias) const
{
    if (!canonicalAlias.isEmpty())
        return matrix::permalink::roomLink(canonicalAlias, {});
    if (roomId.isEmpty())
        return {};
    const RoomInfo info = m_client ? m_client->roomInfo(roomId) : RoomInfo{};
    return matrix::permalink::roomLink(
        roomId, matrix::permalink::serversFor(info, roomId));
}
