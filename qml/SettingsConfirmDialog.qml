import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: dialog

    property string message: ""
    property string confirmText: qsTr("Confirm")
    property string confirmKind: "primary"
    property bool confirmEnabled: true
    // Off when the action can still fail: confirmed() then keeps it open.
    property bool closeOnConfirm: true
    signal confirmed()
    property Item focusBeforeOpen: null
    property alias messageName: body.objectName
    property alias cancelName: cancelButton.objectName
    property alias confirmName: confirmButton.objectName

    anchors.centerIn: parent
    modal: true
    width: Math.min(420, (parent ? parent.width : 420) - 32)
    padding: 20
    topPadding: AppTheme.spacing16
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

    background: Rectangle {
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorderStrong
        border.width: 1
        radius: AppTheme.radiusLg
    }
    // Sized from the dialog's own width: a wrapping label that waits for the
    // dialog to lay it out is a binding loop on implicitHeight.
    header: Item {
        visible: dialog.title.length > 0
        implicitHeight: titleLabel.implicitHeight + 20
        Label {
            id: titleLabel
            x: 20
            y: 20
            width: dialog.width - 20 * 2
            text: dialog.title
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.settingsTitleSize
            font.weight: AppTheme.weightStrong
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
        }
    }
    contentItem: Item {
        implicitHeight: body.implicitHeight
        Label {
            id: body
            objectName: "confirmDialogMessage"
            width: dialog.width - 20 * 2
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
        implicitHeight: footerButtons.implicitHeight + 20 * 2
        GridLayout {
            id: footerButtons
            anchors.right: parent.right
            anchors.rightMargin: 20
            y: 20
            width: Math.min(implicitWidth, dialog.width - 20 * 2)
            columns: cancelButton.implicitWidth + confirmButton.implicitWidth
                     + columnSpacing > dialog.width - 20 * 2 ? 1 : 2
            columnSpacing: AppTheme.spacing12
            rowSpacing: AppTheme.spacing8
            SettingsButton {
                id: cancelButton
                objectName: "confirmDialogCancel"
                Layout.alignment: Qt.AlignRight
                Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                text: qsTr("Cancel")
                onClicked: dialog.reject()
            }
            SettingsButton {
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
