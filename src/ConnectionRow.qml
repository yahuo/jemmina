import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// One saved connection card in the grid: its last session thumbnail (or a
// protocol placeholder), protocol icon, name, and last used date. The address
// stays in the editor, out of sight on the grid.
Item {
    id: row

    required property int index
    required property string connectionId
    required property string name
    required property string protocol
    required property var lastUsed
    required property bool runsLinux
    required property string thumbnail
    required property int thumbnailRevision

    readonly property bool isCurrent: GridView.isCurrentItem
    readonly property color dim: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)
    readonly property color tagColor: protocol === "applehp" ? theme.colors.magenta
                                    : protocol === "rdp" ? theme.colors.blue
                                    : protocol === "omarchy" ? theme.colors.cyan : theme.colors.green
    readonly property string protocolGlyph: protocol === "applehp" ? "\u{f0035}"
                                          : protocol === "rdp" ? (runsLinux ? "\u{f033d}" : "\u{f05b3}")
                                          : protocol === "omarchy" ? "" : "\u{f0379}"
    readonly property string protocolFont: protocol === "omarchy" ? "omarchy" : "monospace"

    signal picked()
    signal opened()

    // Takes the language, so the date is written again when that changes.
    function dateText(language) {
        return new Date(lastUsed).toLocaleDateString(Qt.locale(), Locale.ShortFormat)
    }

    width: GridView.view ? GridView.view.cellWidth : 280
    height: GridView.view ? GridView.view.cellHeight : 220

    Rectangle {
        id: card
        anchors.fill: parent
        anchors.margins: 6
        radius: Math.min(8, theme.radius + 2)
        color: row.isCurrent ? theme.colors.selection
             : hover.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.08)
                             : Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.04)
        border.width: row.isCurrent ? 2 : 1
        border.color: row.isCurrent ? theme.accent
                    : hover.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.22)
                                    : Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.1)

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 8
            spacing: 8

            // 16:10 preview box: cached last-session thumbnail, or a subtle
            // protocol placeholder when no snapshot exists yet.
            Rectangle {
                id: preview
                Layout.fillWidth: true
                Layout.fillHeight: true
                radius: Math.min(5, theme.radius)
                color: Qt.rgba(row.tagColor.r, row.tagColor.g, row.tagColor.b, theme.light ? 0.09 : 0.13)
                border.width: 1
                border.color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.08)
                clip: true

                Image {
                    id: thumb
                    objectName: "rowThumbnail"
                    anchors.fill: parent
                    asynchronous: true
                    cache: false
                    mipmap: true
                    fillMode: Image.PreserveAspectCrop
                    // A tall desktop keeps its top, where the bars and titles are.
                    verticalAlignment: Image.AlignTop
                    // The file keeps its name, so its revision has it read again.
                    source: row.thumbnail !== "" ? row.thumbnail + "?" + row.thumbnailRevision : ""
                    visible: row.thumbnail !== "" && status === Image.Ready
                }

                Label {
                    objectName: "rowPlaceholder"
                    anchors.centerIn: parent
                    visible: !thumb.visible
                    text: row.protocolGlyph
                    color: row.tagColor
                    opacity: 0.72
                    font.family: row.protocolFont
                    font.pixelSize: 40
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.preferredHeight: 30
                spacing: 10

                // The protocol's mark, as the Omarchy shell draws them: its own
                // glyph from the omarchy font, the rest from the Nerd Font that
                // fontconfig's monospace resolves to.
                Label {
                    objectName: "rowProtocol"
                    Layout.preferredWidth: 20
                    Layout.alignment: Qt.AlignVCenter
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    text: row.protocolGlyph
                    color: row.tagColor
                    font.family: row.protocolFont
                    font.pixelSize: 17
                }

                Label {
                    objectName: "rowTitle"
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    text: row.name !== "" ? row.name : qsTr("Unnamed connection")
                    color: row.name !== "" ? theme.foreground : row.dim
                    font.pixelSize: 14
                    font.weight: Font.Medium
                    elide: Text.ElideRight
                    // Said outright, so that mirroring turns it round as well.
                    horizontalAlignment: Text.AlignLeft
                    verticalAlignment: Text.AlignVCenter
                }

                Label {
                    objectName: "rowDate"
                    Layout.alignment: Qt.AlignVCenter
                    visible: row.lastUsed > 0
                    text: row.lastUsed > 0 ? row.dateText(translator.language) : ""
                    color: row.dim
                    font.pixelSize: 11
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }

        HoverHandler { id: hover }
        TapHandler {
            onTapped: row.picked()
            onDoubleTapped: row.opened()
        }
    }
}
