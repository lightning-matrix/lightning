import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "archiveOpenDialog"
    title: qsTr("Open offline archive")
    modal: true
    standardButtons: Dialog.Ok | Dialog.Cancel
    anchors.centerIn: parent
    width: Math.min(520, (parent ? parent.width : 520) - AppTheme.spacing24 * 2)
    padding: AppTheme.spacing16

    signal acceptedPath(string path, string passphrase)

    property var archiveOpen: (typeof app !== "undefined" && app) ? app.archiveOpen : null

    function clearPassphrase() {
        passphraseField.text = "";
    }

    onOpened: {
        pathField.text = "";
        clearPassphrase();
        pathField.forceActiveFocus();
    }
    onClosed: clearPassphrase()
    onAccepted: {
        const raw = pathField.text.trim();
        const local = raw.indexOf("file://") === 0 ? decodeURIComponent(raw.substring(7)) : raw;
        const passphrase = passphraseField.text;
        clearPassphrase();
        if (local.length > 0)
            root.acceptedPath(local, passphrase);
    }

    contentItem: ColumnLayout {
        spacing: AppTheme.spacing12

        Label {
            Layout.fillWidth: true
            text: qsTr("Choose an encrypted Lightning archive. It opens offline into a temporary encrypted index; nothing is sent to a server.")
            wrapMode: Text.Wrap
            color: AppTheme.textSecondary
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing12

            TextField {
                id: pathField
                objectName: "archivePathField"
                Layout.fillWidth: true
                placeholderText: qsTr("Archive file path")
                selectByMouse: true
            }

            Button {
                objectName: "archiveBrowseButton"
                text: qsTr("Choose…")
                onClicked: fileDialog.open()
            }
        }

        TextField {
            id: passphraseField
            objectName: "archivePassphraseField"
            Layout.fillWidth: true
            placeholderText: qsTr("Archive passphrase")
            echoMode: TextInput.Password
            selectByMouse: true
                Keys.onReturnPressed: root.accept()
                Keys.onEnterPressed: root.accept()
        }

        Label {
            objectName: "archiveOpenError"
            Layout.fillWidth: true
            visible: root.archiveOpen && root.archiveOpen.error !== ""
            text: root.archiveOpen ? root.archiveOpen.error : ""
            wrapMode: Text.Wrap
            color: AppTheme.textPrimary
        }
    }

    NativeFileDialog {
        id: fileDialog
        purpose: "archive"
        currentFolder: typeof app !== "undefined" && app ? app.defaultFileDialogFolder() : ""
        fileMode: "open"
        title: qsTr("Choose an encrypted archive")
        nameFilters: [ qsTr("Encrypted archive (*.age)"), qsTr("All files (*)") ]
        onAccepted: {
            const url = selectedFile.toString();
            pathField.text = url.indexOf("file://") === 0
                ? decodeURIComponent(url.substring(7)) : url;
        }
    }
}
