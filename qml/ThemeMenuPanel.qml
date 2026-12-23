import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    property var themes: []
    property string activeId: ""
    property string themeName: ""
    property bool canDuplicate: true
    property bool canCreate: true
    property bool canDelete: true
    property bool confirmingDelete: false
    readonly property alias nameField: nameField

    signal themeRequested(string id)
    signal nameEdited(string text)
    signal newRequested()
    signal duplicateRequested()
    signal shareRequested()
    signal importRequested()
    signal deleteRequested()
    signal deleteConfirmed()
    signal deleteCancelled()

    objectName: "themeMenuPanel"
    spacing: AppTheme.spacing8

    Label {
        Layout.fillWidth: true
        text: qsTr("Your themes")
        color: AppTheme.editorText
        font.family: AppTheme.uiFont
        font.pixelSize: AppTheme.settingsHintSize
        font.weight: AppTheme.weightStrong
        elide: Label.ElideRight
    }

    property bool revealPending: true
    function revealCurrent() {
        if (!root.revealPending)
            return
        let at = -1
        for (let i = 0; i < root.themes.length; ++i) {
            if (root.themes[i].id === root.activeId) { at = i; break }
        }
        const item = at >= 0 ? themeRows.itemAt(at) : null
        if (!item || (at > 0 && item.y <= 0))
            return
        root.revealPending = false
        const maxY = Math.max(0, listScroll.contentHeight - listScroll.height)
        if (item.y < listScroll.contentY)
            listScroll.contentY = Math.min(item.y, maxY)
        else if (item.y + item.height > listScroll.contentY + listScroll.height)
            listScroll.contentY = Math.min(item.y + item.height - listScroll.height,
                                           maxY)
    }
    onActiveIdChanged: { root.revealPending = true; Qt.callLater(root.revealCurrent) }
    onThemesChanged: Qt.callLater(root.revealCurrent)
    onVisibleChanged: if (root.visible) { root.revealPending = true; Qt.callLater(root.revealCurrent) }
    Component.onCompleted: Qt.callLater(root.revealCurrent)

    Item {
        Layout.fillWidth: true
        Layout.preferredHeight: Math.min(listColumn.implicitHeight, 8 * (AppTheme.settingsControlMinHeight + 2))
    Flickable {
        id: listScroll
        objectName: "themeMenuList"
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: listColumn.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        interactive: contentHeight > height + 1

        ScrollBar.vertical: ThemeEditorScrollBar {}

        ColumnLayout {
            id: listColumn
            onHeightChanged: Qt.callLater(root.revealCurrent)
            width: listScroll.width
                   - (listScroll.contentHeight > listScroll.height + 1
                      ? AppTheme.scrollbarWidth : 0)
            spacing: 2

            Repeater {
                id: themeRows
                model: root.themes
                delegate: Rectangle {
                    id: row
                    required property var modelData
                    readonly property bool current: root.activeId === modelData.id
                    readonly property var basePal:
                        AppTheme.paletteForTheme(modelData.baseTheme)
                    objectName: "customThemeChip_" + modelData.id
                    Layout.fillWidth: true
                    implicitHeight: AppTheme.settingsControlMinHeight
                    radius: AppTheme.radiusSm
                    color: row.current ? AppTheme.editorSelection
                         : rowHover.containsMouse ? AppTheme.editorInset
                                                  : "transparent"
                    activeFocusOnTab: true
                    Accessible.role: Accessible.RadioButton
                    Accessible.name: row.modelData.name.length > 0
                                     ? row.modelData.name : qsTr("Untitled")
                    Accessible.checked: row.current
                    Keys.onPressed: (e) => {
                        if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter
                                || e.key === Qt.Key_Space) {
                            root.themeRequested(row.modelData.id)
                            e.accepted = true
                        }
                    }
                    Rectangle {
                        anchors.fill: parent
                        visible: row.activeFocus
                        radius: AppTheme.radiusSm
                        color: "transparent"
                        border.width: 2
                        border.color: AppTheme.editorAccent
                    }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: AppTheme.spacing8
                        anchors.rightMargin: AppTheme.spacing8
                        spacing: AppTheme.spacing8
                        Row {
                            spacing: 1
                            Repeater {
                                model: ["sidebar", "background", "accent"]
                                delegate: Rectangle {
                                    required property string modelData
                                    width: 8
                                    height: 16
                                    radius: 2
                                    color: row.basePal[modelData]
                                }
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            textFormat: Text.PlainText
                            text: row.modelData.name.length > 0
                                  ? row.modelData.name : qsTr("Untitled")
                            color: AppTheme.editorText
                            font.family: AppTheme.uiFont
                            font.pixelSize: AppTheme.settingsHintSize
                            font.weight: row.current ? AppTheme.weightStrong
                                                     : Font.Normal
                            elide: Label.ElideRight
                        }
                        Label {
                            textFormat: Text.PlainText
                            readonly property int gradientCount:
                                row.modelData.gradientCount || 0
                            visible: row.modelData.overrideCount + gradientCount > 0
                            text: AppTheme.customChangeText(
                                      row.modelData.overrideCount, gradientCount)
                            color: AppTheme.editorTextMuted
                            font.family: AppTheme.uiFont
                            font.pixelSize: AppTheme.menuSectionSize
                        }
                        Icon {
                            visible: row.current
                            name: "check"
                            size: 16
                            color: AppTheme.editorAccent
                        }
                    }
                    MouseArea {
                        id: rowHover
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.themeRequested(row.modelData.id)
                    }
                }
            }
        }
    }
    MiddleClickScroller {
        anchors.fill: parent
        objectName: "themeMenuMiddleClickScroller"
        view: listScroll
    }
    }

    Rectangle {
        Layout.fillWidth: true
        implicitHeight: 1
        color: AppTheme.editorBorder
    }

    Label {
        Layout.fillWidth: true
        text: qsTr("Name")
        color: AppTheme.editorText
        font.family: AppTheme.uiFont
        font.pixelSize: AppTheme.settingsHintSize
        font.weight: AppTheme.weightStrong
    }
    ThemeEditorField {
        id: nameField
        objectName: "customThemeNameField"
        Layout.fillWidth: true
        maximumLength: 48
        Accessible.name: qsTr("Theme name")
        placeholderText: qsTr("Name this theme")
        text: root.themeName
        onActiveFocusChanged: if (nameField.activeFocus) nameField.selectAll()
        // Committed as typed: editingFinished is not reliably reached (a
        // click outside takes no focus, and closing the menu destroys
        // nothing but hides it). onTextEdited fires for user edits only,
        // so the text binding cannot trigger a write.
        onTextEdited: root.nameEdited(text)
        onEditingFinished: root.nameEdited(text)
    }

    Flow {
        Layout.fillWidth: true
        visible: !root.confirmingDelete
        spacing: AppTheme.spacing6

        ThemeEditorButton {
            small: true
            objectName: "customThemeNewButton"
            text: qsTr("New")
            enabled: root.canCreate
            onClicked: root.newRequested()
        }
        ThemeEditorButton {
            small: true
            objectName: "customThemeDuplicateButton"
            text: qsTr("Duplicate")
            enabled: root.canDuplicate && root.canCreate
            onClicked: root.duplicateRequested()
        }
        ThemeEditorButton {
            small: true
            objectName: "customThemeShareButton"
            text: qsTr("Share…")
            enabled: root.canDuplicate
            onClicked: root.shareRequested()
        }
        ThemeEditorButton {
            small: true
            objectName: "customThemeImportButton"
            text: qsTr("Import…")
            onClicked: root.importRequested()
        }
        ThemeEditorButton {
            small: true
            objectName: "customThemeDeleteButton"
            text: qsTr("Delete")
            danger: true
            enabled: root.canDelete
            onClicked: root.deleteRequested()
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        visible: root.confirmingDelete
        spacing: AppTheme.spacing6
        Label {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            text: qsTr("Delete “%1”? This cannot be undone.")
                  .arg(root.themeName.length > 0 ? root.themeName
                                                 : qsTr("Untitled"))
            color: AppTheme.editorText
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        Row {
            spacing: AppTheme.spacing6
            ThemeEditorButton {
            small: true
                objectName: "customThemeDeleteConfirmButton"
                danger: true
                text: qsTr("Delete")
                onClicked: root.deleteConfirmed()
            }
            ThemeEditorButton {
            small: true
                objectName: "customThemeDeleteKeepButton"
                text: qsTr("Keep")
                onClicked: root.deleteCancelled()
            }
        }
    }
}
