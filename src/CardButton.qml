import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// A dialog's button. The one that answers yes is filled with the accent.
// Both the fill and the caption are drawn here: Material's own caption can't
// be read on every accent, and its fill is a shader effect that a window
// drawn without a GPU loses.
Button {
    id: button

    property bool primary: false

    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()

    contentItem: Label {
        text: button.text
        font: button.font
        color: button.primary ? theme.accentForeground : theme.foreground
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
    }

    background: Rectangle {
        implicitWidth: 88
        implicitHeight: 36
        radius: theme.radius
        color: button.primary ? theme.accent
             : button.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.08) : "transparent"
        opacity: button.down ? 0.8 : 1
        // The keyboard's place among the buttons is a brighter edge.
        border.width: button.visualFocus ? 2 : button.primary ? 0 : 1
        border.color: button.visualFocus ? theme.foreground : theme.colors.selection
    }
}
