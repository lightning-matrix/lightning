import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A value that is always shown in its field and saved on purpose: the check
// and cross buttons appear while the field is focused or changed. Enter saves,
// Escape puts the stored value back, leaving the field does neither.
ColumnLayout {
    id: edit

    property string value: ""
    property string label: ""
    property alias placeholderText: input.placeholderText
    property alias maximumLength: input.maximumLength
    property alias fieldName: input.objectName
    property alias field: input
    property string saveName: ""
    property string cancelName: ""
    property string errorName: ""
    property string error: ""
    property string counter: ""
    property bool busy: false
    property bool valid: true
    // Whose value this is: a draft never survives a change of owner.
    property string owner: ""
    readonly property string draft: input.text.trim()
    readonly property bool changed: draft !== _stored.trim()
    readonly property string stored: _stored
    readonly property bool editing: input.activeFocus || changed || busy

    signal save(string text)
    signal cancelled()

    // The value the draft is compared with. It moves ahead of `value` in
    // markSaved(), which can run before the owner's value catches up.
    property string _stored: ""

    onOwnerChanged: reset(value)
    onValueChanged: _adopt()
    Component.onCompleted: reset(value)
    function reset(text) {
        savedNote.stop()
        _stored = text
        input.text = text
    }
    function _adopt() {
        var saved = changed && value.trim() === draft
        var follow = !changed || saved
        _stored = value
        if (saved)
            savedNote.restart()
        if (follow && input.text !== value)
            input.text = value
    }

    function commit() {
        if (!busy && valid && changed)
            save(draft)
    }
    function cancel() {
        if (busy)
            return
        input.text = _stored
        cancelled()
    }
    function markSaved() {
        _stored = draft
        savedNote.restart()
    }

    Layout.fillWidth: true
    spacing: AppTheme.spacing4

    SettingsLabel {
        Layout.bottomMargin: AppTheme.spacing4
        visible: edit.label.length > 0
        text: edit.label
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: AppTheme.spacing8
        SettingsTextField {
            id: input
            enabled: edit.enabled
            readOnly: edit.busy
            invalid: edit.error.length > 0 || (edit.changed && !edit.valid && edit.draft.length > 0)
            Accessible.name: edit.label
            onTextEdited: savedNote.stop()
            onAccepted: edit.commit()
            // SettingsScreen's Escape calls this and leaves Settings open.
            function revertTyped() { edit.cancel() }
            Keys.onEscapePressed: (event) => {
                event.accepted = edit.changed
                edit.cancel()
            }
        }
        Loader {
            active: edit.editing
            visible: active
            sourceComponent: Row {
                spacing: AppTheme.spacing8
                IconButton {
                    objectName: edit.saveName
                    implicitWidth: 30
                    implicitHeight: 30
                    radius: 15
                    storm: true
                    fill: enabled
                    fillInk: AppTheme.buttonPrimaryInk
                    iconName: "check"
                    iconSize: 18
                    enabled: edit.changed && edit.valid && !edit.busy
                    Accessible.name: qsTr("Save")
                    ToolTip.text: qsTr("Save")
                    ToolTip.visible: hovered
                    ToolTip.delay: 500
                    onClicked: edit.commit()
                }
                IconButton {
                    objectName: edit.cancelName
                    implicitWidth: 30
                    implicitHeight: 30
                    radius: 15
                    storm: true
                    iconName: "close"
                    iconSize: 18
                    enabled: !edit.busy
                    Accessible.name: qsTr("Cancel")
                    ToolTip.text: qsTr("Cancel")
                    ToolTip.visible: hovered
                    ToolTip.delay: 500
                    onClicked: edit.cancel()
                }
            }
        }
    }
    Loader {
        id: note
        readonly property string kind: edit.busy ? "busy"
            : edit.error.length > 0 ? "error"
            : savedNote.running ? "saved"
            : edit.counter.length > 0 ? "counter" : ""
        Layout.fillWidth: true
        active: kind.length > 0
        visible: active
        sourceComponent: SettingsHint {
            objectName: note.kind === "error" ? edit.errorName
                                              : "settingsEditNote"
            width: note.width
            color: note.kind === "error"
                   || (note.kind === "counter" && !edit.valid)
                   ? AppTheme.stormDanger
                   : note.kind === "saved" ? AppTheme.stormSuccess
                                           : AppTheme.settingsText
            text: note.kind === "busy" ? qsTr("Saving…")
                : note.kind === "error" ? edit.error
                : note.kind === "saved" ? qsTr("Saved") : edit.counter
            Accessible.role: note.kind === "error" ? Accessible.AlertMessage
                                                   : Accessible.StaticText
            Accessible.name: text
        }
    }
    Timer {
        id: savedNote
        interval: 2000
    }
}
