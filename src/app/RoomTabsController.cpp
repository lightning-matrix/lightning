#include "RoomTabsController.h"

#include "SettingsManager.h"

namespace {
constexpr int kSaveDebounceMs = 1000;
}

RoomTabsController::RoomTabsController(QObject *parent)
    : QObject(parent)
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(kSaveDebounceMs);
    connect(&m_saveTimer, &QTimer::timeout, this, &RoomTabsController::saveNow);
}

void RoomTabsController::setEnabled(bool on)
{
    if (m_enabled == on)
        return;
    setNewTabPending(false);
    if (!on) {
        m_saveTimer.stop();
        m_dirty = false;
        m_state.clear();
        clearHistories();
        m_account.clear();
        m_anchorCandidate.clear();
        m_anchorCandidateRoom.clear();
        emitTabsChanged();
    }
    m_enabled = on;
    Q_EMIT enabledChanged();
}

QVariantList RoomTabsController::tabs() const
{
    QVariantList out;
    if (!m_enabled)
        return out;
    out.reserve(m_state.count());
    for (int i = 0; i < m_state.count(); ++i) {
        const lightning::WorkspaceState::Tab tab = m_state.tabAt(i);
        QVariantMap entry{
            { QStringLiteral("roomId"), tab.room },
            { QStringLiteral("thread"), tab.thread },
            { QStringLiteral("anchor"), tab.anchor },
            { QStringLiteral("threadPanel"), tab.threadPanel },
            { QStringLiteral("active"), i == m_state.activeIndex() },
        };
        if (m_summary) {
            const QVariantMap room = m_summary(tab.room);
            entry.insert(QStringLiteral("name"),
                         room.value(QStringLiteral("name")));
            entry.insert(QStringLiteral("avatarUrl"),
                         room.value(QStringLiteral("avatarUrl")));
            entry.insert(QStringLiteral("identityColorKey"),
                         room.value(QStringLiteral("identityColorKey")));
            entry.insert(QStringLiteral("unreadCount"),
                         room.value(QStringLiteral("unreadCount")));
            entry.insert(QStringLiteral("highlightCount"),
                         room.value(QStringLiteral("highlightCount")));
            entry.insert(QStringLiteral("hasUnread"),
                         room.value(QStringLiteral("hasUnread")));
            entry.insert(QStringLiteral("isDirect"),
                         room.value(QStringLiteral("isDirect")));
        }
        out.append(entry);
    }
    return out;
}

void RoomTabsController::startAccount(const QString &userId,
                                       const QString &lastOpenedRoom)
{
    setNewTabPending(false);
    m_saveTimer.stop();
    m_dirty = false;
    m_account = userId;
    m_anchorCandidate.clear();
    m_anchorCandidateRoom.clear();
    if (!m_enabled || userId.isEmpty() || !m_settings) {
        m_state.clear();
        clearHistories();
        m_writeAllowed = false;
        emitTabsChanged();
        return;
    }
    const lightning::WorkspaceState::LoadResult loaded =
        lightning::WorkspaceState::fromJson(
            m_settings->workspaceJson(userId).toUtf8(), lastOpenedRoom);
    m_state = loaded.state;
    clearHistories();
    m_writeAllowed = loaded.usable;
    emitTabsChanged();
}

void RoomTabsController::endAccount()
{
    setNewTabPending(false);
    saveNow();
    m_saveTimer.stop();
    m_dirty = false;
    m_state.clear();
    clearHistories();
    m_account.clear();
    m_anchorCandidate.clear();
    m_anchorCandidateRoom.clear();
    m_writeAllowed = false;
    emitTabsChanged();
}

void RoomTabsController::saveNow()
{
    m_saveTimer.stop();
    if (!m_dirty || !m_writeAllowed || !m_enabled || !m_settings
        || m_account.isEmpty()) {
        return;
    }
    const QByteArray json = m_state.toJson();
    if (json.isEmpty())
        return;
    m_settings->setWorkspaceJson(m_account, QString::fromUtf8(json));
    m_dirty = false;
}

void RoomTabsController::scheduleSave()
{
    if (!m_writeAllowed || !m_enabled || m_account.isEmpty())
        return;
    m_dirty = true;
    m_saveTimer.start();
}

void RoomTabsController::refreshSummaries()
{
    if (m_enabled && tabs() != m_emittedTabs)
        emitTabsChanged();
}

void RoomTabsController::emitTabsChanged()
{
    m_emittedTabs = tabs();
    Q_EMIT tabsChanged();
}

bool RoomTabsController::noteRoomOpened(const QString &roomId, bool newTab,
                                         bool userAction)
{
    if (!m_enabled || roomId.isEmpty())
        return false;
    const lightning::WorkspaceState before = m_state;
    int index = -1;
    if (newTab) {
        index = m_state.openInNewTab(roomId);
        if (index < 0) {
            if (!m_state.tabs().isEmpty()
                && m_state.count() >= lightning::WorkspaceState::kMaxTabs)
                Q_EMIT tabLimitReached();
            return false;
        }
    } else {
        index = m_state.activateRoom(roomId);
        if (index < 0)
            return false;
    }
    if (m_state.count() > m_histories.size())
        m_histories.append(lightning::RoomHistory());
    const bool changed = m_state != before;
    if (userAction)
        m_writeAllowed = true;
    if (changed)
        scheduleSave();
    if (changed || index != before.activeIndex())
        emitTabsChanged();
    return true;
}

bool RoomTabsController::canOpenInNewTab(const QString &roomId) const
{
    return m_enabled && lightning::WorkspaceState::validRoomId(roomId)
        && m_state.count() < lightning::WorkspaceState::kMaxTabs;
}

lightning::RoomHistory *RoomTabsController::activeHistory()
{
    if (!m_enabled)
        return nullptr;
    if (m_newTabPending)
        return &m_emptyTabHistory;
    const int active = m_state.activeIndex();
    return active >= 0 && active < m_histories.size() ? &m_histories[active]
                                                      : nullptr;
}

void RoomTabsController::clearHistories()
{
    m_histories = QList<lightning::RoomHistory>(m_state.count());
}

bool RoomTabsController::setThread(const QString &roomId,
                                    const QString &thread,
                                    bool threadPanel)
{
    if (!m_enabled || roomId.isEmpty())
        return false;
    const bool changed = m_state.setThread(roomId, thread, threadPanel);
    if (changed) {
        m_writeAllowed = true;
        scheduleSave();
        emitTabsChanged();
    }
    return changed;
}

void RoomTabsController::captureAnchor(const QString &roomId)
{
    if (!m_enabled || roomId.isEmpty())
        return;
    if (!m_anchorCandidateRoom.isEmpty()
        && m_anchorCandidateRoom != roomId) {
        return;
    }
    if (m_state.setAnchor(roomId, m_anchorCandidate)) {
        scheduleSave();
        emitTabsChanged();
    }
}

void RoomTabsController::noteAnchorCandidate(const QString &eventId,
                                             const QString &roomId)
{
    m_anchorCandidate =
        eventId.isEmpty() || lightning::WorkspaceState::validEventId(eventId)
            ? eventId : QString();
    m_anchorCandidateRoom = roomId;
}

void RoomTabsController::pruneUnjoined(
    const std::function<bool(const QString &)> &joined)
{
    if (!m_enabled || !joined)
        return;
    const lightning::WorkspaceState before = m_state;
    m_state.prune(joined);
    for (int i = before.count() - 1; i >= 0; --i) {
        if (!joined(before.tabAt(i).room))
            m_histories.removeAt(i);
    }
    if (m_state != before) {
        scheduleSave();
        emitTabsChanged();
    }
}

void RoomTabsController::setNewTabPending(bool pending)
{
    if (m_newTabPending == pending)
        return;
    m_newTabPending = pending;
    Q_EMIT newTabPendingChanged();
}

bool RoomTabsController::takeNewTabPending()
{
    const bool pending = m_newTabPending;
    setNewTabPending(false);
    return pending;
}

void RoomTabsController::openEmptyTab()
{
    if (!m_enabled || m_newTabPending)
        return;
    if (m_state.count() >= lightning::WorkspaceState::kMaxTabs) {
        Q_EMIT tabLimitReached();
        return;
    }
    Q_EMIT emptyTabRequested();
    setNewTabPending(true);
}

void RoomTabsController::closeEmptyTab()
{
    if (!m_newTabPending)
        return;
    setNewTabPending(false);
    if (m_state.activeIndex() >= 0)
        emitActivation(m_state.activeIndex());
}

void RoomTabsController::activateTab(int index)
{
    if (!m_enabled || index < 0 || index >= m_state.count())
        return;
    const bool sameTab = index == m_state.activeIndex() && !m_newTabPending;
    setNewTabPending(false);
    m_writeAllowed = true;
    // The app sees no room change between two tabs on one room.
    if (!sameTab && !m_anchorCandidateRoom.isEmpty())
        m_state.setAnchor(m_anchorCandidateRoom, m_anchorCandidate);
    m_state.select(index);
    scheduleSave();
    emitTabsChanged();
    emitActivation(index, sameTab);
}

void RoomTabsController::moveTab(int from, int to)
{
    if (!m_enabled || !m_state.move(from, to))
        return;
    m_histories.move(from, to);
    m_writeAllowed = true;
    scheduleSave();
    emitTabsChanged();
}

void RoomTabsController::closeTab(int index)
{
    if (!m_enabled || index < 0 || index >= m_state.count())
        return;
    const bool wasActive = index == m_state.activeIndex() && !m_newTabPending;
    m_writeAllowed = true;
    m_state.close(index);
    m_histories.removeAt(index);
    scheduleSave();
    emitTabsChanged();
    if (wasActive && m_state.activeIndex() >= 0)
        emitActivation(m_state.activeIndex());
}

void RoomTabsController::activateNext()
{
    if (!m_enabled || m_state.count() < 2)
        return;
    activateTab((m_state.activeIndex() + 1) % m_state.count());
}

void RoomTabsController::activatePrevious()
{
    if (!m_enabled || m_state.count() < 2)
        return;
    activateTab((m_state.activeIndex() - 1 + m_state.count())
                % m_state.count());
}

void RoomTabsController::closeActiveTab()
{
    if (m_newTabPending) {
        closeEmptyTab();
        return;
    }
    if (m_enabled && m_state.activeIndex() >= 0)
        closeTab(m_state.activeIndex());
}

void RoomTabsController::emitActivation(int index, bool sameTab)
{
    const lightning::WorkspaceState::Tab tab = m_state.tabAt(index);
    if (tab.room.isEmpty())
        return;
    if (!sameTab) {
        // Until the timeline reports a place, the tab is where it was left.
        m_anchorCandidate = tab.anchor;
        m_anchorCandidateRoom = tab.room;
    }
    Q_EMIT activationRequested(sameTab ? -1 : index, tab.room, tab.thread,
                               tab.anchor, tab.threadPanel);
}
