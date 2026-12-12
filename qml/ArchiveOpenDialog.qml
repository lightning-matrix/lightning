import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

Dialog {
    id: root
    objectName: "archiveOpenDialog"
    title: qsTr("Open offline archive")
    modal: true
    standardButtons: Dialog.NoButton
    anchors.centerIn: parent
    width: Math.min(520, (parent ? parent.width : 520) - AppTheme.spacing24 * 2)
    padding: AppTheme.spacing16

    signal acceptedPath(string path, string passphrase)

    property var archiveOpen: (typeof app !== "undefined" && app) ? app.archiveOpen : null

    function clearPassphrase() {
        passphraseField.text = "";
    }

    function decodePath(raw) {
        if (raw.indexOf("file://") !== 0)
            return raw;
        const local = raw.substring(7);
        try {
            return decodeURIComponent(local);
        } catch (e) {
            return local;
        }
    }

    function submit() {
        if (pathField.text.trim() !== "")
            root.accept();
    }

    footer: RowLayout {
        spacing: AppTheme.spacing8

        Item { Layout.fillWidth: true }

        Button {
            objectName: "archiveOpenCancelButton"
            text: qsTr("Cancel")
            onClicked: root.reject()
        }

        Button {
            objectName: "archiveOpenConfirmButton"
            text: qsTr("Open")
            enabled: pathField.text.trim() !== ""
            onClicked: root.submit()
        }
    }

    onOpened: {
        pathField.text = "";
        clearPassphrase();
        pathField.forceActiveFocus();
    }
    onClosed: clearPassphrase()
    onAccepted: {
        const local = decodePath(pathField.text.trim());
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
                Keys.onReturnPressed: root.submit()
                Keys.onEnterPressed: root.submit()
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
                Keys.onReturnPressed: root.submit()
                Keys.onEnterPressed: root.submit()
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
        objectName: "archiveFileDialog"
        purpose: "archive"
        fileMode: "open"
        nameFilters: [ qsTr("Encrypted archive (*.age)"), qsTr("All files (*)") ]
        title: qsTr("Choose an encrypted archive")
        currentFolder: (typeof app !== "undefined" && app)
                       ? app.defaultFileDialogFolder() : ""
        onAccepted: pathField.text = root.decodePath(selectedFile.toString())
    }
}
