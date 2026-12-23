import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "archiveExportDialog"
    parent: Overlay.overlay
    width: Math.min(620, parent ? parent.width - AppTheme.spacing24 * 2 : 620)
    height: Math.min(implicitHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2
                            : implicitHeight)
    title: qsTr("Export offline archive")

    property var exporter: (typeof app !== "undefined" && app && app.archiveExport)
                           ? app.archiveExport : null
    property var rooms: (typeof app !== "undefined" && app && app.allRooms)
                        ? app.allRooms : null

    property bool allRooms: true
    property var selectedRooms: []
    property string rangeMode: "all"
    property bool includeMedia: false
    property bool replaceConsent: false
    property url target
    property string failure: ""
    property string success: ""

    readonly property bool busy: !!exporter && exporter.busy
    readonly property bool selectedEmpty: !allRooms && selectedRooms.length === 0
    readonly property bool passphraseReady: passphraseField.text.length > 0
        && passphraseField.text === confirmField.text
    readonly property bool rangeReady: rangeMode === "all"
        || (parseInt(countField.text, 10) >= 1 && parseInt(countField.text, 10) <= 100000)
    readonly property bool budgetReady: !includeMedia
        || (parseInt(budgetField.text, 10) >= 1 && parseInt(budgetField.text, 10) <= 2048)
    readonly property bool canStart: exporter !== null && !busy
        && target.toString().length > 0 && passphraseReady && !selectedEmpty
        && rangeReady && budgetReady

    function wipe() {
        passphraseField.text = ""
        confirmField.text = ""
    }

    function resetDialog() {
        saveDialog.discardSelection()
        allRooms = true
        selectedRooms = []
        rangeMode = "all"
        includeMedia = false
        replaceConsent = false
        target = ""
        failure = ""
        success = ""
        countField.text = "1000"
        budgetField.text = "1024"
        wipe()
    }

    function openExport() {
        resetDialog()
        if (exporter)
            exporter.clearResult()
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

    function startExport() {
        if (!canStart || typeof app === "undefined" || !app)
            return
        var problem = app.startArchiveExport(
            target, passphraseField.text, includeMedia,
            parseInt(budgetField.text, 10) || 0, replaceConsent,
            allRooms, selectedRoomIds(),
            rangeMode === "latest" ? 0 : 1,
            parseInt(countField.text, 10) || 0)
        if (problem && problem.length > 0) {
            failure = problem
            success = ""
        } else {
            replaceConsent = false
            wipe()
        }
    }

    onClosed: {
        wipe()
        if (busy && exporter)
            exporter.cancel()
    }

    Connections {
        target: root.exporter
        function onFinished(ok, message) {
            wipe()
            if (ok) {
                failure = ""
                success = message
            } else {
                success = ""
                failure = message
            }
        }
    }

    NativeFileDialog {
        id: saveDialog
        purpose: "export"
        objectName: "archiveExportSaveDialog"
        currentFolder: typeof app !== "undefined" && app ? app.defaultFileDialogFolder() : ""
        fileMode: "save"
        title: qsTr("Export offline archive")
        nameFilters: [ qsTr("Encrypted archive (*.age)"), qsTr("All files (*)") ]
        onAccepted: {
            root.target = selectedFile
            root.failure = ""
            root.success = ""
        }
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        Label {
            objectName: "archiveExportIntro"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
            text: qsTr("This writes one encrypted file holding the selected rooms' "
                       + "messages themselves, to open later without signing in. "
                       + "That is different from the recovery bundle, which holds "
                       + "only room keys for a signed-in account and no message text.")
        }
        Label {
            objectName: "archiveExportExperimental"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Experimental. The archive can only contain history this "
                       + "account can still read; anything missing is recorded "
                       + "inside the archive, never presented as complete.")
        }
        Label {
            objectName: "archiveExportRedactionWarning"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Redacting a message later cannot reach an archive that "
                       + "has already been exported; copies keep the message as "
                       + "it was at export time.")
            Accessible.name: text
        }

        Label {
            text: qsTr("Rooms to include")
            color: AppTheme.stormText
            font.pixelSize: AppTheme.textBody
            font.weight: AppTheme.weightStrong
        }
        RowLayout {
            spacing: AppTheme.spacing8
            AppButton {
                objectName: "archiveExportAllRoomsButton"
                storm: true
                kind: root.allRooms ? "primary" : "secondary"
                text: qsTr("All rooms")
                Accessible.name: qsTr("Include all rooms")
                enabled: !root.busy
                onClicked: root.allRooms = true
            }
            AppButton {
                objectName: "archiveExportSelectedRoomsButton"
                storm: true
                kind: root.allRooms ? "secondary" : "primary"
                text: qsTr("Selected rooms")
                Accessible.name: qsTr("Include selected rooms only")
                enabled: !root.busy
                onClicked: root.allRooms = false
            }
        }
        RoomPickerModel {
            id: roomPickerModel
            sourceModel: root.rooms
        }
        ListView {
            id: roomList
            objectName: "archiveExportRoomList"
            readonly property int rowHeight: Math.max(48, AppTheme.scaled(48))
            readonly property int visibleRows: Math.max(1, Math.floor(160 / rowHeight))
            enabled: !root.busy
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(count, visibleRows) * rowHeight
            visible: !root.allRooms
            clip: true
            snapMode: ListView.SnapToItem
            model: !root.allRooms ? roomPickerModel : null
            ScrollBar.vertical: AppScrollBar {
                policy: roomList.count > roomList.visibleRows
                        ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
            }
            delegate: ItemDelegate {
                required property int index
                required property string roomId
                required property string name
                width: ListView.view.width
                height: roomList.rowHeight
                verticalPadding: 0
                activeFocusOnTab: visible
                highlighted: visualFocus
                onClicked: root.toggleRoom(roomId, name)
                contentItem: RowLayout {
                    spacing: AppTheme.spacing8
                    SettingsCheckBox {
                        objectName: "archiveExportRoomCheck"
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
            objectName: "archiveExportEmptyScopeError"
            Layout.fillWidth: true
            visible: root.selectedEmpty
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Choose at least one room. An empty selection exports nothing.")
            Accessible.name: text
        }

        RowLayout {
            spacing: AppTheme.spacing8
            enabled: !root.busy
            Label {
                text: qsTr("History")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
            }
            AppButton {
                objectName: "archiveExportRangeAllButton"
                storm: true
                kind: root.rangeMode === "all" ? "primary" : "secondary"
                text: qsTr("From the beginning")
                Accessible.name: qsTr("Export all available history")
                enabled: !root.busy
                onClicked: root.rangeMode = "all"
            }
            AppButton {
                objectName: "archiveExportRangeLatestButton"
                storm: true
                kind: root.rangeMode === "latest" ? "primary" : "secondary"
                text: qsTr("Latest messages")
                Accessible.name: qsTr("Export only the latest messages")
                enabled: !root.busy
                onClicked: root.rangeMode = "latest"
            }
            AppTextField {
                id: countField
                objectName: "archiveExportCountField"
                storm: true
                visible: root.rangeMode === "latest"
                Layout.preferredWidth: 110
                enabled: !root.busy
                placeholderText: qsTr("Count")
                Accessible.name: qsTr("Number of latest messages")
                inputMethodHints: Qt.ImhDigitsOnly
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            SettingsSwitch {
                objectName: "archiveExportMediaCheck"
                text: qsTr("Include photos and files (downloads them now)")
                checked: root.includeMedia
                enabled: !root.busy
                onToggled: root.includeMedia = checked
            }
            RowLayout {
                visible: root.includeMedia
                spacing: AppTheme.spacing8
                Label {
                    text: qsTr("Media budget (MB)")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                }
                AppTextField {
                    id: budgetField
                    objectName: "archiveExportBudgetField"
                    storm: true
                    Layout.preferredWidth: 110
                    enabled: !root.busy
                    Accessible.name: qsTr("Media budget in megabytes")
                    inputMethodHints: Qt.ImhDigitsOnly
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: qsTr("Media beyond this budget is recorded as omitted.")
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            Label {
                text: qsTr("Archive passphrase")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
            }
            AppTextField {
                id: passphraseField
                objectName: "archiveExportPassphraseField"
                storm: true
                Layout.fillWidth: true
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                placeholderText: qsTr("Archive passphrase")
                Accessible.name: qsTr("Archive passphrase")
                enabled: !root.busy
            }
            AppTextField {
                id: confirmField
                objectName: "archiveExportConfirmField"
                storm: true
                Layout.fillWidth: true
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                placeholderText: qsTr("Confirm the passphrase")
                Accessible.name: qsTr("Confirm the archive passphrase")
                enabled: !root.busy
            }
            Label {
                objectName: "archiveExportPassphraseNote"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("This is separate from your account passphrase. Anyone "
                           + "with the file and this passphrase can read the "
                           + "archive, and a forgotten passphrase cannot be recovered.")
            }
            Label {
                objectName: "archiveExportPassphraseProblem"
                Layout.fillWidth: true
                visible: passphraseField.text.length > 0
                         && !root.passphraseReady
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("The passphrases do not match.")
                Accessible.name: text
            }
        }

        RowLayout {
            spacing: AppTheme.spacing8
            AppButton {
                objectName: "archiveExportChooseButton"
                storm: true
                text: qsTr("Choose file…")
                Accessible.name: qsTr("Choose where to save the archive")
                enabled: !root.busy
                onClicked: saveDialog.open()
            }
            Label {
                objectName: "archiveExportTargetLabel"
                Layout.fillWidth: true
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                elide: Label.ElideMiddle
                text: root.target.toString().length > 0
                      ? root.target.toString().split('/').pop() : ""
            }
        }
        SettingsCheckBox {
            objectName: "archiveExportReplaceCheck"
            Layout.fillWidth: true
            text: qsTr("Replace the file if it already exists")
            checked: root.replaceConsent
            enabled: !root.busy
            onToggled: root.replaceConsent = checked
        }

        RowLayout {
            objectName: "archiveExportProgressRow"
            visible: root.busy
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            BusyIndicator {
                running: root.busy
                Layout.preferredWidth: 20
                Layout.preferredHeight: 20
            }
            Label {
                objectName: "archiveExportProgress"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: root.exporter ? root.exporter.progressText : ""
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
            }
            AppButton {
                objectName: "archiveExportCancelButton"
                storm: true
                text: qsTr("Cancel")
                Accessible.name: qsTr("Cancel the archive export")
                onClicked: root.exporter.cancel()
            }
        }

        Label {
            objectName: "archiveExportFailure"
            Layout.fillWidth: true
            visible: root.failure.length > 0
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.textBody
            text: root.failure
            Accessible.name: text
        }
        ColumnLayout {
            objectName: "archiveExportSuccess"
            Layout.fillWidth: true
            visible: root.success.length > 0
            spacing: AppTheme.spacing4
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: root.success
                Accessible.name: text
            }
            Label {
                objectName: "archiveExportCoverageSummary"
                Layout.fillWidth: true
                visible: root.success.length > 0 && root.exporter !== null
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: root.exporter
                      ? qsTr("%1 room(s) exported. %2 media omitted, %3 media failed.")
                            .arg(root.exporter.roomsCompleted)
                            .arg(root.exporter.mediaOmitted)
                            .arg(root.exporter.mediaFailed)
                      : ""
                Accessible.name: text
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "archiveExportStartButton"
                storm: true
                kind: "primary"
                text: qsTr("Export archive")
                Accessible.name: qsTr("Export the offline archive now")
                enabled: root.canStart
                onClicked: root.startExport()
            }
            AppButton {
                objectName: "archiveExportCloseButton"
                storm: true
                text: qsTr("Close")
                Accessible.name: qsTr("Close")
                onClicked: root.close()
            }
        }
    }
}
