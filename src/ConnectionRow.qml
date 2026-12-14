import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// One saved connection in the list: its protocol, its name, and when it was
// last used. The address stays in the editor, out of sight on the list.
Rectangle {
    id: row

    required property int index
    required property string connectionId
    required property string name
    required property string protocol
    required property var lastUsed

    readonly property color dim: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)
    readonly property color tagColor: protocol === "applehp" ? theme.colors.magenta
                                    : protocol === "rdp" ? theme.colors.blue
                                    : protocol === "omarchy" ? theme.colors.cyan : theme.colors.green

    signal picked()
    signal opened()

    // Takes the language, so the date is written again when that changes.
    function dateText(language) {
        return new Date(lastUsed).toLocaleDateString(Qt.locale(), Locale.ShortFormat)
    }

    width: ListView.view.width
    height: 48
    radius: Math.min(4, theme.radius)
    color: ListView.isCurrentItem ? theme.colors.selection
         : hover.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.05) : "transparent"

    // The cursor: an accent edge on the row the keyboard is on.
    Rectangle {
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: 3
        visible: row.ListView.isCurrentItem
        color: theme.accent
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 20
        anchors.rightMargin: 20
        spacing: 16

        // The protocol's mark, as the Omarchy shell draws them: its own
        // glyph from the omarchy font, the rest from the Nerd Font that
        // fontconfig's monospace resolves to.
        Label {
            objectName: "rowProtocol"
            Layout.preferredWidth: 24
            Layout.alignment: Qt.AlignVCenter
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: row.protocol === "applehp" ? "\u{f0035}"
                : row.protocol === "rdp" ? "\u{f05b3}"
                : row.protocol === "omarchy" ? "" : "\u{f0379}"
            color: row.tagColor
            font.family: row.protocol === "omarchy" ? "omarchy" : "monospace"
            font.pixelSize: 20
        }

        Label {
            objectName: "rowTitle"
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignVCenter
            text: row.name !== "" ? row.name : qsTr("Unnamed connection")
            color: row.name !== "" ? theme.foreground : row.dim
            font.pixelSize: 15
            elide: Text.ElideRight
            // Said outright, so that mirroring turns it round as well.
            horizontalAlignment: Text.AlignLeft
            verticalAlignment: Text.AlignVCenter
        }

        Label {
            objectName: "rowDate"
            Layout.alignment: Qt.AlignVCenter
            text: row.lastUsed > 0 ? row.dateText(translator.language) : ""
            color: row.dim
            font.pixelSize: 12
            verticalAlignment: Text.AlignVCenter
        }
    }

    HoverHandler { id: hover }
    TapHandler {
        onTapped: row.picked()
        onDoubleTapped: row.opened()
    }
}
