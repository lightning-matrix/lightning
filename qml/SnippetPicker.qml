import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "snippetPicker"
    modal: true
    Overlay.modal: Rectangle { color: AppTheme.modalScrim }
    focus: true
    standardButtons: Dialog.NoButton
    closePolicy: root.editing ? Popup.CloseOnEscape : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)
    parent: Overlay.overlay
    width: Math.min(560, parent ? parent.width - AppTheme.spacing24 * 2 : 560)
    anchors.centerIn: parent
    padding: AppTheme.spacing16

    property Item composer: null
    property string query: ""
    property var selected: null
    property var placeholderValues: ({})
    property bool editing: false
    property string editId: ""
    property string saveError: ""

    readonly property var filtered: query.length > 0
        ? (app.snippets ? app.snippets.search(query) : [])
        : (app.snippets ? app.snippets.snippets : [])

    function openPicker() {
        query = ""
        selected = null
        placeholderValues = ({})
        editing = false
        editId = ""
        saveError = ""
        open()
    }

    function selectSnippet(row) {
        selected = row
        placeholderValues = ({})
        editing = false
    }

    function startNew() {
        editing = true
        editId = ""
        editName.text = ""
        editBody.text = ""
        saveError = ""
    }

    function startEdit(row) {
        if (!row)
            return
        editing = true
        editId = row.id || ""
        editName.text = row.name || ""
        editBody.text = row.body || ""
        saveError = ""
    }

    function save() {
        var id = app.snippets.saveSnippet(editId, editName.text, editBody.text)
        if (id.length === 0) {
            saveError = qsTr("A snippet needs a name and some text.")
            return
        }
        saveError = ""
        editing = false
        editId = ""
        selected = null
        query = ""
    }

    function insertSnippet() {
        if (!selected)
            return
        var atStart = true
        if (root.composer && root.composer.activeInput) {
            var editor = root.composer.activeInput()
            if (editor) {
                var pos = editor.selectionStart !== editor.selectionEnd
                          ? editor.selectionStart : editor.cursorPosition
                var before = editor.getText
                             ? editor.getText(0, pos)
                             : editor.text.substring(0, pos)
                atStart = String(before).trim().length === 0
            }
        }
        var text = app.snippets.insertableText(selected.body,
                                               placeholderValues, atStart)
        if (text.length === 0 || !root.composer)
            return
        if (root.composer.insertSnippetText)
            root.composer.insertSnippetText(text)
        else
            root.composer.typeForward(text)
        close()
    }

    background: Rectangle {
        radius: AppTheme.radiusLg
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        RowLayout {
            Layout.fillWidth: true
            Label {
                Layout.fillWidth: true
                text: qsTr("Snippets")
                color: AppTheme.stormText
                font.family: AppTheme.menuFont
                font.pixelSize: AppTheme.textTitle
                font.weight: AppTheme.weightBold
            }
            AppButton {
                storm: true
                kind: "ghost"
                size: "sm"
                text: qsTr("New")
                Accessible.name: qsTr("New snippet")
                onClicked: root.startNew()
            }
        }

        AppTextField {
            id: search
            objectName: "snippetSearch"
            storm: true
            Layout.fillWidth: true
            placeholderText: qsTr("Search snippets")
            text: root.query
            Accessible.name: qsTr("Search snippets")
            onTextChanged: root.query = text
            onAccepted: {
                var rows = root.filtered
                if (rows.length > 0 && !root.selected)
                    root.selectSnippet(rows[0])
                else
                    root.insertSnippet()
            }
            Keys.onDownPressed: (event) => {
                if (!root.selected && root.filtered.length > 0)
                    root.selectSnippet(root.filtered[0])
                event.accepted = true
            }
        }

        ListView {
            id: list
            objectName: "snippetList"
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(180, contentHeight)
            clip: true
            model: root.filtered
            Accessible.name: qsTr("Snippet list")
            delegate: Rectangle {
                required property var modelData
                required property int index
                width: ListView.view ? ListView.view.width : 0
                height: 40
                radius: AppTheme.radiusTile
                color: root.selected
                       && root.selected.id === modelData.id
                       ? AppTheme.selectedBg : "transparent"
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: AppTheme.spacing8
                    anchors.rightMargin: AppTheme.spacing4
                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: modelData.name
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                        elide: Text.ElideRight
                    }
                    Label {
                        visible: (modelData.body || "").indexOf("{{") >= 0
                        text: qsTr("Fields")
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                    }
                }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.selectSnippet(modelData)
                    onDoubleClicked: root.insertSnippet()
                }
            }
        }

        Label {
            Layout.fillWidth: true
            visible: root.filtered.length === 0 && !root.editing
            wrapMode: Text.WordWrap
            text: qsTr("No snippets yet. Save the messages you type again and again.")
            color: AppTheme.stormTextMuted
            font.pixelSize: AppTheme.textMeta
        }

        ColumnLayout {
            Layout.fillWidth: true
            visible: !root.editing
            spacing: AppTheme.spacing8
            Label {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                maximumLineCount: 4
                elide: Text.ElideRight
                text: root.selected
                      ? app.snippets.render(root.selected.body,
                                            root.placeholderValues)
                      : ""
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textBody
                Accessible.name: qsTr("Snippet preview")
            }
            Repeater {
                model: root.selected
                       ? app.snippets.placeholders(root.selected.body) : []
                delegate: RowLayout {
                    required property string modelData
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    Label {
                        text: modelData
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textMeta
                    }
                    AppTextField {
                        objectName: "snippetPlaceholder_" + modelData
                        storm: true
                        Layout.fillWidth: true
                        placeholderText: qsTr("Value for %1").arg(modelData)
                        Accessible.name: qsTr("Value for %1").arg(modelData)
                        onTextChanged: {
                            var values = Object.assign({},
                                                       root.placeholderValues)
                            if (text.length > 0)
                                values[modelData] = text
                            else
                                delete values[modelData]
                            root.placeholderValues = values
                        }
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    storm: true
                    kind: "ghost"
                    size: "sm"
                    visible: !!root.selected
                    text: qsTr("Edit")
                    Accessible.name: qsTr("Edit this snippet")
                    onClicked: root.startEdit(root.selected)
                }
                AppButton {
                    storm: true
                    kind: "danger"
                    size: "sm"
                    visible: !!root.selected
                    text: qsTr("Delete")
                    Accessible.name: qsTr("Delete this snippet")
                    onClicked: {
                        app.snippets.removeSnippet(root.selected.id)
                        root.selected = null
                    }
                }
                AppButton {
                    objectName: "snippetInsert"
                    storm: true
                    kind: "primary"
                    size: "sm"
                    text: qsTr("Insert")
                    enabled: !!root.selected
                    Accessible.name: qsTr("Insert this snippet")
                    onClicked: root.insertSnippet()
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            visible: root.editing
            spacing: AppTheme.spacing8
            AppTextField {
                id: editName
                objectName: "snippetName"
                storm: true
                Layout.fillWidth: true
                placeholderText: qsTr("Name")
                Accessible.name: qsTr("Snippet name")
            }
            ScrollView {
                Layout.fillWidth: true
                Layout.preferredHeight: 140
                clip: true
                TextArea {
                    id: editBody
                    objectName: "snippetBody"
                    placeholderText: qsTr("Text, with {{name}} placeholders")
                    wrapMode: TextArea.Wrap
                    textFormat: TextEdit.PlainText
                    color: AppTheme.stormText
                    placeholderTextColor: AppTheme.stormTextMuted
                    selectionColor: AppTheme.selectedBg
                    selectedTextColor: AppTheme.selectedText
                    font.pixelSize: AppTheme.textBody
                    background: Rectangle {
                        radius: AppTheme.radiusTile
                        color: AppTheme.stormInset
                        border.width: 1
                        border.color: AppTheme.stormBorder
                    }
                    Accessible.name: qsTr("Snippet text")
                }
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: qsTr("Type {{name}} where the same message needs a different word each time.")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
            }
            Label {
                Layout.fillWidth: true
                visible: root.saveError.length > 0
                text: root.saveError
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
            }
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                AppButton {
                    storm: true
                    kind: "ghost"
                    size: "sm"
                    text: qsTr("Cancel")
                    onClicked: {
                        root.editing = false
                        root.saveError = ""
                    }
                }
                AppButton {
                    objectName: "snippetSave"
                    storm: true
                    kind: "primary"
                    size: "sm"
                    text: qsTr("Save")
                    onClicked: root.save()
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AppButton {
                text: qsTr("Close")
                kind: "ghost"
                onClicked: root.close()
            }
        }
    }
}
