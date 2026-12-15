import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Window
import Jemmina

// The window while a connection is open: the remote desktop edge to edge,
// or, before it is up, what the connection is doing or why it failed.
Item {
    id: page

    property QtObject controller: null

    readonly property var session: controller ? controller.session : null
    readonly property bool connected: session !== null && session.state === Session.Connected
    readonly property bool failed: session !== null && session.state === Session.Closed
    readonly property color dim: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)

    signal fullScreenToggled()

    function takeKeyboard() {
        view.forceActiveFocus()
    }

    // The remote desktop is asked to be as large as the room it has here,
    // using the window's effective (fractional) scale rather than Screen's
    // integer buffer scale on Wayland.
    readonly property real pixelRatio: Window.window ? Window.window.devicePixelRatio : Screen.devicePixelRatio
    function reportViewport() {
        if (controller && width > 0 && height > 0)
            controller.setViewport(Math.round(width * pixelRatio), Math.round(height * pixelRatio), pixelRatio)
    }
    onWidthChanged: reportViewport()
    onHeightChanged: reportViewport()
    onPixelRatioChanged: reportViewport()
    Component.onCompleted: reportViewport()

    Rectangle {
        anchors.fill: parent
        color: "black"
    }

    RemoteView {
        id: view
        objectName: "remoteView"
        anchors.fill: parent
        session: page.session
        focus: true
        // With the host key held, these are the window's own.
        onHostKeyPressed: key => page.act(key)
    }

    // Before the desktop is up: what is happening, or what went wrong.
    Rectangle {
        anchors.fill: parent
        visible: !page.connected
        color: theme.background

        ColumnLayout {
            anchors.centerIn: parent
            width: Math.min(parent.width - 96, 520)
            spacing: 16

            BusyIndicator {
                Layout.alignment: Qt.AlignHCenter
                visible: !page.failed
                running: visible && page.visible
            }
            Label {
                objectName: "sessionStatus"
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                text: page.failed ? qsTr("Could not connect to %1").arg(page.controller ? page.controller.sessionTitle : "")
                                  : qsTr("Connecting to %1").arg(page.controller ? page.controller.sessionTitle : "")
                font.pixelSize: 20
                wrapMode: Text.Wrap
            }
            Label {
                objectName: "sessionError"
                Layout.fillWidth: true
                visible: page.failed
                horizontalAlignment: Text.AlignHCenter
                text: page.failed ? page.session.error : ""
                textFormat: Text.PlainText
                color: theme.colors.red
                wrapMode: Text.Wrap
            }
            KeyHints {
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: 8
                model: page.failed ? [{ keys: "R", action: qsTr("Try again") }, { keys: "Esc", action: qsTr("Back") }]
                                   : [{ keys: "Esc", action: qsTr("Cancel") }]
            }
        }
    }

    // What the window itself does while a desktop is connected. Done with
    // local shortcuts released, it takes the keyboard back, so typing right
    // after it reaches the desktop rather than running more of these.
    function act(key) {
        if (key === Qt.Key_F)
            page.fullScreenToggled()
        else if (key === Qt.Key_D && page.controller)
            page.controller.closeSession("disconnect, by its key or in the bar")
        else if (key === Qt.Key_Delete && page.controller && page.controller.sessionProtocol !== "applehp")
            view.sendCtrlAltDelete()
        else
            return
        if (view.shortcutsReleased)
            view.toggleShortcutsReleased()
    }

    // One of those, in the bar: its key and its name, and a click does it.
    component BarAction: MouseArea {
        id: action
        property string keys
        property string name
        property int key: 0
        signal triggered()

        implicitWidth: actionRow.implicitWidth
        implicitHeight: actionRow.implicitHeight
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: key !== 0 ? page.act(key) : triggered()

        Row {
            id: actionRow
            spacing: 6

            Label {
                text: action.keys
                color: theme.accent
                font.bold: true
                font.pixelSize: 12
            }
            Label {
                text: action.name
                color: action.containsMouse ? theme.foreground : page.dim
                font.pixelSize: 12
            }
        }
    }

    // The window's own controls over a connected desktop, where every key
    // and the compositor's shortcuts go to the desktop: shown while local
    // shortcuts are released, the host key is held, or the pointer rests on
    // the top edge.
    Item {
        id: edge
        anchors.top: parent.top
        anchors.horizontalCenter: parent.horizontalCenter
        width: bar.width
        height: bar.visible ? bar.height : 6
        visible: page.connected

        HoverHandler { id: edgeHover }

        Rectangle {
            id: bar
            objectName: "sessionBar"
            visible: view.shortcutsReleased || view.hostKeyHeld || edgeHover.hovered
            width: barRow.implicitWidth + 40
            height: 40
            color: theme.background
            border.color: view.shortcutsReleased ? theme.accent : theme.colors.selection
            radius: theme.radius

            // A click on the bar is never one on the desktop under it.
            MouseArea {
                anchors.fill: parent
                acceptedButtons: Qt.AllButtons
            }

            RowLayout {
                id: barRow
                anchors.centerIn: parent
                spacing: 20

                Label {
                    text: page.controller ? page.controller.sessionTitle : ""
                    font.bold: true
                    font.pixelSize: 12
                }
                Label {
                    visible: page.connected && page.session.remoteSize.width > 0
                    text: page.connected ? page.session.remoteSize.width + " × " + page.session.remoteSize.height : ""
                    color: page.dim
                    font.pixelSize: 12
                }
                Label {
                    visible: view.hostKeyHeld
                    // A key's name, the same in every language.
                    text: "Right Ctrl +"
                    color: page.dim
                    font.pixelSize: 12
                }
                BarAction {
                    objectName: "barShortcuts"
                    visible: !view.hostKeyHeld
                    keys: "Shift+Esc"
                    name: view.shortcutsReleased ? qsTr("Capture") : qsTr("Release")
                    onTriggered: view.toggleShortcutsReleased()
                }
                BarAction {
                    objectName: "barFullScreen"
                    keys: "F"
                    name: qsTr("Full screen")
                    key: Qt.Key_F
                }
                BarAction {
                    visible: (page.controller ? page.controller.sessionProtocol : "") !== "applehp"
                    keys: "Del"
                    // Keys' names, the same in every language.
                    name: "Ctrl+Alt+Del"
                    key: Qt.Key_Delete
                }
                BarAction {
                    objectName: "barDisconnect"
                    keys: "D"
                    name: qsTr("Disconnect")
                    key: Qt.Key_D
                }
            }
        }
    }
}
