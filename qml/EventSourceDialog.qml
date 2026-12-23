import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "eventSourceDialog"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    parent: Overlay.overlay
    width: Math.min(680, parent ? parent.width - AppTheme.spacing24 * 2 : 680)
    height: Math.min(600, parent ? parent.height - AppTheme.spacing24 * 2 : 600)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property var timelineModel: null
    property string eventId: ""
    property string json: ""
    property var encryption: ({})
    property bool loading: false
    property bool failed: false
    // For a state event: what it changed against the version before it.
    readonly property var stateChanges: json.length > 0
        && typeof app !== "undefined"
        && typeof app.stateEventChanges === "function"
        ? app.stateEventChanges(json, (encryption || {}).previousContent || {})
        : ({})
    readonly property var changeRows: stateChanges.changes || []
    property bool showChanges: false

    function changeText(row) {
        if (row.kind === "added")
            return "+ " + row.path + ": " + row.after
        if (row.kind === "removed")
            return "− " + row.path + ": " + row.before
        return "~ " + row.path + ": " + row.before + " → " + row.after
    }

    function openFor(model, id) {
        timelineModel = model
        eventId = id
        json = ""
        encryption = ({})
        showChanges = false
        failed = false
        loading = true
        open()
        if (timelineModel && timelineModel.requestEventSource)
            timelineModel.requestEventSource(id)
    }
    onClosed: {
        json = ""
        encryption = ({})
        eventId = ""
    }
    TextEdit {
        id: clipboardHelper
        visible: false
        width: 1
        height: 1
    }
    function copyText(value) {
        if (!value || value.length === 0)
            return
        clipboardHelper.text = value
        clipboardHelper.selectAll()
        clipboardHelper.copy()
        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function") app.noteClipboardCopy()
        clipboardHelper.text = ""
    }
    Connections {
        target: root.timelineModel
        function onEventSourceReceived(id, ok, text, enc) {
            if (id !== root.eventId)
                return
            root.loading = false
            root.failed = !ok
            root.encryption = ok ? enc : ({})
            root.json = ok ? text : ""
        }
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12
        RowLayout {
            Layout.fillWidth: true
            Label {
                text: qsTr("Event source")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
            }
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "eventSourceChanges"
                kind: "secondary"
                size: "sm"
                visible: root.stateChanges.state === true
                text: root.showChanges ? qsTr("Show source")
                                       : qsTr("Show changes")
                onClicked: root.showChanges = !root.showChanges
            }
            AppButton {
                objectName: "eventSourceCopyId"
                kind: "ghost"
                size: "sm"
                text: qsTr("Copy event ID")
                onClicked: root.copyText(root.eventId)
            }
            AppButton {
                objectName: "eventSourceCopyJson"
                kind: "secondary"
                size: "sm"
                visible: !root.showChanges
                enabled: root.json.length > 0
                text: qsTr("Copy JSON")
                onClicked: root.copyText(root.json)
            }
            AppButton {
                objectName: "eventSourceCopyChanges"
                kind: "secondary"
                size: "sm"
                visible: root.showChanges
                enabled: root.changeRows.length > 0
                text: qsTr("Copy changes")
                onClicked: root.copyText(
                    root.changeRows.map(root.changeText).join("\n"))
            }
        }
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            visible: root.encryption && root.encryption.encrypted === true
            wrapMode: Text.WrapAnywhere
            color: AppTheme.stormTextMuted
            font.family: AppTheme.monoFont
            font.pixelSize: AppTheme.textMeta
            text: qsTr("Encrypted · %1 · sender %2 · device %3 · %4")
                      .arg(root.encryption.algorithm || "")
                      .arg(root.encryption.sender || "")
                      .arg(root.encryption.senderDevice || "")
                      .arg(root.encryption.verification || "")
        }
        Label {
            visible: root.loading
            text: qsTr("Loading…")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
        }
        Label {
            visible: root.failed
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.textBody
            text: qsTr("The event could not be loaded.")
        }
        Label {
            objectName: "eventSourceChangesNote"
            visible: root.showChanges && root.changeRows.length === 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            wrapMode: Text.WordWrap
            verticalAlignment: Text.AlignTop
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textBody
            text: root.stateChanges.known === true
                ? qsTr("Nothing changed: this is the same as the version before it.")
                : qsTr("The server did not send the version before this one, so there is nothing to compare with.")
        }
        ListView {
            id: changeList
            objectName: "eventSourceChangeList"
            visible: root.showChanges && root.changeRows.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: AppTheme.spacing4
            boundsBehavior: Flickable.StopAtBounds
            activeFocusOnTab: true
            keyNavigationEnabled: true
            ScrollBar.vertical: AppScrollBar { thin: true }
            model: root.changeRows
            delegate: Text {
                required property var modelData
                width: ListView.view.width - AppTheme.spacing12
                text: root.changeText(modelData)
                textFormat: Text.PlainText
                wrapMode: Text.WrapAnywhere
                color: modelData.kind === "added" ? AppTheme.stormSuccess
                     : modelData.kind === "removed" ? AppTheme.stormDanger
                     : AppTheme.stormText
                font.family: AppTheme.monoFont
                font.pixelSize: AppTheme.textMeta
            }
        }
        Item {
            visible: !root.showChanges
            Layout.fillWidth: true
            Layout.fillHeight: true
            Flickable {
                id: sourceFlick
                objectName: "eventSourceFlick"
                anchors.fill: parent
                clip: true
                contentWidth: width
                contentHeight: sourceText.paintedHeight
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: AppScrollBar { thin: true }
                TextEdit {
                    id: sourceText
                    width: parent.width
                    wrapMode: TextEdit.WrapAnywhere
                    objectName: "eventSourceText"
                    readOnly: true
                    activeFocusOnTab: true
                    Accessible.role: Accessible.StaticText
                    Accessible.name: qsTr("Event source")
                    onCursorRectangleChanged: {
                        var r = cursorRectangle
                        if (r.y < sourceFlick.contentY)
                            sourceFlick.contentY = r.y
                        else if (r.y + r.height
                                 > sourceFlick.contentY + sourceFlick.height)
                            sourceFlick.contentY =
                                r.y + r.height - sourceFlick.height
                    }
                    selectByMouse: true
                    selectByKeyboard: true
                    Keys.onPressed: (event) => {
                        if (!event.matches(StandardKey.Copy))
                            return
                        if (sourceText.selectedText.length > 0) {
                            sourceText.copy()
                            if (typeof app !== "undefined"
                                    && typeof app.noteClipboardCopy === "function")
                                app.noteClipboardCopy()
                        }
                        event.accepted = true
                    }
                    textFormat: TextEdit.PlainText
                    color: AppTheme.stormText
                    font.family: AppTheme.monoFont
                    font.pixelSize: AppTheme.textMeta
                    text: root.json
                }
            }
            MiddleClickScroller {
                objectName: "eventSourceMiddleClickScroller"
                anchors.fill: parent
                view: sourceFlick
            }
        }
        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AppButton {
                text: qsTr("Close")
                kind: "primary"
                onClicked: root.close()
            }
        }
    }
}
