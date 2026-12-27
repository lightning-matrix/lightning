import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "recoverySection"

    Layout.fillWidth: true
    spacing: AppTheme.settingsRowGap

    readonly property var center: (typeof app !== "undefined" && app)
                                  ? app.recovery : null
    readonly property var rows: root.center ? root.center.items : []

    // SettingsScreen's SettingsCard and SettingsGroupLabel are inline
    // components there and are not visible from this file.
    function refresh() {
        if (root.center)
            root.center.refresh()
    }

    function severityColor(severity) {
        switch (severity) {
        case 1: return AppTheme.stormSuccess
        case 2: return AppTheme.warning
        case 3: return AppTheme.stormDanger
        default: return AppTheme.stormTextMuted
        }
    }

    onVisibleChanged: if (visible) refresh()
    Component.onCompleted: if (visible) refresh()
    Timer {
        objectName: "recoveryRefreshTimer"
        interval: 30000
        repeat: true
        running: root.visible && !!root.center
        onTriggered: root.refresh()
    }

    SettingsSeparator { }
    SettingsHeading {
        objectName: "recoveryHeading"
        Layout.bottomMargin: AppTheme.settingsHeadingGap
        text: qsTr("Recovery")
    }

    SettingsCard {
        separated: false
        ColumnLayout {
            objectName: "recoveryList"
            width: parent.width
            spacing: AppTheme.settingsRowGap

            SettingsHint {
                visible: root.rows.length === 0
                text: qsTr("Checking sync, encryption recovery and notifications…")
            }

            Repeater {
                model: root.rows
                delegate: ColumnLayout {
                    id: recoveryRow
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: 2

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        Rectangle {
                            width: 8
                            height: 8
                            radius: 4
                            color: root.severityColor(recoveryRow.modelData.severity)
                            Accessible.ignored: true
                        }
                        Label {
                            Layout.fillWidth: true
                            text: recoveryRow.modelData.title
                            color: AppTheme.stormText
                            font.weight: AppTheme.weightStrong
                            elide: Label.ElideRight
                        }
                        Label {
                            text: recoveryRow.modelData.scope
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                        }
                    }
                    SettingsHint {
                        text: recoveryRow.modelData.detail
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        Label {
                            visible: recoveryRow.modelData.hasLastSuccess === true
                            text: qsTr("Last working: %1").arg(
                                      Qt.locale(AppLocale.name).toString(
                                          new Date(recoveryRow.modelData.lastSuccess),
                                          Locale.ShortFormat))
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                        }
                        Label {
                            visible: recoveryRow.modelData.resolved === true
                            text: qsTr("Recovered")
                            color: AppTheme.stormSuccess
                            font.pixelSize: AppTheme.settingsHintSize
                            font.weight: AppTheme.weightStrong
                        }
                        Item { Layout.fillWidth: true }
                        SettingsButton {
                            objectName: "recoveryAction"
                            visible: recoveryRow.modelData.actionId !== ""
                                     && recoveryRow.modelData.actionId !== undefined
                            text: recoveryRow.modelData.actionLabel
                            Accessible.name: recoveryRow.modelData.actionLabel
                            onClicked: root.center.perform(
                                           recoveryRow.modelData.actionId)
                        }
                    }
                }
            }

            SettingsHint {
                visible: root.rows.length > 0 && root.center
                         && root.center.allHealthy === true
                text: qsTr("Everything Lightning can check is working.")
            }
        }
    }
}
