import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root
    objectName: "aboutToolsSection"

    Layout.fillWidth: true
    spacing: AppTheme.settingsRowGap

    readonly property var about: (typeof app !== "undefined" && app) ? app.about : null
    readonly property int featurePreviewCount: 6
    property bool versionCopied: false
    property Item resetOpener: null
    property string tipQuery: ""

    function filteredTips() {
        const query = root.tipQuery.trim().toLowerCase()
        const all = root.about ? root.about.featureTips : []
        if (query.length === 0)
            return all
        return all.filter(function (tip) {
            const haystack = (tip.title + " " + tip.body + " " + tip.where).toLowerCase()
            return haystack.indexOf(query) >= 0
        })
    }

    // The version summary is "Label: value" per line, built in C++. In an RTL
    // language the value (commit hash, version, platform) is a left-to-right
    // run embedded in an RTL sentence and the bidi algorithm drags its leading
    // digit or punctuation to the wrong side of the label. Isolate each value
    // (U+2066 LRI ... U+2069 PDI) so it stays one unit. Display only: the
    // clipboard text comes from AboutController::copyVersion, untouched.
    function isolateValues(summary) {
        return String(summary || "").split("\n").map(function (line) {
            const i = line.indexOf(": ")
            if (i < 0 || i + 2 >= line.length)
                return line
            return line.slice(0, i + 2) + "\u2066" + line.slice(i + 2) + "\u2069"
        }).join("\n")
    }

    function maybeLoadHomeserver() {
        if (root.visible && root.about && root.about.homeserverState === "idle")
            root.about.refreshHomeserver()
    }
    onVisibleChanged: maybeLoadHomeserver()
    Component.onCompleted: maybeLoadHomeserver()
    Connections {
        target: root.about
        function onHomeserverChanged() { root.maybeLoadHomeserver() }
    }

    Timer {
        id: copiedTimer
        interval: 1800
        onTriggered: root.versionCopied = false
    }

    SettingsCard {
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap
            SettingsHeading {
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                text: qsTr("This build")
            }
            Label {
                objectName: "aboutVersionSummary"
                Layout.fillWidth: true
                wrapMode: Text.WrapAnywhere
                textFormat: Text.PlainText
                lineHeight: AppTheme.lineHeightCompact
                lineHeightMode: Text.ProportionalHeight
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: root.about ? root.isolateValues(root.about.versionSummary) : ""
            }
            RowLayout {
                spacing: AppTheme.spacing8
                SettingsButton {
                    objectName: "aboutCopyVersionButton"
                    text: root.versionCopied ? qsTr("Copied") : qsTr("Copy version")
                    Accessible.description: qsTr("Copies the version, commit, platform and package kind")
                    onClicked: {
                        root.about.copyVersion()
                        root.versionCopied = true
                        copiedTimer.restart()
                    }
                }
                SettingsButton {
                    objectName: "aboutReportIssueButton"
                    text: qsTr("Report an issue")
                    Accessible.description: qsTr("Opens the issue tracker in your browser")
                    onClicked: Qt.openUrlExternally(root.about.reportIssueUrl)
                }
            }
            SettingsHint {
                text: qsTr("Paste the version into your report. Please leave out "
                           + "anything private.")
            }
        }
    }

    SettingsCard {
        objectName: "featureGuideCard"
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap
            RowLayout {
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                spacing: AppTheme.spacing8
                SettingsHeading {
                    text: qsTr("Feature guide")
                }
                InfoTip {
                    text: qsTr("Useful features are listed here even before you meet "
                               + "them. A tip is shown once while you work, never "
                               + "while you type, and dismissing it keeps it away on "
                               + "this account until you show it again.")
                }
            }
            SettingsTextField {
                id: featureGuideSearch
                objectName: "featureGuideSearch"
                placeholderText: qsTr("Search the feature guide")
                Accessible.name: placeholderText
                onTextChanged: root.tipQuery = text
            }
            Repeater {
                objectName: "featureGuideList"
                model: root.filteredTips().slice(0, root.tipQuery.trim().length > 0
                                                    ? undefined : moreTips.shown)
                delegate: ColumnLayout {
                    Layout.fillWidth: true
                    Layout.topMargin: AppTheme.settingsRowGap
                    spacing: 2
                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        textFormat: Text.PlainText
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightStrong
                        text: modelData.title
                    }
                    SettingsHint {
                        text: modelData.body
                    }
                    SettingsHint {
                        text: modelData.where
                    }
                    RowLayout {
                        spacing: AppTheme.spacing8
                        Label {
                            visible: modelData.dismissed === true
                            text: qsTr("Dismissed")
                            color: AppTheme.stormTextMuted
                            font.pixelSize: AppTheme.settingsHintSize
                        }
                        SettingsButton {
                            visible: modelData.dismissed !== true
                            size: "sm"
                            text: qsTr("Dismiss")
                            Accessible.description: qsTr("Hide this tip on this account")
                            onClicked: if (root.about)
                                           root.about.dismissTip(modelData.id)
                        }
                    }
                }
            }
            SettingsShowMore {
                id: moreTips
                objectName: "featureGuideMore"
                limit: 4
                total: root.tipQuery.trim().length > 0 ? 0 : root.filteredTips().length
            }
            SettingsHint {
                visible: root.filteredTips().length === 0
                text: qsTr("No tips match that search.")
            }
            SettingsButton {
                objectName: "featureGuideReset"
                text: qsTr("Show dismissed tips again")
                onClicked: if (root.about) root.about.resetTips()
            }
        }
    }

    SettingsCard {
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap
            SettingsHeading {
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                text: qsTr("Homeserver")
            }
            SettingsHint {
                objectName: "aboutHomeserverStatus"
                visible: text !== ""
                text: {
                    const s = root.about ? root.about.homeserverState : "idle"
                    if (s === "loading") return qsTr("Asking the homeserver...")
                    if (s === "unsupported")
                        return qsTr("This backend cannot ask a homeserver.")
                    if (s === "failed")
                        return root.about.homeserver.error || ""
                    return ""
                }
            }
            GridLayout {
                columns: 2
                columnSpacing: AppTheme.spacing12
                rowSpacing: AppTheme.spacing4
                visible: root.about && root.about.homeserverState === "ready"
                Label {
                    text: qsTr("Address")
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                }
                Label {
                    objectName: "aboutHomeserverAddress"
                    Layout.fillWidth: true
                    wrapMode: Text.WrapAnywhere
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: root.about ? (root.about.homeserver.address || "") : ""
                }
                Label {
                    text: qsTr("Software")
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                }
                Label {
                    objectName: "aboutHomeserverSoftware"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    text: {
                        const h = root.about ? root.about.homeserver : ({})
                        if (!h.softwareName) return qsTr("Not published by this server")
                        return h.softwareVersion
                            ? h.softwareName + " " + h.softwareVersion
                            : h.softwareName
                    }
                }
                Label {
                    text: qsTr("Features")
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                }
                Label {
                    objectName: "aboutHomeserverFeatures"
                    Layout.fillWidth: true
                    wrapMode: Text.WrapAnywhere
                    textFormat: Text.PlainText
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.settingsHintSize
                    text: {
                        const h = root.about ? root.about.homeserver : ({})
                        const on = (h.features || []).filter(f => f.enabled)
                                                    .map(f => f.name)
                        const specs = (h.versions || [])
                        const head = specs.length > 0
                            ? qsTr("Matrix %1").arg(specs[specs.length - 1]) : ""
                        if (on.length === 0)
                            return head || qsTr("None listed")
                        const shown = on.slice(0, root.featurePreviewCount).join(", ")
                        const more = on.length > root.featurePreviewCount
                            ? qsTr(" and %n more (see Developer tools)", "",
                                   on.length - root.featurePreviewCount)
                            : ""
                        return (head ? head + "; " : "") + shown + more
                    }
                }
            }
            SettingsButton {
                objectName: "aboutHomeserverRefresh"
                text: qsTr("Refresh")
                enabled: root.about && root.about.homeserverState !== "loading"
                onClicked: root.about.refreshHomeserver()
            }
        }
    }

    SettingsCard {
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap
            RowLayout {
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                spacing: AppTheme.spacing8
                SettingsHeading {
                    text: qsTr("Local data")
                }
                InfoTip {
                    text: qsTr("If rooms look stale or stuck, clearing the local cache "
                               + "makes Lightning fetch them from the server again.")
                }
            }
            RowLayout {
                spacing: AppTheme.spacing12
                SettingsButton {
                    id: resetCacheButton
                    objectName: "aboutResetCacheButton"
                    text: qsTr("Reset local cache")
                    kind: "danger"
                    enabled: root.about && root.about.resetState !== "running"
                    onClicked: {
                        root.resetOpener = resetCacheButton
                        resetCacheConfirm.open()
                    }
                }
                BusyIndicator {
                    running: root.about && root.about.resetState === "running"
                    visible: running
                    Layout.preferredWidth: 24
                    Layout.preferredHeight: 24
                }
            }
            SettingsHint {
                objectName: "aboutResetSummary"
                visible: text !== ""
                color: root.about && root.about.resetState === "failed"
                       ? AppTheme.danger : AppTheme.stormTextMuted
                text: root.about ? root.about.resetSummary : ""
            }
        }
    }

    Dialog {
        id: resetCacheConfirm
        objectName: "aboutResetCacheConfirm"
        title: qsTr("Reset the local cache?")
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        width: 360
        padding: AppTheme.spacing20
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.about.resetLocalCache()
        onOpened: resetCancelButton.forceActiveFocus(Qt.TabFocusReason)
        onClosed: {
            if (root.resetOpener)
                root.resetOpener.forceActiveFocus(Qt.TabFocusReason)
        }
        background: Rectangle {
            color: AppTheme.stormPanel
            border.color: AppTheme.stormBorderStrong
            border.width: 1
            radius: AppTheme.radiusLg
        }
        header: Label {
            text: resetCacheConfirm.title
            color: AppTheme.stormText
            font.family: AppTheme.menuFont
            font.pixelSize: AppTheme.textTitle
            font.weight: AppTheme.weightBold
            elide: Label.ElideRight
            leftPadding: AppTheme.spacing20
            rightPadding: AppTheme.spacing20
            topPadding: AppTheme.spacing16
            bottomPadding: AppTheme.spacing8
        }
        footer: Item {
            implicitHeight: resetFooter.implicitHeight + AppTheme.spacing20 * 2
            RowLayout {
                id: resetFooter
                anchors.right: parent.right
                anchors.rightMargin: AppTheme.spacing20
                anchors.verticalCenter: parent.verticalCenter
                spacing: AppTheme.spacing8
                SettingsButton {
                    id: resetCancelButton
                    objectName: "aboutResetCacheCancelButton"
                    text: qsTr("Cancel")
                    onClicked: resetCacheConfirm.reject()
                }
                SettingsButton {
                    objectName: "aboutResetCacheConfirmButton"
                    kind: "dangerPrimary"
                    text: qsTr("Reset cache")
                    onClicked: resetCacheConfirm.accept()
                }
            }
        }
        Label {
            width: 300
            wrapMode: Text.WordWrap
            color: AppTheme.stormTextSecondary
            font.pixelSize: AppTheme.textBody
            lineHeight: AppTheme.lineHeightCompact
            lineHeightMode: Text.ProportionalHeight
            text: qsTr("This clears three things on this device: the event cache "
                       + "(messages stored for quick opening), the media cache, "
                       + "and the search index. Rooms reload from the server and "
                       + "media downloads again, and searching your history stops "
                       + "working until Lightning has indexed it again.\n\n"
                       + "It does not touch your encryption keys, your sign-in "
                       + "or any message on the server, and it does not sign "
                       + "you out.")
        }
    }
}
