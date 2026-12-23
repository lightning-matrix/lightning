import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// Asks before something is done. Cancel has the focus.
AppDialog {
    id: dialog

    property string message: ""
    property string confirmText: qsTr("Confirm")
    property string cancelText: qsTr("Cancel")
    property string confirmKind: "primary"
    property bool confirmEnabled: true
    // Off when the action can still fail: confirmed() then keeps it open.
    property bool closeOnConfirm: true
    signal confirmed()
    property Item focusBeforeOpen: null
    property alias messageName: body.objectName
    property alias cancelName: cancelButton.objectName
    property alias confirmName: confirmButton.objectName

    width: Math.min(400, (parent ? parent.width : 400) - 32)
    bottomPadding: 0

    onAboutToShow: {
        var win = dialog.parent ? dialog.parent.Window.window : null
        focusBeforeOpen = win ? win.activeFocusItem : null
    }
    onOpened: cancelButton.forceActiveFocus(Qt.PopupFocusReason)
    onClosed: {
        if (focusBeforeOpen && focusBeforeOpen.visible)
            focusBeforeOpen.forceActiveFocus(Qt.PopupFocusReason)
        focusBeforeOpen = null
    }

    // Sized from the dialog's own width: a wrapping label that waits for the
    // dialog to lay it out is a binding loop on implicitHeight.
    contentItem: Item {
        implicitHeight: body.implicitHeight
        Label {
            id: body
            objectName: "confirmDialogMessage"
            width: dialog.width - AppTheme.dialogInset * 2
            text: dialog.message
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.settingsOptionSize
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            // A message can quote a long unbroken word the user typed.
            wrapMode: Text.WrapAtWordBoundaryOrAnywhere
            maximumLineCount: 20
            elide: Text.ElideRight
            textFormat: Text.PlainText
        }
    }
    footer: Item {
        implicitHeight: footerButtons.implicitHeight + AppTheme.dialogInset * 2
        GridLayout {
            id: footerButtons
            anchors.right: parent.right
            anchors.rightMargin: AppTheme.dialogInset
            y: AppTheme.dialogInset
            width: Math.min(implicitWidth, dialog.width - AppTheme.dialogInset * 2)
            columns: cancelButton.implicitWidth + confirmButton.implicitWidth
                     + columnSpacing > dialog.width - AppTheme.dialogInset * 2 ? 1 : 2
            columnSpacing: AppTheme.spacing8
            rowSpacing: AppTheme.spacing8
            AppButton {
                storm: true
                id: cancelButton
                objectName: "confirmDialogCancel"
                Layout.alignment: Qt.AlignRight
                Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                text: dialog.cancelText
                onClicked: dialog.reject()
            }
            AppButton {
                storm: true
                id: confirmButton
                objectName: "confirmDialogConfirm"
                Layout.alignment: Qt.AlignRight
                Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                kind: dialog.confirmKind
                text: dialog.confirmText
                enabled: dialog.confirmEnabled
                onClicked: {
                    dialog.confirmed()
                    if (dialog.closeOnConfirm)
                        dialog.accept()
                }
            }
        }
    }
}
