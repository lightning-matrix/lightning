import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: section
    objectName: "photoMetadataSetting"
    spacing: AppTheme.spacing4

    readonly property bool available: typeof app !== "undefined" && app
                                      && !!app.settings

    SettingsComboBox {
        id: combo
        objectName: "imageMetadataCombo"
        Layout.minimumWidth: 0
        textRole: "label"
        valueRole: "value"
        Accessible.name: qsTr("Photo details removed when sending")
        model: [
            { label: qsTr("Remove location (recommended)"), value: "location" },
            { label: qsTr("Remove all details"),            value: "all" },
            { label: qsTr("Keep everything"),               value: "keep" },
        ]
        function syncFromSettings() {
            if (section.available)
                syncToValue(app.settings.imageMetadataMode)
        }
        Component.onCompleted: syncFromSettings()
        Connections {
            target: section.available ? app.settings : null
            function onImageMetadataModeChanged() { combo.syncFromSettings() }
        }
        onActivated: if (section.available)
                         app.settings.imageMetadataMode = currentValue
    }
    SettingsHint {
        objectName: "imageMetadataHint"
        text: {
            var mode = section.available ? app.settings.imageMetadataMode
                                         : "location"
            if (mode === "all")
                return qsTr("Strips location, camera, time and other details "
                            + "from JPEG, PNG, WebP and HEIC photos.")
            if (mode === "keep")
                return qsTr("Photos are sent as-is, including where and when "
                            + "they were taken.")
            return qsTr("Removes GPS and place names from JPEG, PNG, WebP and "
                        + "HEIC photos; camera and time stay.")
        }
    }
    // The one consequence a reader must not miss gets its own line and ink
    // (C42-D07): files that cannot be cleaned are refused, not sent as-is.
    // Shown whenever cleaning is on; "keep everything" sends them untouched.
    SettingsHint {
        objectName: "imageMetadataRefusal"
        visible: section.available
                 && app.settings.imageMetadataMode !== "keep"
        color: AppTheme.warning
        text: qsTr("TIFF, raw and JPEG XL files cannot be cleaned and are "
                   + "not sent.")
    }
}
