import QtQuick
import QtQuick.Controls
import MatrixClient

// A radio group is ONE tab stop: the control itself holds focus and the arrows
// move the selection, with the ring drawn on the current segment.
Rectangle {
    id: root

    // [{ text, name, hint, objectName }]
    property var options: []
    property int current: -1
    property string title: ""
    signal chosen(int index)

    readonly property real _naturalWidth: {
        let w = 4
        for (let i = 0; i < row.children.length; ++i)
            w += row.children[i].implicitWidth || 0
        return w
    }

    implicitWidth: _naturalWidth
    implicitHeight: AppTheme.settingsControlMinHeight
    radius: height / 2
    color: AppTheme.editorInset
    border.width: 1
    border.color: AppTheme.editorBorderStrong
    Accessible.role: Accessible.Grouping
    Accessible.focusable: true
    Accessible.name: root.title
    Accessible.description: {
        const o = root.options[root.current]
        return !o ? "" : o.hint ? (o.name || o.text) + ". " + o.hint : (o.name || o.text)
    }

    activeFocusOnTab: true
    Keys.onPressed: (e) => {
        const last = root.options.length - 1
        let target = -1
        if (e.key === Qt.Key_Left) target = root.current - 1
        else if (e.key === Qt.Key_Right) target = root.current + 1
        else if (e.key === Qt.Key_Home) target = 0
        else if (e.key === Qt.Key_End) target = last
        else return
        if (target >= 0 && target <= last && target !== root.current)
            root.chosen(target)
        e.accepted = true
    }

    Row {
        id: row
        x: 2
        anchors.verticalCenter: parent.verticalCenter
        // Spread over the control when it is wider than its labels.
        readonly property real extra: root.options.length > 0
            ? Math.max(0, root.width - root._naturalWidth) / root.options.length : 0
        Repeater {
            model: root.options
            delegate: Rectangle {
                id: seg
                required property int index
                required property var modelData
                readonly property bool current: root.current === seg.index
                objectName: modelData.objectName || ""
                implicitWidth: Math.ceil(segLabel.implicitWidth) + AppTheme.spacing12 * 2
                width: implicitWidth + row.extra
                height: root.height - 4
                radius: height / 2
                color: seg.current ? AppTheme.editorAccent
                     : segHover.containsMouse ? AppTheme.editorSelection
                                              : "transparent"
                Accessible.role: Accessible.RadioButton
                Accessible.name: seg.modelData.name || seg.modelData.text
                Accessible.description: seg.modelData.hint || ""
                Accessible.checked: seg.current
                Accessible.onPressAction: root.chosen(seg.index)
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: -(AppTheme.focusRingWidth + 2)
                    visible: root.activeFocus && seg.current
                    radius: height / 2
                    color: "transparent"
                    border.width: AppTheme.focusRingWidth
                    border.color: AppTheme.editorAccent
                }
                Label {
                    id: segLabel
                    anchors.centerIn: parent
                    text: seg.modelData.text
                    textFormat: Text.PlainText
                    color: seg.current ? AppTheme.editorAccentInk
                                       : AppTheme.editorText
                    font.family: AppTheme.uiFont
                    font.pixelSize: AppTheme.textMeta
                    font.weight: AppTheme.weightStrong
                }
                MouseArea {
                    id: segHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    ToolTip.visible: containsMouse && ToolTip.text.length > 0
                    ToolTip.delay: 500
                    ToolTip.text: seg.modelData.hint || ""
                    onClicked: {
                        root.forceActiveFocus(Qt.MouseFocusReason)
                        root.chosen(seg.index)
                    }
                }
            }
        }
    }
}
