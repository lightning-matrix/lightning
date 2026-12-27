import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import MatrixClient

// An attached text file, read-only. The content is untrusted: plain text only,
// and nothing in it is a link.
Window {
    id: root
    objectName: "textFileViewerWindow"
    visible: false
    width: 820
    height: 620
    minimumWidth: 360
    minimumHeight: 260
    color: AppTheme.background
    title: root.file && root.file.fileName ? root.file.fileName : qsTr("Text file")

    readonly property var file: typeof app !== "undefined" && app && app.textFile
                                ? app.textFile : null
    readonly property bool ready: !!file && file.active && !file.loading && !file.failed
    property string saveNote: ""
    property bool saveFailed: false

    onClosing: if (root.file) root.file.close()

    function showMatch() {
        if (!root.file || root.file.matchStart < 0) {
            content.deselect()
            return
        }
        content.select(root.file.matchStart,
                       root.file.matchStart + root.file.matchLength)
        const at = content.positionToRectangle(root.file.matchStart)
        const highest = Math.max(0, flick.contentHeight - flick.height)
        if (at.y < flick.contentY || at.y + at.height > flick.contentY + flick.height)
            flick.contentY = Math.max(0, Math.min(highest, at.y - flick.height / 3))
    }
    function focusFind() {
        findField.forceActiveFocus(Qt.ShortcutFocusReason)
        findField.selectAll()
    }

    Connections {
        target: root.file
        function onMatchChanged() { root.showMatch() }
        function onChanged() {
            root.saveNote = ""
            if (saveDialog.mediaKey !== root.file.mediaKey) {
                if (saveChooser.requestId === saveDialog.requestId)
                    saveChooser.cancel()
                saveDialog.discardSelection()
                saveDialog.mediaKey = ""
            }
            if (root.ready || root.file.failed)
                return
            findField.text = ""
            flick.contentY = 0
            if (!root.file.active)
                root.hide()
        }
    }
    Connections {
        target: typeof app !== "undefined" && app ? app.mediaBridge : null
        enabled: root.visible && !!root.file
        function onSaveFinished(ok, message, mediaKey) {
            if (mediaKey !== root.file.mediaKey)
                return
            root.saveFailed = !ok
            root.saveNote = ok ? qsTr("Saved") : message
        }
    }

    Shortcut {
        sequences: [StandardKey.Find]
        enabled: root.ready
        onActivated: root.focusFind()
    }
    Shortcut {
        sequences: [StandardKey.FindNext]
        enabled: root.ready
        onActivated: root.file.findNext(true)
    }
    Shortcut {
        sequences: [StandardKey.FindPrevious]
        enabled: root.ready
        onActivated: root.file.findNext(false)
    }
    Shortcut {
        sequence: "Escape"
        enabled: !saveDialog.busy
        onActivated: {
            if (findField.text !== "")
                findField.text = ""
            else
                root.close()
        }
    }

    FileChooserDialog {
        id: saveChooser
        inAppHost: root.contentItem
    }
    NativeFileDialog {
        id: saveDialog
        objectName: "textFileSaveDialog"
        inAppHost: root.contentItem
        fileMode: "save"
        title: qsTr("Save file")
        currentFolder: typeof app !== "undefined" && app
                       ? app.defaultFileDialogFolder() : ""
        property string mediaKey: ""
        onAccepted: {
            if (mediaKey !== "" && root.file && mediaKey === root.file.mediaKey)
                app.mediaBridge.saveAs(mediaKey, selectedFile)
            mediaKey = ""
            discardSelection()
        }
        onRejected: {
            mediaKey = ""
            discardSelection()
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: AppTheme.spacing12
        spacing: AppTheme.spacing8
        LayoutMirroring.enabled: typeof app !== "undefined" && !!app
                                 && app.localization.rightToLeft
        LayoutMirroring.childrenInherit: true

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Label {
                objectName: "textFileName"
                Layout.fillWidth: true
                Layout.minimumWidth: 60
                text: root.file ? root.file.fileName : ""
                textFormat: Text.PlainText
                elide: Label.ElideMiddle
                color: AppTheme.text
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
            }
            Label {
                objectName: "textFileLines"
                visible: root.ready
                text: qsTr("%n line(s)", "", root.file ? root.file.lineCount : 0)
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMeta
            }
            AppButton {
                objectName: "textFileSaveButton"
                size: "sm"
                minWidth: 0
                iconName: "download"
                text: qsTr("Save as…")
                enabled: !!root.file && root.file.active && !saveDialog.busy
                onClicked: {
                    root.saveNote = ""
                    saveDialog.mediaKey = root.file.mediaKey
                    saveDialog.currentName =
                        app.mediaBridge.suggestedSaveName(root.file.fileName)
                    saveDialog.open()
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            enabled: root.ready
            AppTextField {
                id: findField
                objectName: "textFileFindField"
                Layout.fillWidth: true
                searchIcon: true
                clearButton: true
                placeholderText: qsTr("Find in file")
                Accessible.name: placeholderText
                onTextChanged: if (root.file) root.file.find(text)
                Keys.onReturnPressed: (event) => root.file.findNext(
                    !(event.modifiers & Qt.ShiftModifier))
                Keys.onEnterPressed: (event) => root.file.findNext(
                    !(event.modifiers & Qt.ShiftModifier))
            }
            Label {
                objectName: "textFileMatches"
                visible: findField.text !== ""
                text: root.file && root.file.matchCount > 0
                      ? qsTr("%1 of %2").arg(root.file.matchIndex + 1)
                                        .arg(root.file.matchCount)
                      : qsTr("No matches")
                color: AppTheme.textMuted
                font.pixelSize: AppTheme.textMeta
            }
            IconButton {
                objectName: "textFilePrevious"
                size: "md"
                iconName: "expand_less"
                enabled: !!root.file && root.file.matchCount > 0
                Accessible.name: qsTr("Previous match")
                onClicked: root.file.findNext(false)
            }
            IconButton {
                objectName: "textFileNext"
                size: "md"
                iconName: "expand_more"
                enabled: !!root.file && root.file.matchCount > 0
                Accessible.name: qsTr("Next match")
                onClicked: root.file.findNext(true)
            }
        }

        Label {
            objectName: "textFileNote"
            Layout.fillWidth: true
            visible: text !== ""
            text: {
                if (!root.ready)
                    return ""
                const notes = []
                if (root.file.cut)
                    notes.push(qsTr("Only the first %n line(s) are shown. Save the file to see the rest.",
                                    "", root.file.lineCount))
                if (root.file.wrapped)
                    notes.push(qsTr("Very long lines are split."))
                if (root.file.invalid)
                    notes.push(qsTr("Some characters could not be read."))
                return notes.join(" ")
            }
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: AppTheme.textMuted
            font.pixelSize: AppTheme.textMeta
        }
        Label {
            objectName: "textFileSaveNote"
            Layout.fillWidth: true
            visible: root.saveNote !== ""
            text: root.saveNote
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: root.saveFailed ? AppTheme.danger : AppTheme.success
            font.pixelSize: AppTheme.textMeta
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: AppTheme.inputBackground
            radius: AppTheme.radiusMd
            border.width: content.activeFocus ? AppTheme.focusRingWidth : 1
            border.color: content.activeFocus ? AppTheme.focusRing : AppTheme.border

            Flickable {
                id: flick
                objectName: "textFileFlick"
                anchors.fill: parent
                anchors.margins: AppTheme.spacing8
                visible: root.ready
                clip: true
                contentWidth: width
                contentHeight: content.implicitHeight
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: AppScrollBar { thin: true }
                TextEdit {
                    id: content
                    objectName: "textFileContent"
                    width: flick.width - AppTheme.spacing12
                    text: root.file ? root.file.text : ""
                    textFormat: TextEdit.PlainText
                    readOnly: true
                    selectByMouse: true
                    selectByKeyboard: true
                    persistentSelection: true
                    activeFocusOnTab: true
                    wrapMode: TextEdit.Wrap
                    color: AppTheme.text
                    selectionColor: AppTheme.textSelection
                    selectedTextColor: AppTheme.text
                    font.family: AppTheme.monoFont
                    font.pixelSize: AppTheme.textMeta
                    // The file's own direction decides, not the window's.
                    LayoutMirroring.enabled: false
                    Accessible.role: Accessible.EditableText
                    Accessible.name: root.title
                    onCursorRectangleChanged: {
                        if (!activeFocus)
                            return
                        const r = cursorRectangle
                        if (r.y < flick.contentY)
                            flick.contentY = r.y
                        else if (r.y + r.height > flick.contentY + flick.height)
                            flick.contentY = r.y + r.height - flick.height
                    }
                    Keys.onPressed: (event) => {
                        if (!event.matches(StandardKey.Copy))
                            return
                        event.accepted = true
                        if (selectedText.length === 0)
                            return
                        copy()
                        if (typeof app !== "undefined" && app
                                && typeof app.noteClipboardCopy === "function")
                            app.noteClipboardCopy()
                    }
                }
            }
            ColumnLayout {
                anchors.centerIn: parent
                width: Math.min(parent.width - AppTheme.spacing24, implicitWidth)
                visible: !root.ready || root.file.lineCount === 0
                spacing: AppTheme.spacing8
                AppBusyIndicator {
                    Layout.alignment: Qt.AlignHCenter
                    size: 24
                    visible: !!root.file && root.file.loading
                    running: visible
                }
                Label {
                    objectName: "textFileState"
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    visible: text !== ""
                    text: !root.file ? ""
                        : root.file.tooLarge
                          ? qsTr("This file is too large to show here. Save it to open it.")
                        : root.file.failed ? qsTr("The file could not be loaded.")
                        : root.ready ? qsTr("This file is empty.") : ""
                    color: AppTheme.textMuted
                    font.pixelSize: AppTheme.textBody
                }
                AppButton {
                    objectName: "textFileRetry"
                    Layout.alignment: Qt.AlignHCenter
                    visible: !!root.file && root.file.failed && !root.file.tooLarge
                    text: qsTr("Try again")
                    onClicked: root.file.retry()
                }
            }
        }
    }
}
