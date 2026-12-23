import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "addWidgetDialog"
    title: qsTr("Add a widget")

    readonly property var widgets: typeof app !== "undefined" ? app.widgets : null

    readonly property var kinds: [
        { type: "m.custom",   label: qsTr("Web page"),
          hint: qsTr("Any https page — a dashboard, a document, a board.") },
        { type: "m.etherpad", label: qsTr("Etherpad pad"),
          hint: qsTr("The pad's own address, e.g. https://pad.example/p/notes") },
        { type: "m.jitsi",    label: qsTr("Jitsi meeting"),
          hint: qsTr("The meeting address, e.g. https://meet.example/room-name. "
                     + "Lightning has its own calls; this is for a room that "
                     + "already uses Jitsi.") },
        { type: "m.video",    label: qsTr("Video"),
          hint: qsTr("A video page address.") },
        { type: "m.image",    label: qsTr("Image"),
          hint: qsTr("An image address (https).") },
        { type: "m.grafana",  label: qsTr("Grafana dashboard"),
          hint: qsTr("A Grafana dashboard's share address.") },
    ]

    property string errorText: ""
    /// The control that opened the dialog. AppButton takes no focus on a mouse
    /// click, so Popup has nothing valid to hand focus back to and it lands in
    /// the composer; the opener names itself and gets it on close.
    property Item returnFocusItem: null
    readonly property bool urlOk:
        widgets ? widgets.urlIsAcceptable(urlField.text) : false

    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    width: Math.min(480, parent ? parent.width - AppTheme.spacing24 * 2 : 480)

    onClosed: {
        Qt.callLater(function() {
            if (root.returnFocusItem && root.returnFocusItem.visible)
                root.returnFocusItem.forceActiveFocus(Qt.PopupFocusReason)
        })
    }

    function submit() {
        if (!(root.urlOk && root.widgets && root.widgets.canManage
              && !root.widgets.writing))
            return
        root.errorText = ""
        const kind = root.kinds[kindBox.currentIndex]
        const name = nameField.text.trim().length > 0
                   ? nameField.text.trim() : kind.label
        root.widgets.addWidget(kind.type, name, urlField.text)
    }

    function openDialog() {
        kindBox.currentIndex = 0
        nameField.text = ""
        urlField.text = ""
        root.errorText = ""
        open()
        urlField.forceActiveFocus()
    }

    Connections {
        target: root.widgets ? root.widgets : null
        function onWriteFinished(ok, category) {
            if (!root.opened)
                return
            if (ok) {
                root.close()
                return
            }
            root.errorText = category === "forbidden"
                ? qsTr("You do not have permission to add widgets here.")
                : qsTr("The widget could not be added.")
        }
    }


    contentItem: DialogBody {
        spacing: AppTheme.spacing12

        Label {
            text: qsTr("Kind")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }
        AppComboBox {
            storm: true
            id: kindBox
            objectName: "addWidgetKind"
            Layout.fillWidth: true
            model: root.kinds.map(function (k) { return k.label })
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: root.kinds[kindBox.currentIndex]
                  ? root.kinds[kindBox.currentIndex].hint : ""
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }

        Label {
            text: qsTr("Address")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }
        AppTextField {
            storm: true
            id: urlField
            objectName: "addWidgetUrl"
            Layout.fillWidth: true
            placeholderText: qsTr("https://…")
            inputMethodHints: Qt.ImhUrlCharactersOnly
            Keys.onReturnPressed: root.submit()
            Keys.onEnterPressed: root.submit()
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            visible: urlField.text.trim().length > 0 && !root.urlOk
            text: qsTr("The address must start with https:// and carry no "
                       + "username or password.")
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
        }

        Label {
            text: qsTr("Name (optional)")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
        }
        AppTextField {
            storm: true
            id: nameField
            objectName: "addWidgetName"
            Layout.fillWidth: true
            placeholderText: root.kinds[kindBox.currentIndex]
                             ? root.kinds[kindBox.currentIndex].label : ""
            Keys.onReturnPressed: root.submit()
            Keys.onEnterPressed: root.submit()
        }

        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            text: qsTr("Everyone in the room will see this widget. Lightning "
                       + "opens widgets in your browser, so the page never "
                       + "reaches your account, keys or messages.")
        }

        Label {
            objectName: "addWidgetError"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            visible: root.errorText.length > 0
            text: root.errorText
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Item { Layout.fillWidth: true }
            AppButton {
                storm: true
                text: qsTr("Cancel")
                onClicked: root.close()
            }
            AppButton {
                storm: true
                objectName: "addWidgetSubmit"
                text: qsTr("Add")
                kind: "primary"
                enabled: root.urlOk && root.widgets && root.widgets.canManage
                         && !root.widgets.writing
                onClicked: root.submit()
            }
        }
    }
}
