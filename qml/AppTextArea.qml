import QtQuick
import QtQuick.Controls
import MatrixClient

// A text area drawn like AppTextField.
TextArea {
    id: root

    font.pixelSize: AppTheme.textBody
    color: AppTheme.stormText
    placeholderTextColor: AppTheme.placeholderInk
    selectionColor: AppTheme.textSelection
    selectedTextColor: AppTheme.stormText
    leftPadding: AppTheme.buttonPaddingH
    rightPadding: AppTheme.buttonPaddingH
    topPadding: AppTheme.spacing8
    bottomPadding: AppTheme.spacing8
    background: FieldFrame { control: root }
}
