import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// The call stage's meeting-notes panel: the room's agenda and personal
// follow-ups, kept on this device only. Nothing typed here is sent to the
// room or to anyone else; export is the one deliberate way out.
Rectangle {
    id: root
    objectName: "callAgendaPanel"

    property string roomId
    property var notes: typeof app !== "undefined" ? app.meetingNotes : null
    signal closeRequested()

    property string activeKind: "agenda"
    property string editingId: ""

    function syncRoom() {
        if (root.notes)
            root.notes.currentRoomId = root.roomId
    }
    onRoomIdChanged: root.syncRoom()
    Component.onCompleted: root.syncRoom()

    readonly property var rows: {
        var rev = root.notes ? root.notes.revision : 0
        var out = []
        if (!root.notes)
            return out
        var list = root.notes.items
        for (var i = 0; i < list.length; ++i)
            if (list[i].kind === root.activeKind)
                out.push(list[i])
        return out
    }
    readonly property int doneCount: {
        var n = 0
        for (var i = 0; i < root.rows.length; ++i)
            if (root.rows[i].done === true)
                ++n
        return n
    }

    function timeLabel(ms) {
        if (!ms || ms <= 0)
            return ""
        var d = new Date(ms)
        return d.toDateString() === new Date().toDateString()
               ? Qt.formatTime(d, app.settings.clockTimeFormat)
               : Qt.locale(AppLocale.name).toString(d, Locale.ShortFormat)
    }

    function startEdit(row) {
        // Seed before editingId: the field reads editText once, when it appears.
        root.editText = row.text
        root.editingId = row.id
    }
    property string editText: ""
    function commitEdit() {
        if (root.editingId === "")
            return
        if (root.notes && root.editText.trim() !== "")
            root.notes.setText(root.roomId, root.editingId, root.editText)
        root.editingId = ""
        root.editText = ""
    }

    implicitWidth: 320
    color: AppTheme.stormCanvas
    border.width: 1
    border.color: AppTheme.stormBorder
    clip: true

    ColumnLayout {
        anchors.fill: parent
        spacing: AppTheme.spacing8

        RowLayout {
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing8
            spacing: AppTheme.spacing8

            Icon {
                name: "format_list_bulleted"
                size: 18
                color: AppTheme.accent
            }
            Label {
                objectName: "callAgendaTitle"
                Layout.fillWidth: true
                text: qsTr("Meeting notes")
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightStrong
                elide: Label.ElideRight
            }
            IconButton {
                objectName: "callAgendaExportButton"
                iconName: "download"
                iconSize: 18
                storm: true
                Accessible.name: qsTr("Export meeting notes")
                onClicked: agendaSaveDialog.open()
            }
            IconButton {
                objectName: "callAgendaCloseButton"
                iconName: "close"
                iconSize: 18
                storm: true
                Accessible.name: qsTr("Close meeting notes")
                onClicked: root.closeRequested()
            }
        }

        SegmentedControl {
            objectName: "callAgendaTabs"
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing8
            Layout.rightMargin: AppTheme.spacing8
            storm: true
            dense: true
            fitWidth: true
            model: [
                { label: qsTr("Agenda"), value: "agenda" },
                { label: qsTr("Follow-ups"), value: "followup" }
            ]
            current: root.activeKind
            onActivated: (value) => root.activeKind = value
        }

        Label {
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            text: qsTr("Kept on this device until you export it. Nothing is "
                       + "sent to the room.")
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }

        ListView {
            id: noteList
            objectName: "callAgendaList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: AppTheme.spacing4
            Layout.rightMargin: AppTheme.spacing4
            clip: true
            spacing: AppTheme.spacing4
            model: root.rows
            activeFocusOnTab: true
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Meeting notes")
            ScrollBar.vertical: ScrollBar { }

            delegate: Rectangle {
                id: row
                required property int index
                required property var modelData
                objectName: "callAgendaRow"
                width: noteList.width
                implicitHeight: rowContent.implicitHeight + AppTheme.spacing8 * 2
                radius: AppTheme.radiusTile
                color: rowHover.hovered ? AppTheme.stormSelection
                                        : AppTheme.stormInset
                border.width: 1
                border.color: AppTheme.stormBorder
                readonly property bool done: row.modelData.done === true
                HoverHandler { id: rowHover }

                RowLayout {
                    id: rowContent
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing8
                    spacing: AppTheme.spacing8

                    IconButton {
                        objectName: "callAgendaDoneToggle"
                        Layout.alignment: Qt.AlignTop
                        size: "sm"
                        storm: true
                        visible: row.modelData.kind === "followup"
                        iconName: row.done ? "check_circle"
                                           : "radio_button_unchecked"
                        iconColorOverride: row.done ? AppTheme.success
                                                    : AppTheme.stormTextSecondary
                        Accessible.name: row.done ? qsTr("Done")
                                                  : qsTr("Mark done")
                        onClicked: root.notes.setDone(
                                       root.roomId, row.modelData.id, !row.done)
                    }
                    Icon {
                        Layout.alignment: Qt.AlignTop
                        visible: row.modelData.kind !== "followup"
                        name: "format_list_bulleted"
                        size: 16
                        color: AppTheme.stormTextSecondary
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing2

                        AppTextField {
                            objectName: "callAgendaEditField"
                            storm: true
                            visible: root.editingId === row.modelData.id
                            Layout.fillWidth: true
                            // Seeded when shown, then mirrored into editText:
                            // no binding on text, so typing cannot chase one.
                            onVisibleChanged: if (visible) {
                                text = root.editText
                                forceActiveFocus()
                            }
                            onTextChanged: if (visible) root.editText = text
                            onAccepted: root.commitEdit()
                            onActiveFocusChanged:
                                if (visible && !activeFocus) root.commitEdit()
                            Keys.onEscapePressed: {
                                root.editingId = ""
                                root.editText = ""
                            }
                        }
                        Label {
                            objectName: "callAgendaRowText"
                            visible: root.editingId !== row.modelData.id
                            Layout.fillWidth: true
                            text: row.modelData.text
                            textFormat: Text.PlainText
                            wrapMode: Text.WordWrap
                            color: row.done ? AppTheme.stormTextMuted
                                            : AppTheme.stormText
                            font.strikeout: row.done
                            TapHandler {
                                gesturePolicy: TapHandler.WithinBounds
                                onTapped: root.startEdit(row.modelData)
                            }
                        }
                        Label {
                            objectName: "callAgendaRowMeta"
                            Layout.fillWidth: true
                            text: (row.modelData.author
                                   ? row.modelData.author : qsTr("Unknown author"))
                                  + " · " + root.timeLabel(row.modelData.atMs)
                            textFormat: Text.PlainText
                            elide: Label.ElideRight
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                        }
                    }

                    IconButton {
                        objectName: "callAgendaRowDelete"
                        Layout.alignment: Qt.AlignTop
                        size: "sm"
                        storm: true
                        visible: rowHover.hovered
                        iconName: "delete"
                        Accessible.name: qsTr("Remove note")
                        onClicked: root.notes.remove(root.roomId,
                                                     row.modelData.id)
                    }
                }
            }

            Text {
                anchors.centerIn: parent
                width: parent.width - AppTheme.spacing24 * 2
                visible: noteList.count === 0
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                text: root.activeKind === "agenda"
                      ? qsTr("No agenda yet. Add the points this meeting "
                             + "should cover.")
                      : qsTr("No follow-ups yet. Add the actions someone "
                             + "should take.")
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.scaled(13)
            }
        }

        RowLayout {
            visible: root.activeKind === "followup" && root.doneCount > 0
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing8
            Layout.rightMargin: AppTheme.spacing8
            AppButton {
                objectName: "callAgendaClearDone"
                storm: true
                kind: "ghost"
                size: "sm"
                text: root.doneCount === 1
                      ? qsTr("Clear the done follow-up")
                      : qsTr("Clear %1 done follow-ups").arg(root.doneCount)
                onClicked: root.notes.clearDone(root.roomId)
            }
            Item { Layout.fillWidth: true }
        }

        Label {
            objectName: "callAgendaStatus"
            visible: root.statusText !== ""
            Layout.fillWidth: true
            Layout.leftMargin: AppTheme.spacing12
            Layout.rightMargin: AppTheme.spacing12
            text: root.statusText
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textMeta
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.margins: AppTheme.spacing8
            spacing: AppTheme.spacing8
            AppTextField {
                id: addField
                objectName: "callAgendaInput"
                storm: true
                Layout.fillWidth: true
                placeholderText: root.activeKind === "agenda"
                                 ? qsTr("Add an agenda point")
                                 : qsTr("Add a follow-up")
                onAccepted: root.addFromField()
            }
            AppButton {
                objectName: "callAgendaAddButton"
                storm: true
                kind: "primary"
                size: "sm"
                text: qsTr("Add")
                onClicked: root.addFromField()
            }
        }
    }

    function addFromField() {
        if (!root.notes || addField.text.trim() === "")
            return
        root.notes.add(root.roomId, root.activeKind, addField.text)
        addField.clear()
    }

    NativeFileDialog {
        id: agendaSaveDialog
        purpose: "meeting-notes"
        fileMode: "save"
        currentFolder: (typeof app !== "undefined" && app)
                       ? app.defaultFileDialogFolder() : ""
        currentName: root.notes
                     ? root.notes.exportFileName(root.roomId) : ""
        title: qsTr("Export meeting notes")
        nameFilters: [qsTr("Plain text (*.txt)")]
        onAccepted: root.notes.exportTo(selectedFile, root.roomId)
    }

    Connections {
        target: root.notes
        function onExportFinished(ok, message) {
            root.statusText = ok ? qsTr("Exported.")
                                 : qsTr("Could not save the file: %1").arg(message)
        }
    }
    property string statusText: ""
}
