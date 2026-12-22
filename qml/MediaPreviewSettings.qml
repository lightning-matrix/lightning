import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: section
    objectName: "mediaPreviewSettings"
    spacing: AppTheme.spacing8

    readonly property var prefs: typeof app !== "undefined" && app
                                 ? app.accountPrefs : null

    Label {
        text: qsTr("Media previews")
        color: AppTheme.stormText
        font.pixelSize: AppTheme.textTitle
        font.weight: AppTheme.weightStrong
        Layout.topMargin: AppTheme.spacing8
    }
    Pane {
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
                spacing: AppTheme.spacing8
                Label {
                    text: qsTr("Load media automatically")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                }
                InfoTip {
                    objectName: "mediaPreviewHint"
                    text: qsTr("Pictures, GIFs, stickers, video, audio and files "
                               + "start as one line you can open, and are not "
                               + "downloaded until you do. Private rooms are rooms "
                               + "that not everyone can join: invite-only, knock "
                               + "or restricted to a Space. The choice is saved in "
                               + "your account, so other apps that support it "
                               + "follow it.")
                }
            }
            AppComboBox {
                id: modeCombo
                objectName: "mediaPreviewModeCombo"
                storm: true
                Layout.fillWidth: true
                enabled: !!section.prefs && section.prefs.mediaPreviewKnown
                textRole: "label"
                valueRole: "value"
                model: [
                    { label: qsTr("Always"),             value: "on" },
                    { label: qsTr("Private rooms only"), value: "private" },
                    { label: qsTr("Never"),              value: "off" }
                ]
                function syncFromPrefs() {
                    if (section.prefs)
                        syncToValue(section.prefs.mediaPreviews)
                }
                Component.onCompleted: syncFromPrefs()
                Connections {
                    target: section.prefs
                    function onChanged() { modeCombo.syncFromPrefs() }
                }
                onActivated: section.prefs.setMediaPreviews(currentValue)
                Accessible.name: qsTr("Load media automatically")
            }
            // An account that chose "Private rooms only" when it meant
            // "encrypted rooms and direct messages" keeps that narrower set
            // until the choice is made again (AccountPrefs::collapsesMedia).
            Label {
                objectName: "mediaPreviewPrivateMigration"
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing4
                visible: !!section.prefs && section.prefs.mediaPreviewKnown
                         && section.prefs.mediaPreviews === "private"
                         && !section.prefs.privateMeansNonPublic
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textMeta
                text: qsTr("Still applies only to encrypted rooms and DMs "
                           + "until you choose Private rooms only again.")
            }
            SettingsCheckBox {
                id: inviteCheck
                objectName: "inviteAvatarsCheck"
                palette.windowText: AppTheme.stormText
                enabled: !!section.prefs && section.prefs.mediaPreviewKnown
                text: qsTr("Show avatars in room invitations")
                checked: section.prefs ? section.prefs.inviteAvatars : true
                onToggled: {
                    section.prefs.setInviteAvatars(checked)
                    checked = Qt.binding(function () {
                        return section.prefs ? section.prefs.inviteAvatars : true
                    })
                }
                Accessible.description: qsTr(
                    "Load the picture a stranger set on a room that invites you")
            }
            RowLayout {
                spacing: AppTheme.spacing8
                SettingsCheckBox {
                    id: allowInvitesCheck
                    objectName: "allowInvitesCheck"
                    Layout.fillWidth: true
                    Layout.maximumWidth: implicitWidth
                    palette.windowText: AppTheme.stormText
                    readonly property string policyState: section.prefs
                        ? section.prefs.invitePolicyState : "unknown"
                    enabled: policyState === "ready" && !section.prefs.invitePolicyPending
                    text: qsTr("Allow incoming room invitations")
                    checked: section.prefs ? !section.prefs.invitesBlocked : true
                    onToggled: {
                        section.prefs.setInvitesBlocked(!checked)
                        checked = Qt.binding(function () {
                            return section.prefs ? !section.prefs.invitesBlocked : true
                        })
                    }
                    Accessible.description: allowInvitesHint.text
                }
                InfoTip {
                    objectName: "allowInvitesInfo"
                    text: qsTr("Turn off to have your homeserver reject new "
                               + "invitations to this account. Saved in your "
                               + "account, so other apps follow it. If your "
                               + "homeserver does not support blocking "
                               + "invitations, you can still mute invitation "
                               + "notifications or ignore a person.")
                }
            }
            Label {
                id: allowInvitesHint
                objectName: "allowInvitesHint"
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing4
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
                color: !!section.prefs && section.prefs.invitePolicyWriteFailed
                       ? AppTheme.stormDanger : AppTheme.stormTextSecondary
                font.pixelSize: AppTheme.textMeta
                text: {
                    var st = allowInvitesCheck.policyState
                    if (st === "unsupported")
                        return qsTr("Your homeserver cannot block invitations; "
                                    + "you can still mute or ignore them.")
                    if (st === "offline")
                        return qsTr("Could not check if your homeserver blocks "
                                    + "invitations. Try again when connected.")
                    if (st === "unknown")
                        return qsTr("Checking whether your homeserver can block "
                                    + "invitations…")
                    if (section.prefs && section.prefs.invitePolicyPending)
                        return qsTr("Saving…")
                    if (section.prefs && section.prefs.invitePolicyWriteFailed)
                        return qsTr("Could not save this to your account. It "
                                    + "still shows what your account holds.")
                    return section.prefs && section.prefs.invitesBlocked
                           ? qsTr("Your homeserver rejects new invitations to "
                                  + "this account.")
                           : qsTr("Turn off so your homeserver rejects new "
                                  + "invitations on all your apps.")
                }
            }
            Label {
                objectName: "mediaPreviewWriteFailed"
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing4
                visible: !!section.prefs && section.prefs.writeFailed
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textMeta
                text: qsTr("Could not save this to your account. It still "
                           + "shows what your account holds.")
            }
        }
    }
}
