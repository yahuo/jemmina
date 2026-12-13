import QtQuick
import QtQuick.Controls

// A line of keys and what each does: the key in the accent, its action dimmed.
Row {
    id: hints

    // [{ keys: "N", action: "New" }, ...]
    property var model: []
    property color dim: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)

    spacing: 20

    Repeater {
        model: hints.model
        delegate: Row {
            required property var modelData
            spacing: 6

            Label {
                text: modelData.keys
                color: theme.accent
                font.bold: true
                font.pixelSize: 12
            }
            Label {
                text: modelData.action
                color: hints.dim
                font.pixelSize: 12
            }
        }
    }
}
