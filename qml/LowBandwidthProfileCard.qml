import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "lowBandwidthProfileCard"
    Layout.fillWidth: true
    spacing: AppTheme.settingsRowGap

    readonly property var settings: (typeof app !== "undefined" && app
                                     && app.settings) ? app.settings : null
    readonly property bool profileOn: root.settings
                                      ? root.settings.lowBandwidthMedia : false

    function setProfile(on) {
        if (root.settings)
            root.settings.lowBandwidthMedia = on
    }

    SettingsSwitchRow {
        objectName: "lowBandwidthProfilePane"
        switchName: "lowBandwidthProfileSwitch"
        text: qsTr("Use less data for media")
        checked: root.profileOn
        switchEnabled: !!root.settings
        onToggled: root.setProfile(!root.profileOn)
        InfoTip {
            objectName: "lowBandwidthProfileScopeHint"
            text: qsTr("Turns off media that loads by itself: automatic "
                       + "link previews, images and videos shown from "
                       + "links, animated images and video and audio "
                       + "preloading. Everything still opens when you tap "
                       + "it. Turning the switch off puts back the exact "
                       + "choices that were set before, including any "
                       + "single one you change while the profile is on.")
                + "\n\n" + qsTr("Switches that live in your account (inline link "
                           + "media, animated images) change on every device "
                           + "signed in to this account; this profile switch "
                           + "itself stays on this computer, like your privacy "
                           + "and security switches.")
        }
    }
}
