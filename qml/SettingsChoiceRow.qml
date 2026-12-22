import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

GridLayout {
    id: row

    property alias label: title.text
    property string info: ""
    default property alias content: slot.data
    property int labelWidth: 176
    property int stackBelow: 560

    Layout.fillWidth: true
    columns: width >= row.stackBelow ? 2 : 1
    columnSpacing: AppTheme.spacing16
    rowSpacing: AppTheme.spacing4

    Item {
        id: heading
        readonly property real tipWidth:
            tip.visible ? tip.width + AppTheme.spacing4 : 0
        Layout.preferredWidth: row.columns === 2 ? row.labelWidth : -1
        Layout.fillWidth: row.columns === 1
        Layout.alignment: Qt.AlignTop
        implicitWidth: title.implicitWidth + tipWidth
        implicitHeight: Math.max(title.implicitHeight,
                                 tip.visible ? tip.y + tip.height : 0)

        Label {
            id: title
            width: Math.min(implicitWidth, heading.width - heading.tipWidth)
            topPadding: row.columns === 2 ? AppTheme.spacing8 : 0
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: AppTheme.settingsText
            font.pixelSize: AppTheme.settingsOptionSize
            font.weight: AppTheme.weightStrong
        }
        InfoTip {
            id: tip
            visible: row.info.length > 0
            text: row.info
            x: title.width + AppTheme.spacing4
            y: Math.max(0, title.topPadding
                           + (titleMetrics.height - height) / 2)
        }
        FontMetrics {
            id: titleMetrics
            font: title.font
        }
    }
    ColumnLayout {
        id: slot
        Layout.fillWidth: true
        spacing: AppTheme.spacing4
    }
}
