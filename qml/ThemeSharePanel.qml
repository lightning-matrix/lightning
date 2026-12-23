import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ColumnLayout {
    id: root

    property string mode: "share"

    property string themeName: ""
    property int colourCount: 0
    property int gradientCount: 0
    property int problems: 0
    property string copyNote: ""

    property string importText: ""
    property var preview: null
    property string currentName: ""
    readonly property alias importField: importField

    signal modeRequested(string mode)
    signal copyRequested()
    signal importTextEdited(string text)
    signal importAsNewRequested()
    signal replaceRequested()
    signal clearRequested()

    objectName: "themeSharePanel"
    spacing: AppTheme.spacing8

    ThemeEditorSegments {
        Layout.fillWidth: true
        title: qsTr("Share or import")
        options: [
            { text: qsTr("Share"), objectName: "themeShareMode_share" },
            { text: qsTr("Import"), objectName: "themeShareMode_import" }
        ]
        current: root.mode === "import" ? 1 : 0
        onChosen: (index) => root.modeRequested(index === 1 ? "import" : "share")
    }

    ColumnLayout {
        objectName: "themeShareSection"
        Layout.fillWidth: true
        visible: root.mode === "share"
        spacing: AppTheme.spacing8

        Label {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            text: qsTr("“%1” as a code you can paste to anyone. It holds colours and gradients only, nothing about you or your rooms.")
                  .arg(root.themeName.length > 0 ? root.themeName
                                                 : qsTr("Untitled"))
            color: AppTheme.editorTextSecondary
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        Label {
            objectName: "themeShareSummary"
            Layout.fillWidth: true
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            text: root.problems > 0
                  ? qsTr("%1 · %2 · %n thing(s) in it are hard to read",
                         "custom theme share summary", root.problems)
                    .arg(qsTr("%n colour(s)", "custom theme, edited colours",
                              root.colourCount))
                    .arg(qsTr("%n gradient(s)", "custom theme, gradients",
                              root.gradientCount))
                  : qsTr("%1 · %2 · readable")
                    .arg(qsTr("%n colour(s)", "custom theme, edited colours",
                              root.colourCount))
                    .arg(qsTr("%n gradient(s)", "custom theme, gradients",
                              root.gradientCount))
            color: root.problems > 0 ? AppTheme.editorDanger
                                     : AppTheme.editorTextMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: AppTheme.spacing8
            ThemeEditorButton {
                objectName: "themeShareCopyButton"
                primary: true
                text: qsTr("Copy code")
                onClicked: root.copyRequested()
            }
            Label {
                objectName: "themeShareCopyNote"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: root.copyNote.length > 0
                text: root.copyNote
                color: AppTheme.editorTextSecondary
                font.family: AppTheme.uiFont
                font.pixelSize: AppTheme.textMeta
                elide: Label.ElideRight
            }
        }
    }

    ColumnLayout {
        objectName: "themeImportSection"
        Layout.fillWidth: true
        visible: root.mode === "import"
        spacing: AppTheme.spacing8

        ThemeEditorField {
            id: importField
            objectName: "customThemeImportField"
            Layout.fillWidth: true
            font.family: text.length > 0 ? AppTheme.monoFont : AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
            maximumLength: 24576
            Accessible.name: qsTr("Paste a shared theme")
            placeholderText: qsTr("Paste a shared theme, or drop its file on the editor")
            text: root.importText
            onTextEdited: root.importTextEdited(text)
        }

        Label {
            objectName: "themeImportError"
            Layout.fillWidth: true
            visible: root.preview !== null && root.preview.ok === false
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: root.preview && root.preview.error ? root.preview.error : ""
            color: AppTheme.editorDanger
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }

        Rectangle {
            id: card
            objectName: "themeImportPreview"
            Layout.fillWidth: true
            visible: root.preview !== null && root.preview.ok === true
            implicitHeight: cardRow.implicitHeight + AppTheme.spacing12 * 2
            radius: AppTheme.radiusMd
            color: AppTheme.editorInset
            border.width: 1
            border.color: AppTheme.editorBorder
            readonly property var sw: root.preview && root.preview.swatch
                                      ? root.preview.swatch : ({})

            RowLayout {
                id: cardRow
                anchors.fill: parent
                anchors.margins: AppTheme.spacing12
                spacing: AppTheme.spacing12

                Rectangle {
                    objectName: "themeImportSwatch"
                    Layout.alignment: Qt.AlignTop
                    implicitWidth: 132
                    implicitHeight: 88
                    radius: 4
                    clip: true
                    color: card.sw.background !== undefined ? card.sw.background
                                                            : "transparent"
                    border.width: 1
                    border.color: AppTheme.editorBorderStrong
                    Accessible.role: Accessible.Graphic
                    Accessible.name: qsTr("A small preview of the theme")

                    Rectangle {
                        x: 0; y: 0; width: 14; height: parent.height
                        color: card.sw.rail !== undefined ? card.sw.rail : "transparent"
                        Rectangle {
                            x: 3; y: 6; width: 8; height: 8; radius: 4
                            color: card.sw.accent !== undefined ? card.sw.accent
                                                                : "transparent"
                        }
                    }
                    Rectangle {
                        x: 14; y: 0; width: 38; height: parent.height
                        color: card.sw.sidebar !== undefined ? card.sw.sidebar
                                                             : "transparent"
                        Repeater {
                            model: 4
                            delegate: Rectangle {
                                required property int index
                                x: 5; y: 8 + index * 12
                                width: index === 1 ? 26 : 20
                                height: 4; radius: 2
                                color: card.sw.textPrimary !== undefined
                                       ? card.sw.textPrimary : "transparent"
                                opacity: index === 1 ? 0.9 : 0.5
                            }
                        }
                    }
                    Rectangle {
                        x: 58; y: 8; width: 44; height: 14; radius: 5
                        color: card.sw.otherBubble !== undefined ? card.sw.otherBubble
                                                                 : "transparent"
                        Rectangle {
                            x: 5; y: 5; width: 28; height: 4; radius: 2
                            color: card.sw.textPrimary !== undefined
                                   ? card.sw.textPrimary : "transparent"
                        }
                    }
                    Rectangle {
                        x: 80; y: 28; width: 44; height: 14; radius: 5
                        color: card.sw.ownBubble !== undefined ? card.sw.ownBubble
                                                               : "transparent"
                        Rectangle {
                            x: 5; y: 5; width: 24; height: 4; radius: 2
                            color: card.sw.textPrimary !== undefined
                                   ? card.sw.textPrimary : "transparent"
                            opacity: 0.8
                        }
                    }
                    Rectangle {
                        x: 58; y: parent.height - 22; width: 66; height: 14
                        radius: 5
                        color: card.sw.surface !== undefined ? card.sw.surface
                                                             : "transparent"
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.alignment: Qt.AlignTop
                    spacing: 2
                    Label {
                        objectName: "themeImportName"
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: root.preview && root.preview.name
                              ? root.preview.name : ""
                        color: AppTheme.editorText
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textBody
                        font.weight: AppTheme.weightStrong
                        elide: Label.ElideRight
                    }
                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: qsTr("Based on %1").arg(
                                  root.preview && root.preview.baseName
                                  ? root.preview.baseName : "")
                        color: AppTheme.editorTextSecondary
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                        elide: Label.ElideRight
                    }
                    Label {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        text: root.preview && root.preview.ok
                              ? qsTr("%1 · %2")
                                .arg(qsTr("%n colour(s)", "custom theme, edited colours",
                                          root.preview.colourCount))
                                .arg(qsTr("%n gradient(s)", "custom theme, gradients",
                                          root.preview.gradientCount))
                              : ""
                        color: AppTheme.editorTextSecondary
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                    Label {
                        objectName: "themeImportReadability"
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        readonly property int n: root.preview && root.preview.ok
                                                 ? root.preview.problems : 0
                        text: n > 0
                              ? qsTr("%n thing(s) in it would be hard to read (estimated)",
                                     "custom theme readability", n)
                              : qsTr("Readable (estimated)")
                        color: n > 0 ? AppTheme.editorDanger
                                     : AppTheme.editorTextMuted
                        font.family: AppTheme.uiFont
                        font.pixelSize: AppTheme.textMeta
                    }
                }
            }
        }

        Label {
            Layout.fillWidth: true
            visible: card.visible && root.preview.atLimit === true
            wrapMode: Text.WordWrap
            text: qsTr("You already have the most themes there is room for. Replace the current one, or delete another first.")
            color: AppTheme.editorTextMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }

        Flow {
            Layout.fillWidth: true
            visible: card.visible
            spacing: AppTheme.spacing8
            ThemeEditorButton {
                objectName: "themeImportAsNewButton"
                primary: true
                text: qsTr("Import as new theme")
                enabled: root.preview !== null && root.preview.ok === true
                         && root.preview.atLimit !== true
                onClicked: root.importAsNewRequested()
            }
            ThemeEditorButton {
                objectName: "themeImportReplaceButton"
                danger: true
                text: qsTr("Replace current")
                enabled: root.preview !== null && root.preview.ok === true
                Accessible.description:
                    qsTr("Replace the colours of “%1” with these. Its name stays, and Undo brings the old colours back.")
                        .arg(root.currentName)
                onClicked: root.replaceRequested()
            }
            ThemeEditorButton {
                objectName: "themeImportClearButton"
                text: qsTr("Clear")
                onClicked: root.clearRequested()
            }
        }
        Label {
            Layout.fillWidth: true
            visible: card.visible
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            text: qsTr("Replace keeps the name “%1” and changes only its colours and gradients.")
                  .arg(root.currentName.length > 0 ? root.currentName
                                                   : qsTr("Untitled"))
            color: AppTheme.editorTextMuted
            font.family: AppTheme.uiFont
            font.pixelSize: AppTheme.textMeta
        }
    }
}
