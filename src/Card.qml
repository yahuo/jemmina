import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// The frame every dialog shares: a card in the middle of the window, in the
// theme's colors and corners, with a title over its content.
Popup {
    id: card

    property string title
    default property alias content: body.data

    // Escape was pressed. Closing is left to the dialog, as for some that
    // is an answer in itself.
    signal dismissed()

    anchors.centerIn: Overlay.overlay
    modal: true
    focus: true
    padding: 28
    closePolicy: Popup.NoAutoClose

    // The window behind dims to dark in a light theme as in a dark one.
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.55) }

    // Material's own background leaves the content see-through over a
    // window in the theme's color.
    background: Rectangle {
        color: theme.background
        border.color: theme.colors.selection
        radius: theme.radius
    }

    contentItem: ColumnLayout {
        spacing: 20
        // A popup is not an Item and doesn't inherit the window's mirroring.
        LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        Keys.onEscapePressed: card.dismissed()

        Label {
            Layout.fillWidth: true
            visible: card.title !== ""
            text: card.title
            font.pixelSize: 18
            font.bold: true
            elide: Text.ElideRight
        }

        ColumnLayout {
            id: body
            spacing: 14
        }
    }
}
