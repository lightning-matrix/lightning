import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "recoverySection"

    Layout.fillWidth: true
    spacing: AppTheme.spacing8

    readonly property var center: (typeof app !== "undefined" && app)
                                  ? app.recovery : null
    readonly property var rows: root.center ? root.center.items : []

    // SettingsScreen's SettingsCard and SettingsGroupLabel are inline
    // components there and are not visible from this file.
    component SettingsCard: Pane {
        Layout.fillWidth: true
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorder
            radius: AppTheme.radiusMd
        }
    }
    component SettingsGroupLabel: Label {
        Layout.topMargin: AppTheme.spacing8
        color: AppTheme.stormTextMuted
        font.family: AppTheme.menuSectionFont
        font.pixelSize: AppTheme.menuSectionSize
        font.weight: AppTheme.menuSectionWeight
        font.letterSpacing: AppTheme.menuSectionTracking
    }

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

    SettingsGroupLabel {
        objectName: "recoveryHeading"
        text: qsTr("Recovery")
    }

    SettingsCard {
        ColumnLayout {
            objectName: "recoveryList"
            width: parent.width
            spacing: AppTheme.spacing12

            Label {
                Layout.fillWidth: true
                visible: root.rows.length === 0
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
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
                            font.pixelSize: AppTheme.textMeta
                        }
                    }
                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        lineHeight: AppTheme.lineHeightBody
                        lineHeightMode: Text.ProportionalHeight
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.textMeta
                        text: recoveryRow.modelData.detail
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        Label {
                            visible: recoveryRow.modelData.hasLastSuccess === true
                            text: qsTr("Last working: %1").arg(
                                      Qt.formatDateTime(
                                          recoveryRow.modelData.lastSuccess,
                                          Qt.DefaultLocaleShortDate))
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.textMeta
                        }
                        Label {
                            visible: recoveryRow.modelData.resolved === true
                            text: qsTr("Recovered")
                            color: AppTheme.stormSuccess
                            font.pixelSize: AppTheme.textMeta
                            font.weight: AppTheme.weightStrong
                        }
                        Item { Layout.fillWidth: true }
                        AppButton {
                            objectName: "recoveryAction"
                            storm: true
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

            Label {
                Layout.fillWidth: true
                visible: root.rows.length > 0 && root.center
                         && root.center.actionableCount === 0
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
                text: qsTr("Everything Lightning can check is working.")
            }
        }
    }
}
