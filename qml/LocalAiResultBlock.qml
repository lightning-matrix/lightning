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
    property bool translationOptionsOpen: false
    readonly property bool translationHidden:
        translationLoader.item ? !translationLoader.item.showTranslation : false

    readonly property var ai: (typeof app !== "undefined" && app) ? app.ai ?? null : null
    readonly property var state: ai ? (ai.revision,
        ai.resultForPane(paneId, eventId, capability, viewRootId)) : ({ state: "none" })
    readonly property string title: capability === "transcription" ? qsTr("Transcript")
        : capability === "ocr" ? qsTr("Text in picture")
        : capability === "translation" ? qsTr("Translation") : qsTr("Result")
    readonly property bool finished: state.state === "done" || state.state === "failed"
    readonly property bool running: state.state === "queued" || state.state === "running"
    readonly property string resultText: state.text || ""
    readonly property bool targetRightToLeft:
        translationLoader.item ? translationLoader.item.targetRightToLeft : false
    readonly property bool rightToLeft: textDirection.rightToLeft || targetRightToLeft
    readonly property var segmentRanges: {
        if (capability !== "transcription" || state.state !== "done")
            return []
        const ranges = []
        const plain = resultText.replace(/\r\n?/g, "\n")
        let offset = 0
        for (const segment of state.segments || []) {
            const text = (segment.text || "").replace(/\r\n?/g, "\n").trim()
            if (!text)
                continue
            const start = plain.indexOf(text, offset)
            if (start < 0)
                continue
            offset = start + text.length
            ranges.push({ start: start, end: offset, startMs: segment.startMs,
                          uncertain: segment.uncertain === true })
        }
        return ranges
    }

    color: AppTheme.stormPanel
    radius: AppTheme.radiusMd
    border.color: AppTheme.stormBorder
    implicitHeight: blockLayout.implicitHeight + 2 * AppTheme.spacing8
    implicitWidth: 0

    LayoutMirroring.enabled: root.rightToLeft
        || (typeof app !== "undefined" && app && app.localization
            && app.localization.rightToLeft === true)
    LayoutMirroring.childrenInherit: true

    Accessible.name: root.title

    ColumnLayout {
        id: blockLayout
        anchors.fill: parent
        anchors.margins: AppTheme.spacing8
        spacing: AppTheme.spacing4

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing4

            AbstractButton {
                id: heading
                objectName: "localAiEngineLabel"
                text: root.title
                Layout.fillWidth: true
                hoverEnabled: true
                focusPolicy: heading.ToolTip.text || hasOptions ? Qt.TabFocus : Qt.NoFocus
                Accessible.role: hasOptions ? Accessible.Button : Accessible.Heading
                Accessible.description: hasOptions ? qsTr("Translation options") : ""
                readonly property bool hasOptions: root.capability === "translation" && root.finished

                ToolTip.text: root.state.modelName || ""
                ToolTip.visible: ToolTip.text !== "" && (hovered || visualFocus)
                ToolTip.delay: 500

                contentItem: RowLayout {
                    spacing: AppTheme.spacing4
                    Label {
                        text: heading.text
                        textFormat: Text.PlainText
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.settingsHintSize
                        font.weight: AppTheme.weightStrong
                    }
                    Icon {
                        visible: heading.hasOptions
                        name: root.translationOptionsOpen ? "expand_less" : "expand_more"
                        size: 14
                        color: AppTheme.stormTextMuted
                    }
                    Item { Layout.fillWidth: true }
                }

                background: Rectangle {
                    color: "transparent"
                    radius: AppTheme.radiusControl
                    border.color: heading.visualFocus ? AppTheme.bolt : "transparent"
                }

                onClicked: if (hasOptions) root.translationOptionsOpen = !root.translationOptionsOpen
                Keys.onReturnPressed: if (hasOptions) click()
                Keys.onEnterPressed: if (hasOptions) click()
            }

            AppButton {
                objectName: "localAiCancelResult"
                visible: root.running
                kind: "ghost"
                size: "sm"
                minWidth: 0
                text: qsTr("Cancel")
                onClicked: {
                    if (root.state.state === "queued")
                        root.closeResult()
                    else
                        root.ai.cancel(root.state.jobId)
                }
            }

            AppButton {
                objectName: "localAiRetry"
                visible: root.state.state === "failed"
                kind: "ghost"
                size: "sm"
                minWidth: 0
                text: qsTr("Retry")
                onClicked: root.ai.retryForPane(root.paneId, root.eventId, root.capability,
                                               root.viewRootId)
            }

            IconButton {
                objectName: "localAiCopy"
                visible: root.state.state === "done" && root.resultText.length > 0
                         && !root.translationHidden
                iconName: "content_copy"
                size: "sm"
                storm: true
                Accessible.name: qsTr("Copy")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered || visualFocus
                ToolTip.delay: 500
                onClicked: root.copyResult()
            }

            IconButton {
                objectName: "localAiDiscard"
                visible: root.finished
                iconName: "close"
                size: "sm"
                storm: true
                Accessible.name: qsTr("Close")
                ToolTip.text: Accessible.name
                ToolTip.visible: hovered || visualFocus
                ToolTip.delay: 500
                onClicked: root.closeResult()
            }
        }

        AppProgressBar {
            Layout.fillWidth: true
            visible: root.running
            indeterminate: root.running && value === 0
            value: root.state.progress || 0
        }

        Loader {
            id: translationLoader
            Layout.fillWidth: true
            active: root.capability === "translation"
            visible: active && root.translationOptionsOpen
            sourceComponent: LocalAiTranslationResultBar {
                roomId: root.roomId
                eventId: root.eventId
                paneId: root.paneId
                viewRootId: root.viewRootId
            }
        }

        TextEdit {
            id: bodyText
            objectName: "localAiResultText"

            property int keyboardRange: -1
            readonly property int hoverRange: hover.hovered
                ? transcript.rangeAt(hover.point.position.x, hover.point.position.y) : -1
            readonly property int indicatedRange: hoverRange >= 0 ? hoverRange : keyboardRange

            Layout.fillWidth: true
            visible: root.resultText.length > 0 && !root.translationHidden
            text: root.resultText
            textFormat: Text.PlainText
            readOnly: true
            selectByMouse: true
            selectByKeyboard: true
            activeFocusOnTab: true
            wrapMode: Text.Wrap
            color: AppTheme.stormText
            selectionColor: AppTheme.textSelection
            selectedTextColor: AppTheme.selectedText
            font.pixelSize: AppTheme.settingsOptionSize
            LayoutMirroring.enabled: false
            horizontalAlignment: root.rightToLeft ? Text.AlignRight : Text.AlignLeft
            Accessible.name: root.resultText
            Accessible.description: keyboardRange >= 0
                ? root.segmentTip(keyboardRange) : ""

            ParagraphDirection {
                id: textDirection
                document: bodyText.textDocument
            }
            TranscriptTextFormat {
                id: transcript
                textDocument: bodyText.textDocument
                ranges: root.segmentRanges
                highlightedIndex: bodyText.indicatedRange
                highlightColor: AppTheme.stormSelection
            }

            HoverHandler {
                id: hover
                enabled: root.segmentRanges.length > 0
                cursorShape: bodyText.hoverRange >= 0 ? Qt.PointingHandCursor : Qt.IBeamCursor
            }

            TapHandler {
                enabled: root.segmentRanges.length > 0
                gesturePolicy: TapHandler.DragThreshold
                onTapped: point => {
                    bodyText.keyboardRange = -1
                    if (bodyText.selectedText.length === 0)
                        root.playSegment(transcript.rangeAt(point.position.x, point.position.y))
                }
            }

            ToolTip.text: indicatedRange >= 0 ? root.segmentTip(indicatedRange) : ""
            ToolTip.visible: ToolTip.text !== "" && (hover.hovered || activeFocus)
            ToolTip.delay: 500

            onSelectedTextChanged: if (selectedText.length > 0) keyboardRange = -1
            onActiveFocusChanged: keyboardRange = activeFocus && root.segmentRanges.length > 0
                                                    ? 0 : -1
            Keys.onTabPressed: event => event.accepted = moveSegment(1)
            Keys.onBacktabPressed: event => event.accepted = moveSegment(-1)
            Keys.onReturnPressed: event => event.accepted = root.playSegment(keyboardRange)
            Keys.onEnterPressed: event => event.accepted = root.playSegment(keyboardRange)
            Keys.onEscapePressed: event => {
                event.accepted = keyboardRange >= 0
                keyboardRange = -1
            }

            function moveSegment(step) {
                const next = keyboardRange + step
                if (next < 0 || next >= root.segmentRanges.length)
                    return false
                keyboardRange = next
                return true
            }

            Rectangle {
                anchors.fill: parent
                anchors.margins: -2
                visible: bodyText.activeFocus && bodyText.keyboardRange < 0
                color: "transparent"
                radius: AppTheme.radiusControl
                border.color: AppTheme.bolt
            }
        }

        Label {
            Layout.fillWidth: true
            visible: root.state.state === "failed"
            text: root.state.errorText || ""
            textFormat: Text.PlainText
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.settingsHintSize
            wrapMode: Text.Wrap
        }
    }

    TextEdit {
        id: clipboard
        visible: false
        textFormat: Text.PlainText
    }

    function closeResult() {
        ai.discardForPane(paneId, eventId, capability, viewRootId)
    }

    function copyResult() {
        clipboard.text = resultText
        clipboard.selectAll()
        clipboard.copy()
        clipboard.clear()
    }

    function segmentTip(index) {
        const segment = segmentRanges[index]
        if (!segment)
            return ""
        const seconds = Math.max(0, Math.floor(segment.startMs / 1000))
        const time = Math.floor(seconds / 60) + ":" + String(seconds % 60).padStart(2, "0")
        return segment.uncertain ? qsTr("Play from %1 · Uncertain").arg(time)
                                 : qsTr("Play from %1").arg(time)
    }

    function playSegment(index) {
        const segment = segmentRanges[index]
        const playback = (typeof app !== "undefined" && app) ? app.voicePlayback : null
        if (!segment || segment.startMs < 0 || !playback || mediaKey === "")
            return false
        if (playback.isCurrent(eventId) && playback.mediaKey === mediaKey) {
            playback.seek(segment.startMs)
            if (!playback.playing)
                playback.resume()
        } else {
            playback.play(eventId, roomId, mediaKey,
                          { roomId: roomId, isVoice: true, startAtMs: segment.startMs })
        }
        return true
    }
}
