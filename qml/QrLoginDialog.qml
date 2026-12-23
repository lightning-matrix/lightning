import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "qrLoginDialog"
    title: qsTr("Sign in another device")

    readonly property var qr: app.qrLogin
    readonly property string state: qr ? qr.state : "idle"

    focus: true
    standardButtons: Dialog.NoButton
    // Escape cancels the flow, not just the dialog: an open channel could still
    // be completed by something else.
    closePolicy: Popup.CloseOnEscape
    parent: Overlay.overlay
    width: Math.min(460, parent ? parent.width - AppTheme.spacing24 * 2 : 460)

    property bool errorStale: false
    Connections {
        target: root.qr
        function onStateChanged() { root.errorStale = false }
    }

    onClosed: if (root.qr) root.qr.cancel()

    function openDialog() {
        if (root.qr)
            root.qr.cancel()
        pasteField.text = ""
        codeField.text = ""
        root.errorStale = false
        open()
    }


    contentItem: DialogBody {
        Accessible.role: Accessible.Dialog
        Accessible.name: qsTr("Sign in another device")
        spacing: AppTheme.spacing12

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state === "idle" || root.state === "failed"

            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("The other device will be signed in AND verified: "
                           + "your cross-signing and message-backup keys are "
                           + "sent to it over an encrypted channel, so it can "
                           + "read your existing conversations straight away.")
            }

            AppButton {
                storm: true
                objectName: "qrLoginShowButton"
                Layout.fillWidth: true
                text: qsTr("Show a code for the other device to scan")
                kind: "primary"
                enabled: root.qr && root.qr.available
                onClicked: root.qr.showCode()
            }

            Label {
                Layout.fillWidth: true
                text: qsTr("…or paste the code the other device is showing")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                AppTextField {
                    storm: true
                    id: pasteField
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    placeholderText: qsTr("Paste the sign-in code")
                    Accessible.name: qsTr("Sign-in code from the other device")
                    onTextChanged: root.errorStale = true
                    onAccepted: root.qr.enterCode(text)
                }
                AppButton {
                    storm: true
                    text: qsTr("Continue")
                    size: "sm"
                    enabled: root.qr && root.qr.available
                             && pasteField.text.trim().length > 0
                    onClicked: root.qr.enterCode(pasteField.text)
                }
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                visible: root.qr && !root.qr.available
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("This build cannot sign in another device.")
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state === "showing"

            Image {
                Layout.alignment: Qt.AlignHCenter
                Layout.preferredWidth: 220
                Layout.preferredHeight: 220
                visible: source != ""
                smooth: false
                fillMode: Image.PreserveAspectFit
                source: root.qr ? root.qr.qrSource : ""
                cache: false
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("Scan this with the other device. If it cannot "
                           + "scan, copy the text below into it instead.")
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: root.qr && root.qr.qrText.length > 0
                AppTextField {
                    storm: true
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    readOnly: true
                    text: root.qr ? root.qr.qrText : ""
                }
                AppButton {
                    storm: true
                    text: qsTr("Copy")
                    size: "sm"
                    onClicked: {
                        clipboardHelper.text = root.qr.qrText
                        clipboardHelper.selectAll()
                        clipboardHelper.copy()
                        if (typeof app !== "undefined" && typeof app.noteClipboardCopy === "function") app.noteClipboardCopy()
                        clipboardHelper.text = ""
                    }
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state === "waiting_for_code"

            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormText
                text: qsTr("The other device is showing two digits. Type them "
                           + "here.")
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("This proves the two devices are talking to each "
                           + "other and not to something in between. If the "
                           + "digits do not match, stop.")
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                AppTextField {
                    storm: true
                    id: codeField
                    Layout.preferredWidth: 90
                    placeholderText: qsTr("00")
                    Accessible.name: qsTr("Two-digit confirmation code")
                    inputMethodHints: Qt.ImhDigitsOnly
                    validator: IntValidator { bottom: 0; top: 99 }
                    onAccepted: root.qr.submitCheckCode(parseInt(text, 10))
                }
                AppButton {
                    storm: true
                    text: qsTr("Confirm")
                    kind: "primary"
                    size: "sm"
                    enabled: codeField.acceptableInput
                    onClicked: root.qr.submitCheckCode(parseInt(codeField.text, 10))
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state === "code_shown"

            Label {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                text: root.qr && root.qr.checkCode >= 0
                      ? ("" + root.qr.checkCode).padStart(2, "0") : ""
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textDisplay
                font.weight: AppTheme.weightStrong
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("Type these digits on the other device. If it "
                           + "shows something different, stop.")
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state === "waiting_for_auth"

            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormText
                text: qsTr("One more step: confirm the new sign-in on your "
                           + "account page.")
            }
            AppButton {
                storm: true
                Layout.fillWidth: true
                text: qsTr("Open the confirmation page")
                kind: "primary"
                enabled: root.qr && root.qr.verificationUri.length > 0
                onClicked: app.media.openWebUrl(root.qr.verificationUri)
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            visible: root.state === "starting" || root.state === "syncing"
            AppBusyIndicator { implicitWidth: 18; implicitHeight: 18 }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: AppTheme.stormTextMuted
                text: root.state === "syncing"
                      ? qsTr("Sending your keys to the new device…")
                      : qsTr("Starting…")
            }
        }

        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            visible: root.state === "done"
            color: AppTheme.stormText
            text: qsTr("The other device is signed in and verified.")
        }

        Label {
            objectName: "qrLoginError"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            visible: root.qr && root.qr.errorText.length > 0 && !root.errorStale
            text: root.qr ? root.qr.errorText : ""
            color: AppTheme.stormDanger
            font.pixelSize: AppTheme.settingsHintSize
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            Item { Layout.fillWidth: true }
            AppButton {
                storm: true
                text: root.state === "done" || root.state === "idle"
                      || root.state === "failed"
                      ? qsTr("Close") : qsTr("Cancel")
                onClicked: root.close()
            }
        }
    }

    TextEdit {
        id: clipboardHelper
        visible: false
        width: 0
        height: 0
    }
}
