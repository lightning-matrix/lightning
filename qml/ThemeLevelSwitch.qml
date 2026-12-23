import QtQuick
import MatrixClient

ThemeEditorSegments {
    id: root

    property int level: 0
    signal levelRequested(int level)

    objectName: "themeLevelSwitch"
    title: qsTr("Detail level")
    options: [
        { text: qsTr("Simple"), objectName: "themeLevel_0",
          hint: qsTr("A few base colours; everything else follows them") },
        { text: qsTr("Groups"), objectName: "themeLevel_1",
          hint: qsTr("Each group of colours, such as panels or text") },
        { text: qsTr("Elements"), objectName: "themeLevel_2",
          hint: qsTr("Every part of the window on its own") }
    ]
    current: root.level
    onChosen: (index) => root.levelRequested(index)
}
