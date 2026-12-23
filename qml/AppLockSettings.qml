import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: section
    objectName: "appLockSettings"
    spacing: AppTheme.settingsRowGap

    readonly property var lock: app.appLock
    property string editorMode: ""
    property string editorError: ""
    property string pendingMode: ""

    function begin(mode) {
        editorMode = mode
        editorError = ""
        pendingMode = ""
        currentField.text = ""
        newField.text = ""
        confirmField.text = ""
        if (mode === "enable")
            newField.forceActiveFocus()
        else
            currentField.forceActiveFocus()
    }
    function end() {
        editorMode = ""
        editorError = ""
        pendingMode = ""
        currentField.text = ""
        newField.text = ""
        confirmField.text = ""
    }
    function errorFor(error) {
        if (error === "wrong")
            return qsTr("That passcode is not correct.")
        if (error === "throttled")
            return qsTr("Too many attempts. Try again in %1 seconds.")
                .arg(section.lock.retryAfterSeconds)
        if (error === "invalid_verifier")
            return qsTr("The saved lock verifier is invalid. Use Forgot "
                        + "passcode on the lock screen to reset Lightning.")
        return error
    }
    function save() {
        editorError = ""
        if (editorMode === "disable") {
            pendingMode = "disable"
            lock.disable(currentField.text)
            return
        }
        if (newField.text !== confirmField.text) {
            editorError = qsTr("The two passcodes do not match.")
            return
        }
        const problem = lock.passcodeProblem(newField.text)
        if (problem.length > 0) {
            editorError = problem
            return
        }
        if (editorMode === "enable") {
            pendingMode = "enable"
            lock.setPasscode(newField.text)
            return
        }
        pendingMode = "change"
        lock.changePasscode(currentField.text, newField.text)
    }

    SettingsSeparator { }
    RowLayout {
        Layout.bottomMargin: AppTheme.settingsHeadingGap
        spacing: AppTheme.spacing8
        SettingsHeading {
            text: qsTr("App lock")
        }
        InfoTip {
            objectName: "appLockHint"
            text: qsTr("A lock hides the window and makes desktop "
                       + "notifications private. It is not disk "
                       + "encryption: anyone who can read your user "
                       + "account's files can read the message store. "
                       + "Forgotten passcodes cannot be recovered; "
                       + "resetting signs out every account on this device "
                       + "after you type the confirmation word.")
                + "\n\n" + qsTr("Lightning asks for your passcode after the chosen "
                                + "idle time and when it starts.")
        }
    }
    SettingsCard {
        separated: false
        ColumnLayout {
            width: parent.width
            spacing: AppTheme.settingsRowGap

            Label {
                objectName: "appLockState"
                Layout.bottomMargin: AppTheme.settingsHeadingGap
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                text: section.lock.enabled
                      ? qsTr("App lock is on.")
                      : qsTr("Require a passcode to view your chats after "
                             + "Lightning is idle or starts.")
            }

            SettingsSwitch {
                objectName: "appLockWhenHiddenCheck"
                text: qsTr("Lock when the window is hidden or minimized")
                checked: section.lock.lockWhenHidden
                onToggled: {
                    section.lock.lockWhenHidden = checked
                    checked = Qt.binding(function() {
                        return section.lock.lockWhenHidden
                    })
                }
            }
            SettingsSwitch {
                objectName: "appLockClearClipboardCheck"
                text: qsTr("Clear clipboard content Lightning copied when locking")
                checked: section.lock.clearClipboard
                onToggled: {
                    section.lock.clearClipboard = checked
                    checked = Qt.binding(function() {
                        return section.lock.clearClipboard
                    })
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: !section.lock.enabled && section.editorMode === ""
                SettingsButton {
                    objectName: "appLockSetButton"
                    kind: "primary"
                    text: qsTr("Set a passcode")
                    onClicked: section.begin("enable")
                }
                Item { Layout.fillWidth: true }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap
                visible: section.lock.enabled && section.editorMode === ""

                SettingsLabel {
                    Layout.topMargin: AppTheme.settingsLabelGap
                    text: qsTr("Lock after")
                }
                SettingsComboBox {
                    id: timeoutCombo
                    objectName: "appLockTimeoutCombo"
                    textRole: "label"
                    valueRole: "value"
                    model: [
                        { label: qsTr("1 minute"), value: 1 },
                        { label: qsTr("5 minutes"), value: 5 },
                        { label: qsTr("15 minutes"), value: 15 },
                        { label: qsTr("30 minutes"), value: 30 },
                        { label: qsTr("1 hour"), value: 60 },
                        { label: qsTr("Never (lock only when asked)"), value: 0 }
                    ]
                    Component.onCompleted: syncToValue(section.lock.timeoutMinutes)
                    Connections {
                        target: section.lock
                        function onStateChanged() {
                            timeoutCombo.syncToValue(section.lock.timeoutMinutes)
                        }
                    }
                    onActivated: section.lock.timeoutMinutes = currentValue
                    Accessible.name: qsTr("Lock after")
                }
                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    SettingsButton {
                        objectName: "appLockNowButton"
                        text: qsTr("Lock now")
                        iconName: "lock"
                        onClicked: section.lock.lockNow()
                    }
                    SettingsButton {
                        objectName: "appLockChangeButton"
                        text: qsTr("Change passcode")
                        onClicked: section.begin("change")
                    }
                    SettingsButton {
                        objectName: "appLockDisableButton"
                        kind: "danger"
                        text: qsTr("Turn off")
                        onClicked: section.begin("disable")
                    }
                    Item { Layout.fillWidth: true }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.settingsRowGap
                visible: section.editorMode !== ""

                Label {
                    objectName: "appLockEditorTitle"
                    Layout.fillWidth: true
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightStrong
                    text: section.editorMode === "enable" ? qsTr("Choose a passcode")
                        : section.editorMode === "change" ? qsTr("Change passcode")
                        : qsTr("Turn off app lock")
                }
                SettingsHint {
                    objectName: "appLockPasscodeWarning"
                    visible: section.editorMode !== "disable"
                    text: qsTr("This is not disk encryption. A forgotten passcode means signing out every account.")
                }
                SettingsTextField {
                    id: currentField
                    objectName: "appLockCurrentField"
                    visible: section.editorMode !== "enable"
                    placeholderText: qsTr("Current passcode")
                    echoMode: TextInput.Password
                    maximumLength: 128
                    inputMethodHints: Qt.ImhSensitiveData
                    onAccepted: section.save()
                    Accessible.name: qsTr("Current passcode")
                }
                SettingsTextField {
                    id: newField
                    objectName: "appLockNewField"
                    visible: section.editorMode !== "disable"
                    placeholderText: qsTr("New passcode (at least 6 characters)")
                    echoMode: TextInput.Password
                    maximumLength: 128
                    inputMethodHints: Qt.ImhSensitiveData
                    onAccepted: section.save()
                    Accessible.name: qsTr("New passcode")
                }
                SettingsTextField {
                    id: confirmField
                    objectName: "appLockConfirmField"
                    visible: section.editorMode !== "disable"
                    placeholderText: qsTr("Repeat the new passcode")
                    echoMode: TextInput.Password
                    maximumLength: 128
                    inputMethodHints: Qt.ImhSensitiveData
                    onAccepted: section.save()
                    Accessible.name: qsTr("Repeat the new passcode")
                }
                SettingsHint {
                    objectName: "appLockEditorError"
                    visible: section.editorError.length > 0
                    text: section.editorError
                    color: AppTheme.stormDanger
                }
                RowLayout {
                    Layout.fillWidth: true
                    spacing: AppTheme.spacing8
                    SettingsButton {
                        objectName: "appLockEditorCancel"
                        kind: "ghost"
                        text: qsTr("Cancel")
                        onClicked: section.end()
                    }
                    SettingsButton {
                        objectName: "appLockEditorSave"
                        kind: section.editorMode === "disable" ? "danger" : "primary"
                        text: section.editorMode === "enable" ? qsTr("Turn on")
                            : section.editorMode === "change" ? qsTr("Change")
                            : qsTr("Turn off")
                        enabled: !section.lock.verifying
                        onClicked: section.save()
                    }
                    Item { Layout.fillWidth: true }
                }
            }

            SettingsHint {
                objectName: "appLockThrottleHint"
                visible: section.lock.retryAfterSeconds > 0
                text: qsTr("Too many attempts. Try again in %1 seconds.")
                    .arg(section.lock.retryAfterSeconds)
                color: AppTheme.stormDanger
            }
            Connections {
                target: section.lock
                function onOperationFinished(op, ok, error) {
                    if (op !== section.pendingMode)
                        return
                    section.pendingMode = ""
                    if (ok)
                        section.end()
                    else
                        section.editorError = section.errorFor(error)
                }
            }
        }
    }
}
