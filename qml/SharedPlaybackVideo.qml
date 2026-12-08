import QtQuick
import QtMultimedia
import MatrixClient

// The session-owned shared player's picture surface. It never owns a player
// or an audio output; it lends its VideoOutput sink to the one joined
// SharedPlaybackPlayer, so scrolling the source row away or destroying this
// item only detaches that view.
Item {
    id: root
    objectName: "sharedPlaybackVideo"

    property var player: null
    property bool attached: true
    property var boundPlayer: null
    property bool ready: false


    function detachBound() {
        if (boundPlayer)
            boundPlayer.detachSink(output)
        boundPlayer = null
    }
    function bindPlayer() {
        if (boundPlayer && boundPlayer === player && attached && player.loaded)
            return
        detachBound()
        if (attached && player && player.loaded && player.attachSink(output))
            boundPlayer = player
    }

    Connections {
        target: root.player
        function onLoadedChanged() {
            if (root.ready)
                root.bindPlayer()
        }
    }

    onPlayerChanged: if (ready) bindPlayer()
    onAttachedChanged: {
        if (!ready)
            return
        if (attached)
            bindPlayer()
        else
            detachBound()
    }
    Component.onCompleted: {
        ready = true
        bindPlayer()
    }
    Component.onDestruction: detachBound()

    VideoOutput {
        id: output
        objectName: "sharedPlaybackVideoOutput"
        anchors.fill: parent
        fillMode: VideoOutput.PreserveAspectFit
    }

    SoftwareVideoNotice {
        objectName: "sharedPlaybackSoftwareNotice"
        anchors.fill: output
        shown: root.attached && !!root.player
    }
}
