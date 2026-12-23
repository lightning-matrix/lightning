import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

SettingsHint {
    id: origin
    property string key: ""
    visible: {
        var _deps = [app.settings.layoutPreset,
                     app.settings.layoutPresetCustomized,
                     app.settings.messageLayout,
                     app.settings.messageSpacing,
                     app.settings.threadPlacement]
        return app.settings.layoutPreset === 1
               && app.settings.presetSuppliesValue(origin.key)
    }
    text: qsTr("Set by the Nheko compact preset. Changing it customizes the "
               + "preset only.")
}
