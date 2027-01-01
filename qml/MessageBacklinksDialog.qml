import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "messageBacklinksDialog"
    focus: true
    title: qsTr("References to this message")
    showClose: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    parent: Overlay.overlay
    width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)

    property string targetRoomId: ""
    property string targetEventId: ""

    function openFor(roomId, eventId) {
        targetRoomId = roomId
        targetEventId = eventId
        open()
    }
    onOpened: app.messageSearch.findBacklinks(targetRoomId, targetEventId)
    onClosed: app.messageSearch.clearBacklinks()

    function openResult(row) {
        if (!row.roomId || !row.eventId)
            return
        app.openRoom(row.roomId)
        var eventId = row.eventId
        Qt.callLater(function() { app.pagination.jumpToEvent(eventId) })
        root.close()
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        Label {
            Layout.fillWidth: true
            text: qsTr("Messages in this device's search index that link to this message. Unindexed and inaccessible rooms are not searched.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.Wrap
        }
        Label {
            Layout.fillWidth: true
            visible: app.messageSearch.backlinksTruncated
                     || app.messageSearch.backlinkState === "results"
            text: qsTr("Showing the newest references only.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.Wrap
        }
        AppBusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            visible: app.messageSearch.backlinkState === "loading"
            running: visible
        }
        Label {
            objectName: "messageBacklinksEmpty"
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
            visible: app.messageSearch.backlinkState === "empty"
                     || app.messageSearch.backlinkState === "unavailable"
                     || app.messageSearch.backlinkState === "error"
            text: app.messageSearch.backlinkState === "error"
                  ? qsTr("References could not be loaded.")
                  : app.messageSearch.backlinkState === "unavailable"
                    ? qsTr("References need the local search index on this device.")
                    : qsTr("No indexed messages link to this one.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.Wrap
        }
        ListView {
            id: backlinksList
            objectName: "messageBacklinksList"
            SmoothWheelArea {}
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: Math.min(Math.max(48, contentHeight), 420)
            clip: true
            spacing: AppTheme.spacing4
            visible: count > 0
            model: app.messageSearch.backlinks
            ScrollBar.vertical: AppScrollBar { policy: ScrollBar.AsNeeded }
            delegate: Rectangle {
                required property int index
                required property var modelData
                width: backlinksList.width
                implicitHeight: rowColumn.implicitHeight + AppTheme.spacing8 * 2
                radius: AppTheme.radiusMd
                color: hover.hovered ? AppTheme.stormSelection : "transparent"
                HoverHandler { id: hover }
                TapHandler {
                    gesturePolicy: TapHandler.WithinBounds
                    onTapped: root.openResult(modelData)
                }
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Open reference in %1")
                    .arg(modelData.roomName || modelData.roomId)
                ColumnLayout {
                    id: rowColumn
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing8
                    spacing: 2
                    RowLayout {
                        Layout.fillWidth: true
                        Label {
                            textFormat: Text.PlainText
                            text: ShownNames.shown(modelData.sender,
                                                   modelData.senderDisplayName)
                                  || modelData.sender
                            color: AppTheme.stormText
                            font.weight: AppTheme.weightStrong
                            elide: Label.ElideRight
                            Layout.fillWidth: true
                        }
                        Label {
                            textFormat: Text.PlainText
                            text: modelData.roomName || modelData.roomId
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                            elide: Label.ElideRight
                            Layout.maximumWidth: 180
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        text: modelData.body
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.settingsHintSize
                        wrapMode: Text.Wrap
                        maximumLineCount: 3
                        elide: Label.ElideRight
                    }
                }
            }
        }
    }
}
