import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

AppDialog {
    id: root
    objectName: "storeUnlockDialog"
    parent: Overlay.overlay
    width: Math.min(520, parent ? parent.width - AppTheme.spacing24 * 2 : 520)
    height: Math.min(implicitHeight,
                     parent ? parent.height - AppTheme.spacing24 * 2
                            : implicitHeight)
    title: root.mode === "enroll" ? qsTr("Set a storage passphrase")
           : root.mode === "change" ? qsTr("Change storage passphrase")
                                    : qsTr("Unlock local storage")

    property string mode: "unlock"
    property var storeUnlock: (typeof app !== "undefined" && app && app.storeUnlock)
                              ? app.storeUnlock : null

    readonly property bool busy: storeUnlock !== null && storeUnlock.busy
    readonly property string problem: storeUnlock === null ? "unavailable"
        : (root.mode === "unlock"
           ? (currentField.text.length === 0 ? "empty" : "")
           : storeUnlock.localProblem(newField.text, confirmField.text))
    readonly property bool canSubmit: storeUnlock !== null && storeUnlock.available
                                      && !busy && problem.length === 0
                                      && (root.mode !== "change"
                                          || currentField.text.length > 0)

    function wipe() {
        currentField.text = ""
        newField.text = ""
        confirmField.text = ""
    }

    function openFor(nextMode) {
        mode = nextMode
        wipe()
        if (storeUnlock)
            storeUnlock.clearResult()
        open()
        if (mode === "enroll")
            newField.forceActiveFocus()
        else
            currentField.forceActiveFocus()
    }

    function submit() {
        if (!canSubmit)
            return
        if (mode === "enroll")
            storeUnlock.enroll(newField.text, confirmField.text)
        else if (mode === "change")
            storeUnlock.changePassphrase(currentField.text, newField.text,
                                         confirmField.text)
        else
            storeUnlock.unlock(currentField.text)
        wipe()
    }

    onClosed: {
        wipe()
        if (storeUnlock && storeUnlock.busy)
            storeUnlock.cancel()
    }

    Connections {
        target: root.storeUnlock
        ignoreUnknownSignals: true
        function onFinished(ok, finishedMode) {
            root.wipe()
            if (ok)
                root.close()
        }
    }

    Connections {
        target: (typeof app !== "undefined" && app && app.accounts)
                ? app.accounts : null
        ignoreUnknownSignals: true
        function onActiveUserIdChanged() {
            root.wipe()
            if (root.visible)
                root.close()
        }
    }

    contentItem: ScrollView {
        id: scroller
        objectName: "storeUnlockScroller"
        contentWidth: availableWidth
        implicitHeight: bodyColumn.implicitHeight
        clip: true

        ColumnLayout {
            id: bodyColumn
            width: scroller.availableWidth
            spacing: AppTheme.spacing12

            Label {
                objectName: "storeUnlockWarning"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                lineHeight: AppTheme.lineHeightCompact
                lineHeightMode: Text.ProportionalHeight
                color: AppTheme.stormText
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("If you forget this passphrase, the local data it "
                           + "protects may become unreadable. Lightning "
                           + "cannot recover it for you.")
                Accessible.name: text
            }
            Label {
                objectName: "storeUnlockKeyringRecommendation"
                Layout.fillWidth: true
                visible: root.mode === "enroll"
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                lineHeight: AppTheme.lineHeightCompact
                lineHeightMode: Text.ProportionalHeight
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("When your system offers a secure credential "
                           + "store (keyring), using it is the recommended "
                           + "option. This passphrase route is for systems "
                           + "without one.")
            }

            AppTextField {
                id: currentField
                objectName: "storeUnlockCurrentField"
                storm: true
                Layout.fillWidth: true
                visible: root.mode !== "enroll"
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                placeholderText: root.mode === "change"
                                 ? qsTr("Current passphrase")
                                 : qsTr("Passphrase")
                Accessible.name: root.mode === "change"
                                 ? qsTr("Current passphrase")
                                 : qsTr("Passphrase")
                enabled: !root.busy
                onAccepted: root.submit()
            }
            AppTextField {
                id: newField
                objectName: "storeUnlockNewField"
                storm: true
                Layout.fillWidth: true
                visible: root.mode !== "unlock"
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                placeholderText: root.mode === "change"
                                 ? qsTr("New passphrase")
                                 : qsTr("Passphrase")
                Accessible.name: root.mode === "change"
                                 ? qsTr("New passphrase")
                                 : qsTr("Passphrase")
                enabled: !root.busy
                onAccepted: root.submit()
            }
            AppTextField {
                id: confirmField
                objectName: "storeUnlockConfirmField"
                storm: true
                Layout.fillWidth: true
                visible: root.mode !== "unlock"
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                placeholderText: qsTr("Confirm the passphrase")
                Accessible.name: qsTr("Confirm the passphrase")
                enabled: !root.busy
                onAccepted: root.submit()
            }

            Label {
                objectName: "storeUnlockProblem"
                Layout.fillWidth: true
                visible: !root.busy && root.problem.length > 0
                         && root.problem !== "empty"
                         && (currentField.text.length > 0
                             || newField.text.length > 0
                             || confirmField.text.length > 0)
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
                text: root.problem === "mismatch"
                      ? qsTr("The passphrases do not match.")
                      : root.problem === "too_short"
                        ? qsTr("Use at least %1 characters.")
                              .arg(root.storeUnlock
                                   ? root.storeUnlock.minimumLength : 8)
                        : root.problem === "too_weak"
                          ? qsTr("This passphrase is too weak. Use at least 12 "
                                 + "characters, or 10 that mix upper and lower "
                                 + "case, digits or symbols.")
                          : qsTr("The passphrase cannot be used.")
                Accessible.name: text
            }
            Label {
                objectName: "storeUnlockUnavailable"
                Layout.fillWidth: true
                visible: root.storeUnlock === null || !root.storeUnlock.available
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormDanger
                font.pixelSize: AppTheme.settingsHintSize
                text: qsTr("Passphrase storage is not available here. Your "
                           + "system credential store is unchanged.")
                Accessible.name: text
            }

            ColumnLayout {
                objectName: "storeUnlockBusyPanel"
                Layout.fillWidth: true
                visible: root.busy
                spacing: AppTheme.spacing4
                AppProgressBar {
                    objectName: "storeUnlockProgress"
                    Layout.fillWidth: true
                    indeterminate: true
                }
                Label {
                    objectName: "storeUnlockBusyLabel"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    color: AppTheme.stormTextMuted
                    font.pixelSize: AppTheme.settingsHintSize
                    text: qsTr("Working… this can take a moment.")
                }
            }

            Label {
                objectName: "storeUnlockResult"
                Layout.fillWidth: true
                visible: text.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.storeUnlock && root.storeUnlock.resultOk
                       ? AppTheme.stormSuccess : AppTheme.stormDanger
                font.pixelSize: AppTheme.textBody
                text: root.storeUnlock ? root.storeUnlock.resultMessage : ""
                Accessible.name: text
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                Item { Layout.fillWidth: true }
                AppButton {
                    objectName: "storeUnlockCancelButton"
                    storm: true
                    text: root.busy ? qsTr("Cancel") : qsTr("Close")
                    Accessible.name: root.busy
                        ? qsTr("Cancel the running passphrase operation")
                        : qsTr("Close")
                    onClicked: {
                        if (root.busy && root.storeUnlock)
                            root.storeUnlock.cancel()
                        root.wipe()
                        root.close()
                    }
                }
                AppButton {
                    objectName: "storeUnlockSubmitButton"
                    storm: true
                    kind: "primary"
                    text: root.mode === "enroll" ? qsTr("Set passphrase")
                          : root.mode === "change" ? qsTr("Change passphrase")
                                                   : qsTr("Unlock")
                    Accessible.name: text
                    enabled: root.canSubmit
                    onClicked: root.submit()
                }
            }
        }
    }
}
