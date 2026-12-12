import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root
    objectName: "streamInfoOverlay"
    property var stats: []
    property var health: []
    property var controller: null
    Timer {
        interval: 1000
        repeat: true
        running: root.visible && root.controller !== null
                 && root.controller.streamInfoVisible
        onRunningChanged: {
            if (running) {
                root.controller.resetStreamInfoRates()
                root.controller.refreshStreamInfo()
            }
        }
        onTriggered: root.controller.refreshStreamInfo()
    }
    implicitWidth: 460
    implicitHeight: content.implicitHeight + 2 * AppTheme.spacing12
    color: Qt.rgba(AppTheme.surfaceElevated.r, AppTheme.surfaceElevated.g,
                   AppTheme.surfaceElevated.b, 0.94)
    border.color: AppTheme.borderSubtle
    radius: AppTheme.spacing8
    clip: true

    function measured(value, digits) {
        return value >= 0 ? Number(value).toFixed(digits) : "—"
    }

    function count(value) {
        return value === undefined || value === null ? "—" : String(value)
    }

    function copyText(value) {
        if (!value || value.length === 0)
            return
        var helper = Qt.createQmlObject(
                    "import QtQuick; TextEdit { visible: false }", root)
        helper.text = value
        helper.selectAll()
        helper.copy()
        helper.destroy()
    }

    function runHealthAction(action, identity) {
        if (!root.controller || !action)
            return
        if (action === "unmute") {
            root.controller.setMicrophoneMuted(false)
        } else if (action === "repair_call_audio") {
            root.controller.requestCallKeyRepair(identity || "")
        } else if (action === "copy_diagnostics") {
            if (typeof root.controller.callHealthReport === "function")
                copyText(root.controller.callHealthReport())
        }
    }

    ScrollView {
        anchors.fill: parent
        anchors.margins: AppTheme.spacing12
        contentWidth: availableWidth
        ColumnLayout {
            id: content
            width: parent.width
            spacing: AppTheme.spacing8
            Label {
                text: qsTr("Stream Info")
                color: AppTheme.textPrimary
                font.bold: true
            }
            Label {
                text: qsTr("Call health")
                color: AppTheme.textPrimary
                font.bold: true
            }
            Label {
                visible: root.health.length === 0
                text: qsTr("No call problems to report")
                color: AppTheme.textSecondary
            }
            Repeater {
                model: root.health
                delegate: ColumnLayout {
                    objectName: "streamHealthRow"
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing4
                    Label {
                        objectName: "streamHealthLabel"
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: modelData.state === "ok"
                               ? AppTheme.textSecondary : AppTheme.textPrimary
                        text: modelData.label || ""
                    }
                    Label {
                        objectName: "streamHealthDetail"
                        visible: (modelData.detail || "").length > 0
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: AppTheme.textSecondary
                        font.pixelSize: AppTheme.textMeta
                        text: modelData.detail || ""
                    }
                    AppButton {
                        objectName: "streamHealthAction"
                        visible: (modelData.action || "").length > 0
                        text: modelData.actionLabel || ""
                        kind: "secondary"
                        size: "sm"
                        onClicked: root.runHealthAction(modelData.action, modelData.identity || "")
                    }
                }
            }
            AppButton {
                objectName: "streamInfoCopyReport"
                text: qsTr("Copy diagnostics")
                kind: "secondary"
                size: "sm"
                onClicked: root.runHealthAction("copy_diagnostics")
            }
            Label {
                text: qsTr("Video streams")
                color: AppTheme.textPrimary
                font.bold: true
            }
            Label {
                visible: root.stats.length === 0
                text: qsTr("No video streams")
                color: AppTheme.textSecondary
            }
            Repeater {
                model: root.stats
                delegate: Label {
                    objectName: "streamInfoRow"
                    required property var modelData
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: AppTheme.textPrimary
                    font.pixelSize: AppTheme.textMeta
                    text: {
                        const s = modelData
                        const heading = s.outgoing
                            ? (s.screen ? qsTr("%1 · outgoing share") : qsTr("%1 · outgoing camera"))
                            : (s.screen ? qsTr("%1 · received share") : qsTr("%1 · received camera"))
                        let lines = [heading.arg(s.participant),
                            qsTr("%1 · %2 × %3 · %4 FPS · %5 kbps")
                                .arg(s.codec).arg(s.width || "—").arg(s.height || "—")
                                .arg(root.measured(s.fps, 1)).arg(root.measured(s.kbps, 0))]
                        lines.push(s.encrypted ? qsTr("Encryption on") : qsTr("Encryption off"))
                        if (s.outgoing) {
                            lines.push(qsTr("Encoder: %1 · Scaling: %2 · Capture: %3")
                                .arg(s.encoder).arg(s.scaling).arg(s.source))
                            if (s.screen)
                                lines.push(s.encodedFrameObserved ? qsTr("Encoded frames observed") : qsTr("Waiting for an encoded frame"))
                            lines.push(qsTr("RTP packets sent: %1 · Lost on the way to the server: %2")
                                .arg(root.count(s.packetsSent)).arg(root.count(s.lost)))
                            lines.push(qsTr("Keyframes encoded: %1 · Keyframe requests: %2 · Resend requests: %3")
                                .arg(s.keyframes).arg(s.keyframeRequests).arg(root.count(s.nack)))
                        } else {
                            lines.push(qsTr("Decoder: %1 · RTP packets: %2 · Lost: %3 · Jitter: %4 ms")
                                .arg(s.encoder || "—").arg(root.count(s.packets))
                                .arg(root.count(s.lost)).arg(root.measured(s.jitterMs, 1)))
                            lines.push(qsTr("Keyframes: %1 · Keyframes asked for: %2 · Resend requests: %3")
                                .arg(s.keyframes).arg(s.keyframeRequests).arg(root.count(s.nack)))
                            lines.push(qsTr("Frames decrypted: %1 · Dropped: %2")
                                .arg(s.decrypted).arg(s.dropped))
                        }
                        return lines.join("\n")
                    }
                }
            }
        }
    }
}
