import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Puts an application of a Mac in the app launcher: the Mac's applications,
// asked of it over ssh, narrowed by what is typed. The one picked gets a
// launcher of its own, which opens the Mac with that application up.
Card {
    id: picker

    property string connectionId: ""
    readonly property color faded: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)
    readonly property bool failed: !backend.apps.busy && backend.apps.error !== ""
    readonly property bool added: !backend.apps.busy && backend.apps.added !== ""

    function pick(id) {
        connectionId = id
        search.text = ""
        backend.apps.load(id)
        open()
    }

    title: qsTr("Applications on %1").arg(backend.connections.get(connectionId).title || "")
    onOpened: search.forceActiveFocus()
    onDismissed: close()

    // Asking the Mac and narrowing the list each rebuild it; the cursor goes
    // back to its first row.
    Connections {
        target: backend.apps
        function onModelReset() { list.currentIndex = backend.apps.count > 0 ? 0 : -1 }
    }

    // The keyboard stays in the search, and moves the list's cursor from
    // there; Enter takes the row it is on.
    Field {
        id: search
        objectName: "appSearch"
        Layout.fillWidth: true
        Layout.preferredWidth: 440
        placeholderText: qsTr("Search")
        inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
        onTextChanged: backend.apps.filter = text
        onAccepted: backend.apps.add(list.currentIndex)
        Keys.onUpPressed: list.decrementCurrentIndex()
        Keys.onDownPressed: list.incrementCurrentIndex()
    }

    ListView {
        id: list
        objectName: "appList"
        Layout.fillWidth: true
        // Eight rows; a Mac that gave none leaves the room to why.
        Layout.preferredHeight: 302
        visible: count > 0 || !picker.failed
        clip: true
        spacing: 2
        boundsBehavior: Flickable.StopAtBounds
        model: backend.apps
        delegate: Rectangle {
            id: row

            required property int index
            required property string name
            required property string bundleId

            width: ListView.view.width
            height: 36
            radius: Math.min(4, theme.radius)
            color: ListView.isCurrentItem ? theme.colors.selection
                 : hover.hovered ? Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.05) : "transparent"

            // The cursor, as on the list of connections.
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
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                spacing: 16

                Label {
                    objectName: "appName"
                    Layout.fillWidth: true
                    text: row.name
                    elide: Text.ElideRight
                    horizontalAlignment: Text.AlignLeft
                }
                // What tells two applications of one name apart.
                Label {
                    Layout.maximumWidth: 200
                    text: row.bundleId
                    color: picker.faded
                    font.pixelSize: 12
                    elide: Text.ElideMiddle
                }
            }

            HoverHandler { id: hover }
            TapHandler {
                onTapped: list.currentIndex = row.index
                onDoubleTapped: {
                    list.currentIndex = row.index
                    backend.apps.add(row.index)
                }
            }
        }

        Label {
            anchors.centerIn: parent
            visible: list.count === 0 && !backend.apps.busy && !picker.failed
            text: qsTr("Nothing matches the search")
            color: picker.faded
        }
    }

    // What is going on: the Mac is being asked, why it gave no answer, or
    // which launcher was written.
    Label {
        objectName: "appStatus"
        Layout.fillWidth: true
        Layout.maximumWidth: 440
        text: backend.apps.busy ? qsTr("Asking the Mac…")
            : picker.failed ? backend.apps.error
            : picker.added ? qsTr("%1 is in the app launcher.").arg(backend.apps.added)
            : qsTr("Enter puts the selected application in the app launcher.")
        color: picker.failed ? theme.colors.red : picker.added ? theme.foreground : picker.faded
        wrapMode: Text.Wrap
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 6
        spacing: 8

        Item { Layout.fillWidth: true }
        CardButton {
            text: qsTr("Close")
            onClicked: picker.close()
        }
        CardButton {
            objectName: "addButton"
            primary: true
            text: qsTr("Add to launcher")
            onClicked: backend.apps.add(list.currentIndex)
        }
    }
}
