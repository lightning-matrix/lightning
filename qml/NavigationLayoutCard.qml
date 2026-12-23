import QtQuick
import QtQuick.Controls
import MatrixClient

AbstractButton {
    id: root

    property string title: ""
    property string subtitle: ""
    property string variant: "classic"
    property bool current: false
    property bool compact: false

    implicitWidth: 200
    implicitHeight: Math.max(root.compact ? 56 : 152, cardBody.implicitHeight)
    hoverEnabled: true
    focusPolicy: Qt.StrongFocus

    Accessible.role: Accessible.RadioButton
    Accessible.name: root.title
    Accessible.description: root.subtitle
    Accessible.checked: root.current

    background: Rectangle {
        radius: AppTheme.radiusMd
        // stormSelection / hover are the routed pair; a non-existent token name
        // yields an undefined colour silently.
        color: root.hovered ? Qt.alpha(AppTheme.stormSelection, 0.55) : "transparent"
        border.width: root.current ? 2 : 1
        border.color: root.current ? AppTheme.switchOnEdge : AppTheme.settingsControlEdge
        SettingsFocusRing {
            visible: root.visualFocus
            cornerRadius: parent.radius
        }
        Behavior on color {
            ColorAnimation {
                duration: 90
            }
        }
    }

    contentItem: Grid {
        id: cardBody
        columns: root.compact ? 3 : 1
        spacing: root.compact ? AppTheme.spacing8 : AppTheme.spacing12
        padding: root.compact ? AppTheme.spacing8 : AppTheme.spacing12

        Rectangle {
            id: radio
            objectName: "radioCircle"
            width: AppTheme.scaled(20)
            height: width
            radius: width / 2
            color: root.current ? AppTheme.bolt : "transparent"
            border.width: 1
            border.color: root.current || root.hovered ? AppTheme.switchOnEdge
                                                       : AppTheme.settingsControlEdge
            Rectangle {
                anchors.centerIn: parent
                width: 8
                height: 8
                radius: 4
                visible: root.current
                color: AppTheme.switchOnInk
            }
        }

        Rectangle {
            width: root.compact ? 72 : root.width - AppTheme.spacing12 * 2
            height: root.compact ? 40 : 76
            radius: AppTheme.radiusSm
            color: AppTheme.sidebar
            clip: true

            Column {
                visible: root.variant === "classic"
                anchors.fill: parent
                anchors.margins: 6
                spacing: 3
                Repeater {
                    model: 4
                    delegate: Row {
                        required property int index
                        spacing: 5
                        Rectangle {
                            width: 12
                            height: 12
                            radius: 6
                            color: AppTheme.channelCategoryText
                            opacity: 0.45
                        }
                        Column {
                            spacing: 2
                            Rectangle {
                                width: 74 - index * 6
                                height: 4
                                radius: 2
                                color: AppTheme.text
                                opacity: index === 0 ? 0.85 : 0.55
                            }
                            Rectangle {
                                width: 92 - index * 9
                                height: 3
                                radius: 1.5
                                color: AppTheme.channelCategoryText
                                opacity: 0.5
                            }
                        }
                    }
                }
            }

            Column {
                visible: root.variant === "channels"
                anchors.fill: parent
                anchors.margins: 6
                spacing: 4

                Repeater {
                    model: 2
                    delegate: Column {
                        required property int index
                        spacing: 3
                        Rectangle {
                            width: 40
                            height: 3
                            radius: 1.5
                            color: AppTheme.channelCategoryText
                            opacity: 0.8
                        }
                        Repeater {
                            model: index === 0 ? 3 : 2
                            delegate: Row {
                                required property int index
                                spacing: 4
                                Item {
                                    width: 8
                                    height: 1
                                }
                                Rectangle {
                                    width: 4
                                    height: 4
                                    radius: 1
                                    color: AppTheme.channelCategoryText
                                    opacity: 0.7
                                }
                                Rectangle {
                                    width: 66 - index * 10
                                    height: 4
                                    radius: 2
                                    color: index === 0 ? AppTheme.text : AppTheme.channelText
                                    opacity: index === 0 ? 0.9 : 0.6
                                }
                            }
                        }
                    }
                }
            }
        }

        Column {
            id: cardTexts
            spacing: AppTheme.spacing4
            width: root.compact
                   ? root.width - radio.width - 72 - cardBody.spacing * 2
                     - cardBody.padding * 2
                   : root.width - AppTheme.spacing12 * 2
            Loader {
                active: root.title.length > 0
                sourceComponent: Label {
                    textFormat: Text.PlainText
                    text: root.title
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightMedium
                }
            }
            Loader {
                active: root.subtitle.length > 0
                sourceComponent: SettingsHint {
                    lineHeight: AppTheme.lineHeightTight
                    width: cardTexts.width
                    text: root.subtitle
                }
            }
        }
    }
}
