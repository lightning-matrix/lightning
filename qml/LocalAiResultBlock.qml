import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root

    property string roomId: ""
    property string eventId: ""
    property string capability: ""
    property string mediaKey: ""
    property string viewRootId: ""
    property string paneId: ""
    property bool hidden: false
    property bool translationHidden: false

    readonly property var ai: (typeof app !== "undefined" && app && app.ai)
                              ? app.ai : null
    property int revisionTick: 0
    readonly property var state: {
        if (!ai)
            return ({ state: "none" })
        revisionTick
        return ai.resultForPane(paneId, eventId, capability, viewRootId)
    }
    readonly property string titlePrefix: capability === "transcription"
        ? qsTr("Transcript:") : capability === "ocr" ? qsTr("Text in image:")
        : capability === "translation" ? qsTr("Translation:") : qsTr("Result:")
    readonly property string resultText: state.text || ""
    readonly property bool targetRightToLeft: {
        var code = String(state.language || "").toLowerCase().split(/[-_]/)[0]
        return code === "ar" || code === "he" || code === "fa" || code === "ur"
    }
    readonly property var segments: state.segments || []

    visible: !hidden
    color: AppTheme.stormPanel
    radius: AppTheme.radiusMd
    border.color: AppTheme.stormBorder
    implicitHeight: blockLayout.implicitHeight + AppTheme.spacing12

    LayoutMirroring.enabled: bodyText.horizontalAlignment === Text.AlignRight
    LayoutMirroring.childrenInherit: true

    Connections {
        target: root.ai
        function onRevisionChanged() { root.revisionTick++ }
    }

    Accessible.name: titlePrefix + " " + resultText

    ColumnLayout {
        id: blockLayout
        anchors.fill: parent
        anchors.margins: AppTheme.spacing12
        spacing: AppTheme.spacing8

        RowLayout {
            Layout.fillWidth: true
            Label {
                objectName: "localAiEngineLabel"
                Layout.fillWidth: true
                text: root.titlePrefix + " "
                      + (root.state.engineLabel || qsTr("On this device"))
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                wrapMode: Text.WordWrap
            }
            AppButton {
                objectName: "localAiCancelResult"
                visible: root.state.state === "queued"
                         || root.state.state === "running"
                text: qsTr("Cancel")
                onClicked: {
                    if (!root.ai)
                        return
                    if (root.state.state === "queued")
                        root.ai.discardForPane(root.paneId, root.eventId,
                                               root.capability, root.viewRootId)
                    else
                        root.ai.cancel(root.state.jobId)
                }
            }
        }

        AppProgressBar {
            Layout.fillWidth: true
            visible: root.state.state === "queued"
                     || root.state.state === "running"
            value: root.state.progress || 0
        }

        Loader {
            id: translationLoader
            Layout.fillWidth: true
            active: root.capability === "translation"
            visible: active
            source: "LocalAiTranslationResultBar.qml"
            onLoaded: if (item) {
                item.roomId = Qt.binding(function() { return root.roomId })
                item.eventId = Qt.binding(function() { return root.eventId })
                item.paneId = Qt.binding(function() { return root.paneId })
                item.viewRootId = Qt.binding(function() { return root.viewRootId })
            }
        }

        Connections {
            target: translationLoader.item
            function onShowTranslationChanged() {
                root.translationHidden = translationLoader.item
                                         ? !translationLoader.item.showTranslation
                                         : false
            }
        }

        TextEdit {
            id: bodyText
            objectName: "localAiResultText"
            Layout.fillWidth: true
            visible: root.resultText.length > 0 && !root.translationHidden
            text: root.resultText
            textFormat: Text.PlainText
            readOnly: true
            selectByMouse: true
            selectByKeyboard: true
            wrapMode: Text.Wrap
            color: AppTheme.stormText
            font.pixelSize: AppTheme.settingsOptionSize
            horizontalAlignment: textDirection.rightToLeft
                                 || root.targetRightToLeft
                                 ? Text.AlignRight : Text.AlignLeft
            Accessible.name: root.resultText

            ParagraphDirection {
                id: textDirection
                document: bodyText.textDocument
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            visible: root.capability === "transcription"
                     && root.segments.length > 0
            spacing: AppTheme.spacing4
            Repeater {
                objectName: "localAiSegments"
                model: root.capability === "transcription" ? root.segments : []
                delegate: AppButton {
                    id: segmentButton
                    required property var modelData
                    required property int index
                    Layout.fillWidth: true
                    objectName: "localAiSegment_" + segmentButton.index
                    kind: "ghost"
                    text: modelData.text || qsTr("Segment %1").arg(index + 1)
                    Accessible.name: modelData.text || text
                    Accessible.description: modelData.uncertain
                                            ? qsTr("Uncertain") : ""
                    activeFocusOnTab: true
                    font.italic: modelData.uncertain === true
                    inkOverride: modelData.uncertain
                                 ? AppTheme.stormTextMuted : "transparent"
                    onClicked: {
                        if (root.capability !== "transcription"
                                || !root.ai || modelData.startMs < 0)
                            return
                        var playback = (typeof app !== "undefined" && app)
                                       ? app.voicePlayback : null
                        if (!playback || root.mediaKey.length === 0)
                            return
                        if (playback.isCurrent(root.eventId)
                                && playback.mediaKey === root.mediaKey) {
                            playback.seek(modelData.startMs)
                            return
                        }
                        playback.play(root.eventId, root.roomId,
                                      root.mediaKey,
                                      ({ roomId: root.roomId,
                                         isVoice: true,
                                         startAtMs: modelData.startMs }))
                    }
                }
            }
        }

        Label {
            Layout.fillWidth: true
            visible: root.state.state === "failed"
            text: root.state.errorText || ""
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.WordWrap
        }

        Flow {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state.state === "done" || root.state.state === "failed"
            AppButton {
                objectName: "localAiRetry"
                visible: root.state.state === "failed"
                text: qsTr("Retry")
                onClicked: if (root.ai) root.ai.retryForPane(root.paneId, root.eventId, root.capability, root.viewRootId)
            }
            AppButton {
                objectName: "localAiCopy"
                visible: root.state.state === "done"
                text: qsTr("Copy")
                onClicked: root.copyResult()
            }
            AppButton {
                objectName: "localAiHide"
                visible: root.state.state === "done"
                text: qsTr("Hide")
                onClicked: root.hidden = true
            }
            AppButton {
                objectName: "localAiDiscard"
                text: qsTr("Discard")
                onClicked: {
                    if (root.ai)
                        root.ai.discardForPane(root.paneId, root.eventId, root.capability, root.viewRootId)
                }
            }
        }
    }

    function copyResult() {
        if (resultText.length === 0)
            return
        var helper = Qt.createQmlObject(
                    "import QtQuick; TextEdit { visible: false }", root)
        helper.text = resultText
        helper.selectAll()
        helper.copy()
        helper.destroy()
    }

    // Segments are keyboard reachable through the normal Tab chain; this keeps
    // the second button focusable in the offscreen tests.
    activeFocusOnTab: true
}
