#include "WorkspaceSet.h"

#include <QCoreApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPair>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

#include <cmath>
#include <utility>

namespace lightning {

namespace {

const QRegularExpression &roomPattern()
{
    // v12 room IDs are the create event ID: 43 unpadded base64url characters.
    static const QRegularExpression re(
        QStringLiteral("^(?:![^:\\s]+:\\S+|![A-Za-z0-9_-]{43})$"));
    return re;
}

const QRegularExpression &eventPattern()
{
    static const QRegularExpression re(QStringLiteral("^\\$\\S+$"));
    return re;
}

const QRegularExpression &workspaceIdPattern()
{
    static const QRegularExpression re(QStringLiteral("^w[0-9]{1,4}$"));
    return re;
}

const QRegularExpression &paneIdPattern()
{
    static const QRegularExpression re(QStringLiteral("^p[0-9]{1,4}$"));
    return re;
}

bool hasCompositeSeparator(const QString &value)
{
    return value.contains(QChar(0x1f));
}

QString defaultName()
{
    return QCoreApplication::translate("WorkspaceSet", "Default");
}

QString numberedName(int number)
{
    return QCoreApplication::translate("WorkspaceSet", "Workspace %1")
        .arg(number);
}

QString copyName(const QString &name)
{
    return QCoreApplication::translate("WorkspaceSet", "%1 copy").arg(name);
}

} // namespace

bool WorkspaceSet::validRoomId(const QString &room)
{
    return !hasCompositeSeparator(room) && roomPattern().match(room).hasMatch();
}

bool WorkspaceSet::validEventId(const QString &eventId)
{
    return !hasCompositeSeparator(eventId)
        && eventPattern().match(eventId).hasMatch();
}

bool WorkspaceSet::validWorkspaceId(const QString &id)
{
    return !hasCompositeSeparator(id)
        && workspaceIdPattern().match(id).hasMatch();
}

bool WorkspaceSet::validPaneId(const QString &id)
{
    return !hasCompositeSeparator(id)
        && paneIdPattern().match(id).hasMatch();
}

QString WorkspaceSet::sanitisedName(const QString &raw)
{
    QString out;
    out.reserve(raw.size());
    for (const QChar c : raw) {
        if (c.category() != QChar::Other_Control)
            out.append(c);
    }
    return out.trimmed().left(kMaxNameChars);
}

QString WorkspaceSet::fallbackName(const QList<QString> &taken)
{
    const QSet<QString> used(taken.cbegin(), taken.cend());
    for (int n = 1;; ++n) {
        const QString candidate = numberedName(n);
        if (!used.contains(candidate))
            return candidate;
    }
}

QString WorkspaceSet::nextId(const QString &prefix,
                             const QList<QString> &taken)
{
    const QSet<QString> used(taken.cbegin(), taken.cend());
    for (int n = 1;; ++n) {
        const QString candidate = prefix + QString::number(n);
        if (!used.contains(candidate))
            return candidate;
    }
}

bool WorkspaceSet::normaliseSizes(QList<PaneRecord> &panes)
{
    const qsizetype n = panes.size();
    if (n == 0)
        return false;
    QList<double> values;
    values.reserve(n);
    for (const PaneRecord &pane : panes) {
        if (!std::isfinite(pane.size))
            return false;
        values.append(pane.size > 0.0 ? pane.size : 0.0);
    }
    QList<bool> fixed(n, false);
    for (qsizetype guard = 0; guard <= n; ++guard) {
        double fixedSum = 0.0;
        double maxFree = 0.0;
        qsizetype freeCount = 0;
        for (qsizetype i = 0; i < n; ++i) {
            if (fixed.at(i))
                fixedSum += values.at(i);
            else
                maxFree = qMax(maxFree, values.at(i));
        }
        for (qsizetype i = 0; i < n; ++i) {
            if (!fixed.at(i))
                ++freeCount;
        }
        if (freeCount == 0)
            break;
        const double remaining = 1.0 - fixedSum;
        double weightSum = 0.0;
        if (maxFree > 0.0) {
            for (qsizetype i = 0; i < n; ++i) {
                if (!fixed.at(i))
                    weightSum += values.at(i) / maxFree;
            }
        }
        const auto fraction = [&](qsizetype i) {
            if (maxFree > 0.0 && weightSum > 0.0)
                return (values.at(i) / maxFree) / weightSum;
            return 1.0 / double(freeCount);
        };
        bool changed = false;
        for (qsizetype i = 0; i < n; ++i) {
            if (fixed.at(i))
                continue;
            if (fraction(i) * remaining < kMinPaneSize) {
                values[i] = kMinPaneSize;
                fixed[i] = true;
                changed = true;
            }
        }
        if (changed)
            continue;
        for (qsizetype i = 0; i < n; ++i) {
            if (!fixed.at(i))
                values[i] = fraction(i) * remaining;
        }
        break;
    }
    if (n == 1)
        values[0] = 1.0;
    for (qsizetype i = 0; i < n; ++i)
        panes[i].size = values.at(i);
    return true;
}

int WorkspaceSet::targetIndex(const Workspace &workspace, const QString &room,
                              const QString &thread, int except)
{
    for (qsizetype i = 0; i < workspace.panes.size(); ++i) {
        if (int(i) == except)
            continue;
        const PaneRecord &pane = workspace.panes.at(i);
        if (pane.room != room)
            continue;
        if (thread.isEmpty()) {
            if (pane.thread.isEmpty() || pane.threadPanel)
                return int(i);
        } else if (!pane.thread.isEmpty() && pane.thread == thread) {
            return int(i);
        }
    }
    return -1;
}

WorkspaceSet WorkspaceSet::defaultFor(const QString &lastOpenedRoom)
{
    WorkspaceSet set;
    Workspace workspace;
    workspace.id = QStringLiteral("w1");
    workspace.name = defaultName();
    PaneRecord pane;
    pane.id = QStringLiteral("p1");
    if (validRoomId(lastOpenedRoom))
        pane.room = lastOpenedRoom;
    workspace.panes.append(pane);
    workspace.focus = pane.id;
    set.m_workspaces.append(workspace);
    set.m_active = workspace.id;
    return set;
}

WorkspaceSet::LoadResult WorkspaceSet::fromJson(const QByteArray &json,
                                                const QString &lastOpenedRoom)
{
    LoadResult result;
    const auto fallback = [&](bool newer, bool damaged) {
        result.set = defaultFor(lastOpenedRoom);
        result.usable = false;
        result.newer = newer;
        result.damaged = damaged;
        return result;
    };
    if (json.isEmpty() || json.size() > kMaxJsonBytes)
        return fallback(false, true);

    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        return fallback(false, true);

    const QJsonObject root = doc.object();
    const QJsonValue versionValue = root.value(QStringLiteral("v"));
    if (!versionValue.isDouble())
        return fallback(false, true);
    const double version = versionValue.toDouble();
    if (version > 1.0)
        return fallback(true, false);
    if (version != 1.0)
        return fallback(false, true);

    const QJsonValue workspacesValue = root.value(QStringLiteral("workspaces"));
    if (!workspacesValue.isArray())
        return fallback(false, true);

    const PaneRecord emptyPane = [&] {
        PaneRecord pane;
        pane.id = QStringLiteral("p1");
        if (validRoomId(lastOpenedRoom))
            pane.room = lastOpenedRoom;
        return pane;
    }();

    QList<Workspace> loaded;
    QStringList workspaceIds;
    for (const QJsonValue &value : workspacesValue.toArray()) {
        if (loaded.size() >= kMaxWorkspaces)
            break;
        if (!value.isObject())
            continue;
        const QJsonObject object = value.toObject();
        const QString id = object.value(QStringLiteral("id")).toString();
        const QString rawName = object.value(QStringLiteral("name")).toString();
        const QString rawFocus = object.value(QStringLiteral("focus")).toString();
        if (!validWorkspaceId(id) || workspaceIds.contains(id))
            continue;
        if (hasCompositeSeparator(rawName) || hasCompositeSeparator(rawFocus))
            continue;

        QList<PaneRecord> panes;
        QStringList paneIds;
        QList<QPair<QString, QString>> targets;
        for (const QJsonValue &paneValue :
             object.value(QStringLiteral("panes")).toArray()) {
            if (panes.size() >= kMaxPanes)
                break;
            if (!paneValue.isObject())
                continue;
            const QJsonObject paneObject = paneValue.toObject();
            const QString paneId =
                paneObject.value(QStringLiteral("id")).toString();
            const QString room =
                paneObject.value(QStringLiteral("room")).toString();
            const QString thread =
                paneObject.value(QStringLiteral("thread")).toString();
            bool threadPanel =
                paneObject.value(QStringLiteral("threadPanel")).toBool();
            if (!validPaneId(paneId) || paneIds.contains(paneId))
                continue;
            if (hasCompositeSeparator(room) || hasCompositeSeparator(thread))
                continue;
            if (!room.isEmpty() && !validRoomId(room))
                continue;
            if (!thread.isEmpty() && !validEventId(thread))
                continue;
            if (thread.isEmpty())
                threadPanel = false;
            if (room.isEmpty() && (!thread.isEmpty() || threadPanel))
                continue;

            QList<QPair<QString, QString>> keys;
            if (thread.isEmpty() || threadPanel) {
                keys.append(QPair<QString, QString>(QStringLiteral("r"),
                                                    room));
            }
            if (!thread.isEmpty()) {
                keys.append(QPair<QString, QString>(
                    room, QStringLiteral("t%1").arg(thread)));
            }
            bool duplicate = false;
            for (const auto &key : std::as_const(keys)) {
                if (targets.contains(key)) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate)
                continue;
            for (const auto &key : std::as_const(keys))
                targets.append(key);

            double size = paneObject.value(QStringLiteral("size")).toDouble(0.0);
            if (!std::isfinite(size))
                size = 0.0;
            panes.append({ paneId, room, thread, threadPanel, size });
            paneIds.append(paneId);
        }

        if (panes.isEmpty())
            panes.append(emptyPane);
        normaliseSizes(panes);

        QString focus = rawFocus;
        if (!paneIds.contains(focus))
            focus = panes.first().id;

        Workspace workspace;
        workspace.id = id;
        workspace.name = sanitisedName(rawName);
        workspace.panes = panes;
        workspace.focus = focus;
        loaded.append(workspace);
        workspaceIds.append(id);
    }

    if (loaded.isEmpty())
        return fallback(false, true);

    QList<QString> names;
    for (const Workspace &workspace : std::as_const(loaded)) {
        if (!workspace.name.isEmpty())
            names.append(workspace.name);
    }
    for (Workspace &workspace : loaded) {
        if (!workspace.name.isEmpty())
            continue;
        workspace.name = fallbackName(names);
        names.append(workspace.name);
    }

    QString active = root.value(QStringLiteral("active")).toString();
    if (hasCompositeSeparator(active) || !workspaceIds.contains(active))
        active = loaded.first().id;

    result.set.m_workspaces = loaded;
    result.set.m_active = active;
    result.usable = true;
    return result;
}

QByteArray WorkspaceSet::toJson() const
{
    QJsonArray workspaces;
    for (const Workspace &workspace : m_workspaces) {
        QJsonArray panes;
        for (const PaneRecord &pane : workspace.panes) {
            panes.append(QJsonObject{
                { QStringLiteral("id"), pane.id },
                { QStringLiteral("room"), pane.room },
                { QStringLiteral("thread"), pane.thread },
                { QStringLiteral("threadPanel"), pane.threadPanel },
                { QStringLiteral("size"), pane.size },
            });
        }
        workspaces.append(QJsonObject{
            { QStringLiteral("id"), workspace.id },
            { QStringLiteral("name"), workspace.name },
            { QStringLiteral("focus"), workspace.focus },
            { QStringLiteral("panes"), panes },
        });
    }
    const QJsonObject root{
        { QStringLiteral("v"), 1 },
        { QStringLiteral("active"), m_active },
        { QStringLiteral("workspaces"), workspaces },
    };
    const QByteArray json =
        QJsonDocument(root).toJson(QJsonDocument::Compact);
    return json.size() <= kMaxJsonBytes ? json : QByteArray();
}

int WorkspaceSet::indexOfWorkspace(const QString &id) const
{
    for (qsizetype i = 0; i < m_workspaces.size(); ++i) {
        if (m_workspaces.at(i).id == id)
            return int(i);
    }
    return -1;
}

int WorkspaceSet::activeIndex() const
{
    const int index = indexOfWorkspace(m_active);
    if (index >= 0)
        return index;
    return m_workspaces.isEmpty() ? -1 : 0;
}

const WorkspaceSet::Workspace &WorkspaceSet::activeWorkspace() const
{
    return m_workspaces.at(qMax(0, activeIndex()));
}

WorkspaceSet::Workspace &WorkspaceSet::active()
{
    return m_workspaces[qMax(0, activeIndex())];
}

WorkspaceSet::Workspace *WorkspaceSet::findWorkspace(const QString &id)
{
    const int index = indexOfWorkspace(id);
    return index < 0 ? nullptr : &m_workspaces[index];
}

const WorkspaceSet::Workspace *
WorkspaceSet::findWorkspace(const QString &id) const
{
    const int index = indexOfWorkspace(id);
    return index < 0 ? nullptr : &m_workspaces.at(index);
}

QString WorkspaceSet::create(const QString &name)
{
    if (m_workspaces.size() >= kMaxWorkspaces)
        return {};

    QStringList ids;
    QStringList names;
    for (const Workspace &workspace : std::as_const(m_workspaces)) {
        ids.append(workspace.id);
        names.append(workspace.name);
    }

    const Workspace &source = active();
    const PaneRecord *sourcePane = nullptr;
    for (const PaneRecord &pane : source.panes) {
        if (pane.id == source.focus) {
            sourcePane = &pane;
            break;
        }
    }
    if (!sourcePane && !source.panes.isEmpty())
        sourcePane = &source.panes.first();

    Workspace workspace;
    workspace.id = nextId(QStringLiteral("w"), ids);
    workspace.name = sanitisedName(name);
    if (workspace.name.isEmpty())
        workspace.name = fallbackName(names);
    PaneRecord pane;
    pane.id = QStringLiteral("p1");
    if (sourcePane) {
        pane.room = sourcePane->room;
        if (!sourcePane->threadPanel)
            pane.thread = sourcePane->thread;
    }
    workspace.panes.append(pane);
    workspace.focus = pane.id;

    const int after = qMax(0, activeIndex());
    m_workspaces.insert(after + 1, workspace);
    m_active = workspace.id;
    return workspace.id;
}

bool WorkspaceSet::rename(const QString &id, const QString &name)
{
    Workspace *workspace = findWorkspace(id);
    if (!workspace)
        return false;
    QString next = sanitisedName(name);
    if (next.isEmpty()) {
        QStringList names;
        for (const Workspace &other : std::as_const(m_workspaces)) {
            if (other.id != id)
                names.append(other.name);
        }
        next = fallbackName(names);
    }
    workspace->name = next;
    return true;
}

QString WorkspaceSet::duplicate(const QString &id)
{
    if (m_workspaces.size() >= kMaxWorkspaces)
        return {};
    const int sourceIndex = indexOfWorkspace(id);
    if (sourceIndex < 0)
        return {};
    const Workspace source = m_workspaces.at(sourceIndex);

    QStringList ids;
    QStringList names;
    for (const Workspace &workspace : std::as_const(m_workspaces)) {
        ids.append(workspace.id);
        names.append(workspace.name);
    }

    Workspace copy;
    copy.id = nextId(QStringLiteral("w"), ids);
    QString base = source.name;
    if (base.isEmpty())
        base = fallbackName(names);
    copy.name = sanitisedName(copyName(base));
    if (copy.name.isEmpty())
        copy.name = fallbackName(names);

    QStringList paneIds;
    for (const PaneRecord &pane : source.panes)
        paneIds.append(pane.id);
    QHash<QString, QString> idMap;
    for (const PaneRecord &pane : source.panes) {
        PaneRecord fresh = pane;
        fresh.id = nextId(QStringLiteral("p"), paneIds);
        paneIds.append(fresh.id);
        idMap.insert(pane.id, fresh.id);
        copy.panes.append(fresh);
    }
    if (copy.panes.isEmpty()) {
        PaneRecord pane;
        pane.id = QStringLiteral("p1");
        copy.panes.append(pane);
    }
    normaliseSizes(copy.panes);
    copy.focus = idMap.value(source.focus, copy.panes.first().id);

    m_workspaces.insert(sourceIndex + 1, copy);
    m_active = copy.id;
    return copy.id;
}

bool WorkspaceSet::remove(const QString &id)
{
    const int index = indexOfWorkspace(id);
    if (index < 0 || m_workspaces.size() <= 1)
        return false;
    const bool wasActive =
        m_active == id || indexOfWorkspace(m_active) < 0;
    m_workspaces.removeAt(index);
    if (wasActive) {
        m_active =
            m_workspaces.at(qBound(0, index, int(m_workspaces.size()) - 1)).id;
    }
    return true;
}

bool WorkspaceSet::activate(const QString &id)
{
    if (!findWorkspace(id))
        return false;
    m_active = id;
    return true;
}

QString WorkspaceSet::paneIdForTarget(const QString &room,
                                      const QString &thread) const
{
    if (m_workspaces.isEmpty() || !validRoomId(room))
        return {};
    if (!thread.isEmpty() && !validEventId(thread))
        return {};
    const Workspace &workspace = activeWorkspace();
    const int index = targetIndex(workspace, room, thread);
    return index >= 0 ? workspace.panes.at(index).id : QString();
}

QString WorkspaceSet::openInNewPane(const QString &room, const QString &thread)
{
    if (!validRoomId(room))
        return {};
    if (!thread.isEmpty() && !validEventId(thread))
        return {};

    Workspace &workspace = active();
    const int existing = targetIndex(workspace, room, thread);
    if (existing >= 0) {
        workspace.focus = workspace.panes.at(existing).id;
        return workspace.focus;
    }
    if (workspace.panes.size() >= kMaxPanes)
        return {};

    QStringList ids;
    for (const PaneRecord &pane : std::as_const(workspace.panes))
        ids.append(pane.id);
    int focusIndex = 0;
    for (qsizetype i = 0; i < workspace.panes.size(); ++i) {
        if (workspace.panes.at(i).id == workspace.focus) {
            focusIndex = int(i);
            break;
        }
    }
    if (workspace.panes.isEmpty()) {
        PaneRecord pane;
        pane.id = nextId(QStringLiteral("p"), ids);
        pane.room = room;
        pane.thread = thread;
        workspace.panes.append(pane);
        workspace.focus = pane.id;
        return pane.id;
    }

    PaneRecord pane;
    pane.id = nextId(QStringLiteral("p"), ids);
    pane.room = room;
    pane.thread = thread;
    pane.size = workspace.panes.at(focusIndex).size / 2.0;
    workspace.panes[focusIndex].size = pane.size;
    workspace.panes.insert(focusIndex + 1, pane);
    workspace.focus = pane.id;
    normaliseSizes(workspace.panes);
    return pane.id;
}

QString WorkspaceSet::retarget(const QString &paneId, const QString &room,
                               const QString &thread)
{
    if (!validRoomId(room))
        return {};
    if (!thread.isEmpty() && !validEventId(thread))
        return {};
    Workspace &workspace = active();
    int index = -1;
    for (qsizetype i = 0; i < workspace.panes.size(); ++i) {
        if (workspace.panes.at(i).id == paneId) {
            index = int(i);
            break;
        }
    }
    if (index < 0)
        return {};
    const int existing = targetIndex(workspace, room, thread, index);
    if (existing >= 0) {
        workspace.focus = workspace.panes.at(existing).id;
        return workspace.focus;
    }
    PaneRecord &pane = workspace.panes[index];
    pane.room = room;
    pane.thread = thread;
    pane.threadPanel = false;
    workspace.focus = pane.id;
    return pane.id;
}

bool WorkspaceSet::closePane(const QString &paneId)
{
    Workspace &workspace = active();
    if (workspace.panes.size() <= 1)
        return false;
    int index = -1;
    for (qsizetype i = 0; i < workspace.panes.size(); ++i) {
        if (workspace.panes.at(i).id == paneId) {
            index = int(i);
            break;
        }
    }
    if (index < 0)
        return false;

    const double size = workspace.panes.at(index).size;
    const bool wasFocused = workspace.focus == paneId;
    workspace.panes.removeAt(index);
    const int neighbour =
        qBound(0, index, int(workspace.panes.size()) - 1);
    workspace.panes[neighbour].size += size;
    if (wasFocused)
        workspace.focus = workspace.panes.at(neighbour).id;
    normaliseSizes(workspace.panes);
    return true;
}

bool WorkspaceSet::movePane(const QString &paneId, int delta)
{
    Workspace &workspace = active();
    int index = -1;
    for (qsizetype i = 0; i < workspace.panes.size(); ++i) {
        if (workspace.panes.at(i).id == paneId) {
            index = int(i);
            break;
        }
    }
    if (index < 0)
        return false;
    const int target =
        qBound(0, index + delta, int(workspace.panes.size()) - 1);
    if (target == index)
        return false;
    workspace.panes.move(index, target);
    return true;
}

bool WorkspaceSet::setSizes(const QList<double> &sizes)
{
    Workspace &workspace = active();
    if (sizes.size() != workspace.panes.size())
        return false;
    for (const double size : sizes) {
        if (!std::isfinite(size))
            return false;
    }
    for (qsizetype i = 0; i < sizes.size(); ++i)
        workspace.panes[i].size = sizes.at(i);
    return normaliseSizes(workspace.panes);
}

bool WorkspaceSet::collapseActiveToFocused()
{
    Workspace &workspace = active();
    if (workspace.panes.size() <= 1)
        return false;
    for (int i = 0; i < workspace.panes.size(); ++i) {
        if (workspace.panes.at(i).id == workspace.focus) {
            PaneRecord kept = workspace.panes.at(i);
            kept.size = 1.0;
            workspace.panes = { kept };
            return true;
        }
    }
    return false;
}

bool WorkspaceSet::setFocus(const QString &paneId)
{
    Workspace &workspace = active();
    for (const PaneRecord &pane : std::as_const(workspace.panes)) {
        if (pane.id == paneId) {
            workspace.focus = paneId;
            return true;
        }
    }
    return false;
}

bool WorkspaceSet::setThreadPanel(const QString &paneId, const QString &root,
                                  bool open)
{
    Workspace &workspace = active();
    int index = -1;
    for (qsizetype i = 0; i < workspace.panes.size(); ++i) {
        if (workspace.panes.at(i).id == paneId) {
            index = int(i);
            break;
        }
    }
    if (index < 0)
        return false;
    PaneRecord &pane = workspace.panes[index];
    if (open) {
        if (!validEventId(root) || pane.room.isEmpty())
            return false;
        if (!pane.thread.isEmpty() && !pane.threadPanel)
            return false;
        if (pane.threadPanel && pane.thread == root)
            return true;
        if (targetIndex(workspace, pane.room, root, index) >= 0)
            return false;
        pane.thread = root;
        pane.threadPanel = true;
        return true;
    }
    if (!pane.threadPanel)
        return false;
    if (!root.isEmpty() && pane.thread != root)
        return false;
    pane.thread.clear();
    pane.threadPanel = false;
    return true;
}

}
