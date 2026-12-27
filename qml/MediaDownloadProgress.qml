import QtQuick
import MatrixClient

// How far one media download is, as a thin line and as text for the host to
// show. Hosts create it while a download is wanted; `shown` stays false until
// MediaBridge has something worth showing, so a short download shows nothing.
Item {
    id: root
    objectName: "mediaDownloadProgress"

    property string mediaKey: ""
    property color trackColor: AppTheme.borderStrong
    property color fillColor: AppTheme.accent

    property real received: 0
    property real total: 0
    readonly property bool shown: received > 0
    readonly property real fraction:
        total > 0 ? Math.min(1, received / total) : 0
    readonly property string sizeText: sizeLine(received)
    // For a label that must not change its width with every step.
    readonly property string widestText: sizeLine(Math.max(received, total))

    function megabytes(bytes) {
        return Number(bytes / 1048576).toLocaleString(
                    Qt.locale(AppLocale.name), "f", 1)
    }
    function sizeLine(bytes) {
        return total > 0
            ? qsTr("%1 of %2 MB").arg(megabytes(bytes)).arg(megabytes(total))
            : qsTr("%1 MB").arg(megabytes(bytes))
    }
    function refresh() {
        var bridge = app.mediaBridge
        if (!bridge || typeof bridge.downloadProgress !== "function")
            return
        var now = bridge.downloadProgress(root.mediaKey)
        if (!now || !(now.received > 0))
            return
        root.total = now.total || 0
        root.received = now.received
    }
    onMediaKeyChanged: {
        root.received = 0
        root.total = 0
        root.refresh()
    }
    Component.onCompleted: root.refresh()

    Connections {
        target: app.mediaBridge || null
        ignoreUnknownSignals: true
        function onDownloadProgressChanged(mediaKey) {
            if (mediaKey === root.mediaKey)
                root.refresh()
        }
    }

    implicitHeight: 4
    Accessible.role: Accessible.ProgressBar
    Accessible.name: qsTr("Download progress")
    Accessible.description: root.sizeText
    Accessible.ignored: !root.shown

    Rectangle {
        anchors.fill: parent
        visible: root.shown && root.total > 0
        radius: height / 2
        color: root.trackColor
        Rectangle {
            objectName: "mediaDownloadFill"
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: parent.width * root.fraction
            radius: parent.radius
            color: root.fillColor
        }
    }
}
