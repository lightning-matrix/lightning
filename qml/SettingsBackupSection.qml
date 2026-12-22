import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: backup
    objectName: "settingsBackupSection"
    Layout.fillWidth: true
    spacing: AppTheme.spacing12

    readonly property var sync: (typeof app !== "undefined" && app)
                                ? app.settingsSync : null
    readonly property bool previewHasExtras: (backup.preview.shortcutChanges || 0) > 0
                                             || (backup.preview.themesNew || 0) > 0
    readonly property bool previewHasChanges:
        (backup.preview.changes ? backup.preview.changes.length : 0) > 0 || previewHasExtras
    readonly property bool syncAvailable: !!sync && sync.supported
    readonly property bool previewActiveThemeDropped: !!backup.preview.activeThemeDropped
    property var preview: ({})
    property var profilePreview: ({})
    property string notice: ""
    property bool noticeIsError: false

    function groupLabel(group) {
        switch (group) {
        case "Appearance": return qsTr("Appearance")
        case "Layout": return qsTr("Layout")
        case "Window": return qsTr("Window")
        case "Notifications": return qsTr("Notifications and sounds")
        case "Privacy": return qsTr("Privacy")
        case "Media": return qsTr("Media and previews")
        case "Calls": return qsTr("Calls")
        case "Timeline": return qsTr("Timeline")
        case "Composer": return qsTr("Composer")
        }
        return group
    }
    function valueText(v) {
        if (v === true) return qsTr("on")
        if (v === false) return qsTr("off")
        if (v === undefined || v === null) return qsTr("not set")
        if (Array.isArray(v)) return v.length > 0 ? v.join(", ") : qsTr("none")
        var s = String(v)
        return s.length > 0 ? s : qsTr("none")
    }
    function scopeText(row) {
        var parts = []
        if (row.scope === "account") parts.push(qsTr("synced to your account"))
        else if (row.scope === "device") parts.push(qsTr("this device only"))
        if (row.restarts === true || row.restart === "restart")
            parts.push(qsTr("takes effect after restart"))
        return parts.length > 0 ? " · " + parts.join(" · ") : ""
    }

    component CardTitle: Label {
        color: AppTheme.stormTextSecondary
        font.pixelSize: AppTheme.textBody
        font.weight: AppTheme.weightStrong
    }
    component Hint: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textMeta
    }
    component Card: Pane {
        Layout.fillWidth: true
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
    }

    Card {
        objectName: "settingsFileCard"
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8
            RowLayout {
                spacing: AppTheme.spacing8
                CardTitle {
                    Layout.fillWidth: true
                    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                    text: qsTr("Settings file")
                }
                InfoTip {
                    text: qsTr("Save your preferences to a file, or load them from one. "
                               + "It holds how Lightning looks and behaves: appearance, "
                               + "layout, notifications, sounds, shortcuts and your custom "
                               + "themes. It never holds your sign-in, keys, devices, "
                               + "accounts or where files are kept on this computer.")
                }
            }
            RowLayout {
                spacing: AppTheme.spacing8
                AppButton {
                    storm: true
                    objectName: "exportSettingsButton"
                    text: qsTr("Export settings…")
                    enabled: !!backup.sync
                    onClicked: exportDialog.open()
                }
                AppButton {
                    storm: true
                    objectName: "importSettingsButton"
                    text: qsTr("Import settings…")
                    enabled: !!backup.sync
                    onClicked: importFileDialog.open()
                }
            }
            Label {
                objectName: "settingsFileNotice"
                Layout.fillWidth: true
                visible: backup.notice.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                font.pixelSize: AppTheme.textMeta
                color: backup.noticeIsError ? AppTheme.stormDanger
                                             : AppTheme.stormTextMuted
                text: backup.notice
            }
            AppButton {
                storm: true
                objectName: "undoImportButton"
                size: "sm"
                visible: !!backup.sync && backup.sync.canUndoImport
                text: qsTr("Undo last import")
                onClicked: {
                    backup.noticeIsError = false
                    if (backup.sync.undoLastImport())
                        backup.notice = qsTr("Import undone. Your previous settings "
                                             + "are back.")
                    else {
                        backup.noticeIsError = true
                        backup.notice = qsTr("The import could not be undone.")
                    }
                }
            }
        }
    }

    Card {
        objectName: "deviceProfilesCard"
        visible: !!backup.sync
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8
            RowLayout {
                spacing: AppTheme.spacing8
                CardTitle {
                    Layout.fillWidth: true
                    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                    text: qsTr("Device profiles")
                }
                InfoTip {
                    text: qsTr("Save how this computer shows and sounds as a named "
                               + "profile, then try one before applying it. Profiles "
                               + "stay on this device and never carry your sign-in, "
                               + "keys, devices or privacy choices.")
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                TextField {
                    id: profileNameField
                    objectName: "deviceProfileName"
                    Layout.fillWidth: true
                    placeholderText: qsTr("Profile name")
                    Accessible.name: placeholderText
                }
                AppButton {
                    storm: true
                    objectName: "deviceProfileSave"
                    text: qsTr("Save this device as…")
                    enabled: !!backup.sync && profileNameField.text.trim().length > 0
                    onClicked: {
                        var problem = backup.sync.saveDeviceProfile(
                                          profileNameField.text.trim())
                        backup.noticeIsError = problem.length > 0
                        backup.notice = problem.length > 0
                                         ? problem
                                         : qsTr("Saved this device as “%1”.")
                                           .arg(profileNameField.text.trim())
                        profileCombo.model = backup.sync.deviceProfiles
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                ComboBox {
                    id: profileCombo
                    objectName: "deviceProfileCombo"
                    Layout.fillWidth: true
                    model: backup.sync ? backup.sync.deviceProfiles : []
                    Accessible.name: qsTr("Device profile")
                }
                AppButton {
                    storm: true
                    objectName: "deviceProfilePreviewButton"
                    text: qsTr("Preview…")
                    enabled: !!backup.sync && profileCombo.count > 0
                    onClicked: {
                        var p = backup.sync.previewDeviceProfile(
                                    profileCombo.currentText)
                        if (!p.ok) {
                            backup.profilePreview = ({})
                            backup.noticeIsError = true
                            backup.notice = p.error
                            return
                        }
                        backup.profilePreview = p
                        profilePreviewDialog.open()
                    }
                }
                AppButton {
                    storm: true
                    kind: "danger"
                    objectName: "deviceProfileDeleteButton"
                    text: qsTr("Delete")
                    enabled: !!backup.sync && profileCombo.count > 0
                    onClicked: {
                        var gone = backup.sync.deleteDeviceProfile(
                                       profileCombo.currentText)
                        profileCombo.model = backup.sync.deviceProfiles
                        backup.noticeIsError = !gone
                        backup.notice = gone
                                         ? qsTr("Deleted “%1”.")
                                           .arg(profileCombo.currentText)
                                         : qsTr("That profile no longer exists.")
                    }
                }
            }
            Label {
                Layout.fillWidth: true
                visible: backup.notice.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                font.pixelSize: AppTheme.textMeta
                color: backup.noticeIsError ? AppTheme.stormDanger
                                             : AppTheme.stormTextMuted
                text: backup.notice
            }
        }
    }

    Card {
        objectName: "settingsSyncCard"
        visible: backup.syncAvailable
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8
            RowLayout {
                spacing: AppTheme.spacing8
                CardTitle {
                    Layout.fillWidth: true
                    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                    text: qsTr("Sync across your devices")
                }
                InfoTip {
                    objectName: "settingsSyncInfo"
                    text: qsTr("Keeps the same preferences on every device signed in to "
                               + "this account, and brings them back when you sign in on "
                               + "a new one. They are stored in your account data on your "
                               + "homeserver, which its administrator can read; they hold "
                               + "no keys or passwords. Things that belong to one computer "
                               + "(window size, zoom, volumes, microphone and camera, "
                               + "privacy and security switches, custom themes) stay on "
                               + "that computer.")
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                AppSwitch {
                    id: syncSwitch
                    objectName: "settingsSyncSwitch"
                    checked: !!backup.sync && backup.sync.enabled
                    enabled: !!backup.sync && backup.sync.state !== "busy"
                    // The controller's answer moves `checked`, not the click.
                    onToggled: backup.sync.setSyncEnabled(!backup.sync.enabled)
                    Accessible.name: syncLabel.text
                }
                Label {
                    id: syncLabel
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: qsTr("Sync settings across your devices")
                    TapHandler {
                        onTapped: if (syncSwitch.enabled) {
                            syncSwitch.focusFromPointer()
                            backup.sync.setSyncEnabled(!backup.sync.enabled)
                        }
                    }
                }
            }
            Hint {
                objectName: "settingsSyncHint"
                text: qsTr("Your homeserver's administrator can read synced preferences; no keys or passwords.")
            }
            Label {
                objectName: "settingsSyncStatus"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                font.pixelSize: AppTheme.textMeta
                color: backup.sync && backup.sync.state === "error"
                       ? AppTheme.stormDanger : AppTheme.stormTextMuted
                visible: text.length > 0
                text: {
                    if (!backup.sync) return ""
                    switch (backup.sync.state) {
                    case "checking": return qsTr("Checking your homeserver…")
                    case "busy": return qsTr("Syncing…")
                    case "readOnly":
                        return qsTr("Your account's settings were saved by a newer "
                                    + "Lightning. This version reads what it knows "
                                    + "and writes nothing.")
                    case "error":
                        return qsTr("Settings could not be synced (%1). Trying again "
                                    + "shortly.").arg(backup.sync.error)
                    case "idle":
                        if (backup.sync.pendingCount > 0)
                            return qsTr("%n change(s) waiting to sync.", "",
                                        backup.sync.pendingCount)
                        if (backup.sync.lastSyncedMs > 0)
                            return qsTr("Up to date. Last synced %1.")
                                   .arg(new Date(backup.sync.lastSyncedMs)
                                        .toLocaleString(Qt.locale(AppLocale.name), Locale.ShortFormat))
                        return qsTr("Up to date.")
                    }
                    return ""
                }
            }

            ColumnLayout {
                objectName: "settingsSyncChoice"
                Layout.fillWidth: true
                visible: !!backup.sync && backup.sync.state === "choice"
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: backup.sync
                          ? qsTr("Your account already has synced settings, and %n "
                                 + "setting(s) you chose on this device differ. "
                                 + "Nothing has been changed yet.", "",
                                 backup.sync.choiceDiffering)
                          : ""
                }
                RowLayout {
                    spacing: AppTheme.spacing8
                    AppButton {
                        storm: true
                        kind: "primary"
                        objectName: "settingsSyncAdoptButton"
                        text: qsTr("Use my account's settings")
                        onClicked: backup.sync.chooseAdoptServer()
                    }
                    AppButton {
                        storm: true
                        objectName: "settingsSyncUploadButton"
                        text: qsTr("Upload this device's settings")
                        onClicked: backup.sync.chooseUploadMine()
                    }
                }
            }

            ColumnLayout {
                objectName: "settingsSyncConflicts"
                Layout.fillWidth: true
                readonly property var details: backup.sync
                    ? (backup.sync.conflictDetails || []) : []
                visible: !!backup.sync
                         && (backup.sync.conflicts.length > 0 || details.length > 0)
                spacing: AppTheme.spacing4
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textMeta
                    text: backup.sync && backup.sync.conflicts.length > 0
                          ? qsTr("Changed on another device since you edited them here, "
                                 + "so the newer value was kept: %1.")
                            .arg(backup.sync.conflicts.join(", "))
                          : ""
                }
                Repeater {
                    model: backup.sync ? (backup.sync.conflictDetails || []) : []
                    delegate: ColumnLayout {
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: 2
                        Label {
                            objectName: "settingsSyncConflictRow"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            textFormat: Text.PlainText
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.textMeta
                            text: qsTr("%1 — this device: %2; account: %3; account value saved %4")
                                  .arg(modelData.label)
                                  .arg(modelData.localText)
                                  .arg(modelData.serverText)
                                  .arg(new Date(modelData.serverTs)
                                       .toLocaleString(Qt.locale(AppLocale.name),
                                                       Locale.ShortFormat))
                        }
                        AppButton {
                            objectName: "settingsSyncRestoreConflict"
                            storm: true
                            kind: "secondary"
                            size: "sm"
                            text: qsTr("Use this device's value")
                            onClicked: backup.sync.restoreConflict(modelData.name)
                        }
                    }
                }
                AppButton {
                    storm: true
                    objectName: "settingsSyncConflictsOk"
                    text: qsTr("OK")
                    onClicked: backup.sync.acknowledgeConflicts()
                }
            }

            RowLayout {
                objectName: "settingsSyncRecovery"
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: !!backup.sync && backup.sync.recovering
                Label {
                    objectName: "settingsSyncRecoveryStatus"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    font.pixelSize: AppTheme.textMeta
                    color: backup.sync && backup.sync.state === "recoveryError"
                           ? AppTheme.stormDanger : AppTheme.stormTextMuted
                    text: {
                        if (!backup.sync) return ""
                        return backup.sync.state === "recoveryError"
                            ? qsTr("Could not confirm the leftover settings write was "
                                   + "cleaned up (%1). Retrying shortly.")
                              .arg(backup.sync.error)
                            : qsTr("Cleaning up a settings write that landed after "
                                   + "another device turned sync off…")
                    }
                }
                AppButton {
                    storm: true
                    kind: "secondary"
                    size: "sm"
                    objectName: "settingsSyncRecoveryRetry"
                    visible: !!backup.sync && backup.sync.state === "recoveryError"
                    text: qsTr("Retry")
                    onClicked: backup.sync.retry()
                }
            }

            Label {
                objectName: "settingsSyncRemovalStatus"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                font.pixelSize: AppTheme.textMeta
                color: backup.sync && backup.sync.removal === "failed"
                       ? AppTheme.stormDanger : AppTheme.stormTextMuted
                visible: text.length > 0
                text: {
                    if (!backup.sync) return ""
                    switch (backup.sync.removal) {
                    case "pending":
                        return qsTr("Removing your settings from your homeserver…")
                    case "confirmed":
                        return qsTr("Removed from your homeserver. A device that turns "
                                    + "sync back on will upload its settings again.")
                    case "failed":
                        return qsTr("Could not confirm that your settings were removed "
                                    + "from your homeserver. Try again.")
                    }
                    return ""
                }
            }

            AppButton {
                storm: true
                kind: "danger"
                objectName: "settingsSyncRemoveButton"
                visible: !!backup.sync
                         && (backup.sync.enabled || backup.sync.removal === "failed")
                text: qsTr("Turn off and remove from my homeserver")
                onClicked: removeConfirm.open()
            }
        }
    }

    NativeFileDialog {
        id: exportDialog
        purpose: "settings"
        objectName: "exportSettingsDialog"
        fileMode: "save"
        currentFolder: app.defaultFileDialogFolder()
        currentName: "lightning-settings.json"
        title: qsTr("Export settings")
        nameFilters: [ qsTr("Settings (*.json)"), qsTr("All files (*)") ]
        onAccepted: {
            var problem = app.settingsSync.exportSettings(selectedFile)
            backup.noticeIsError = problem.length > 0
            backup.notice = problem.length > 0
                             ? problem : qsTr("Settings exported.")
        }
    }
    NativeFileDialog {
        id: importFileDialog
        purpose: "settings"
        objectName: "importSettingsDialog"
        fileMode: "open"
        currentFolder: app.defaultFileDialogFolder()
        title: qsTr("Import settings")
        nameFilters: [ qsTr("Settings (*.json)"), qsTr("All files (*)") ]
        onAccepted: {
            var p = app.settingsSync.previewImport(selectedFile)
            if (!p.ok) {
                backup.preview = ({})
                backup.noticeIsError = true
                backup.notice = p.error
                return
            }
            backup.notice = ""
            backup.preview = p
            importPreview.open()
        }
    }

    AppDialog {
        id: importPreview
        objectName: "importSettingsPreview"
        title: qsTr("Import settings")
        parent: Overlay.overlay
        width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)
        onClosed: if (!importApplying) app.settingsSync.cancelImport()
        property bool importApplying: false

        contentItem: ColumnLayout {
            spacing: AppTheme.spacing8
            Label {
                objectName: "importPreviewSummary"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: {
                    var n = backup.preview.changes ? backup.preview.changes.length : 0
                    var extra = (backup.preview.shortcutChanges || 0)
                                + (backup.preview.themesNew || 0)
                    if (n === 0 && extra === 0)
                        return qsTr("This file changes nothing: every setting in it "
                                    + "already has that value.")
                    return qsTr("Importing will change %n setting(s).", "", n)
                }
            }
            Label {
                Layout.fillWidth: true
                visible: !!backup.preview.newerVersion
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("This file was made by a newer Lightning. The settings "
                           + "this version knows are read; the rest are ignored.")
            }
            Label {
                objectName: "importPreviewActiveThemeDropped"
                Layout.fillWidth: true
                visible: backup.previewActiveThemeDropped
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("The active custom theme in this file could not be "
                           + "imported, so your current custom theme stays selected.")
            }
            ListView {
                objectName: "importPreviewList"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(contentHeight, 280)
                clip: true
                model: backup.preview.changes || []
                section.property: "group"
                section.delegate: Label {
                    required property string section
                    width: ListView.view.width
                    topPadding: AppTheme.spacing8
                    text: backup.groupLabel(section)
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightStrong
                }
                delegate: Label {
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textMeta
                    text: qsTr("%1: %2 → %3").arg(modelData.label)
                          .arg(modelData.fromText ? modelData.fromText
                                                  : backup.valueText(modelData.from))
                          .arg(modelData.toText ? modelData.toText
                                                : backup.valueText(modelData.to))
                          + backup.scopeText(modelData)
                }
            }
            Label {
                Layout.fillWidth: true
                visible: backup.previewHasExtras
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textMeta
                text: {
                    var parts = []
                    if ((backup.preview.shortcutChanges || 0) > 0)
                        parts.push(qsTr("%n shortcut(s)", "", backup.preview.shortcutChanges))
                    if ((backup.preview.themesNew || 0) > 0)
                        parts.push(qsTr("%n custom theme(s) added", "", backup.preview.themesNew))
                    return parts.join(", ")
                }
            }
            Label {
                objectName: "importPreviewRejected"
                Layout.fillWidth: true
                visible: !!backup.preview.rejected && backup.preview.rejected.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
                text: {
                    var r = backup.preview.rejected || []
                    var items = []
                    for (var i = 0; i < r.length; ++i)
                        items.push(r[i].label + " (" + r[i].reason + ")")
                    return qsTr("Skipped because the value is not valid: %1.")
                           .arg(items.join(", "))
                }
            }
            Label {
                objectName: "importPreviewShortcutConflicts"
                Layout.fillWidth: true
                visible: !!backup.preview.shortcutConflicts
                         && backup.preview.shortcutConflicts.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
                text: {
                    var rows = backup.preview.shortcutConflicts || []
                    var items = []
                    for (var i = 0; i < rows.length; ++i)
                        items.push(rows[i].label + " (" + rows[i].sequence + "): "
                                   + rows[i].reason)
                    return qsTr("These shortcuts cannot be used: %1.")
                           .arg(items.join(", "))
                }
            }
            Label {
                Layout.fillWidth: true
                visible: (backup.preview.unknownCount || 0) > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("%n entry(ies) this version does not know were ignored.",
                           "", backup.preview.unknownCount || 0)
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: AppTheme.spacing8
                AppButton {
                    storm: true
                    objectName: "importCancelButton"
                    text: qsTr("Cancel")
                    onClicked: importPreview.close()
                }
                AppButton {
                    storm: true
                    kind: "primary"
                    objectName: "importApplyButton"
                    enabled: backup.previewHasChanges
                    text: qsTr("Import")
                    onClicked: {
                        importPreview.importApplying = true
                        var res = app.settingsSync.applyImport()
                        importPreview.importApplying = false
                        backup.noticeIsError = !res.ok
                        if (res.ok) {
                            var msg = qsTr("Imported %n setting(s).", "", res.applied)
                            if (res.shortcutsSkipped > 0)
                                msg += " " + qsTr("%n shortcut(s) could not be used and were skipped.",
                                                  "", res.shortcutsSkipped)
                            backup.notice = msg
                        } else {
                            backup.notice = res.error
                        }
                        importPreview.close()
                    }
                }
            }
        }
    }

    AppDialog {
        id: profilePreviewDialog
        objectName: "deviceProfilePreview"
        title: qsTr("Apply device profile")
        parent: Overlay.overlay
        width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)
        contentItem: ColumnLayout {
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: (backup.profilePreview.changes
                       ? backup.profilePreview.changes.length : 0) === 0
                      ? qsTr("This profile changes nothing.")
                      : qsTr("Applying “%1” will change %n setting(s) on this device.",
                             "", backup.profilePreview.changes.length)
                        .arg(backup.profilePreview.name || "")
            }
            ListView {
                objectName: "deviceProfilePreviewList"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(contentHeight, 260)
                clip: true
                model: backup.profilePreview.changes || []
                delegate: Label {
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textMeta
                    text: qsTr("%1: %2 → %3").arg(modelData.label)
                          .arg(modelData.fromText ? modelData.fromText
                                                  : backup.valueText(modelData.from))
                          .arg(modelData.toText ? modelData.toText
                                                : backup.valueText(modelData.to))
                          + (modelData.restart === "restart"
                             ? qsTr(" · takes effect after restart") : "")
                }
            }
            Label {
                Layout.fillWidth: true
                visible: !!backup.profilePreview.unsupported
                         && backup.profilePreview.unsupported.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("%n entry(ies) were left out: they are not a "
                           + "device setting or would loosen privacy.",
                           "", (backup.profilePreview.unsupported || []).length)
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: AppTheme.spacing8
                AppButton {
                    storm: true
                    objectName: "deviceProfileCancelButton"
                    text: qsTr("Cancel")
                    onClicked: profilePreviewDialog.close()
                }
                AppButton {
                    storm: true
                    kind: "primary"
                    objectName: "deviceProfileApplyButton"
                    text: qsTr("Apply profile")
                    onClicked: {
                        var res = backup.sync.applyDeviceProfile(
                                      backup.profilePreview.name || "")
                        backup.noticeIsError = !res.ok
                        if (res.ok) {
                            var msg = qsTr("Applied %n setting(s).", "", res.applied)
                            if (res.unsupported > 0)
                                msg += " " + qsTr("%n entry(ies) were left out.",
                                                  "", res.unsupported)
                            backup.notice = msg
                        } else {
                            backup.notice = res.error
                        }
                        profilePreviewDialog.close()
                    }
                }
            }
        }
    }

    AppDialog {
        id: removeConfirm
        objectName: "settingsSyncRemoveConfirm"
        title: qsTr("Remove synced settings?")
        parent: Overlay.overlay
        width: Math.min(480, parent ? parent.width - AppTheme.spacing24 * 2 : 480)
        contentItem: ColumnLayout {
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: qsTr("This turns settings sync off for every device on this "
                           + "account and empties the copy on your homeserver. "
                           + "Every device keeps the settings it has now.")
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                spacing: AppTheme.spacing8
                AppButton {
                    storm: true
                    text: qsTr("Cancel")
                    onClicked: removeConfirm.close()
                }
                AppButton {
                    storm: true
                    kind: "dangerPrimary"
                    objectName: "settingsSyncRemoveConfirmButton"
                    text: qsTr("Turn off and remove")
                    onClicked: {
                        backup.sync.removeFromServer()
                        removeConfirm.close()
                    }
                }
            }
        }
    }
}
