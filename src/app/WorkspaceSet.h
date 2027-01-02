#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

namespace lightning {

// Persistent pane layout for one account. Pure state, including the
// accounts/<slug>/workspaces JSON, so it is testable without Qt GUI.
class WorkspaceSet
{
public:
    static constexpr int kMaxPanes = 4;
    static constexpr int kMaxWorkspaces = 12;
    static constexpr int kMaxNameChars = 64;
    static constexpr int kMaxJsonBytes = 32 * 1024;
    static constexpr double kMinPaneSize = 0.15;

    struct PaneRecord {
        QString id;
        QString room;
        QString thread;
        bool threadPanel = false;
        double size = 1.0;
        bool operator==(const PaneRecord &) const = default;
    };

    struct Workspace {
        QString id;
        QString name;
        QList<PaneRecord> panes;
        QString focus;
        bool operator==(const Workspace &) const = default;
    };

    struct LoadResult;

    static WorkspaceSet defaultFor(const QString &lastOpenedRoom);
    static LoadResult fromJson(const QByteArray &json,
                               const QString &lastOpenedRoom);
    QByteArray toJson() const;

    static bool validRoomId(const QString &room);
    static bool validEventId(const QString &eventId);
    static bool validWorkspaceId(const QString &id);
    static bool validPaneId(const QString &id);

    const QList<Workspace> &workspaces() const { return m_workspaces; }
    QString activeId() const { return m_active; }
    int activeIndex() const;
    const Workspace &activeWorkspace() const;
    int indexOfWorkspace(const QString &id) const;

    QString create(const QString &name = {});
    bool rename(const QString &id, const QString &name);
    QString duplicate(const QString &id);
    bool remove(const QString &id);
    bool activate(const QString &id);

    QString openInNewPane(const QString &room, const QString &thread = {});
    QString paneIdForTarget(const QString &room,
                            const QString &thread = {}) const;
    QString retarget(const QString &paneId, const QString &room,
                     const QString &thread = {});
    bool closePane(const QString &paneId);
    bool movePane(const QString &paneId, int delta);
    bool setSizes(const QList<double> &sizes);
    bool setFocus(const QString &paneId);
    bool setThreadPanel(const QString &paneId, const QString &root, bool open);
    // Keep only the focused pane of the active workspace (room tabs own
    // multi-room navigation, so panes stay single while they are on).
    bool collapseActiveToFocused();

    bool operator==(const WorkspaceSet &) const = default;

private:
    static QString sanitisedName(const QString &raw);
    static QString fallbackName(const QList<QString> &taken);
    static QString nextId(const QString &prefix, const QList<QString> &taken);
    static bool normaliseSizes(QList<PaneRecord> &panes);
    static int targetIndex(const Workspace &workspace, const QString &room,
                           const QString &thread, int except = -1);

    Workspace *findWorkspace(const QString &id);
    const Workspace *findWorkspace(const QString &id) const;
    Workspace &active();

    QList<Workspace> m_workspaces;
    QString m_active;
};

struct WorkspaceSet::LoadResult {
    WorkspaceSet set;
    bool usable = false;
    bool newer = false;
    bool damaged = false;
};

}
