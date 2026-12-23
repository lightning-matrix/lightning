import QtQuick
import QtQuick.Controls
import MatrixClient

// Always drawn while there is something to scroll.
ScrollBar {
    id: root

    implicitWidth: AppTheme.scrollbarWidth
    implicitHeight: AppTheme.scrollbarWidth
    padding: AppTheme.scrollbarMargin
    policy: size < 1.0 ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
    visible: size < 1.0
    minimumSize: Math.min(1, 28 / Math.max(1, orientation === Qt.Vertical ? height : width))
    contentItem: Rectangle {
        radius: AppTheme.scrollbarRadius
        color: root.pressed || root.hovered ? AppTheme.editorTextSecondary
                                            : AppTheme.editorBorderStrong
    }
}
