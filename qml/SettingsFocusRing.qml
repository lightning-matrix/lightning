import QtQuick
import MatrixClient

Rectangle {
    property real cornerRadius: 0

    objectName: "focusRing"
    anchors.fill: parent
    anchors.margins: -(AppTheme.focusRingWidth + 1)
    radius: cornerRadius + AppTheme.focusRingWidth + 1
    color: "transparent"
    border.width: AppTheme.focusRingWidth
    border.color: AppTheme.switchOnEdge
}
