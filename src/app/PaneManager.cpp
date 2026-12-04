#include "app/PaneManager.h"

#include "app/ConversationPane.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"

#include <QCoreApplication>
#include <QLoggingCategory>
#include <QSet>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcPanes, "lightning.panes")

PaneManager::PaneManager(QObject *parent)
    : QAbstractListModel(parent)
{
}

PaneManager::~PaneManager() = default;

void PaneManager::setPrimaryPane(ConversationPane *pane)
{
    m_primary = pane;
    if (!pane)
        return;
    beginResetModel();
    m_entries.clear();
    Entry entry;
    entry.pane = pane;
    entry.id = pane->paneId().isEmpty() ? QStringLiteral("p1") : pane->paneId();
    m_entries.append(entry);
    m_focusedId = entry.id;
    endResetModel();
}

void PaneManager::setPaneFactory(PaneFactory factory)
{
    m_factory = std::move(factory);
}

void PaneManager::setClient(MatrixClient *client)
{
    m_client = client;
}

void PaneManager::setSettings(SettingsManager *settings)
{
    m_settings = settings;
}

void PaneManager::setReturnModeProvider(std::function<int()> provider)
{
    m_returnMode = std::move(provider);
}

void PaneManager::setAccountContextProvider(std::function<QString()> userId,
                                            std::function<quint64()> generation)
{
    m_accountUserId = std::move(userId);
    m_accountGeneration = std::move(generation);
}

int PaneManager::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_entries.size());
}

QVariant PaneManager::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const Entry &entry = m_entries.at(index.row());
    switch (role) {
    case PaneRole:
        return QVariant::fromValue(entry.pane);
    case PaneIdRole:
        return entry.id;
    case SizeRole:
        return entry.size;
    case FocusedRole:
        return entry.id == m_focusedId;
    case RenderedRole:
        return entry.rendered;
    default:
        return {};
    }
}

QHash<int, QByteArray> PaneManager::roleNames() const
{
    return { { PaneRole, "pane" },
             { PaneIdRole, "paneId" },
             { SizeRole, "size" },
             { FocusedRole, "focused" },
             { RenderedRole, "rendered" } };
}

int PaneManager::indexOfEntry(const QString &paneId) const
{
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries.at(i).id == paneId)
            return i;
    }
    return -1;
}

ConversationPane *PaneManager::focusedPane() const
{
    const int index = indexOfEntry(m_focusedId);
    return index >= 0 ? m_entries.at(index).pane : nullptr;
}

QString PaneManager::focusedPaneId() const
{
    return m_focusedId;
}

ConversationPane *PaneManager::paneForId(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 ? m_entries.at(index).pane : nullptr;
}

ConversationPane *PaneManager::paneForRoom(const QString &roomId) const
{
    if (roomId.isEmpty())
        return nullptr;
    for (const Entry &entry : m_entries) {
        if (entry.pane && entry.pane->roomId() == roomId)
            return entry.pane;
    }
    return nullptr;
}

QString PaneManager::paneIdForRoom(const QString &roomId) const
{
    if (roomId.isEmpty())
        return {};
    for (const Entry &entry : m_entries) {
        if (entry.pane && entry.pane->roomId() == roomId)
            return entry.id;
    }
    return {};
}

int PaneManager::paneIndex(const QString &paneId) const
{
    return indexOfEntry(paneId);
}

QString PaneManager::paneIdAt(int index) const
{
    if (index < 0 || index >= m_entries.size())
        return {};
    return m_entries.at(index).id;
}

QList<ConversationPane *> PaneManager::panes() const
{
    QList<ConversationPane *> out;
    out.reserve(m_entries.size());
    for (const Entry &entry : m_entries)
        out.append(entry.pane);
    return out;
}

bool PaneManager::isPaneVisible(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).visible;
}

bool PaneManager::isRendered(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).rendered;
}

bool PaneManager::paneAtLatest(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).atLatest;
}

bool PaneManager::paneHydrating(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    return index >= 0 && m_entries.at(index).hydrating;
}

QStringList PaneManager::openRoomViewsForTest() const
{
    QStringList out;
    for (const QString &room : m_openRooms)
        out.append(room);
    out.sort();
    return out;
}

int PaneManager::visiblePaneCount() const
{
    int count = 0;
    for (const Entry &entry : m_entries) {
        if (entry.visible)
            ++count;
    }
    return count;
}

QStringList PaneManager::targetRoomIds() const
{
    QStringList out;
    for (const Entry &entry : m_entries) {
        const QString room = entry.pane ? entry.pane->roomId() : QString();
        if (!room.isEmpty() && !out.contains(room))
            out.append(room);
    }
    return out;
}

QStringList PaneManager::visibleRoomsAtLatest() const
{
    QStringList out;
    for (const Entry &entry : m_entries) {
        if (!entry.visible || !entry.atLatest || !entry.pane)
            continue;
        const QString room = entry.pane->roomId();
        if (!room.isEmpty() && !out.contains(room))
            out.append(room);
    }
    return out;
}

QString PaneManager::focusedRoom() const
{
    ConversationPane *pane = focusedPane();
    return pane ? pane->roomId() : QString();
}

void PaneManager::syncThread(Entry &entry)
{
    if (!entry.pane)
        return;
    ThreadController *thread = entry.pane->thread();
    if (!thread || !entry.visible || entry.threadRoot.isEmpty()) {
        if (thread && thread->active()) {
            thread->close();
            entry.pane->advanceThreadComposerGeneration();
        }
        return;
    }
    if (thread->active() && thread->roomId() == entry.pane->roomId()
        && thread->rootEventId() == entry.threadRoot)
        return;
    thread->openThread(entry.pane->roomId(), entry.threadRoot);
    entry.pane->advanceThreadComposerGeneration();
}

void PaneManager::hideEntry(Entry &entry)
{
    if (!entry.pane)
        return;
    entry.visible = false;
    entry.pane->setVisible(false);
    if (entry.pane->readReceipts()) {
        if (entry.atLatest && !entry.pane->roomId().isEmpty())
            entry.pane->pagination()->saveFollowingLatest(entry.pane->roomId());
        entry.pane->readReceipts()->flushFullyReadMarker();
        entry.pane->readReceipts()->setTimelineVisible(false);
    }
    if (entry.pane->thread() && entry.pane->thread()->active()) {
        entry.pane->thread()->close();
        entry.pane->advanceThreadComposerGeneration();
    }
    entry.pane->timeline()->setRoomId(QString());
}

void PaneManager::showEntry(Entry &entry)
{
    if (!entry.pane || entry.pane->roomId().isEmpty())
        return;
    entry.visible = true;
    entry.pane->setVisible(true);
    entry.pane->timeline()->setRoomId(entry.pane->roomId());
    if (entry.pane->readReceipts())
        entry.pane->readReceipts()->setTimelineVisible(true);
    syncThread(entry);
    if (entry.pane->pagination()) {
        const int mode = m_returnMode ? m_returnMode() : 0;
        entry.pane->pagination()->restoreConversation(entry.pane->roomId(), mode);
    }
}

void PaneManager::rebuildVisibility()
{
    for (Entry &entry : m_entries) {
        const bool wanted = m_mainScreenShown && entry.rendered && entry.pane
            && !entry.pane->roomId().isEmpty();
        if (wanted && !entry.visible)
            showEntry(entry);
        else if (!wanted && entry.visible)
            hideEntry(entry);
        else if (wanted)
            syncThread(entry);
    }
    rebuildBackendViews();
}

void PaneManager::rebuildBackendViews()
{
    QHash<QString, int> desired;
    QString soleRoom;
    for (const Entry &entry : m_entries) {
        if (!entry.visible || !entry.pane || entry.pane->roomId().isEmpty())
            continue;
        ++desired[entry.pane->roomId()];
        soleRoom = entry.pane->roomId();
    }

    const QSet<QString> openSnapshot = m_openRooms;
    for (const QString &room : openSnapshot) {
        if (desired.contains(room))
            continue;
        if (m_client)
            m_client->closeRoomView(room);
        m_openRooms.remove(room);
    }

    const int visiblePanes = visiblePaneCount();
    if (visiblePanes >= 2) {
        m_pendingSingleOpen.clear();
        for (auto it = desired.cbegin(); it != desired.cend(); ++it) {
            if (m_openRooms.contains(it.key()))
                continue;
            if (m_client && m_client->openRoomView(it.key()))
                m_openRooms.insert(it.key());
        }
    } else if (visiblePanes == 1) {
        const bool enteringSingle = m_lastVisibleCount != 1;
        if (!m_openRooms.contains(soleRoom)
            && (m_pendingSingleOpen == soleRoom
                || (enteringSingle && m_everVisible))) {
            if (m_client && m_client->openRoomView(soleRoom)) {
                m_openRooms.insert(soleRoom);
                m_pendingSingleOpen.clear();
            } else {
                m_pendingSingleOpen = soleRoom;
            }
        } else if (m_openRooms.contains(soleRoom)) {
            m_pendingSingleOpen.clear();
        }
    } else {
        m_pendingSingleOpen.clear();
    }
    m_roomRefs = desired;
    m_lastVisibleCount = visiblePanes;
    if (visiblePanes > 0)
        m_everVisible = true;
}

void PaneManager::releaseAllViews()
{
    if (m_client) {
        for (const QString &room : std::as_const(m_openRooms))
            m_client->closeRoomView(room);
    }
    m_openRooms.clear();
    m_roomRefs.clear();
    m_pendingSingleOpen.clear();
    m_lastVisibleCount = 0;
    m_everVisible = false;
}

void PaneManager::applyWorkspace(const WorkspaceSet::Workspace &workspace)
{
    if (workspace.panes.isEmpty() || !m_primary)
        return;

    const QList<WorkspaceSet::PaneRecord> records = workspace.panes;
    QHash<QString, ConversationPane *> reusable;
    QHash<ConversationPane *, Entry> previous;
    for (const Entry &entry : std::as_const(m_entries)) {
        previous.insert(entry.pane, entry);
        if (entry.pane)
            reusable.insert(entry.id, entry.pane);
    }

    QList<Entry> next;
    next.reserve(records.size());
    const bool primarySurvives = std::any_of(records.cbegin(), records.cend(),
        [&reusable, this](const WorkspaceSet::PaneRecord &record) {
            return reusable.value(record.id) == m_primary;
        });
    bool primaryUsed = false;
    for (const WorkspaceSet::PaneRecord &record : records) {
        Entry entry;
        if (reusable.contains(record.id))
            entry.pane = reusable.take(record.id);
        if (!entry.pane && !primaryUsed && !primarySurvives) {
            entry.pane = m_primary;
            primaryUsed = true;
        } else if (!entry.pane && m_factory) {
            entry.pane = m_factory(record.id);
        }
        if (!entry.pane)
            continue;
        if (entry.pane == m_primary)
            primaryUsed = true;
        else
            entry.pane->setParent(this);
        entry.id = record.id;
        entry.size = record.size;
        entry.threadRoot = record.thread;
        if (previous.contains(entry.pane)) {
            const Entry old = previous.value(entry.pane);
            entry.visible = old.visible;
            entry.rendered = old.rendered;
            entry.atLatest = old.atLatest;
            entry.hydrating = old.hydrating;
        }
        next.append(entry);
    }
    if (next.isEmpty())
        return;
    if (!primaryUsed)
        next.first().pane = m_primary;

    QSet<ConversationPane *> kept;
    for (const Entry &entry : std::as_const(next))
        kept.insert(entry.pane);
    QList<ConversationPane *> leftovers;
    for (const Entry &entry : std::as_const(m_entries)) {
        if (entry.pane && entry.pane != m_primary
            && !kept.contains(entry.pane))
            leftovers.append(entry.pane);
    }
    for (ConversationPane *pane : std::as_const(reusable)) {
        if (pane != m_primary && !kept.contains(pane)
            && !leftovers.contains(pane))
            leftovers.append(pane);
    }

    QHash<ConversationPane *, QString> oldRooms;
    QHash<ConversationPane *, QString> oldThreads;
    for (const Entry &entry : std::as_const(m_entries)) {
        oldRooms.insert(entry.pane, entry.pane ? entry.pane->roomId() : QString());
        oldThreads.insert(entry.pane,
                          entry.pane ? entry.pane->threadRootId() : QString());
    }
    for (ConversationPane *pane : std::as_const(leftovers)) {
        if (pane) {
            pane->advanceComposerGeneration();
            pane->advanceThreadComposerGeneration();
        }
        for (Entry &entry : m_entries) {
            if (entry.pane == pane)
                hideEntry(entry);
        }
    }

    const QString oldFocus = m_focusedId;
    const QString oldFocusedRoom = focusedRoom();
    ConversationPane *oldFocusedPane = focusedPane();
    beginResetModel();
    m_entries = next;
    for (int i = 0; i < m_entries.size(); ++i) {
        Entry &entry = m_entries[i];
        if (!entry.pane)
            continue;
        if (entry.pane->paneId() != entry.id)
            entry.pane->setPaneId(entry.id);
        const WorkspaceSet::PaneRecord &record = records.at(i);
        const bool threadTarget = !record.threadPanel && !record.thread.isEmpty();
        const QString nextThread = threadTarget ? record.thread : QString();
        if (oldRooms.value(entry.pane, QString()) != record.room
            || oldThreads.value(entry.pane, QString()) != nextThread
            || previous.value(entry.pane).threadRoot != record.thread) {
            entry.atLatest = false;
            entry.hydrating = false;
        }
        entry.pane->setTarget(record.room, nextThread);
        if (!entry.visible) {
            entry.pane->timeline()->setRoomId(QString());
        } else {
            const bool changed =
                oldRooms.value(entry.pane, QString()) != record.room
                || oldThreads.value(entry.pane, QString())
                    != entry.pane->threadRootId();
            if (changed) {
                if (entry.pane->roomId().isEmpty()) {
                    hideEntry(entry);
                } else {
                    entry.pane->timeline()->setRoomId(entry.pane->roomId());
                    syncThread(entry);
                    if (entry.pane->pagination()) {
                        const int mode = m_returnMode ? m_returnMode() : 0;
                        entry.pane->pagination()->restoreConversation(
                            entry.pane->roomId(), mode);
                    }
                }
            }
        }
    }
    m_focusedId = indexOfEntry(workspace.focus) >= 0
        ? workspace.focus : m_entries.first().id;
    endResetModel();

    for (ConversationPane *pane : std::as_const(leftovers))
        pane->deleteLater();

    Q_EMIT countChanged();
    rebuildVisibility();
    if (oldFocusedPane != focusedPane() || oldFocus != m_focusedId
        || oldFocusedRoom != focusedRoom())
        Q_EMIT focusedPaneChanged();
}

void PaneManager::setPaneSizes(const QList<WorkspaceSet::PaneRecord> &panes)
{
    for (const WorkspaceSet::PaneRecord &pane : panes) {
        const int row = indexOfEntry(pane.id);
        if (row < 0 || qFuzzyCompare(m_entries.at(row).size, pane.size))
            continue;
        m_entries[row].size = pane.size;
        Q_EMIT dataChanged(index(row), index(row), {SizeRole});
    }
}

bool PaneManager::focusPane(const QString &paneId)
{
    const int index = indexOfEntry(paneId);
    if (index < 0 || paneId == m_focusedId)
        return false;
    const QString previous = std::exchange(m_focusedId, paneId);
    const int oldIndex = indexOfEntry(previous);
    if (oldIndex >= 0) {
        const QModelIndex idx = this->index(oldIndex, 0);
        Q_EMIT dataChanged(idx, idx, { FocusedRole });
    }
    const QModelIndex idx = this->index(index, 0);
    Q_EMIT dataChanged(idx, idx, { FocusedRole });
    Q_EMIT focusedPaneChanged();
    return true;
}

bool PaneManager::focusNextPane()
{
    if (m_entries.size() < 2)
        return false;
    const int index = indexOfEntry(m_focusedId);
    if (index < 0)
        return false;
    return focusPane(m_entries.at((index + 1) % m_entries.size()).id);
}

bool PaneManager::focusPreviousPane()
{
    if (m_entries.size() < 2)
        return false;
    const int index = indexOfEntry(m_focusedId);
    if (index < 0)
        return false;
    return focusPane(
        m_entries.at((index - 1 + m_entries.size()) % m_entries.size()).id);
}

void PaneManager::setPaneTarget(const QString &paneId, const QString &room,
                                const QString &threadRoot)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    Entry &entry = m_entries[index];
    if (!entry.pane)
        return;
    if (entry.pane->roomId() != room || entry.pane->threadRootId() != threadRoot) {
        entry.atLatest = false;
        entry.hydrating = false;
    }
    entry.threadRoot = threadRoot;
    entry.pane->setTarget(room, threadRoot);
    rebuildVisibility();
    const QModelIndex idx = this->index(index, 0);
    Q_EMIT dataChanged(idx, idx,
                       { PaneRole, PaneIdRole, FocusedRole, RenderedRole });
}

void PaneManager::setThreadPanel(const QString &paneId, const QString &root,
                                 bool open)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    Entry &entry = m_entries[index];
    entry.threadRoot = open ? root : QString();
    if (entry.visible)
        syncThread(entry);
    const QModelIndex idx = this->index(index, 0);
    Q_EMIT dataChanged(idx, idx, { PaneRole });
}

void PaneManager::setRenderedPanes(const QStringList &paneIds)
{
    bool changed = false;
    for (Entry &entry : m_entries) {
        const bool rendered = paneIds.contains(entry.id);
        if (entry.rendered != rendered) {
            entry.rendered = rendered;
            changed = true;
        }
    }
    if (!changed)
        return;
    rebuildVisibility();
    if (!m_entries.isEmpty())
        Q_EMIT dataChanged(index(0, 0), index(int(m_entries.size()) - 1, 0),
                           { RenderedRole });
}

void PaneManager::setMainScreenShown(bool shown)
{
    if (m_mainScreenShown == shown)
        return;
    m_mainScreenShown = shown;
    rebuildVisibility();
}

void PaneManager::setPaneAtLatest(const QString &paneId, bool atLatest)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    m_entries[index].atLatest = atLatest;
}

void PaneManager::setPaneHydrating(const QString &paneId, bool hydrating)
{
    const int index = indexOfEntry(paneId);
    if (index < 0)
        return;
    m_entries[index].hydrating = hydrating;
}

PaneSourceRef PaneManager::captureSource(const QString &paneId) const
{
    PaneSourceRef source;
    const int index = indexOfEntry(paneId);
    if (index < 0 || !m_entries.at(index).pane)
        return source;
    const Entry &entry = m_entries.at(index);
    source.accountUserId = m_accountUserId ? m_accountUserId() : QString();
    source.generation = m_accountGeneration ? m_accountGeneration() : 0;
    source.paneId = entry.id;
    source.roomId = entry.pane->roomId();
    if (entry.pane->threadRootId().isEmpty()) {
        source.composerGeneration = entry.pane->composerGeneration();
    } else {
        source.threadSource = true;
        source.threadRootId = entry.pane->threadRootId();
        source.composerGeneration = entry.pane->threadComposerGeneration();
    }
    return source;
}

PaneSourceRef PaneManager::captureThreadSource(const QString &paneId) const
{
    const int index = indexOfEntry(paneId);
    if (index < 0 || !m_entries.at(index).pane)
        return {};
    ConversationPane *pane = m_entries.at(index).pane;
    if (!pane->threadRootId().isEmpty())
        return captureSource(paneId);
    ThreadController *thread = pane->thread();
    if (!thread || !thread->active() || thread->roomId() != pane->roomId()
        || thread->rootEventId().isEmpty())
        return {};
    PaneSourceRef source;
    source.accountUserId = m_accountUserId ? m_accountUserId() : QString();
    source.generation = m_accountGeneration ? m_accountGeneration() : 0;
    source.paneId = m_entries.at(index).id;
    source.roomId = pane->roomId();
    source.threadRootId = thread->rootEventId();
    source.composerGeneration = pane->threadComposerGeneration();
    source.threadSource = true;
    return source;
}

ConversationPane *PaneManager::paneForSource(const PaneSourceRef &source) const
{
    if (source.paneId.isEmpty())
        return nullptr;
    const int index = indexOfEntry(source.paneId);
    if (index < 0 || !m_entries.at(index).pane)
        return nullptr;
    ConversationPane *pane = m_entries.at(index).pane;
    const QString account = m_accountUserId ? m_accountUserId() : QString();
    const quint64 generation = m_accountGeneration ? m_accountGeneration() : 0;
    if (source.accountUserId != account || source.generation != generation
        || source.paneId != pane->paneId()
        || source.roomId != pane->roomId())
        return nullptr;
    if (source.threadSource) {
        if (pane->threadRootId().isEmpty()) {
            ThreadController *thread = pane->thread();
            if (!thread || !thread->active()
                || thread->roomId() != pane->roomId()
                || thread->rootEventId() != source.threadRootId)
                return nullptr;
        } else if (pane->threadRootId() != source.threadRootId) {
            return nullptr;
        }
        if (source.composerGeneration != pane->threadComposerGeneration())
            return nullptr;
    } else {
        if (!pane->threadRootId().isEmpty()
            || source.composerGeneration != pane->composerGeneration())
            return nullptr;
    }
    return pane;
}

bool PaneManager::isCurrent(const PaneSourceRef &source) const
{
    return paneForSource(source) != nullptr;
}

PaneManager::OpenLimit PaneManager::openLimit() const
{
    if (!m_client || m_client->maxRoomViews() < 2)
        return OpenLimit::Backend;
    if (m_entries.size() >= WorkspaceSet::kMaxPanes)
        return OpenLimit::Count;
    return OpenLimit::None;
}

bool PaneManager::canOpenPane() const
{
    return openLimit() == OpenLimit::None;
}

QString PaneManager::paneLimitReason() const
{
    switch (openLimit()) {
    case OpenLimit::Backend:
        return tr("Side-by-side panes need the Matrix SDK backend.");
    case OpenLimit::Count:
        return tr("A workspace can show up to %n panes.", nullptr,
                  WorkspaceSet::kMaxPanes);
    case OpenLimit::None:
        break;
    }
    return {};
}

void PaneManager::clearForAccountSwitch()
{
    ConversationPane *oldFocused = focusedPane();
    for (Entry &entry : m_entries) {
        if (entry.pane && entry.pane->readReceipts()) {
            entry.pane->readReceipts()->flushFullyReadMarker();
            entry.pane->readReceipts()->setTimelineVisible(false);
        }
    }
    releaseAllViews();
    for (Entry &entry : m_entries) {
        if (entry.pane && entry.pane->thread() && entry.pane->thread()->active())
            entry.pane->thread()->close();
        if (entry.pane) {
            entry.pane->advanceComposerGeneration();
            entry.pane->advanceThreadComposerGeneration();
            entry.pane->setVisible(false);
        }
    }
    beginResetModel();
    QList<ConversationPane *> extras;
    for (const Entry &entry : std::as_const(m_entries)) {
        if (entry.pane && entry.pane != m_primary) {
            extras.append(entry.pane);
            entry.pane->setTarget(QString());
            entry.pane->timeline()->setRoomId(QString());
            entry.pane->composer()->clear();
            entry.pane->composer()->setClient(nullptr);
        }
    }
    m_entries.clear();
    m_focusedId.clear();
    if (m_primary) {
        m_primary->setTarget(QString());
        m_primary->timeline()->setRoomId(QString());
        m_primary->composer()->clear();
        m_primary->setPaneId(QStringLiteral("p1"));
        Entry entry;
        entry.pane = m_primary;
        entry.id = QStringLiteral("p1");
        m_entries.append(entry);
        m_focusedId = entry.id;
    }
    endResetModel();
    for (ConversationPane *pane : std::as_const(extras))
        pane->deleteLater();
    Q_EMIT countChanged();
    if (oldFocused != m_primary)
        Q_EMIT focusedPaneChanged();
}
