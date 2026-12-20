import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import MatrixClient

Window {
    id: root
    objectName: "archiveViewerWindow"
    visible: false
    width: 900
    height: 640
    minimumWidth: 420
    minimumHeight: 320
    title: qsTr("Offline archive (read-only)")

    property var archiveModel: (typeof app !== "undefined" && app) ? app.archiveModel : null
    property var archiveOpen: (typeof app !== "undefined" && app) ? app.archiveOpen : null
    property string pendingLink: ""
    property string saveAsError: ""

    function coverageText() {
        if (!root.archiveOpen || !root.archiveOpen.opened || !root.archiveModel)
            return qsTr("No archive is open.");
        if (root.archiveModel.rooms.length === 0)
            return qsTr("This archive contains no rooms.");
        const cov = root.archiveModel.roomCoverage(root.archiveModel.currentRoom);
        if (cov.complete === true)
            return qsTr("Coverage: this room's archived history is complete.");
        const reason = cov.gap || cov.reason || cov.network_reason || "";
        if (reason)
            return qsTr("Coverage is partial for this room: %1").arg(reason);
        return qsTr("Coverage for this room is not marked complete in the archive.");
    }

    function firstLink(body) {
        const m = /(https?:\/\/[^\s<>"']+)/.exec(body || "");
        return m ? m[1] : "";
    }

    onClosing: {
        if (root.archiveOpen)
            root.archiveOpen.closeArchive();
    }

    FileChooserDialog {
        inAppHost: root.contentItem
    }

    ArchiveOpenDialog {
        id: openDialog
        inAppHost: root.contentItem
        onAcceptedPath: function(path, passphrase) {
            if (root.archiveOpen)
                root.archiveOpen.openArchive(path, passphrase);
        }
    }

    Dialog {
        id: linkConfirm
        objectName: "archiveLinkConfirm"
        title: qsTr("Open link in your browser?")
        modal: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        anchors.centerIn: parent
        width: Math.min(480, root.width - AppTheme.spacing24 * 2)
        Label {
            anchors.fill: parent
            text: root.pendingLink
            wrapMode: Text.WrapAnywhere
            textFormat: Text.PlainText
            color: AppTheme.textPrimary
        }
        onAccepted: {
            if (root.pendingLink && typeof app !== "undefined" && app && app.media)
                app.media.openWebUrl(root.pendingLink);
            root.pendingLink = "";
        }
        onRejected: root.pendingLink = ""
    }

    Dialog {
        id: saveConfirm
        objectName: "archiveSaveConfirm"
        title: qsTr("Save this room as plain text?")
        modal: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        anchors.centerIn: parent
        width: Math.min(480, root.width - AppTheme.spacing24 * 2)
        Label {
            anchors.fill: parent
            text: qsTr("This writes the decrypted messages of the current room to a plain-text file that anyone who can read it can read in full. It is not encrypted. Continue only to a file you control.")
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            color: AppTheme.textPrimary
        }
        onAccepted: saveDialog.open()
    }

    NativeFileDialog {
        id: saveDialog
        objectName: "archiveSaveDialog"
        inAppHost: root.contentItem
        fileMode: "save"
        title: qsTr("Save archive room as text")
        currentFolder: (typeof app !== "undefined" && app)
                       ? app.defaultFileDialogFolder() : ""
        currentName: "archive-room.txt"
        nameFilters: [qsTr("Text (*.txt)"), qsTr("All files (*)")]
        onAccepted: {
            root.saveAsError = (typeof app !== "undefined" && app)
                    ? app.exportArchiveRoomText(selectedFile, true) : ""
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: AppTheme.spacing16
        spacing: AppTheme.spacing12

        Label {
            objectName: "archiveOfflineBanner"
            Layout.fillWidth: true
            visible: root.archiveOpen && root.archiveOpen.opened
            text: qsTr("Read-only offline archive — nothing here is sent or synced, and no account is needed.")
            wrapMode: Text.Wrap
            color: AppTheme.textSecondary
            font.pixelSize: AppTheme.textBody
        }

        Label {
            objectName: "archiveCoverageBanner"
            Layout.fillWidth: true
            text: root.coverageText()
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: AppTheme.textSecondary
            font.pixelSize: AppTheme.textBody
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing12

            AppComboBox {
                id: roomSelector
                objectName: "archiveRoomSelector"
                Layout.minimumWidth: 200
                textRole: "name"
                valueRole: "ordinal"
                model: root.archiveModel ? root.archiveModel.rooms : []
                enabled: root.archiveOpen && root.archiveOpen.opened
                contentItem: Label {
                    text: roomSelector.displayText
                    textFormat: Text.PlainText
                    font: roomSelector.font
                    color: roomSelector.enabled ? AppTheme.textPrimary
                                                : AppTheme.textDisabled
                    verticalAlignment: Text.AlignVCenter
                    elide: Label.ElideRight
                    leftPadding: AppTheme.buttonPaddingH
                    rightPadding: AppTheme.buttonPaddingH
                }
                onActivated: {
                    if (root.archiveModel)
                        root.archiveModel.selectRoom(currentValue);
                }
            }

            TextField {
                id: findField
                objectName: "archiveFindField"
                Layout.fillWidth: true
                placeholderText: qsTr("Find in archive")
                enabled: root.archiveOpen && root.archiveOpen.opened
                onTextEdited: {
                    if (!root.archiveModel)
                        return;
                    if (text.trim() === "")
                        root.archiveModel.clearSearch();
                    else
                        root.archiveModel.search(text);
                }
                onEnabledChanged: if (!enabled) text = ""
            }

            Button {
                objectName: "archiveOpenButton"
                text: qsTr("Open archive…")
                onClicked: openDialog.open()
            }

            Button {
                objectName: "archiveSaveAsButton"
                text: qsTr("Save room as text…")
                visible: root.archiveOpen && root.archiveOpen.opened
                onClicked: saveConfirm.open()
            }

            Button {
                objectName: "archiveCloseButton"
                text: qsTr("Close archive")
                visible: root.archiveOpen && root.archiveOpen.opened
                onClicked: {
                    if (root.archiveOpen)
                        root.archiveOpen.closeArchive();
                    root.hide();
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing12
            visible: root.archiveOpen && root.archiveOpen.busy

            BusyIndicator {
                running: visible
            }
            Label {
                text: qsTr("Opening archive…")
                color: AppTheme.textSecondary
            }
            Button {
                objectName: "archiveCancelOpenButton"
                text: qsTr("Cancel")
                onClicked: {
                    if (root.archiveOpen)
                        root.archiveOpen.cancelOpen();
                }
            }
        }

        Label {
            objectName: "archiveErrorLabel"
            Layout.fillWidth: true
            visible: root.archiveOpen && root.archiveOpen.error !== ""
            text: root.archiveOpen ? root.archiveOpen.error : ""
            wrapMode: Text.Wrap
            color: AppTheme.textPrimary
        }

        Label {
            objectName: "archiveSaveAsError"
            Layout.fillWidth: true
            visible: root.saveAsError !== ""
            text: root.saveAsError
            wrapMode: Text.Wrap
            color: AppTheme.textPrimary
        }

        ListView {
            id: messageList
            objectName: "archiveMessageList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: root.archiveModel
            boundsBehavior: Flickable.StopAtBounds
            onMovementEnded: {
                if (atYEnd)
                    root.archiveModel.fetchNextPage();
            }

            delegate: ColumnLayout {
                id: delegateCol
                width: messageList.width
                spacing: AppTheme.spacing4

                property bool mediaShown: false
                property string mediaUrl: ""

                Label {
                    objectName: "archiveAuthor"
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: (displayName && displayName.length > 0 ? displayName : sender)
                    color: AppTheme.textSecondary
                    font.pixelSize: AppTheme.textBody
                    font.weight: AppTheme.weightStrong
                }

                Label {
                    objectName: "archiveBody"
                    Layout.fillWidth: true
                    visible: !redacted
                    text: body
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: AppTheme.textPrimary
                    font.pixelSize: AppTheme.textBody
                }

                Label {
                    visible: redacted
                    text: qsTr("(redacted)")
                    color: AppTheme.textSecondary
                    font.pixelSize: AppTheme.textBody
                }
                Label {
                    visible: undecryptable
                    text: qsTr("Unable to decrypt this message in the archive.")
                    color: AppTheme.textSecondary
                    font.pixelSize: AppTheme.textBody
                }

                Button {
                    objectName: "archiveMediaButton"
                    visible: hasMedia && !delegateCol.mediaShown
                    text: qsTr("Show included media")
                    onClicked: {
                        delegateCol.mediaUrl = root.archiveModel.mediaDataUri(mediaOrdinal);
                        delegateCol.mediaShown = true;
                    }
                }

                Image {
                    id: mediaImage
                    objectName: "archiveMediaImage"
                    Layout.fillWidth: true
                    Layout.maximumHeight: 360
                    visible: delegateCol.mediaShown && delegateCol.mediaUrl.length > 0 && status !== Image.Error
                    source: delegateCol.mediaShown ? delegateCol.mediaUrl : ""
                    fillMode: Image.PreserveAspectFit
                    smooth: true
                }

                Label {
                    objectName: "archiveMediaUnsupported"
                    visible: delegateCol.mediaShown && (delegateCol.mediaUrl.length === 0 || mediaImage.status === Image.Error)
                    text: qsTr("Included media cannot be displayed here.")
                    color: AppTheme.textSecondary
                }

                Label {
                    objectName: "archiveMediaMissing"
                    visible: !hasMedia && mediaOrdinal >= 0
                    text: qsTr("Media is not included in this archive.")
                    color: AppTheme.textSecondary
                }

                Button {
                    objectName: "archiveLinkButton"
                    visible: root.firstLink(body).length > 0 && !redacted
                    text: qsTr("Open link…")
                    onClicked: {
                        root.pendingLink = root.firstLink(body);
                        linkConfirm.open();
                    }
                }

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 1
                    color: AppTheme.border
                }
            }
        }

        Label {
            objectName: "archiveEmptyState"
            Layout.fillWidth: true
            visible: root.archiveOpen && root.archiveOpen.opened
                    && root.archiveModel && root.archiveModel.rooms.length > 0
                    && messageList.count === 0
            text: root.archiveModel && root.archiveModel.searching
                  ? qsTr("No archived messages match the find text.")
                  : qsTr("No messages in this room.")
            color: AppTheme.textSecondary
        }

        Label {
            Layout.fillWidth: true
            visible: !root.archiveOpen || !root.archiveOpen.opened
            text: qsTr("Open an encrypted archive to read it offline. No account or network is used.")
            wrapMode: Text.Wrap
            color: AppTheme.textSecondary
        }
    }

    Connections {
        target: root.archiveOpen
        function onChanged() {
            if (root.archiveOpen && !root.archiveOpen.opened)
                findField.text = "";
        }
    }
    Connections {
        target: root.archiveModel
        function onCurrentRoomChanged() {
            const rooms = root.archiveModel.rooms;
            for (let i = 0; i < rooms.length; i++) {
                if (rooms[i].ordinal === root.archiveModel.currentRoom) {
                    roomSelector.currentIndex = i;
                    break;
                }
            }
        }
    }
}
