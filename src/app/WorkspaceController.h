#pragma once

#include "app/WorkspaceSet.h"

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>

using lightning::WorkspaceSet;

class PaneManager;
class SettingsManager;

// The active account's persistent pane layout plus the actions that edit it.
// Every edit is applied to PaneManager and saved once, debounced.
class WorkspaceController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("WorkspaceController is exposed via app.workspaces")
    Q_PROPERTY(QVariantList workspaces READ workspaces NOTIFY workspacesChanged)
    Q_PROPERTY(QString activeWorkspaceId READ activeWorkspaceId
                   NOTIFY workspacesChanged)
    Q_PROPERTY(bool canOpenPane READ canOpenPane NOTIFY canOpenPaneChanged)
    Q_PROPERTY(QString paneLimitReason READ paneLimitReason
                   NOTIFY canOpenPaneChanged)
    Q_PROPERTY(bool canOpenCurrentRoomInNewPane
                   READ canOpenCurrentRoomInNewPane
                   NOTIFY openCurrentRoomInNewPaneChanged)
    Q_PROPERTY(QString openCurrentRoomInNewPaneReason
                   READ openCurrentRoomInNewPaneReason
                   NOTIFY openCurrentRoomInNewPaneChanged)

public:
    explicit WorkspaceController(PaneManager *panes, SettingsManager *settings,
                                 QObject *parent = nullptr);

    void setLifecycleGenerationProvider(std::function<quint64()> provider);
    void loadForAccount(const QString &userId, bool seedLastRoom = true);
    void collapseActiveToFocused();
    void clearForAccountSwitch();
    void flushNow();

    QVariantList workspaces() const;
    QString activeWorkspaceId() const;
    bool canOpenPane() const;
    QString paneLimitReason() const;
    bool canOpenCurrentRoomInNewPane() const;
    QString openCurrentRoomInNewPaneReason() const;
    Q_INVOKABLE bool canOpenInNewPane(const QString &room,
                                      const QString &threadRoot = {}) const;
    Q_INVOKABLE QString openInNewPaneReason(
        const QString &room, const QString &threadRoot = {}) const;
    QString focusedRoom() const;
    bool isWritable() const { return m_writable; }

    Q_INVOKABLE QString createWorkspace(const QString &name = {});
    Q_INVOKABLE bool renameWorkspace(const QString &id, const QString &name);
    Q_INVOKABLE QString duplicateWorkspace(const QString &id);
    Q_INVOKABLE bool deleteWorkspace(const QString &id);
    Q_INVOKABLE bool switchWorkspace(const QString &id);
    Q_INVOKABLE void openInNewPane(const QString &room, const QString &threadRoot = {});
    Q_INVOKABLE bool closePane(const QString &paneId);
    Q_INVOKABLE bool movePane(const QString &paneId, int delta);
    Q_INVOKABLE void setPaneSizes(const QVariantList &sizes);
    Q_INVOKABLE bool replacePaneTarget(const QString &paneId, const QString &room,
                                       const QString &threadRoot = {});
    Q_INVOKABLE bool setThreadPanel(const QString &paneId, const QString &root,
                                    bool open);

    void retargetFocused(const QString &room);

Q_SIGNALS:
    void workspacesChanged();
    void canOpenPaneChanged();
    void openCurrentRoomInNewPaneChanged();
    void conversationOpened();

private:
    void applyActive();
    void scheduleApply();
    void afterMutation(bool defer);
    void refreshOpenCurrentRoomState();
    void markDirty();
    void saveNow();
    quint64 generation() const;

    PaneManager *m_panes = nullptr;
    SettingsManager *m_settings = nullptr;
    std::function<quint64()> m_generationProvider;
    WorkspaceSet m_set;
    QString m_userId;
    bool m_writable = false;
    bool m_applying = false;
    bool m_canOpen = false;
    bool m_canOpenCurrent = false;
    QString m_openCurrentReason;
    QTimer m_saveTimer;
};
