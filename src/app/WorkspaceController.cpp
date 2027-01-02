#include "app/WorkspaceController.h"

#include "app/ConversationPane.h"
#include "app/PaneManager.h"
#include "app/SettingsManager.h"

#include <QLoggingCategory>
#include <QVariantMap>

#include <utility>

Q_LOGGING_CATEGORY(lcWorkspaces, "lightning.workspaces")

WorkspaceController::WorkspaceController(PaneManager *panes,
                                         SettingsManager *settings,
                                         QObject *parent)
    : QObject(parent)
    , m_panes(panes)
    , m_settings(settings)
{
    m_set = WorkspaceSet::defaultFor(QString());
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(1000);
    connect(&m_saveTimer, &QTimer::timeout, this, &WorkspaceController::saveNow);
    if (m_panes) {
        connect(m_panes, &PaneManager::focusedPaneChanged, this, [this] {
            if (m_applying)
                return;
            const QString paneId = m_panes->focusedPaneId();
            if (!paneId.isEmpty() && m_set.setFocus(paneId)) {
                markDirty();
                Q_EMIT workspacesChanged();
            }
        });
        connect(m_panes, &PaneManager::sideThreadChanged, this,
                [this](const QString &paneId, const QString &root) {
            // A thread another pane already shows is not recorded twice.
            if ((root.isEmpty() || !m_set.setThreadPanel(paneId, root, true))
                && !m_set.setThreadPanel(paneId, QString(), false))
                return;
            markDirty();
            Q_EMIT workspacesChanged();
        });
        connect(m_panes, &PaneManager::focusedPaneChanged, this,
                &WorkspaceController::refreshOpenCurrentRoomState);
        connect(m_panes, &PaneManager::countChanged, this,
                &WorkspaceController::refreshOpenCurrentRoomState);
        connect(m_panes, &PaneManager::dataChanged, this,
                &WorkspaceController::refreshOpenCurrentRoomState);
        connect(m_panes, &PaneManager::modelReset, this,
                &WorkspaceController::refreshOpenCurrentRoomState);
    }
    if (m_settings) {
        connect(m_settings, &SettingsManager::roomTabsEnabledChanged, this,
                &WorkspaceController::refreshOpenCurrentRoomState);
    }
    connect(this, &WorkspaceController::workspacesChanged, this,
            &WorkspaceController::refreshOpenCurrentRoomState);
    connect(this, &WorkspaceController::canOpenPaneChanged, this,
            &WorkspaceController::refreshOpenCurrentRoomState);
    refreshOpenCurrentRoomState();
}

void WorkspaceController::setLifecycleGenerationProvider(
    std::function<quint64()> provider)
{
    m_generationProvider = std::move(provider);
}

quint64 WorkspaceController::generation() const
{
    return m_generationProvider ? m_generationProvider() : 0;
}

void WorkspaceController::loadForAccount(const QString &userId,
                                         bool seedLastRoom)
{
    m_saveTimer.stop();
    m_userId = userId;
    const WorkspaceSet::LoadResult result = WorkspaceSet::fromJson(
        m_settings ? m_settings->workspacesJson(userId) : QByteArray(),
        m_settings && seedLastRoom ? m_settings->lastOpenedRoom(userId)
                                   : QString());
    m_set = result.set;
    m_writable = result.usable;
    if (m_settings && m_settings->roomTabsEnabled()
        && m_set.collapseActiveToFocused() && result.usable)
        markDirty();
    m_applying = true;
    applyActive();
    m_applying = false;
    Q_EMIT workspacesChanged();
    Q_EMIT canOpenPaneChanged();
}

void WorkspaceController::collapseActiveToFocused()
{
    if (!m_set.collapseActiveToFocused())
        return;
    m_applying = true;
    applyActive();
    m_applying = false;
    if (m_writable)
        markDirty();
    Q_EMIT workspacesChanged();
    Q_EMIT canOpenPaneChanged();
}

void WorkspaceController::clearForAccountSwitch()
{
    m_saveTimer.stop();
    m_userId.clear();
    m_writable = false;
    m_applying = true;
    if (m_panes)
        m_panes->clearForAccountSwitch();
    m_set = WorkspaceSet::defaultFor(QString());
    m_applying = false;
    Q_EMIT workspacesChanged();
    Q_EMIT canOpenPaneChanged();
}

void WorkspaceController::flushNow()
{
    m_saveTimer.stop();
    saveNow();
}

void WorkspaceController::saveNow()
{
    if (!m_writable || !m_settings || m_userId.isEmpty())
        return;
    m_settings->setWorkspacesJson(m_userId, m_set.toJson());
}

void WorkspaceController::markDirty()
{
    if (!m_writable) {
        m_writable = true;
    }
    m_saveTimer.start();
}

void WorkspaceController::applyActive()
{
    if (!m_panes)
        return;
    const bool old = m_canOpen;
    m_panes->applyWorkspace(m_set.activeWorkspace());
    m_canOpen = m_panes->canOpenPane();
    if (old != m_canOpen)
        Q_EMIT canOpenPaneChanged();
}

void WorkspaceController::scheduleApply()
{
    const quint64 epoch = generation();
    QTimer::singleShot(0, this, [this, epoch] {
        if (epoch != generation())
            return;
        m_applying = true;
        applyActive();
        m_applying = false;
        Q_EMIT workspacesChanged();
    });
}

void WorkspaceController::afterMutation(bool defer)
{
    if (defer) {
        scheduleApply();
    } else {
        m_applying = true;
        applyActive();
        m_applying = false;
    }
    markDirty();
    Q_EMIT workspacesChanged();
    Q_EMIT canOpenPaneChanged();
}

QVariantList WorkspaceController::workspaces() const
{
    QVariantList out;
    for (const WorkspaceSet::Workspace &workspace : m_set.workspaces()) {
        QVariantMap row;
        row.insert(QStringLiteral("id"), workspace.id);
        row.insert(QStringLiteral("name"), workspace.name);
        row.insert(QStringLiteral("active"), workspace.id == m_set.activeId());
        row.insert(QStringLiteral("paneCount"), int(workspace.panes.size()));
        out.append(row);
    }
    return out;
}

QString WorkspaceController::activeWorkspaceId() const
{
    return m_set.activeId();
}

bool WorkspaceController::canOpenPane() const
{
    return m_panes && m_panes->canOpenPane();
}

QString WorkspaceController::paneLimitReason() const
{
    return m_panes ? m_panes->paneLimitReason() : QString();
}

bool WorkspaceController::canOpenInNewPane(const QString &room,
                                           const QString &threadRoot) const
{
    if (m_settings && m_settings->roomTabsEnabled())
        return false;
    if (!canOpenPane() || !WorkspaceSet::validRoomId(room))
        return false;
    if (!threadRoot.isEmpty() && !WorkspaceSet::validEventId(threadRoot))
        return false;
    return m_set.paneIdForTarget(room, threadRoot).isEmpty();
}

QString WorkspaceController::openInNewPaneReason(
    const QString &room, const QString &threadRoot) const
{
    if (m_settings && m_settings->roomTabsEnabled())
        return tr("Turn off room tabs to use panes.");
    if (!canOpenPane())
        return paneLimitReason();
    if (room.isEmpty())
        return tr("Open a room first");
    const QString existing = m_set.paneIdForTarget(room, threadRoot);
    if (!existing.isEmpty()) {
        const QString focusedId = m_panes ? m_panes->focusedPaneId()
                                          : m_set.activeWorkspace().focus;
        return existing == focusedId
            ? tr("Already open in this pane")
            : tr("Already open in another pane");
    }
    return {};
}

bool WorkspaceController::canOpenCurrentRoomInNewPane() const
{
    return canOpenInNewPane(focusedRoom(), QString());
}

QString WorkspaceController::openCurrentRoomInNewPaneReason() const
{
    return openInNewPaneReason(focusedRoom(), QString());
}

void WorkspaceController::refreshOpenCurrentRoomState()
{
    const QString room = focusedRoom();
    const bool nextCan = canOpenInNewPane(room, QString());
    const QString nextReason = nextCan ? QString()
                                       : openInNewPaneReason(room, QString());
    if (nextCan == m_canOpenCurrent && nextReason == m_openCurrentReason)
        return;
    m_canOpenCurrent = nextCan;
    m_openCurrentReason = nextReason;
    Q_EMIT openCurrentRoomInNewPaneChanged();
}

QString WorkspaceController::focusedRoom() const
{
    return m_panes && m_panes->focusedPane()
        ? m_panes->focusedPane()->roomId() : QString();
}

QString WorkspaceController::createWorkspace(const QString &name)
{
    const QString id = m_set.create(name);
    if (id.isEmpty())
        return {};
    afterMutation(false);
    return id;
}

bool WorkspaceController::renameWorkspace(const QString &id,
                                          const QString &name)
{
    if (!m_set.rename(id, name))
        return false;
    afterMutation(false);
    return true;
}

QString WorkspaceController::duplicateWorkspace(const QString &id)
{
    const QString copy = m_set.duplicate(id);
    if (copy.isEmpty())
        return {};
    afterMutation(false);
    return copy;
}

bool WorkspaceController::deleteWorkspace(const QString &id)
{
    if (!m_set.remove(id))
        return false;
    afterMutation(false);
    return true;
}

bool WorkspaceController::switchWorkspace(const QString &id)
{
    if (m_set.indexOfWorkspace(id) < 0)
        return false;
    const quint64 epoch = generation();
    const QString user = m_userId;
    QTimer::singleShot(0, this, [this, epoch, user, id] {
        if (epoch != generation() || user != m_userId)
            return;
        if (!m_set.activate(id))
            return;
        if (m_settings && m_settings->roomTabsEnabled())
            m_set.collapseActiveToFocused();
        m_applying = true;
        applyActive();
        m_applying = false;
        markDirty();
        Q_EMIT workspacesChanged();
        Q_EMIT canOpenPaneChanged();
        Q_EMIT conversationOpened();
    });
    return true;
}

void WorkspaceController::openInNewPane(const QString &room,
                                        const QString &threadRoot)
{
    if (!canOpenPane())
        return;
    const quint64 epoch = generation();
    const QString user = m_userId;
    QTimer::singleShot(0, this, [this, epoch, user, room, threadRoot] {
        if (epoch != generation() || user != m_userId)
            return;
        if (m_set.openInNewPane(room, threadRoot).isEmpty())
            return;
        m_applying = true;
        applyActive();
        m_applying = false;
        markDirty();
        Q_EMIT workspacesChanged();
        Q_EMIT canOpenPaneChanged();
        Q_EMIT conversationOpened();
    });
}

bool WorkspaceController::closePane(const QString &paneId)
{
    const bool wasFocused = m_set.activeWorkspace().focus == paneId;
    if (!m_set.closePane(paneId))
        return false;
    afterMutation(false);
    if (wasFocused)
        Q_EMIT conversationOpened();
    return true;
}

bool WorkspaceController::movePane(const QString &paneId, int delta)
{
    if (!m_set.movePane(paneId, delta))
        return false;
    afterMutation(false);
    return true;
}

void WorkspaceController::setPaneSizes(const QVariantList &sizes)
{
    QList<double> values;
    values.reserve(sizes.size());
    for (const QVariant &size : sizes)
        values.append(size.toDouble());
    if (!m_set.setSizes(values))
        return;
    if (m_panes)
        m_panes->setPaneSizes(m_set.activeWorkspace().panes);
    markDirty();
    Q_EMIT workspacesChanged();
}

bool WorkspaceController::replacePaneTarget(const QString &paneId,
                                            const QString &room,
                                            const QString &threadRoot)
{
    if (m_set.retarget(paneId, room, threadRoot).isEmpty())
        return false;
    afterMutation(false);
    Q_EMIT conversationOpened();
    return true;
}

bool WorkspaceController::setThreadPanel(const QString &paneId,
                                         const QString &root, bool open)
{
    if (!m_set.setThreadPanel(paneId, root, open))
        return false;
    if (m_panes)
        m_panes->setThreadPanel(paneId, root, open);
    markDirty();
    Q_EMIT workspacesChanged();
    return true;
}

void WorkspaceController::retargetFocused(const QString &room)
{
    const QString paneId = m_set.activeWorkspace().focus;
    const QString target = m_set.retarget(paneId, room, QString());
    if (target.isEmpty())
        return;
    if (target != paneId && m_panes) {
        m_panes->focusPane(target);
    } else if (m_panes) {
        m_panes->setPaneTarget(paneId, room, QString());
    }
    markDirty();
    Q_EMIT workspacesChanged();
}
