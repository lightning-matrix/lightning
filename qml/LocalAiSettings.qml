import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    readonly property var ai: (typeof app !== "undefined" && app && app.ai)
                              ? app.ai : null
    readonly property bool masterOn: ai ? ai.enabled : false

    Layout.fillWidth: true
    spacing: AppTheme.spacing12

    Label {
        objectName: "localAiHeading"
        text: qsTr("Local AI")
        color: AppTheme.settingsHeading
        font.pixelSize: AppTheme.textTitle
        font.weight: AppTheme.weightBold
    }
    Label {
        Layout.fillWidth: true
        text: qsTr("Experimental. Runs only on this device, works offline once a model is installed, and sends nothing anywhere. Results are kept in memory until you close them or Lightning.")
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.settingsHintSize
        wrapMode: Text.WordWrap
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
    }
    SettingsCheckBox {
        objectName: "localAiMasterSwitch"
        text: qsTr("Enable Local AI")
        checked: root.masterOn
        onToggled: if (root.ai) root.ai.enabled = checked
    }

    Loader {
        id: cardsLoader
        objectName: "localAiCardsLoader"
        Layout.fillWidth: true
        active: root.masterOn
        visible: active
        sourceComponent: ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing12
            LocalAiCapabilityCard { capability: "transcription" }
            LocalAiCapabilityCard { capability: "ocr" }
            LocalAiCapabilityCard { capability: "translation" }
            LocalAiCapabilityCard { capability: "dictation" }
            LocalAiCapabilityCard { capability: "summarization";
                                    objectName: "localAiCard_summarization" }
        }
    }

    Component.onCompleted: if (root.ai) root.ai.setLabsVisible(true)
    Component.onDestruction: if (root.ai) root.ai.setLabsVisible(false)
}
