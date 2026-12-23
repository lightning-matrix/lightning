import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import MatrixClient

// The one dialog shell. Never taller than the window: put a long body in a
// DialogBody so that it scrolls.
Dialog {
    id: root

    // A close button beside the title.
    property bool showClose: false
    property bool destructive: false
    property bool storm: true
    readonly property bool _hasHeader: title.length > 0

    modal: true
    anchors.centerIn: parent
    height: parent ? Math.min(implicitHeight, parent.height - AppTheme.spacing16 * 2)
                   : implicitHeight
    padding: AppTheme.dialogInset
    topPadding: _hasHeader ? AppTheme.spacing4 : AppTheme.dialogInset
    bottomPadding: standardButtons !== 0 ? 0 : AppTheme.dialogInset
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    Overlay.modal: Rectangle {
        color: AppTheme.modalScrim
    }

    header: Item {
        visible: root._hasHeader
        implicitHeight: root._hasHeader
                        ? Math.max(headerLabel.height,
                                   root.showClose ? headerClose.height : 0)
                          + AppTheme.dialogInset + AppTheme.spacing8
                        : 0
        Label {
            // Remote or externally chosen text: never markup.
            textFormat: Text.PlainText
            id: headerLabel
            objectName: "dialogTitle"
            text: root.title
            // The dialog's own width: a wrapping title that waits for the
            // header to be laid out is a binding loop.
            readonly property real closeSpace:
                root.showClose ? headerClose.width + AppTheme.spacing8 : 0
            x: AppTheme.dialogInset + (root.mirrored ? closeSpace : 0)
            y: AppTheme.dialogInset
               + (root.showClose && lineCount < 2
                  ? Math.round((headerClose.height - height) / 2) : 0)
            width: Math.max(0, root.width - AppTheme.dialogInset * 2 - closeSpace)
            horizontalAlignment: Text.AlignLeft
            wrapMode: Text.Wrap
            maximumLineCount: 3
            elide: Label.ElideRight
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.settingsHeadingSize
            font.weight: AppTheme.weightStrong
            color: root.storm ? AppTheme.stormText : AppTheme.textPrimary
        }
        IconButton {
            id: headerClose
            objectName: "dialogCloseButton"
            visible: root.showClose
            x: root.mirrored ? AppTheme.dialogInset
                                    : root.width - AppTheme.dialogInset - width
            y: AppTheme.dialogInset
            storm: root.storm
            size: "sm"
            iconName: "close"
            Accessible.name: qsTr("Close")
            ToolTip.text: Accessible.name
            ToolTip.visible: hovered
            ToolTip.delay: 500
            onClicked: root.reject()
        }
    }

    footer: DialogButtonBox {
        visible: root.standardButtons !== 0
        alignment: Qt.AlignRight
        spacing: AppTheme.spacing8
        padding: AppTheme.dialogInset
        topPadding: AppTheme.dialogFooterGap
        background: Item {}

        delegate: AppButton {
            storm: root.storm
            readonly property int _role: DialogButtonBox.buttonRole
            kind: {
                if (_role === DialogButtonBox.DestructiveRole)
                    return "dangerPrimary"
                if (_role === DialogButtonBox.AcceptRole
                        || _role === DialogButtonBox.YesRole
                        || _role === DialogButtonBox.ApplyRole)
                    return root.destructive ? "dangerPrimary" : "primary"
                return "secondary"
            }
        }
    }

    background: Item {
        implicitWidth: 320

        MultiEffect {
            source: dialogPanel
            anchors.fill: dialogPanel
            z: -1
            shadowEnabled: !AppTheme.reducedMotion
            shadowColor: AppTheme.shadowStrong
            shadowBlur: 1.0
            shadowVerticalOffset: AppTheme.elevationModalY
            shadowHorizontalOffset: 0
        }

        Rectangle {
            id: dialogPanel
            objectName: "dialogPanel"
            anchors.fill: parent
            color: AppTheme.popoverSurface
            border.color: root.storm ? AppTheme.stormBorderStrong
                                     : AppTheme.borderStrong
            border.width: 1
            radius: AppTheme.radiusLg
        }
    }
}
