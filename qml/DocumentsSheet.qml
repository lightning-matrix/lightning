import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "documentsSheet"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    parent: Overlay.overlay
    width: Math.min(480, parent ? parent.width - AppTheme.spacing24 * 2 : 480)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property var controller: (typeof app !== "undefined" && app && app.document)
                             ? app.document : null
    property var documents: []
    property bool canCreate: false
    property var returnFocusItem: null

    readonly property bool _unavailable: !!controller
        && controller.status === "unavailable" && controller.error === "unsupported"

    signal documentChosen(var document)
    signal newDocumentRequested(string title)

    function openSheet() {
        open()
        Qt.callLater(function () {
            if (root.visible)
                titleField.forceActiveFocus()
        })
    }

    function openForCreate() {
        root.openSheet()
        Qt.callLater(function () {
            if (root.visible) {
                titleField.forceActiveFocus()
                titleField.selectAll()
            }
        })
    }

    onClosed: {
        if (returnFocusItem && typeof returnFocusItem.forceActiveFocus === "function")
            returnFocusItem.forceActiveFocus()
    }

    contentItem: ColumnLayout {
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Documents")
        LayoutMirroring.enabled: (typeof app !== "undefined" && app && app.localization)
                                 ? app.localization.rightToLeft : false
        LayoutMirroring.childrenInherit: true
        spacing: AppTheme.spacing12

        RowLayout {
            Layout.fillWidth: true
            Label {
                objectName: "documentsSheetTitle"
                text: qsTr("Documents")
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightStrong
            }
            Item { Layout.fillWidth: true }
            AppButton {
                objectName: "documentsSheetCloseButton"
                text: qsTr("Close")
                kind: "ghost"
                storm: true
                Accessible.name: qsTr("Close documents")
                onClicked: root.close()
            }
        }
        Label {
            objectName: "documentsUnavailableLabel"
            visible: root._unavailable
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Documents are not available in this build.")
            textFormat: Text.PlainText
            color: AppTheme.stormDanger
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        ListView {
            objectName: "documentsList"
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(240, Math.max(48, contentHeight))
            clip: true
            spacing: AppTheme.spacing4
            model: root.documents || []
            activeFocusOnTab: true
            keyNavigationEnabled: true
            Accessible.role: Accessible.List
            Accessible.name: qsTr("Documents")
            delegate: AppButton {
                id: rowButton
                objectName: "documentRow"
                required property var modelData
                required property int index
                width: ListView.view ? ListView.view.width : implicitWidth
                text: modelData.title || qsTr("Untitled document")
                Accessible.name: text
                onClicked: root.documentChosen(modelData)
            }
        }
        Label {
            objectName: "documentsEmptyLabel"
            visible: !root.documents || root.documents.length === 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("No documents in this room yet.")
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: AppTheme.stormBorder
        }
        Label {
            text: qsTr("New document")
            textFormat: Text.PlainText
            color: AppTheme.stormText
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textBody
            font.weight: AppTheme.weightStrong
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            AppTextField {
                id: titleField
                objectName: "documentTitleField"
                storm: true
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                maximumLength: 120
                placeholderText: qsTr("Document title")
                Accessible.name: qsTr("Document title")
                enabled: root.canCreate && !root._unavailable
                onAccepted: if (createButton.enabled) createButton.clicked()
            }
            AppButton {
                id: createButton
                objectName: "documentCreateButton"
                text: qsTr("New document")
                kind: "primary"
                storm: true
                enabled: root.canCreate && !root._unavailable
                         && titleField.text.trim().length > 0
                Accessible.name: qsTr("New document")
                onClicked: {
                    root.newDocumentRequested(titleField.text.trim())
                    titleField.text = ""
                }
            }
        }
    }
}
