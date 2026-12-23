import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Rectangle {
    id: root

    property string presetName: ""
    property int changes: 0
    property int gradientChanges: 0

    signal keepRequested()
    signal replaceRequested()
    signal cancelRequested()

    objectName: "themePresetPrompt"
    implicitWidth: Math.min(460, column.implicitWidth + AppTheme.spacing20 * 2)
    implicitHeight: column.implicitHeight + AppTheme.spacing20 * 2
    radius: AppTheme.radiusLg
    color: AppTheme.editorPanel
    border.width: 1
    border.color: AppTheme.editorBorderStrong
    Accessible.role: Accessible.Dialog
    Accessible.name: qsTr("Start from %1?").arg(root.presetName)

    // The prompt is an in-tree overlay, not a Popup, so nothing moves focus
    // into it: without this Tab walked the editor behind it and only Escape
    // worked from the keyboard. On show, focus lands on Keep my changes and
    // Tab cycles inside the three buttons; on hide it returns to what had it.
    property Item _returnFocusTo: null
    function focusFirstButton() {
        keepButton.forceActiveFocus(Qt.TabFocusReason)
    }
    onVisibleChanged: {
        if (root.visible) {
            const w = root.Window.window
            const prev = w ? w.activeFocusItem : null
            root._returnFocusTo = (prev && prev !== root) ? prev : null
            Qt.callLater(function () {
                if (root.visible)
                    root.focusFirstButton()
            })
        } else {
            const back = root._returnFocusTo
            root._returnFocusTo = null
            const w = root.Window.window
            const held = w ? w.activeFocusItem : null
            let inside = held === null
            for (let i = held; i && !inside; i = i.parent)
                inside = (i === root)
            if (back && inside)
                back.forceActiveFocus(Qt.TabFocusReason)
        }
    }

    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.AllButtons
    }

    ColumnLayout {
        id: column
        anchors.fill: parent
        anchors.margins: AppTheme.spacing20
        spacing: AppTheme.spacing8

        Label {
            objectName: "themePresetPromptTitle"
            Layout.fillWidth: true
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            text: qsTr("Start from %1?").arg(root.presetName)
            color: AppTheme.editorText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.settingsHeadingSize
            font.weight: AppTheme.weightStrong
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            objectName: "themePresetPromptChanges"
            text: qsTr("This theme has its own changes: %1.")
                  .arg(AppTheme.customChangeText(root.changes,
                                                 root.gradientChanges))
            color: AppTheme.editorTextSecondary
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.settingsHintSize
            lineHeight: AppTheme.lineHeightCompact
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: qsTr("Keep them on top of the new preset, or start over from it?")
            color: AppTheme.editorTextMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.settingsHintSize
            lineHeight: AppTheme.lineHeightCompact
        }
        Flow {
            Layout.fillWidth: true
            Layout.topMargin: AppTheme.spacing6
            spacing: AppTheme.spacing8
            ThemeEditorButton {
                id: keepButton
                objectName: "themePresetKeepButton"
                KeyNavigation.tab: replaceButton
                KeyNavigation.backtab: cancelButton
                primary: true
                text: qsTr("Keep my changes")
                onClicked: root.keepRequested()
            }
            ThemeEditorButton {
                id: replaceButton
                objectName: "themePresetReplaceButton"
                KeyNavigation.tab: cancelButton
                KeyNavigation.backtab: keepButton
                danger: true
                text: qsTr("Replace")
                onClicked: root.replaceRequested()
            }
            ThemeEditorButton {
                id: cancelButton
                objectName: "themePresetCancelButton"
                KeyNavigation.tab: keepButton
                KeyNavigation.backtab: replaceButton
                text: qsTr("Cancel")
                onClicked: root.cancelRequested()
            }
        }
    }
}
