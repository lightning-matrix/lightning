import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    spacing: AppTheme.settingsRowGap

    component QualityRow: ColumnLayout {
        id: row
        property string title: ""
        property string setting: ""
        property var choices: []
        property alias combo: combo

        Layout.fillWidth: true
        spacing: AppTheme.spacing8

        SettingsLabel {
            text: row.title
        }
        SettingsComboBox {
            id: combo
            textRole: "label"
            valueRole: "value"
            model: row.choices
            Accessible.name: row.title
            // Never bind currentIndex: indexOfValue() is -1 at creation.
            function resync() { syncToValue(app.settings[row.setting]) }
            Component.onCompleted: resync()
            onActivated: {
                app.settings[row.setting] = currentValue
                resync()
            }
            Connections {
                target: app.settings
                function onShareQualityChanged() { combo.resync() }
                function onCameraQualityChanged() { combo.resync() }
            }
        }
    }

    RowLayout {
        Layout.bottomMargin: AppTheme.settingsHeadingGap
        spacing: AppTheme.spacing8
        SettingsHeading {
            text: qsTr("Quality")
        }
        InfoTip {
            text: qsTr("Auto is 720p for the camera and 1080p at 30 fps for a "
                       + "screen share. A bitrate limit only ever lowers the "
                       + "share's quality, which helps on a slow connection. "
                       + "A new frame rate applies at once; the other changes "
                       + "apply to the next camera or share you start.")
        }
    }

    QualityRow {
        objectName: "cameraResolutionRow"
        title: qsTr("Camera resolution")
        setting: "cameraResolution"
        choices: [
            { label: qsTr("Auto"), value: 0 },
            { label: qsTr("360p"), value: 360 },
            { label: qsTr("480p"), value: 480 },
            { label: qsTr("720p"), value: 720 },
            { label: qsTr("1080p"), value: 1080 }
        ]
    }
    QualityRow {
        objectName: "shareResolutionRow"
        title: qsTr("Screen share resolution")
        setting: "shareMaxHeight"
        choices: [
            { label: qsTr("Auto"), value: 0 },
            { label: qsTr("720p"), value: 720 },
            { label: qsTr("1080p"), value: 1080 },
            { label: qsTr("1440p"), value: 1440 },
            { label: qsTr("4K"), value: 2160 }
        ]
    }
    QualityRow {
        objectName: "shareFrameRateRow"
        title: qsTr("Screen share frame rate")
        setting: "shareFps"
        choices: [
            { label: qsTr("Auto"), value: 0 },
            { label: qsTr("15 fps"), value: 15 },
            { label: qsTr("30 fps"), value: 30 },
            { label: qsTr("60 fps"), value: 60 }
        ]
    }
    QualityRow {
        objectName: "shareBitrateRow"
        title: qsTr("Screen share bitrate limit")
        setting: "shareBitrateCapKbps"
        choices: [
            { label: qsTr("Auto"), value: 0 },
            { label: qsTr("0.5 Mbps"), value: 500 },
            { label: qsTr("1 Mbps"), value: 1000 },
            { label: qsTr("2 Mbps"), value: 2000 },
            { label: qsTr("3 Mbps"), value: 3000 },
            { label: qsTr("4.5 Mbps"), value: 4500 }
        ]
    }
    SettingsHint {
        objectName: "settingsShareQualityWarning"
        visible: app.settings.shareQualityDemanding
        color: AppTheme.warning
        text: qsTr("This resolution and frame rate ask a lot of your "
                   + "computer and may stutter.")
    }

    SettingsSeparator { }
    SettingsHeading {
        Layout.bottomMargin: AppTheme.settingsHeadingGap
        text: qsTr("Microphone processing")
    }
    SettingsSwitch {
        objectName: "autoGainControlCheck"
        text: qsTr("Automatic gain control")
        checked: app.settings.autoGainControl
        onToggled: app.settings.autoGainControl = checked
    }
    SettingsHint {
        underSwitch: true
        text: qsTr("Lifts a quiet microphone and evens out loud and soft "
                   + "speech. Turn it off if you set your level by hand.")
    }
    RowLayout {
        spacing: AppTheme.spacing8
        SettingsSwitch {
            objectName: "echoCancellationCheck"
            text: qsTr("Echo cancellation")
            checked: app.settings.echoCancellation
            onToggled: app.settings.echoCancellation = checked
        }
        InfoTip {
            text: qsTr("Removes your callers' voices from your microphone when "
                       + "you use speakers. Headphones do not need it. It needs "
                       + "the WebRTC audio component. Both apply to your next call.")
        }
    }
}
