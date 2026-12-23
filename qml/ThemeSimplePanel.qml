import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Flickable {
    id: root

    property var swatches: []
    property var gradientRoles: []
    property string openRole: ""

    signal roleRequested(string key)

    objectName: "themeSimplePanel"
    clip: true
    contentWidth: width
    contentHeight: column.implicitHeight
    boundsBehavior: Flickable.StopAtBounds

    function ensureVisible(item) {
        if (!item || item === root)
            return
        let inside = false
        for (let i = item; i && !inside; i = i.parent)
            inside = (i === root.contentItem)
        if (!inside)
            return
        const top = item.mapToItem(root.contentItem, 0, 0).y - AppTheme.spacing6
        const bottom = top + item.height + AppTheme.spacing6 * 2
        const maxY = Math.max(0, root.contentHeight - root.height)
        if (top < root.contentY)
            root.contentY = Math.max(0, top)
        else if (bottom > root.contentY + root.height)
            root.contentY = Math.min(maxY, bottom - root.height)
    }
    Connections {
        target: root.Window.window
        function onActiveFocusItemChanged() {
            root.ensureVisible(root.Window.window.activeFocusItem)
        }
    }
    // A click on the panel's own text gives it the keys below.
    TapHandler { onTapped: root.forceActiveFocus(Qt.MouseFocusReason) }
    Keys.onPressed: (e) => {
        const maxY = Math.max(0, root.contentHeight - root.height)
        const page = Math.max(40, root.height - 40)
        let y = root.contentY
        if (e.key === Qt.Key_PageDown) y += page
        else if (e.key === Qt.Key_PageUp) y -= page
        else if (e.key === Qt.Key_Down) y += 40
        else if (e.key === Qt.Key_Up) y -= 40
        else if (e.key === Qt.Key_Home) y = 0
        else if (e.key === Qt.Key_End) y = maxY
        else return
        root.contentY = Math.max(0, Math.min(maxY, y))
        e.accepted = true
    }

    ScrollBar.vertical: ThemeEditorScrollBar { id: bar }

    component Heading: Label {
        Layout.fillWidth: true
        textFormat: Text.PlainText
        color: AppTheme.editorText
        font.family: AppTheme.uiFont
        font.pixelSize: AppTheme.settingsHintSize
        font.weight: AppTheme.weightStrong
        Accessible.role: Accessible.Heading
    }
    component Hint: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        color: AppTheme.editorTextSecondary
        font.family: AppTheme.uiFont
        font.pixelSize: AppTheme.textMeta
        lineHeight: AppTheme.lineHeightCompact
    }

    ColumnLayout {
        id: column
        x: LayoutMirroring.enabled && bar.visible ? bar.width : 0
        width: root.width - (bar.visible ? bar.width : 0)
        spacing: AppTheme.settingsRowGap

        Heading { text: qsTr("Base colours") }

        Repeater {
            model: root.swatches
            delegate: Rectangle {
                id: swatchRow
                required property var modelData
                readonly property bool open: root.openRole === modelData.key
                objectName: "themeSimpleSwatch_" + modelData.key
                Layout.fillWidth: true
                implicitHeight: AppTheme.settingsControlMinHeight + 2
                radius: AppTheme.radiusSm
                color: open ? AppTheme.editorSelection
                     : swatchHover.containsMouse ? AppTheme.editorInset
                                                 : "transparent"
                activeFocusOnTab: true
                Accessible.role: Accessible.Button
                Accessible.name: modelData.label
                Keys.onPressed: (e) => {
                    if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter
                            || e.key === Qt.Key_Space) {
                        root.roleRequested(swatchRow.modelData.key)
                        e.accepted = true
                    }
                }
                Rectangle {
                    anchors.fill: parent
                    visible: swatchRow.activeFocus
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
                    Rectangle {
                        implicitWidth: 22
                        implicitHeight: 22
                        radius: AppTheme.radiusSm
                        color: swatchRow.modelData.color
                        border.width: 1
                        border.color: AppTheme.editorBorderStrong
                    }
                    Label {
                        Layout.fillWidth: true
                        text: swatchRow.modelData.label
                        textFormat: Text.PlainText
                        color: AppTheme.editorText
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.settingsHintSize
                        elide: Label.ElideRight
                    }
                }
                MouseArea {
                    id: swatchHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.roleRequested(swatchRow.modelData.key)
                }
            }
        }

        Hint {
            objectName: "themeSimpleHint"
            text: qsTr("Everything else is worked out from these. Groups and Elements refine it.")
        }

        Heading {
            visible: root.gradientRoles.length > 0
            Layout.topMargin: AppTheme.settingsGroupGap - AppTheme.settingsRowGap
            text: qsTr("Gradients")
        }
        Hint {
            visible: root.gradientRoles.length > 0
            text: qsTr("Large areas can be a gradient: open one, then choose Linear or Radial.")
        }
        Flow {
            objectName: "themeSimpleGradients"
            Layout.fillWidth: true
            spacing: AppTheme.spacing4
            visible: root.gradientRoles.length > 0
            Repeater {
                model: root.gradientRoles
                delegate: Rectangle {
                    id: gchip
                    required property var modelData
                    objectName: "themeSimpleGradient_" + modelData.key
                    implicitWidth: gchipRow.implicitWidth + AppTheme.spacing8 * 2
                    implicitHeight: 24
                    radius: AppTheme.radiusPill
                    color: gchipHover.containsMouse ? AppTheme.editorInset
                                                    : "transparent"
                    border.width: 1
                    border.color: AppTheme.editorBorderStrong
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: modelData.label
                    Keys.onPressed: (e) => {
                        if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter
                                || e.key === Qt.Key_Space) {
                            root.roleRequested(gchip.modelData.key)
                            e.accepted = true
                        }
                    }
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: 2
                        visible: gchip.activeFocus
                        radius: AppTheme.radiusPill
                        color: "transparent"
                        border.width: 2
                        border.color: AppTheme.editorAccent
                    }
                    Row {
                        id: gchipRow
                        anchors.centerIn: parent
                        spacing: AppTheme.spacing6
                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            width: 10
                            height: 10
                            radius: 5
                            color: gchip.modelData.color
                            border.width: 1
                            border.color: AppTheme.editorBorderStrong
                        }
                        Label {
                            anchors.verticalCenter: parent.verticalCenter
                            textFormat: Text.PlainText
                            text: gchip.modelData.label
                            color: AppTheme.editorText
                            font.family: AppTheme.uiFont
                            font.pixelSize: AppTheme.textMeta
                        }
                    }
                    MouseArea {
                        id: gchipHover
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.roleRequested(gchip.modelData.key)
                    }
                }
            }
        }
    }
}
