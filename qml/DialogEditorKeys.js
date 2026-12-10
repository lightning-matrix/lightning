.pragma library
.import QtQuick as Quick

function ownsKey(editor, event, action) {
    if (!editor || !editor.activeFocus)
        return false
    if (editor.inputMethodComposing || (event.modifiers & Qt.GroupSwitchModifier))
        return true
    if ((event.modifiers & (Qt.ControlModifier | Qt.AltModifier))
            === (Qt.ControlModifier | Qt.AltModifier)
            && event.text.length > 0 && event.text.charCodeAt(0) >= 32)
        return true
    // Wayland treats Ctrl+K as DeleteEndOfLine; the visible picker's navigation wins.
    const navigation = action === "dialog.previousItem" || action === "dialog.nextItem"
    return event.key === Qt.Key_Backspace || event.key === Qt.Key_Delete
        || event.matches(Quick.StandardKey.DeleteStartOfWord)
        || event.matches(Quick.StandardKey.DeleteEndOfWord)
        || (!navigation && event.matches(Quick.StandardKey.DeleteEndOfLine))
        || event.matches(Quick.StandardKey.Paste)
        || event.matches(Quick.StandardKey.Undo)
        || event.matches(Quick.StandardKey.Redo)
        || event.matches(Quick.StandardKey.SelectAll)
        || (editor.selectedText.length > 0
            && (event.matches(Quick.StandardKey.Copy) || event.matches(Quick.StandardKey.Cut)))
}

function ownsSubmitKey(editor, event) {
    if (!editor || !editor.activeFocus)
        return false
    switch (event.key) {
    case Qt.Key_Left:
    case Qt.Key_Right:
    case Qt.Key_Up:
    case Qt.Key_Down:
    case Qt.Key_Home:
    case Qt.Key_End:
    case Qt.Key_Tab:
    case Qt.Key_Backtab:
        return true
    }
    return false
}
