import QtQuick
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "localAiResultLoaders"

    property string roomId: ""
    property string eventId: ""
    property string mediaKey: ""
    property string paneId: ""
    property string viewRootId: ""

    Layout.fillWidth: true
    spacing: AppTheme.spacing4

    readonly property var ai: (typeof app !== "undefined" && app && app.ai)
                              ? app.ai : null
    property int revisionTick: 0

    Connections {
        target: root.ai
        function onRevisionChanged() { root.revisionTick++ }
    }

    function resultState(capability) {
        if (!root.ai)
            return "none"
        root.revisionTick
        if (root.paneId.length > 0)
            return root.ai.resultForPane(root.paneId, root.eventId,
                                         capability, root.viewRootId).state
        return root.ai.result(root.eventId, capability).state
    }

    Loader {
        objectName: "localAiResultLoader_transcription"
        Layout.fillWidth: true
        active: root.resultState("transcription") !== "none"
        visible: active
        sourceComponent: LocalAiResultBlock {
            roomId: root.roomId
            eventId: root.eventId
            capability: "transcription"
            mediaKey: root.mediaKey
            paneId: root.paneId
            viewRootId: root.viewRootId
        }
    }
    Loader {
        objectName: "localAiResultLoader_ocr"
        Layout.fillWidth: true
        active: root.resultState("ocr") !== "none"
        visible: active
        sourceComponent: LocalAiResultBlock {
            roomId: root.roomId
            eventId: root.eventId
            capability: "ocr"
            mediaKey: root.mediaKey
            paneId: root.paneId
            viewRootId: root.viewRootId
        }
    }
    Loader {
        objectName: "localAiResultLoader_translation"
        Layout.fillWidth: true
        active: root.resultState("translation") !== "none"
        visible: active
        sourceComponent: LocalAiResultBlock {
            roomId: root.roomId
            eventId: root.eventId
            capability: "translation"
            mediaKey: root.mediaKey
            paneId: root.paneId
            viewRootId: root.viewRootId
        }
    }
}
