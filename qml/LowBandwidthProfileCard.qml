import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "lowBandwidthProfileCard"
    Layout.fillWidth: true
    spacing: AppTheme.spacing12

    readonly property var settings: (typeof app !== "undefined" && app
                                     && app.settings) ? app.settings : null
    readonly property bool profileOn: root.settings
                                      ? root.settings.lowBandwidthMedia : false

    component Hint: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        lineHeight: AppTheme.lineHeightBody
        lineHeightMode: Text.ProportionalHeight
        color: AppTheme.stormTextMuted
        font.pixelSize: AppTheme.textMeta
    }

    function setProfile(on) {
        if (root.settings)
            root.settings.lowBandwidthMedia = on
    }

    Pane {
        objectName: "lowBandwidthProfilePane"
        Layout.fillWidth: true
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.spacing8
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                AppSwitch {
                    id: profileSwitch
                    objectName: "lowBandwidthProfileSwitch"
                    checked: root.profileOn
                    enabled: !!root.settings
                    onToggled: root.setProfile(!root.profileOn)
                    Accessible.name: profileLabel.text
                }
                Label {
                    id: profileLabel
                    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: qsTr("Use less data for media")
                    TapHandler {
                        onTapped: if (root.settings)
                                      root.setProfile(!root.profileOn)
                    }
                }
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
                Item { Layout.fillWidth: true }
            }
        }
    }
}
