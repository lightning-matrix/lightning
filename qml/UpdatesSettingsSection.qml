import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "updatesSettingsSection"

    Layout.fillWidth: true
    spacing: AppTheme.settingsRowGap

    readonly property var um: (typeof app !== "undefined" && app)
                               ? app.updateManager : null
    readonly property bool packageManaged:
        root.um ? (root.um.packageManaged === true) : false
    readonly property bool canInstallAutomatically:
        root.um ? (root.um.canInstallAutomatically === true) : false
    readonly property bool downloadAvailable:
        root.um ? (root.um.downloadAvailable === true) : false
    readonly property string installType: root.um ? root.um.installType : ""
    readonly property bool isDevOrUnknown:
        root.installType === "development" || root.installType === "unknown"
    readonly property bool everChecked:
        !!(root.um && root.um.lastCheckTime
           && !isNaN(root.um.lastCheckTime.getTime()))

    property bool failureDismissed: false
    property string managedHelpCommand: ""
    property string managedHelpExplanation: ""
    property bool managedHelpRevealed: false
    property bool managedHelpCopied: false
    property string installRefusedReason: ""
    Connections {
        target: root.um
        function onStateChanged() {
            if (root.um.state === UpdateManager.Failed)
                root.failureDismissed = false
        }
        function onManagedUpdateHelpRequested(command, explanation) {
            root.managedHelpCommand = command
            root.managedHelpExplanation = explanation
            root.managedHelpRevealed = true
        }
        function onInstallRefused(reason) {
            root.installRefusedReason = reason
        }
    }
    TextEdit {
        id: managedCommandClipboard
        visible: false
        width: 0
        height: 0
    }
    Timer {
        id: managedHelpCopiedTimer
        interval: 1500
        onTriggered: root.managedHelpCopied = false
    }

    function formatBytes(n) {
        if (!n || n <= 0) return "0 B"
        if (n < 1024) return n + " B"
        if (n < 1024 * 1024) return Math.round(n / 1024) + " KB"
        return Number(n / (1024 * 1024)).toLocaleString(Qt.locale(AppLocale.name), "f", 1) + " MB"
    }

    RowLayout {
        Layout.bottomMargin: AppTheme.settingsTitleGap
        spacing: AppTheme.spacing8
        SettingsHeading {
            level: 1
            text: qsTr("Updates")
        }
        InfoTip {
            text: qsTr("Check for and install new Lightning releases. Every "
                       + "download is verified against a signed manifest "
                       + "before it is ever installed.")
        }
    }

    SettingsCard {
        separated: false
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap
            SettingsHeading {
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                text: qsTr("This installation")
            }
            Label {
                objectName: "updateCurrentVersionLabel"
                color: AppTheme.stormText
                text: qsTr("Version %1")
                      .arg(root.um ? root.um.currentVersion : "")
            }
            Label {
                objectName: "updateInstallTypeLabel"
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("Installation type: %1")
                      .arg(root.um ? root.um.installTypeLabel : "")
            }
            Label {
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("Update channel: Stable")
            }
        }
    }

    SettingsCard {
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap
            RowLayout {
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                spacing: AppTheme.spacing8
                SettingsHeading {
                    text: qsTr("Automatic checks")
                }
                InfoTip {
                    objectName: "updateAutomaticChecksInfo"
                    text: qsTr("On by default; turn it off here at any time. Lightning periodically checks our release server for a newer version. The request never includes any account, device, or Matrix information, and creates no tracking identifier; Lightning sends only its own version number.")
                }
            }
            SettingsSwitchRow {
                switchName: "updateAutomaticChecksSwitch"
                text: qsTr("Automatically check for updates")
                checked: root.um ? root.um.automaticChecksEnabled : false
                onToggled: {
                    if (root.um)
                        root.um.automaticChecksEnabled =
                            !root.um.automaticChecksEnabled
                }
            }
            SettingsHint {
                objectName: "updateAutomaticChecksCaption"
                text: qsTr("On by default; turn it off here. A check never includes any account, device, or Matrix data.")
            }
            SettingsHint {
                objectName: "updateLastCheckedLabel"
                visible: root.everChecked
                text: qsTr("Last checked: %1").arg(
                    root.everChecked
                        ? Qt.locale(AppLocale.name).toString(root.um.lastCheckTime,
                                            "d MMM yyyy hh:mm")
                        : "")
            }
            SettingsButton {
                objectName: "updateCheckNowButton"
                text: root.um && root.um.state === UpdateManager.Checking
                      ? qsTr("Checking…") : qsTr("Check for updates")
                enabled: root.um
                         && root.um.state !== UpdateManager.Checking
                         && root.um.state !== UpdateManager.Downloading
                onClicked: if (root.um) root.um.checkForUpdates()
            }
            SettingsHint {
                objectName: "updateDevBuildNotice"
                visible: root.isDevOrUnknown
                text: qsTr("Automatic installation is disabled for this build; a check may still report a newer version.")
            }
        }
    }

    SettingsCard {
        objectName: "updateStatusCard"
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap

            SettingsHeading {
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                text: qsTr("Status")
            }

            SettingsHint {
                objectName: "updateStatusDetailLabel"
                visible: root.um && root.um.statusDetail
                         && root.um.statusDetail.length > 0
                         && root.um.statusDetail !== root.um.handoffSummary
                text: root.um ? root.um.statusDetail : ""
            }

            RowLayout {
                objectName: "updateInstallRefusedBlock"
                visible: root.installRefusedReason.length > 0
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                SettingsHint {
                    color: AppTheme.stormDanger
                    text: root.installRefusedReason
                }
                SettingsButton {
                    objectName: "updateInstallRefusedDismissButton"
                    text: qsTr("Dismiss")
                    onClicked: root.installRefusedReason = ""
                }
            }

            Label {
                objectName: "updateIdleLabel"
                visible: root.um && root.um.state === UpdateManager.Idle
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                lineHeight: AppTheme.lineHeightCompact
                lineHeightMode: Text.ProportionalHeight
                color: AppTheme.stormTextMuted
                //: Shown under Status when no update check has run since the
                //: application started, but one has run before -- the date is
                //: on the "Last checked" row above.
                text: root.everChecked
                      ? qsTr("No check has run since Lightning started.")
                      : qsTr("Updates haven't been checked yet.")
            }

            RowLayout {
                objectName: "updateCheckingBlock"
                visible: root.um && root.um.state === UpdateManager.Checking
                spacing: AppTheme.spacing8
                AppProgressBar {
                    indeterminate: true
                    Layout.preferredWidth: 120
                }
                Label {
                    color: AppTheme.stormTextSecondary
                    text: qsTr("Checking for updates…")
                }
            }

            Label {
                objectName: "updateUpToDateLabel"
                visible: root.um && root.um.state === UpdateManager.UpToDate
                color: AppTheme.stormSuccess
                font.weight: AppTheme.weightStrong
                text: qsTr("Lightning is up to date.")
            }

            ColumnLayout {
                id: availableBlock
                objectName: "updateAvailableBlock"
                visible: root.um && root.um.state === UpdateManager.UpdateAvailable
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap

                Label {
                    objectName: "updateAvailableVersionLabel"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                    color: AppTheme.stormText
                    font.weight: AppTheme.weightStrong
                    text: qsTr("Lightning %1 is available (you have %2).")
                          .arg(root.um ? root.um.latestVersion : "")
                          .arg(root.um ? root.um.currentVersion : "")
                }
                Label {
                    visible: root.um && root.um.totalBytes > 0
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: qsTr("Download size: %1")
                          .arg(root.formatBytes(
                              root.um ? root.um.totalBytes : 0))
                }
                SettingsHint {
                    text: qsTr("Update method: %1")
                          .arg(root.um ? root.um.installTypeLabel : "")
                }

                ColumnLayout {
                    objectName: "updateManagedBlock"
                    visible: root.packageManaged
                    Layout.fillWidth: true
                    spacing: AppTheme.settingsRowGap
                    Label {
                        objectName: "updateManagedMessage"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightCompact
                        lineHeightMode: Text.ProportionalHeight
                        color: AppTheme.stormTextSecondary
                        text: root.installType === "linux-flatpak"
                            ? qsTr("Updates for this installation are managed by Flatpak.")
                            : root.installType === "linux-snap"
                                ? qsTr("Updates for this installation are managed by Snap.")
                                : root.installType === "linux-rpm-repo" && root.um
                                      && root.um.packageManagerName === "zypper"
                                    ? qsTr("Updates for this installation are managed by zypper.")
                                    : root.installType === "linux-rpm-repo"
                                        ? qsTr("Updates for this installation are managed by dnf.")
                                        : ""
                    }
                    SettingsButton {
                        objectName: "updateManagedHelpButton"
                        text: qsTr("Get update instructions")
                        onClicked: if (root.um) root.um.openManagedUpdateHelp()
                    }
                    ColumnLayout {
                        objectName: "updateManagedCommandBlock"
                        visible: root.managedHelpRevealed
                                 && root.managedHelpCommand.length > 0
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing4
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: AppTheme.spacing8
                            Label {
                                objectName: "updateManagedCommandText"
                                Layout.fillWidth: true
                                wrapMode: Text.WrapAnywhere
                                textFormat: Text.PlainText
                                color: AppTheme.stormText
                                font.family: AppTheme.monoFont
                                font.pixelSize: AppTheme.settingsHintSize
                                text: root.managedHelpCommand
                            }
                            SettingsButton {
                                objectName: "updateManagedCopyCommandButton"
                                text: root.managedHelpCopied
                                      ? qsTr("Copied") : qsTr("Copy")
                                onClicked: {
                                    managedCommandClipboard.text =
                                        root.managedHelpCommand
                                    managedCommandClipboard.selectAll()
                                    managedCommandClipboard.copy()
                                    if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function") app.noteClipboardCopy()
                                    managedCommandClipboard.text = ""
                                    root.managedHelpCopied = true
                                    managedHelpCopiedTimer.restart()
                                }
                            }
                        }
                    }
                }

                RowLayout {
                    objectName: "updateActionsRow"
                    visible: !root.packageManaged && root.canInstallAutomatically
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    SettingsButton {
                        kind: "primary"
                        objectName: "updateNowButton"
                        visible: root.downloadAvailable
                        text: qsTr("Update now")
                        onClicked: if (root.um) root.um.downloadUpdate()
                    }
                    SettingsButton {
                        kind: "primary"
                        objectName: "updateReleasePageButton"
                        visible: !root.packageManaged && !root.downloadAvailable
                                 && root.um && root.um.releaseNotesUrl.toString().length > 0
                        text: qsTr("Open release page")
                        onClicked: Qt.openUrlExternally(root.um.releaseNotesUrl)
                    }
                    SettingsButton {
                        objectName: "updateLaterButton"
                        text: qsTr("Later")
                        onClicked: if (root.um) root.um.dismissVersion()
                    }
                }
            }

            ColumnLayout {
                objectName: "updateDownloadingBlock"
                visible: root.um && root.um.state === UpdateManager.Downloading
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap
                Label {
                    color: AppTheme.stormTextSecondary
                    text: qsTr("Downloading update…")
                }
                AppProgressBar {
                    objectName: "updateDownloadProgressBar"
                    Layout.fillWidth: true
                    from: 0
                    to: 1
                    value: root.um ? root.um.downloadProgress : 0
                }
                Label {
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: root.um && root.um.totalBytes > 0
                        ? qsTr("%1 of %2")
                            .arg(root.formatBytes(root.um.downloadedBytes))
                            .arg(root.formatBytes(root.um.totalBytes))
                        : root.formatBytes(root.um ? root.um.downloadedBytes : 0)
                }
                SettingsButton {
                    objectName: "updateCancelDownloadButton"
                    text: qsTr("Cancel")
                    onClicked: if (root.um) root.um.cancelDownload()
                }
            }

            RowLayout {
                objectName: "updateVerifyingBlock"
                visible: root.um && root.um.state === UpdateManager.Verifying
                spacing: AppTheme.spacing8
                AppProgressBar {
                    indeterminate: true
                    Layout.preferredWidth: 120
                }
                Label {
                    color: AppTheme.stormTextSecondary
                    text: qsTr("Verifying download…")
                }
            }

            // Ready to install. installAndRestart()/installUpdate() are only
            // valid here (startInstall guards on ReadyToInstall) and are only
            // called from here. installAndRestart() also requests quit so the
            // updater helper can finish; installUpdate() applies on the user's
            // own next quit.
            ColumnLayout {
                objectName: "updateReadyToInstallBlock"
                visible: root.um && root.um.state === UpdateManager.ReadyToInstall
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                    color: AppTheme.stormTextSecondary
                    text: qsTr("Update %1 downloaded and verified.")
                          .arg(root.um ? root.um.latestVersion : "")
                }
                RowLayout {
                    objectName: "updateReadyToInstallActionsRow"
                    visible: root.canInstallAutomatically
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    SettingsButton {
                        kind: "primary"
                        objectName: "updateInstallAndRestartButton"
                        text: qsTr("Install and restart")
                        onClicked: if (root.um) root.um.installAndRestart()
                    }
                    SettingsButton {
                        objectName: "updateInstallButton"
                        text: qsTr("Install without restarting")
                        onClicked: if (root.um) root.um.installUpdate()
                    }
                }
            }

            RowLayout {
                objectName: "updateInstallingBlock"
                visible: root.um && root.um.state === UpdateManager.Installing
                spacing: AppTheme.spacing8
                AppProgressBar {
                    indeterminate: true
                    Layout.preferredWidth: 120
                }
                Label {
                    color: AppTheme.stormTextSecondary
                    text: qsTr("Installing…")
                }
            }

            ColumnLayout {
                objectName: "updateRestartRequiredBlock"
                visible: root.um && root.um.state === UpdateManager.RestartRequired
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                    color: AppTheme.stormText
                    font.weight: AppTheme.weightStrong
                    text: qsTr("Lightning %1 is ready to install.")
                          .arg(root.um ? root.um.latestVersion : "")
                }
                SettingsHint {
                    text: root.um ? root.um.handoffSummary : ""
                }
            }

            ColumnLayout {
                objectName: "updateLastResultBlock"
                visible: root.um
                         && root.um.lastUpdateResult !== UpdateManager.NoResult
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap
                Label {
                    objectName: "updateLastResultLabel"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                    textFormat: Text.PlainText
                    color: root.um
                           && root.um.lastUpdateResult === UpdateManager.InstallFailed
                           ? AppTheme.stormDanger : AppTheme.stormText
                    text: {
                        if (!root.um)
                            return ""
                        if (root.um.lastUpdateResult !== UpdateManager.InstallFailed)
                            return qsTr("The last update was installed successfully.")
                        // Called on the instance: a Q_INVOKABLE static on an
                        // uncreatable non-singleton is not reliably reachable
                        // through the type name.
                        var explained = root.um.explainInstallError(
                            root.um.lastUpdateError, root.um.lastUpdateBackupPath)
                        return explained.length > 0
                            ? explained
                            : qsTr("The last update could not be installed, and "
                                   + "nothing was changed.")
                    }
                }
                SettingsHint {
                    objectName: "updateLastResultCode"
                    visible: root.um
                             && root.um.lastUpdateResult === UpdateManager.InstallFailed
                             && root.um.lastUpdateError.length > 0
                    text: qsTr("Code: %1").arg(root.um ? root.um.lastUpdateError : "")
                }
                SettingsButton {
                    objectName: "updateLastResultDismissButton"
                    text: qsTr("Dismiss")
                    Accessible.name: text
                    onClicked: if (root.um) root.um.clearLastUpdateResult()
                }
            }

            SettingsHint {
                objectName: "updateFailureDismissedNote"
                visible: root.um && root.um.state === UpdateManager.Failed
                         && root.failureDismissed
                text: qsTr("The last check failed. Use Check for updates to try again.")
            }

            ColumnLayout {
                objectName: "updateFailedBlock"
                visible: root.um && root.um.state === UpdateManager.Failed
                         && !root.failureDismissed
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap
                Label {
                    objectName: "updateErrorMessageLabel"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                    color: AppTheme.stormDanger
                    font.weight: AppTheme.weightStrong
                    textFormat: Text.PlainText
                    text: root.um ? root.um.errorMessage : ""
                }
                SettingsHint {
                    text: qsTr("Updates that fail verification are never installed; this cannot be bypassed.")
                }
                RowLayout {
                    spacing: AppTheme.spacing8
                    SettingsButton {
                        objectName: "updateRetryButton"
                        text: qsTr("Retry")
                        onClicked: if (root.um) root.um.checkForUpdates()
                    }
                    SettingsButton {
                        objectName: "updateDismissFailureButton"
                        text: qsTr("Dismiss")
                        onClicked: root.failureDismissed = true
                    }
                }
            }
        }
    }
}
