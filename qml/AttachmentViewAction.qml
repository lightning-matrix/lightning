import QtQuick
import MatrixClient

// Child of an attachment's small picture: opens it large before it is sent.
Item {
    id: root
    objectName: "attachmentViewAction"

    property string source: ""
    property string title: ""
    property alias viewer: viewerLoader.item

    function activate() {
        if (source.length === 0)
            return
        viewerLoader.active = true
        viewerLoader.item.openArtwork(source, title)
    }

    anchors.fill: parent
    visible: source.length > 0
    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: qsTr("View picture")
    Accessible.onPressAction: activate()
    Keys.onReturnPressed: activate()
    Keys.onEnterPressed: activate()
    Keys.onSpacePressed: activate()

    HoverHandler { cursorShape: Qt.PointingHandCursor }
    TapHandler {
        gesturePolicy: TapHandler.WithinBounds
        onTapped: root.activate()
    }

    Rectangle {
        anchors.fill: parent
        radius: AppTheme.radiusSm
        color: "transparent"
        border.color: AppTheme.focusRing
        border.width: 2
        visible: root.activeFocus
    }

    Loader {
        id: viewerLoader
        active: false
        sourceComponent: ImageViewerOverlay {}
    }
}
