import QtQuick
import QtQuick.Layouts
import MatrixClient

// SettingsSwitch's look for a value something else owns: the switch shows
// `checked` and only asks for a change, so a refused write never looks saved.
RowLayout {
    id: row

    property alias text: label.text
    property alias checked: control.checked
    property alias switchName: control.objectName
    // Not the row's own `enabled`: its info button stays usable.
    property alias switchEnabled: control.enabled
    property alias switchItem: control
    signal toggled()

    Layout.fillWidth: true
    Layout.minimumHeight: AppTheme.settingsControlMinHeight
    spacing: AppTheme.spacing12

    AppSwitch {
        id: control
        Accessible.name: label.text
        onToggled: row.toggled()
    }
    SettingsLabel {
        id: label
        enabled: control.enabled
        TapHandler {
            enabled: control.enabled
            // The label acts on the switch, so Space must too afterwards.
            onTapped: {
                control.focusFromPointer()
                control.toggled()
            }
        }
        HoverHandler {
            enabled: control.enabled
            cursorShape: Qt.PointingHandCursor
        }
    }
}
