import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "recoveryBundleDialog"
    parent: Overlay.overlay
    width: Math.min(620, parent ? parent.width - AppTheme.spacing24 * 2 : 620)
    height: Math.min(implicitHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2
                            : implicitHeight)
    title: root.mode === "export" ? qsTr("Back up this account")
                                  : qsTr("Restore recovery bundle")
    standardButtons: (root.mode === "export" ? root.bundle && root.bundle.busy
                                              : root.restore && root.restore.busy)
                     ? Dialog.NoButton : Dialog.Close

    property string mode: "export"
    property var bundle: (typeof app !== "undefined" && app && app.recoveryBundleExport)
                         ? app.recoveryBundleExport : null
    property var restore: (typeof app !== "undefined" && app && app.portableBackup)
                          ? app.portableBackup : null
    property var rooms: (typeof app !== "undefined" && app && app.allRooms)
                        ? app.allRooms : null

    property bool allRooms: true
    property var selectedRooms: []
    property bool includeSettings: true
    property bool previewShown: false
    property bool replaceConsent: false
    // Kept only until the export settles, so Replace consent needs no retyping.
    property string stagedPassphrase: ""
    property url target
    property string fileError: ""
    property bool restorePreviewReady: false
    property bool restoreRoomKeys: true
    property bool restorePortableSettings: true
    property string chosenFileName: ""
    property url restorePath: ""

    onRestorePathChanged: {
        if (restorePath.toString().length > 0)
            chooseRestoreFile(restorePath)
    }
    onTargetChanged: {
        root.replaceConsent = false
        root.previewShown = false
        root.stagedPassphrase = ""
    }

    readonly property bool selectedEmpty: !allRooms && selectedRooms.length === 0
    readonly property string problem: bundle
        ? bundle.localProblem(passphraseField.text, confirmField.text) : "unavailable"
    readonly property bool passphraseReady: problem.length === 0
    readonly property bool targetReady: target.toString().length > 0
    readonly property bool needsReplace: bundle !== null
                                         && bundle.state === "needs_overwrite"
    readonly property bool exportReady: bundle !== null && bundle.available
                                        && !bundle.busy && targetReady
                                        && previewShown && passphraseReady
                                        && !selectedEmpty
    readonly property bool replaceReady: needsReplace && bundle !== null
                                         && bundle.available && !bundle.busy
                                         && targetReady && previewShown
                                         && !selectedEmpty
                                         && (passphraseReady
                                             || stagedPassphrase.length > 0)
    readonly property bool canRestore: restore !== null && restore.previewReady
                                        && (restoreRoomKeys || restorePortableSettings)
                                        && (restoreRoomKeys
                                            ? restorePassphrase.text.length > 0 : true)

    function settingValue(v) {
        if (v === true) return qsTr("on")
        if (v === false) return qsTr("off")
        if (v === undefined || v === null) return qsTr("not set")
        if (Array.isArray(v)) return v.length > 0 ? v.join(", ") : qsTr("none")
        var text = String(v)
        return text.length > 0 ? text : qsTr("none")
    }

    function wipe() {
        passphraseField.text = ""
        confirmField.text = ""
        restorePassphrase.text = ""
        stagedPassphrase = ""
    }

    function clearStagedIfSettled() {
        if (!bundle)
            return
        var s = bundle.state
        if (s !== "exporting" && s !== "writing"
            && s !== "needs_overwrite" && s !== "cancelling")
            stagedPassphrase = ""
    }

    function resetDialog() {
        saveDialog.discardSelection()
        openDialog.discardSelection()
        allRooms = true
        selectedRooms = []
        includeSettings = true
        previewShown = false
        replaceConsent = false
        target = ""
        fileError = ""
        restorePreviewReady = false
        restoreRoomKeys = true
        restorePortableSettings = true
        chosenFileName = ""
        wipe()
    }

    function openExport() {
        resetDialog()
        if (bundle)
            bundle.clear()
        mode = "export"
        open()
    }

    function openRestore() {
        resetDialog()
        if (restore)
            restore.clear()
        mode = "restore"
        open()
    }

    function isChosen(roomId) {
        for (var i = 0; i < selectedRooms.length; ++i) {
            if (selectedRooms[i].roomId === roomId)
                return true
        }
        return false
    }

    function toggleRoom(roomId, name) {
        var next = []
        var found = false
        for (var i = 0; i < selectedRooms.length; ++i) {
            if (selectedRooms[i].roomId === roomId) {
                found = true
                continue
            }
            next.push(selectedRooms[i])
        }
        if (!found)
            next.push({ roomId: roomId, name: name })
        selectedRooms = next
    }

    function selectedRoomIds() {
        var ids = []
        for (var i = 0; i < selectedRooms.length; ++i)
            ids.push(selectedRooms[i].roomId)
        return ids
    }

    function showPreview() {
        if (!bundle || previewShown)
            return
        if (selectedEmpty) {
            fileError = qsTr("Choose at least one room. An empty selection does "
                             + "not export everything.")
            return
        }
        fileError = ""
        previewShown = true
    }

    function startWithPassphrase(pass, confirmation, consent) {
        var started = bundle.start(target, pass, confirmation,
                                   allRooms ? "all" : "selected",
                                   selectedRoomIds(), includeSettings, consent)
        replaceConsent = false
        wipe()
        stagedPassphrase = started === false ? "" : pass
        return started
    }

    function startExport() {
        if (!exportReady)
            return
        startWithPassphrase(passphraseField.text, confirmField.text,
                            replaceConsent)
    }

    function replaceExisting() {
        if (!needsReplace || !bundle || bundle.busy)
            return
        if (exportReady) {
            replaceConsent = true
            startExport()
            return
        }
        if (!previewShown || !targetReady || selectedEmpty
            || !bundle.available || stagedPassphrase.length === 0)
            return
        startWithPassphrase(stagedPassphrase, stagedPassphrase, true)
    }

    function chooseRestoreFile(url) {
        chosenFileName = url.toString().split('/').pop()
        fileError = ""
        restorePreviewReady = false
        if (!restore)
            return
        if (!restore.preview(url)) {
            fileError = restore.message
            return
        }
        restorePreviewReady = true
        restorePortableSettings = !!restore.bundleHasSettings
    }

    function startRestore() {
        if (!canRestore)
            return
        restore.confirm(restorePassphrase.text, restoreRoomKeys,
                        restorePortableSettings && restore.bundleHasSettings)
        wipe()
    }

    onAboutToHide: {
        saveDialog.discardSelection()
        openDialog.discardSelection()
    }

    onClosed: {
        wipe()
        fileError = ""
        if (bundle && bundle.busy)
            bundle.cancel()
    }

    Connections {
        target: root.bundle
        ignoreUnknownSignals: true
        function onChanged() { root.clearStagedIfSettled() }
        function onStateChanged() { root.clearStagedIfSettled() }
    }

    Connections {
        target: (typeof app !== "undefined" && app) ? app.accounts : null
        ignoreUnknownSignals: true
        function onActiveUserIdChanged() {
            root.resetDialog()
            root.close()
            if (root.bundle)
                root.bundle.clear()
            if (root.restore)
                root.restore.clear()
        }
    }

    function ensureVisible(item) {
        var flick = scroller.contentItem
        if (!item || !flick || !flick.contentHeight)
            return
        for (var p = item; p && p !== bodyColumn; p = p.parent) {}
        if (!p)
            return
        var top = item.mapToItem(bodyColumn, 0, 0).y
        var bottom = top + item.height
        var y = flick.contentY
        if (top < y)
            y = top
        else if (bottom > y + flick.height)
            y = bottom - flick.height
        flick.contentY = Math.max(0, Math.min(y, flick.contentHeight - flick.height))
    }
    Connections {
        target: scroller.Window.window
        function onActiveFocusItemChanged() {
            root.ensureVisible(scroller.Window.window.activeFocusItem)
        }
    }

    contentItem: ScrollView {
        id: scroller
        objectName: "recoveryBundleScroller"
        contentWidth: availableWidth
        implicitHeight: bodyColumn.implicitHeight
        clip: true

    ColumnLayout {
        id: bodyColumn
        width: scroller.availableWidth
        spacing: AppTheme.spacing12

        Label {
            objectName: "recoveryBundleIntro"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
            text: root.mode === "export"
                  ? qsTr("A recovery bundle is not an offline archive. It holds "
                         + "your encrypted room keys and, if you choose, your "
                         + "portable settings. Message history and media are not "
                         + "in the file: they come from your homeserver, and the "
                         + "restored keys decrypt whatever your account can still "
                         + "fetch from there.")
                  : qsTr("Restore a recovery bundle you made with Lightning. The "
                         + "bundle restores room keys and portable settings "
                         + "separately. Message history and media are not in it; "
                         + "they come from your homeserver after the keys are "
                         + "restored.")
        }

        Label {
            objectName: "recoveryBundleEncryptionScope"
            Layout.fillWidth: true
            visible: root.mode === "export"
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Only the room keys are encrypted, with the passphrase you "
                       + "choose. The manifest and the portable settings in the "
                       + "bundle are readable by anyone who opens the file.")
        }

        Label {
            objectName: "recoveryBundlePassphraseWarning"
            Layout.fillWidth: true
            visible: root.mode === "export"
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            color: AppTheme.stormText
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Anyone with the bundle and its passphrase can read your "
                       + "encrypted messages. Keep the file private, never send it "
                       + "in a chat, and store the passphrase apart from it. There "
                       + "is no way to recover a forgotten passphrase.")
        }

        ColumnLayout {
            objectName: "recoveryBundleExportPanel"
            Layout.fillWidth: true
            visible: root.mode === "export"
            spacing: AppTheme.spacing8

            Label {
                text: qsTr("Room keys to include")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
            }
            RowLayout {
                spacing: AppTheme.spacing8
                AppButton {
                    objectName: "recoveryBundleAllRoomsButton"
                    storm: true
                    kind: root.allRooms ? "primary" : "secondary"
                    text: qsTr("All rooms")
                    Accessible.name: qsTr("Include room keys for all rooms")
                    enabled: root.bundle !== null && !root.bundle.busy
                    onClicked: {
                        root.allRooms = true
                        root.previewShown = false
                        root.stagedPassphrase = ""
                    }
                }
                AppButton {
                    objectName: "recoveryBundleSelectedRoomsButton"
                    storm: true
                    kind: root.allRooms ? "secondary" : "primary"
                    text: qsTr("Selected rooms")
                    Accessible.name: qsTr("Include room keys for selected rooms only")
                    enabled: root.bundle !== null && !root.bundle.busy
                    onClicked: {
                        root.allRooms = false
                        root.previewShown = false
                        root.stagedPassphrase = ""
                    }
                }
            }

            ListView {
                objectName: "recoveryBundleRoomList"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(contentHeight, 180)
                visible: !root.allRooms
                clip: true
                model: !root.allRooms ? root.rooms : null
                ScrollBar.vertical: AppScrollBar {}
                delegate: ItemDelegate {
                    required property int index
                    required property string roomId
                    required property string name
                    width: ListView.view.width
                    activeFocusOnTab: visible
                    highlighted: visualFocus
                    onClicked: {
                        root.toggleRoom(roomId, name)
                        root.previewShown = false
                        root.stagedPassphrase = ""
                    }
                    contentItem: RowLayout {
                        spacing: AppTheme.spacing8
                        SettingsCheckBox {
                            objectName: "recoveryBundleRoomCheck"
                            checked: root.isChosen(roomId)
                            enabled: false
                            opacity: 1
                            // Display only: the disabled box must not look dimmed.
                            dimmed: false
                        }
                        Label {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: name
                            color: AppTheme.stormText
                            elide: Label.ElideRight
                        }
                    }
                }
            }

            Label {
                objectName: "recoveryBundleSelectedCount"
                Layout.fillWidth: true
                visible: !root.allRooms
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.selectedEmpty ? AppTheme.stormDanger : AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("%n room(s) selected.", "", root.selectedRooms.length)
                Accessible.name: text
            }
            Label {
                objectName: "recoveryBundleEmptyScopeError"
                Layout.fillWidth: true
                visible: root.selectedEmpty
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("Choose at least one room. An empty selection does not "
                           + "export everything.")
                Accessible.name: text
            }

            SettingsSwitch {
                objectName: "recoveryBundleIncludeSettings"
                text: qsTr("Include portable settings (readable without the passphrase)")
                checked: root.includeSettings
                enabled: root.bundle !== null && !root.bundle.busy
                onToggled: {
                    root.includeSettings = checked
                    root.previewShown = false
                    root.stagedPassphrase = ""
                }
            }

            AppTextField {
                id: passphraseField
                objectName: "recoveryBundlePassphraseField"
                storm: true
                Layout.fillWidth: true
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                placeholderText: qsTr("Passphrase for the room keys")
                Accessible.name: qsTr("Passphrase for the room keys")
                enabled: root.bundle !== null && !root.bundle.busy
                onTextEdited: {
                    root.previewShown = false
                    root.stagedPassphrase = ""
                }
            }
            AppTextField {
                id: confirmField
                objectName: "recoveryBundleConfirmField"
                storm: true
                Layout.fillWidth: true
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                placeholderText: qsTr("Confirm the passphrase")
                Accessible.name: qsTr("Confirm the passphrase")
                enabled: root.bundle !== null && !root.bundle.busy
                onTextEdited: {
                    root.previewShown = false
                    root.stagedPassphrase = ""
                }
            }
            Label {
                objectName: "recoveryBundlePassphraseProblem"
                Layout.fillWidth: true
                visible: root.problem.length > 0
                         && (passphraseField.text.length > 0
                             || confirmField.text.length > 0)
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
                text: root.problem === "mismatch"
                      ? qsTr("The passphrases do not match.")
                      : root.problem === "too_short"
                        ? qsTr("Use at least %1 characters.")
                              .arg(root.bundle ? root.bundle.minimumLength : 8)
                        : root.problem === "too_weak"
                          ? qsTr("This passphrase is too weak. Use at least 12 "
                                 + "characters, or 10 that mix upper and lower "
                                 + "case, digits or symbols.")
                          : root.problem === "empty"
                            ? ""
                            : qsTr("The passphrase cannot be used.")
                Accessible.name: text
            }

            AppButton {
                objectName: "recoveryBundlePreviewButton"
                storm: true
                Layout.alignment: Qt.AlignLeft
                text: qsTr("Preview and choose where to save…")
                enabled: root.bundle !== null && !root.bundle.busy
                         && !root.selectedEmpty
                onClicked: saveDialog.open()
            }

            ColumnLayout {
                objectName: "recoveryBundleExportPreview"
                Layout.fillWidth: true
                visible: root.previewShown
                spacing: AppTheme.spacing4
                Label {
                    objectName: "recoveryBundleExportPreviewSummary"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: root.allRooms
                          ? qsTr("This bundle will include room keys for all rooms%1.")
                                .arg(root.includeSettings
                                     ? qsTr(" and your portable settings") : "")
                          : qsTr("This bundle will include room keys for %n selected room(s)%1.",
                                 "", root.selectedRooms.length)
                                .arg(root.includeSettings
                                     ? qsTr(" and your portable settings") : "")
                }
                Label {
                    objectName: "recoveryBundleReplaceWarning"
                    Layout.fillWidth: true
                    visible: root.needsReplace
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormDanger
                    font.pixelSize: AppTheme.settingsHintSize
                    text: qsTr("A file with that name already exists and was left "
                               + "untouched. Replacing it overwrites \"%1\" only "
                               + "after you confirm here.")
                          .arg(root.target.toString().split('/').pop())
                    Accessible.name: text
                }
                AppButton {
                    objectName: "recoveryBundleCreateButton"
                    storm: true
                    kind: "primary"
                    Layout.alignment: Qt.AlignLeft
                    visible: !root.needsReplace
                    text: qsTr("Create bundle")
                    enabled: root.exportReady
                    Accessible.description: !root.exportReady
                        ? qsTr("Preview the bundle and choose a destination first.")
                        : ""
                    onClicked: root.startExport()
                }
                AppButton {
                    objectName: "recoveryBundleReplaceButton"
                    storm: true
                    kind: "dangerPrimary"
                    Layout.alignment: Qt.AlignLeft
                    visible: root.needsReplace
                    text: qsTr("Replace existing file")
                    enabled: root.replaceReady && !root.replaceConsent
                    Accessible.description: qsTr("Replace the existing file at the chosen destination.")
                    onClicked: root.replaceExisting()
                }
            }
        }

        ColumnLayout {
            objectName: "recoveryBundleRestorePanel"
            Layout.fillWidth: true
            visible: root.mode === "restore"
            spacing: AppTheme.spacing8

            RowLayout {
                spacing: AppTheme.spacing8
                AppButton {
                    objectName: "recoveryBundleChooseFileButton"
                    storm: true
                    text: qsTr("Choose recovery bundle…")
                    enabled: root.restore !== null && !root.restore.busy
                    onClicked: openDialog.open()
                }
                Label {
                    objectName: "recoveryBundleChosenFile"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: root.chosenFileName
                }
            }
            Label {
                objectName: "recoveryBundleFileError"
                Layout.fillWidth: true
                visible: root.fileError.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
                text: root.fileError
                Accessible.name: text
            }

            ColumnLayout {
                objectName: "recoveryBundleRestorePreview"
                Layout.fillWidth: true
                visible: root.restorePreviewReady
                spacing: AppTheme.spacing4
                Label {
                    objectName: "recoveryBundleRestoreMeta"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: {
                        if (!root.restore) return ""
                        var scope = root.restore.bundleScope === "all_rooms"
                            ? qsTr("all rooms")
                            : qsTr("%n selected room(s)", "",
                                   root.restore.bundleSelectedRoomCount)
                        var when = root.restore.bundleCreatedAt
                        return qsTr("Made %1 with Lightning %2. Room-key scope: %3.")
                            .arg(when).arg(root.restore.bundleAppVersion).arg(scope)
                    }
                }
                Label {
                    objectName: "recoveryBundleRestoreSettingsSummary"
                    Layout.fillWidth: true
                    visible: root.restore && root.restore.bundleHasSettings
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: root.restore
                          ? qsTr("The bundle also carries portable settings; they "
                                 + "are readable without the passphrase. %n "
                                 + "setting(s) here differ.", "",
                                 root.restore.settingChanges
                                 ? root.restore.settingChanges.length : 0)
                          : ""
                    Accessible.name: text
                }
                ListView {
                    objectName: "recoveryBundleSettingChanges"
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.min(contentHeight, 180)
                    visible: root.restore && root.restore.bundleHasSettings
                             && (root.restore.settingChanges
                                 ? root.restore.settingChanges.length : 0) > 0
                    clip: true
                    model: root.restore ? root.restore.settingChanges : []
                    ScrollBar.vertical: AppScrollBar {}
                    delegate: Label {
                        required property var modelData
                        objectName: "recoveryBundleSettingChange"
                        width: ListView.view.width
                        wrapMode: Text.WordWrap
                        textFormat: Text.PlainText
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.settingsHintSize
                        text: qsTr("%1 · %2: %3 → %4")
                              .arg(modelData.group ? modelData.group : "")
                              .arg(modelData.name)
                              .arg(root.settingValue(modelData.from))
                              .arg(root.settingValue(modelData.to))
                        Accessible.name: text
                    }
                }
                SettingsSwitch {
                    objectName: "recoveryBundleRestoreKeys"
                    text: qsTr("Restore room keys")
                    checked: root.restoreRoomKeys
                    onToggled: root.restoreRoomKeys = checked
                }
                SettingsSwitch {
                    objectName: "recoveryBundleRestoreSettings"
                    visible: root.restore && root.restore.bundleHasSettings
                    text: qsTr("Restore portable settings")
                    checked: root.restorePortableSettings
                    onToggled: root.restorePortableSettings = checked
                }
                AppTextField {
                    id: restorePassphrase
                    objectName: "recoveryBundleRestorePassphrase"
                    storm: true
                    Layout.fillWidth: true
                    visible: root.restoreRoomKeys
                    echoMode: TextInput.Password
                    inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                    placeholderText: qsTr("Passphrase for the room keys")
                    Accessible.name: qsTr("Passphrase for the room keys")
                    enabled: root.restore !== null && !root.restore.busy
                }
                Label {
                    objectName: "recoveryBundleRestoreSeparate"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: qsTr("Room keys and settings are restored as separate "
                               + "operations. If one fails, the other result is "
                               + "reported on its own; nothing is rolled back.")
                }
                AppButton {
                    objectName: "recoveryBundleRestoreButton"
                    storm: true
                    kind: "primary"
                    Layout.alignment: Qt.AlignLeft
                    text: qsTr("Restore")
                    enabled: root.canRestore && !root.restore.busy
                    onClicked: root.startRestore()
                }
            }
        }

        ColumnLayout {
            objectName: "recoveryBundleProgressPanel"
            Layout.fillWidth: true
            visible: (root.bundle && root.bundle.busy)
                     || (root.restore && root.restore.busy)
            spacing: AppTheme.spacing4
            AppProgressBar {
                objectName: "recoveryBundleProgress"
                Layout.fillWidth: true
                indeterminate: true
            }
            Label {
                objectName: "recoveryBundleProgressLabel"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: {
                    if (root.mode === "export" && root.bundle) {
                        if (root.bundle.collected > 0)
                            return qsTr("Exporting room keys… %n gathered so far.",
                                        "", root.bundle.collected)
                        return qsTr("Exporting room keys… This can take a while.")
                    }
                    if (root.restore && root.restore.busy) {
                        if (root.restore.keyTotal > 0)
                            return qsTr("Importing room keys… %1 of %2.")
                                .arg(root.restore.keyImported)
                                .arg(root.restore.keyTotal)
                        return qsTr("Importing room keys… This can take a while.")
                    }
                    return ""
                }
            }
            AppButton {
                objectName: "recoveryBundleCancelButton"
                storm: true
                Layout.alignment: Qt.AlignLeft
                text: qsTr("Cancel")
                Accessible.name: qsTr("Cancel the running restore or backup")
                onClicked: {
                    if (root.mode === "export" && root.bundle)
                        root.bundle.cancel()
                    else if (root.restore)
                        root.restore.cancel()
                }
            }
        }

        ColumnLayout {
            objectName: "recoveryBundleResults"
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            Label {
                objectName: "recoveryBundleExportResult"
                Layout.fillWidth: true
                visible: root.mode === "export" && text.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.bundle && root.bundle.resultOk
                       ? AppTheme.stormSuccess : AppTheme.stormDanger
                font.pixelSize: AppTheme.textBody
                text: root.bundle ? root.bundle.resultMessage : ""
                Accessible.name: text
            }
            Label {
                objectName: "recoveryBundleKeyResult"
                Layout.fillWidth: true
                visible: root.mode === "restore" && text.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.restore && root.restore.keyState === "success"
                       ? AppTheme.stormSuccess : AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
                text: root.restore ? root.restore.keyMessage : ""
                Accessible.name: text
            }
            Label {
                objectName: "recoveryBundleSettingsResult"
                Layout.fillWidth: true
                visible: root.mode === "restore" && text.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.restore && root.restore.settingsState === "applied"
                       ? AppTheme.stormSuccess : AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: root.restore ? root.restore.settingsMessage : ""
                Accessible.name: text
            }
            Label {
                objectName: "recoveryBundleOverallResult"
                Layout.fillWidth: true
                visible: root.mode === "restore" && text.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.restore && (root.restore.state === "partial"
                                        || root.restore.state === "failed"
                                        || root.restore.state === "canceled"
                                        || root.restore.state === "timed_out")
                       ? AppTheme.stormDanger : AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: root.restore ? root.restore.message : ""
                Accessible.name: text
            }
        }
    }
    }

    NativeFileDialog {
        id: saveDialog
        purpose: "recovery"
        objectName: "recoveryBundleSaveDialog"
        fileMode: "save"
        currentFolder: (typeof app !== "undefined" && app)
                       ? app.defaultFileDialogFolder() : ""
        currentName: root.bundle ? root.bundle.suggestedFileName()
                                 : "lightning-recovery.zip"
        title: qsTr("Save recovery bundle")
        nameFilters: [ qsTr("Recovery bundle (*.zip)"), qsTr("All files (*)") ]
        onAccepted: {
            root.target = selectedFile
            root.replaceConsent = false
            root.previewShown = true
        }
    }

    NativeFileDialog {
        id: openDialog
        purpose: "recovery"
        objectName: "recoveryBundleOpenDialog"
        fileMode: "open"
        currentFolder: (typeof app !== "undefined" && app)
                       ? app.defaultFileDialogFolder() : ""
        title: qsTr("Open recovery bundle")
        nameFilters: [ qsTr("Recovery bundle (*.zip)"), qsTr("All files (*)") ]
        onAccepted: root.chooseRestoreFile(selectedFile)
    }
}
