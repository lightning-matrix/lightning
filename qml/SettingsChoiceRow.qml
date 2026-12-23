import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

// A label, with its explanation behind an info button, above its control.
ColumnLayout {
    id: row

    property alias label: title.text
    property string info: ""
    property alias infoObjectName: tip.objectName
    default property alias content: slot.data

    Layout.fillWidth: true
    Layout.topMargin: AppTheme.settingsLabelGap
    spacing: AppTheme.spacing4

    RowLayout {
        spacing: AppTheme.spacing8
        SettingsLabel { id: title }
        InfoTip {
            id: tip
            visible: row.info.length > 0
            text: row.info
        }
    }
    ColumnLayout {
        id: slot
        Layout.fillWidth: true
        spacing: AppTheme.spacing4
    }
}
