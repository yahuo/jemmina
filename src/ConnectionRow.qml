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

        Rectangle {
            Layout.preferredWidth: 46
            Layout.preferredHeight: 22
            Layout.alignment: Qt.AlignVCenter
            radius: Math.min(4, theme.radius)
            color: "transparent"
            border.color: row.tagColor

            Label {
                anchors.centerIn: parent
                // Protocol names, the same in every language.
                text: row.protocol === "applehp" ? "MAC" : row.protocol === "omarchy" ? "OMA" : row.protocol.toUpperCase()
                color: row.tagColor
                font.pixelSize: 11
                font.bold: true
                font.letterSpacing: 1
            }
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
