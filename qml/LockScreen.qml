import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Item {
    id: root
    objectName: "lockScreen"
    visible: app.appLock.locked
    enabled: visible
    anchors.fill: parent
    z: 10000
    focus: visible

    readonly property bool groupLive: !!(app.groupCall && app.groupCall.active)
    readonly property bool oneToOneLive: !!app.calls
        && (app.calls.state === CallController.Active
            || app.calls.state === CallController.Connecting)
    readonly property bool callLive: groupLive || oneToOneLive
    readonly property bool incomingRinging: !!app.calls
        && (app.calls.ringing === true || app.calls.rtcRing === true)
    readonly property bool muted: groupLive
        ? app.groupCall.microphoneMuted : app.calls.microphoneMuted

    property bool forgotMode: false
    property string errorText: ""
    readonly property string confirmWord: qsTr("SIGN OUT")

    function resetPage() {
        forgotMode = false
        errorText = ""
        passcodeField.text = ""
        resetConfirmField.text = ""
        passcodeField.forceActiveFocus()
    }
    function tryUnlock() {
        if (app.appLock.verifying)
            return
        errorText = ""
        app.appLock.unlock(passcodeField.text)
    }
    function errorMessage() {
        if (app.appLock.lastError === "throttled")
            return qsTr("Too many attempts. Try again in %1 seconds.")
                .arg(app.appLock.retryAfterSeconds)
        if (app.appLock.lastError === "invalid_verifier")
            return qsTr("The saved lock verifier is invalid. Use Forgot "
                        + "passcode to reset Lightning.")
        return errorText
    }
    function toggleMute() {
        if (groupLive)
            app.groupCall.toggleMicrophoneMuted()
        else if (app.calls)
            app.calls.toggleMicrophoneMuted()
    }
    function leaveCall() {
        if (groupLive)
            app.groupCall.leave()
        else if (app.calls)
            app.calls.hangup()
    }

    onVisibleChanged: {
        if (visible)
            Qt.callLater(resetPage)
    }
    // Keys that reach the page itself are meant for its field.
    onActiveFocusChanged: {
        if (activeFocus && visible)
            (forgotMode ? resetConfirmField : passcodeField).forceActiveFocus()
    }
    Component.onCompleted: {
        if (visible)
            Qt.callLater(resetPage)
    }
    Connections {
        target: app.appLock
        function onLockedChanged() {
            if (app.appLock.locked)
                root.resetPage()
        }
        function onOperationFinished(op, ok, error) {
            if (op !== "unlock")
                return
            passcodeField.text = ""
            if (ok) {
                root.errorText = ""
            } else if (error === "throttled") {
                root.errorText = ""
            } else if (error === "invalid_verifier") {
                root.errorText = qsTr("The saved lock verifier is invalid. "
                                      + "Use Forgot passcode to reset Lightning.")
            } else {
                root.errorText = qsTr("That passcode is not correct.")
            }
            passcodeField.forceActiveFocus()
        }
    }

    Rectangle {
        anchors.fill: parent
        color: AppTheme.stormCanvas
        // A lock is a screen cover, not a page: no click or key may reach the
        // window below it.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            onWheel: (wheel) => wheel.accepted = true
        }
    }

    Flickable {
        id: lockFlick
        objectName: "lockFlick"
        anchors.fill: parent
        contentWidth: width
        contentHeight: lockColumn.y + lockColumn.implicitHeight + AppTheme.spacing16
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: AppScrollBar {
            policy: lockFlick.contentHeight > lockFlick.height
                    ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
        }

        ColumnLayout {
            id: lockColumn
            x: Math.round((lockFlick.width - width) / 2)
            y: Math.max(AppTheme.spacing16,
                        Math.round((lockFlick.height - implicitHeight) / 2))
            width: Math.min(440, lockFlick.width - AppTheme.spacing16 * 2)
            spacing: AppTheme.spacing12

            Rectangle {
                Layout.alignment: Qt.AlignHCenter
                width: 56
                height: 56
                radius: AppTheme.radiusLg
                color: AppTheme.stormPanel
                border.color: AppTheme.stormBorder
                Icon {
                    anchors.centerIn: parent
                    name: root.forgotMode ? "lock_open" : "lock"
                    size: 28
                    color: AppTheme.bolt
                }
            }
            Label {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Lightning")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.settingsTitleSize
                font.weight: AppTheme.weightStrong
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: !root.forgotMode

                Label {
                    objectName: "lockTitle"
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Lightning is locked")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.settingsHeadingSize
                    font.weight: AppTheme.weightStrong
                }
                Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    text: qsTr("Enter your passcode to view your chats.")
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textBody
                }
                AppTextField {
                    id: passcodeField
                    objectName: "lockPasscodeField"
                    Layout.fillWidth: true
                    Layout.topMargin: AppTheme.spacing4
                    storm: true
                    horizontalAlignment: TextInput.AlignHCenter
                    echoMode: TextInput.Password
                    passwordCharacter: "●"
                    inputMethodHints: Qt.ImhSensitiveData
                    maximumLength: 128
                    focus: root.visible && !root.forgotMode
                    onAccepted: root.tryUnlock()
                    onTextChanged: root.errorText = ""
                    Keys.onEscapePressed: (event) => {
                        text = ""
                        event.accepted = true
                    }
                    Accessible.name: qsTr("Passcode")
                }
                Label {
                    objectName: "lockError"
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    visible: root.errorMessage().length > 0
                    text: root.errorMessage()
                    color: AppTheme.stormDanger
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.WordWrap
                }
                AppButton {
                    objectName: "lockUnlockButton"
                    Layout.fillWidth: true
                    storm: true
                    kind: "primary"
                    iconName: "lock_open"
                    text: qsTr("Unlock")
                    busy: app.appLock.verifying
                    enabled: passcodeField.text.length > 0 && !app.appLock.verifying
                    onClicked: root.tryUnlock()
                }
                AppButton {
                    objectName: "lockForgotButton"
                    Layout.alignment: Qt.AlignHCenter
                    storm: true
                    kind: "ghost"
                    text: qsTr("Forgot passcode?")
                    onClicked: {
                        root.errorText = ""
                        root.forgotMode = true
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: AppTheme.spacing8
                visible: root.forgotMode

                Label {
                    objectName: "lockForgotTitle"
                    Layout.fillWidth: true
                    text: qsTr("Forgot passcode?")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.settingsHeadingSize
                    font.weight: AppTheme.weightStrong
                }
                Label {
                    objectName: "lockForgotWarning"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    text: qsTr("Lightning cannot recover a forgotten passcode. "
                               + "This device has %1 accounts. Resetting signs "
                               + "them out and removes their local message "
                               + "history, encryption keys and saved sign-ins "
                               + "from this device. Your accounts and Secure "
                               + "Backup on the server are not deleted.")
                        .arg(app.appLock.accountCount)
                    color: AppTheme.stormTextSecondary
                    font.pixelSize: AppTheme.textBody
                    lineHeight: AppTheme.lineHeightCompact
                    lineHeightMode: Text.ProportionalHeight
                }
                AppTextField {
                    id: resetConfirmField
                    objectName: "lockResetConfirmField"
                    storm: true
                    Layout.fillWidth: true
                    placeholderText: qsTr("Type %1 to confirm").arg(root.confirmWord)
                    maximumLength: 32
                    onTextChanged: root.errorText = ""
                    Accessible.name: qsTr("Type the confirmation word")
                }
                Label {
                    objectName: "lockResetProgress"
                    Layout.fillWidth: true
                    visible: app.appLock.resetInProgress
                    text: qsTr("Signing out accounts…")
                    color: AppTheme.stormText
                    font.pixelSize: AppTheme.textBody
                }
                Label {
                    objectName: "lockResetError"
                    Layout.fillWidth: true
                    visible: app.appLock.resetError.length > 0
                    text: app.appLock.resetError
                    color: AppTheme.stormDanger
                    font.pixelSize: AppTheme.textMeta
                    wrapMode: Text.WordWrap
                }
                AppButton {
                    objectName: "lockResetButton"
                    Layout.fillWidth: true
                    storm: true
                    kind: "danger"
                    iconName: "logout"
                    text: qsTr("Reset Lightning")
                    enabled: resetConfirmField.text === root.confirmWord
                             && !app.appLock.resetInProgress
                    onClicked: app.appLock.resetForForgottenPasscode(
                                   resetConfirmField.text)
                }
                AppButton {
                    objectName: "lockCancelForgotButton"
                    Layout.alignment: Qt.AlignHCenter
                    storm: true
                    kind: "ghost"
                    text: qsTr("Cancel")
                    enabled: !app.appLock.resetInProgress
                    onClicked: root.resetPage()
                }
            }

            Rectangle {
                objectName: "lockCallCard"
                Layout.fillWidth: true
                Layout.topMargin: AppTheme.spacing8
                visible: root.callLive
                implicitHeight: callColumn.implicitHeight + AppTheme.spacing12 * 2
                radius: AppTheme.radiusMd
                color: AppTheme.stormPanel
                border.color: AppTheme.stormBorder
                ColumnLayout {
                    id: callColumn
                    anchors.fill: parent
                    anchors.margins: AppTheme.spacing12
                    spacing: AppTheme.spacing8
                    Label {
                        Layout.fillWidth: true
                        text: qsTr("Call in progress")
                        color: AppTheme.stormText
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightStrong
                    }
                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        text: qsTr("Audio and video keep running while Lightning "
                                   + "is locked.")
                        color: AppTheme.stormTextSecondary
                        font.pixelSize: AppTheme.textMeta
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: AppTheme.spacing8
                        AppButton {
                            objectName: "lockCallMuteButton"
                            Layout.fillWidth: true
                            storm: true
                            iconName: root.muted ? "mic_off" : "mic"
                            text: root.muted ? qsTr("Unmute") : qsTr("Mute")
                            onClicked: root.toggleMute()
                        }
                        AppButton {
                            objectName: "lockCallLeaveButton"
                            Layout.fillWidth: true
                            storm: true
                            kind: "danger"
                            iconName: "call_end"
                            text: qsTr("Leave call")
                            onClicked: root.leaveCall()
                        }
                    }
                }
            }

            Label {
                objectName: "lockIncomingCallHint"
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                visible: root.incomingRinging
                text: qsTr("Unlock to answer")
                color: AppTheme.stormText
                font.pixelSize: AppTheme.textBody
                font.weight: AppTheme.weightStrong
            }
            Label {
                Layout.fillWidth: true
                Layout.topMargin: AppTheme.spacing8
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                text: qsTr("A lock hides the window. It does not encrypt the "
                           + "message store or the files on disk.")
                color: AppTheme.stormTextMuted
                font.pixelSize: AppTheme.textMeta
            }
        }
    }

    Keys.onPressed: (event) => {
        // Nothing behind the cover may receive a stray key.
        if (event.key !== Qt.Key_Escape)
            event.accepted = true
    }
}
