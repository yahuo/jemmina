import QtQuick
import QtQuick.Controls

// A text field in the look of Omarchy's own apps (after Folio's PlainField):
// a flat box in the window's corners, edged with the accent while it has the
// keyboard, with its hint inside it rather than floating up as a label.
TextField {
    id: field

    // The value was turned down: the edge says so until it is changed.
    property bool refused: false

    selectionColor: theme.accent
    selectedTextColor: theme.accentForeground
    // Material floats its own placeholder onto the edge; the hint below
    // takes its place.
    placeholderTextColor: "transparent"
    leftPadding: 12
    rightPadding: 12
    topPadding: 9
    bottomPadding: 9

    background: Rectangle {
        implicitWidth: 200
        implicitHeight: 38
        color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.04)
        border.width: 1
        border.color: field.refused ? theme.colors.red : field.activeFocus ? theme.accent : theme.colors.selection
        radius: Math.min(4, theme.radius)
    }

    Label {
        x: field.leftPadding
        width: field.width - field.leftPadding - field.rightPadding
        anchors.verticalCenter: parent.verticalCenter
        visible: field.length === 0 && field.preeditText.length === 0
        text: field.placeholderText
        color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.45)
        font: field.font
        elide: Text.ElideRight
        horizontalAlignment: Text.AlignLeft
    }
}
