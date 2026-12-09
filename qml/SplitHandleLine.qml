import QtQuick
import MatrixClient

Item {
    id: root
    property bool pressed: false
    property bool hovered: false
    property bool focused: false
    property string focusRingObjectName: ""

    implicitWidth: 1

    Rectangle {
        anchors.fill: parent
        color: root.pressed ? AppTheme.accent
             : root.hovered ? AppTheme.borderStrong
                            : AppTheme.border
        Behavior on color { ColorAnimation { duration: 90 } }
    }
    Rectangle {
        objectName: root.focusRingObjectName
        visible: root.focused
        x: -1
        width: 3
        height: parent.height
        color: AppTheme.focusRing
    }
}
