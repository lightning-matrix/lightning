import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Popup {
    id: root
    objectName: "identityWarningDialog"
    modal: true
    focus: true
    width: Math.min(480, (parent ? parent.width : 480) - 2 * AppTheme.spacing16)
    padding: 0
    height: Math.min(implicitHeight,
                     (parent ? parent.height : implicitHeight)
                     - 2 * AppTheme.spacing16)
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    property string roomId: ""
    property int refreshTick: 0
    property var reviewedFingerprints: ({})
    property string verifyForUserId: ""
    property string withdrawForUserId: ""

    readonly property var warningList: {
        var _ = root.refreshTick;
        return root.roomId.length > 0
            ? app.identityChanges.warnings(root.roomId) : [];
    }
    readonly property bool failed: {
        var _ = root.refreshTick;
        return root.roomId.length > 0
            && app.identityChanges.loadState(root.roomId) === 3;
    }

    function fingerprintChangedAgain(entry) {
        var seen = root.reviewedFingerprints[entry.userId];
        return seen !== undefined && seen !== entry.fingerprint;
    }
    function captureReviewed() {
        var map = ({});
        var list = app.identityChanges.warnings(root.roomId);
        for (var i = 0; i < list.length; i++)
            map[list[i].userId] = list[i].fingerprint;
        root.reviewedFingerprints = map;
    }
    function errorTextFor(userId) {
        if (app.identityActionUserId !== userId
                || app.identityActionErrorCategory.length === 0)
            return "";
        switch (app.identityActionErrorCategory) {
        case "invalid":
            return qsTr("That identity changed again. Review the new "
                        + "identity key before accepting it.");
        case "network":
            return qsTr("Couldn't reach the server. Nothing was changed.");
        case "not_found":
            return qsTr("That identity is no longer available.");
        default:
            return qsTr("That change could not be saved. Nothing was changed.");
        }
    }

    onOpened: {
        root.captureReviewed()
        app.republishIdentityWarnings()
    }
    onClosed: {
        root.verifyForUserId = "";
        root.withdrawForUserId = "";
    }

    Timer {
        interval: 15000
        repeat: true
        running: root.visible
        onTriggered: app.republishIdentityWarnings()
    }

    Connections {
        target: app.identityChanges
        function onWarningsChanged(changedRoomId) {
            if (changedRoomId === root.roomId || changedRoomId.length === 0)
                root.refreshTick = root.refreshTick + 1;
        }
    }
    Connections {
        target: app
        function onIdentityActionStateChanged() {
            root.refreshTick = root.refreshTick + 1;
        }
    }

    Overlay.modal: Rectangle { color: AppTheme.modalScrim }

    background: Rectangle {
        color: AppTheme.stormPanel
        border.color: AppTheme.stormBorder
        border.width: 1
        radius: AppTheme.radiusLg
    }

    contentItem: Flickable {
        id: scroller
        objectName: "identityWarningDialogScroller"
        clip: true
        contentWidth: width
        contentHeight: column.implicitHeight
        implicitHeight: column.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {}
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Identity warnings")

        ColumnLayout {
            id: column
            width: scroller.width
            spacing: AppTheme.spacing12

            RowLayout {
                Layout.fillWidth: true
                Layout.margins: AppTheme.spacing16
                Layout.bottomMargin: 0
                spacing: AppTheme.spacing8
                Label {
                    Layout.fillWidth: true
                    objectName: "identityWarningDialogTitle"
                    text: qsTr("Identity warnings in this room")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textTitle
                    font.weight: AppTheme.weightBold
                    elide: Label.ElideRight
                }
                IconButton {
                    objectName: "identityWarningDialogClose"
                    iconName: "close"
                    storm: true
                    Accessible.name: qsTr("Close")
                    onClicked: root.close()
                }
            }

            Label {
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing16
                Layout.rightMargin: AppTheme.spacing16
                objectName: "identityWarningDialogIntro"
                text: qsTr("Someone's identity key changed. Pinning accepts "
                          + "the key below without verifying the person; "
                          + "verifying proves it through the other person.")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.WordWrap
                lineHeight: AppTheme.lineHeightBody
                lineHeightMode: Text.ProportionalHeight
            }

            Label {
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing16
                Layout.rightMargin: AppTheme.spacing16
                objectName: "identityWarningDialogEmpty"
                visible: root.warningList.length === 0 && !root.failed
                text: qsTr("No identity warnings in this room right now.")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.WordWrap
            }

            Label {
                Layout.fillWidth: true
                Layout.leftMargin: AppTheme.spacing16
                Layout.rightMargin: AppTheme.spacing16
                objectName: "identityWarningDialogFailed"
                visible: root.failed
                text: qsTr("Identity warnings couldn't be loaded for this room.")
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.textBody
                wrapMode: Text.WordWrap
            }

            Repeater {
                model: root.warningList
                delegate: ColumnLayout {
                    id: warningRow
                    required property var modelData
                    Layout.fillWidth: true
                    Layout.leftMargin: AppTheme.spacing16
                    Layout.rightMargin: AppTheme.spacing16
                    spacing: AppTheme.spacing6
                    readonly property var entry: modelData
                    readonly property bool changedAgain:
                        root.fingerprintChangedAgain(entry)
                    readonly property bool actionsEnabled:
                        !changedAgain && entry.fingerprint.length > 0
                        && !app.identityActionBusy

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        Avatar {
                            size: 32
                            name: entry.displayName
                            mxc: entry.avatarUrl || ""
                            colorKey: entry.userId
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 0
                            Label {
                                Layout.fillWidth: true
                                objectName: "identityWarningName"
                                text: entry.displayName
                                textFormat: Text.PlainText
                                color: AppTheme.stormText
                                font.pixelSize: AppTheme.textBody
                                font.weight: AppTheme.weightBold
                                elide: Label.ElideRight
                            }
                            Label {
                                Layout.fillWidth: true
                                objectName: "identityWarningKind"
                                text: entry.kind === "verification_violation"
                                      ? qsTr("Verified identity changed")
                                      : qsTr("Identity key changed")
                                color: AppTheme.stormDanger
                                font.pixelSize: AppTheme.textMeta
                                elide: Label.ElideRight
                            }
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        objectName: "identityWarningUserId"
                        text: entry.userId
                        textFormat: Text.PlainText
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                        elide: Label.ElideRight
                    }

                    Label {
                        Layout.fillWidth: true
                        objectName: "identityWarningFingerprint"
                        visible: entry.fingerprint.length > 0
                        text: entry.fingerprint
                        textFormat: Text.PlainText
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                        font.family: "monospace"
                        wrapMode: Text.WrapAnywhere
                    }

                    Label {
                        Layout.fillWidth: true
                        objectName: "identityWarningChangedAgain"
                        visible: parent.changedAgain
                        text: qsTr("This identity changed again since you "
                                  + "opened this review. Close and review "
                                  + "the new key before acting.")
                        color: AppTheme.stormDanger
                        font.pixelSize: AppTheme.textMeta
                        font.weight: AppTheme.weightStrong
                        wrapMode: Text.WordWrap
                    }

                    Label {
                        Layout.fillWidth: true
                        objectName: "identityWarningError"
                        visible: text.length > 0
                        textFormat: Text.PlainText
                        text: root.errorTextFor(entry.userId)
                        color: AppTheme.stormDanger
                        font.pixelSize: AppTheme.textMeta
                        wrapMode: Text.WordWrap
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        visible: root.verifyForUserId === entry.userId
                        spacing: AppTheme.spacing6
                        Label {
                            Layout.fillWidth: true
                            objectName: "identityWarningVerifyConsent"
                            text: qsTr("Verifying may create a private "
                                       + "conversation with %1, or re-invite "
                                       + "them to your existing one, and "
                                       + "sends them a verification request.")
                                      .arg(entry.displayName)
                            color: AppTheme.stormText
                            font.pixelSize: AppTheme.textMeta
                            wrapMode: Text.WordWrap
                        }
                        RowLayout {
                            spacing: AppTheme.spacing8
                            AppButton {
                                objectName: "identityWarningVerifyConfirm"
                                text: qsTr("Send verification request")
                                size: "sm"
                                storm: true
                                kind: "primary"
                                enabled: warningRow.actionsEnabled
                                onClicked: {
                                    root.verifyForUserId = "";
                                    if (app.startUserVerification(entry.userId))
                                        root.close();
                                }
                            }
                            AppButton {
                                objectName: "identityWarningVerifyCancel"
                                text: qsTr("Cancel")
                                size: "sm"
                                storm: true
                                onClicked: root.verifyForUserId = ""
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        visible: root.verifyForUserId !== entry.userId

                        AppButton {
                            objectName: "identityWarningPinButton"
                            text: qsTr("Pin this identity")
                            size: "sm"
                            storm: true
                            enabled: warningRow.actionsEnabled
                            Accessible.name: qsTr("Pin this identity")
                            onClicked: app.pinIdentityWarning(
                                           root.roomId, entry.userId,
                                           entry.fingerprint)
                        }

                        AppButton {
                            objectName: "identityWarningVerifyButton"
                            text: qsTr("Verify this person")
                            size: "sm"
                            storm: true
                            kind: "primary"
                            enabled: warningRow.actionsEnabled
                            onClicked: root.verifyForUserId = entry.userId
                        }

                        AppButton {
                            objectName: "identityWarningWithdrawButton"
                            visible: entry.kind === "verification_violation"
                            text: root.withdrawForUserId === entry.userId
                                  ? qsTr("Confirm withdrawal")
                                  : qsTr("Withdraw verification")
                            size: "sm"
                            storm: true
                            kind: root.withdrawForUserId === entry.userId
                                  ? "danger" : "secondary"
                            enabled: warningRow.actionsEnabled
                            onClicked: {
                                if (root.withdrawForUserId === entry.userId) {
                                    root.withdrawForUserId = "";
                                    app.withdrawVerificationWarning(
                                        root.roomId, entry.userId,
                                        entry.fingerprint);
                                } else {
                                    root.withdrawForUserId = entry.userId;
                                }
                            }
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        objectName: "identityWarningWithdrawExplain"
                        visible: root.withdrawForUserId === entry.userId
                        text: qsTr("This withdraws your previous verification "
                                  + "of %1. It does not verify the new "
                                  + "identity.").arg(entry.displayName)
                        color: AppTheme.stormTextMuted
                        font.pixelSize: AppTheme.textMeta
                        wrapMode: Text.WordWrap
                    }
                }
            }

            Item { Layout.preferredHeight: AppTheme.spacing4 }
        }
    }
}
