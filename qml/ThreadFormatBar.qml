import QtQuick
import QtQuick.Controls
import MatrixClient

// The thread message box's formatting buttons. They wrap in a narrow panel.
Flow {
    id: bar

    property bool richMode: false
    property var flags: ({})
    // A rich text link needs an address, so the selection has to be one.
    property bool linkAvailable: true
    readonly property bool inlineAvailable: !richMode || flags["inlineTarget"] !== false
    signal formatRequested(string format)
    signal modeToggleRequested()

    spacing: 2

    Repeater {
        model: [
            { key: "bold", icon: "format_bold", label: qsTr("Bold"), inline: true },
            { key: "italic", icon: "format_italic", label: qsTr("Italic"), inline: true },
            { key: "strike", icon: "strikethrough_s", label: qsTr("Strikethrough"), inline: true },
            { key: "code", icon: "code", label: qsTr("Inline code"), inline: true },
            { key: "link", icon: "link", label: qsTr("Link"), inline: false },
            { key: "list", icon: "format_list_bulleted", label: qsTr("Bulleted list"), inline: false },
            { key: "quote", icon: "format_quote", label: qsTr("Quote"), inline: false }
        ]
        IconButton {
            required property var modelData
            objectName: "threadFormat_" + modelData.key
            width: 26
            height: 26
            radius: AppTheme.radiusControl
            iconName: modelData.icon
            iconSize: 17
            enabled: modelData.inline ? bar.inlineAvailable
                                      : modelData.key !== "link" || bar.linkAvailable
            active: bar.flags[modelData.key] === true
            Accessible.name: modelData.label
            ToolTip.text: modelData.label
            ToolTip.visible: hovered
            ToolTip.delay: 500
            onClicked: bar.formatRequested(modelData.key)
        }
    }
    Repeater {
        model: bar.richMode ? [
            { key: "underline", text: "U̲", label: qsTr("Underline") },
            { key: "orderedlist", text: "1.", label: qsTr("Numbered list") },
            { key: "heading", text: "H1", label: qsTr("Heading") }
        ] : []
        AppButton {
            required property var modelData
            objectName: "threadFormat_" + modelData.key
            kind: "ghost"
            size: "sm"
            minWidth: 0
            text: modelData.text
            enabled: modelData.key !== "underline" || bar.inlineAvailable
            Accessible.name: modelData.label
            ToolTip.text: modelData.label
            ToolTip.visible: hovered
            ToolTip.delay: 500
            onClicked: bar.formatRequested(modelData.key)
        }
    }
    AppButton {
        objectName: "threadComposerModeToggle"
        kind: "secondary"
        size: "sm"
        minWidth: 0
        text: bar.richMode ? qsTr("Rich text") : qsTr("Markdown")
        Accessible.name: bar.richMode ? qsTr("Switch to Markdown composing")
                                      : qsTr("Switch to rich-text composing")
        ToolTip.text: Accessible.name
        ToolTip.visible: hovered
        ToolTip.delay: 500
        onClicked: bar.modeToggleRequested()
    }
}
