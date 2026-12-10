import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root
    objectName: "identityWarningBanner"

    property string roomId: ""
    property int refreshTick: 0

    readonly property int warningCount: {
        var _ = root.refreshTick;
        return root.roomId.length > 0
            ? app.identityChanges.warningCount(root.roomId) : 0;
    }

    visible: warningCount > 0
    implicitHeight: visible ? content.implicitHeight + AppTheme.spacing12 * 2 : 0
    height: implicitHeight
    color: AppTheme.chipWarningFill
    border.color: AppTheme.chipWarningBorder
    border.width: 1
    radius: AppTheme.radiusLg

    Connections {
        target: app.identityChanges
        function onWarningsChanged(changedRoomId) {
            if (changedRoomId === root.roomId)
                root.refreshTick = root.refreshTick + 1;
        }
    }

    IdentityWarningDialog {
        id: warningDialog
        parent: Overlay.overlay
        anchors.centerIn: parent
        roomId: root.roomId
    }

    RowLayout {
        id: content
        anchors.fill: parent
        anchors.margins: AppTheme.spacing12
        spacing: AppTheme.spacing12

        Icon {
            name: "warning"
            size: 18
            color: AppTheme.chipWarningInk
            Layout.alignment: Qt.AlignVCenter
        }

        Label {
            objectName: "identityWarningBannerText"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: root.warningCount === 1
                  ? qsTr("1 identity warning in this room")
                  : qsTr("%1 identity warnings in this room").arg(root.warningCount)
            color: AppTheme.chipWarningInk
            font.pixelSize: AppTheme.scaled(13)
            font.weight: Font.Medium
            elide: Label.ElideRight
        }

        AppButton {
            objectName: "identityWarningReviewButton"
            text: qsTr("Review")
            size: "sm"
            Layout.minimumWidth: implicitWidth
            Accessible.name: qsTr("Review identity warnings")
            onClicked: warningDialog.open()
        }
    }
}
