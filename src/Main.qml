import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Jemmina

ApplicationWindow {
    id: win
    width: 1100
    height: 720
    minimumWidth: 640
    minimumHeight: 460
    visible: true
    title: win.inSession ? backend.sessionTitle + " – Jemmina" : "Jemmina"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property color dim: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)
    // A connection is being opened, is open, or has failed and says why.
    readonly property bool inSession: backend.sessionId !== ""
    readonly property bool connected: backend.session !== null && backend.session.state === Session.Connected
    readonly property bool dialogOpen: editor.opened || removal.opened || question.opened || help.opened
    // Single keys are the list's while nothing is being typed and no
    // connection has the window.
    property bool searching: false
    readonly property bool listKeys: !inSession && !dialogOpen && !search.activeFocus

    // Saving, connecting and searching each rebuild the list; the cursor
    // stays on the connection it was on.
    property string keptId: ""
    Connections {
        target: backend.connections
        function onModelAboutToBeReset() { win.keptId = win.currentId() }
        function onModelReset() {
            const row = backend.connections.rowOf(win.keptId)
            list.currentIndex = row >= 0 ? row : list.count > 0 ? 0 : -1
        }
    }

    function currentId() {
        return backend.connections.idAt(list.currentIndex)
    }
    function openCurrent() {
        if (currentId() !== "")
            backend.open(currentId())
    }
    function toggleFullScreen() {
        if (win.visibility === Window.FullScreen)
            win.showNormal()
        else
            win.showFullScreen()
    }
    function openSearch() {
        win.searching = true
        search.forceActiveFocus()
        search.selectAll()
    }
    function closeSearch() {
        search.text = ""
        win.searching = false
        list.forceActiveFocus()
    }

    onInSessionChanged: {
        if (inSession) {
            sessionPage.takeKeyboard()
        } else {
            if (win.visibility === Window.FullScreen)
                win.showNormal()
            list.forceActiveFocus()
        }
    }

    Shortcut { sequence: "?"; enabled: win.listKeys || help.opened; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: win.listKeys; onActivated: Qt.quit() }
    Shortcut { sequence: "N"; enabled: win.listKeys; onActivated: editor.edit("") }
    Shortcut { sequence: "E"; enabled: win.listKeys && list.count > 0; onActivated: editor.edit(win.currentId()) }
    Shortcut { sequence: "D"; enabled: win.listKeys && list.count > 0; onActivated: removal.open() }
    Shortcut { sequence: "/"; enabled: win.listKeys; onActivated: win.openSearch() }
    Shortcut { sequence: "Escape"; enabled: win.listKeys && win.searching; onActivated: win.closeSearch() }
    Shortcut { sequence: "Up"; enabled: win.listKeys; onActivated: list.decrementCurrentIndex() }
    Shortcut { sequence: "Down"; enabled: win.listKeys; onActivated: list.incrementCurrentIndex() }
    Shortcut { sequence: "Home"; enabled: win.listKeys && list.count > 0; onActivated: list.currentIndex = 0 }
    Shortcut { sequence: "End"; enabled: win.listKeys && list.count > 0; onActivated: list.currentIndex = list.count - 1 }
    Shortcut { sequence: "Return"; enabled: win.listKeys; onActivated: win.openCurrent() }
    Shortcut { sequences: ["Enter", "Space"]; enabled: win.listKeys; onActivated: win.openCurrent() }
    // Until the desktop is up, the keys are still the window's.
    Shortcut { sequence: "Escape"; enabled: win.inSession && !win.connected && !win.dialogOpen; onActivated: backend.closeSession() }
    Shortcut {
        sequence: "R"
        enabled: win.inSession && !win.dialogOpen && backend.session !== null && backend.session.state === Session.Closed
        onActivated: backend.retry()
    }

    // Right-to-left languages mirror the window; the Translator sets the
    // application's layout direction.
    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        StackLayout {
            anchors.fill: parent
            currentIndex: win.inSession ? 1 : 0

            // The saved connections.
            Item {
                // A column in the middle: a wide or full-screen window keeps
                // the name and the date of a row within one glance.
                ColumnLayout {
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.margins: 24
                    width: Math.min(parent.width - 48, 880)
                    spacing: 16

                    RowLayout {
                        Layout.fillWidth: true
                        visible: win.searching || backend.connections.total > 0
                        spacing: 16

                        Field {
                            id: search
                            objectName: "search"
                            visible: win.searching
                            Layout.fillWidth: true
                            Layout.maximumWidth: 360
                            placeholderText: qsTr("Search")
                            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                            onTextChanged: {
                                backend.connections.filter = text
                                list.currentIndex = list.count > 0 ? 0 : -1
                            }
                            onActiveFocusChanged: {
                                if (!activeFocus && text === "")
                                    win.searching = false
                            }
                            // Enter opens what the search found; Escape
                            // gives the search up and returns to the list.
                            onAccepted: win.openCurrent()
                            Keys.onEscapePressed: win.closeSearch()
                            Keys.onDownPressed: text === "" ? win.closeSearch() : list.forceActiveFocus()
                        }
                        Item { Layout.fillWidth: true }
                        Label {
                            objectName: "count"
                            visible: backend.connections.total > 0
                            text: qsTr("%Ln connections", "", backend.connections.count)
                            color: win.dim
                            font.pixelSize: 12
                        }
                    }

                    ListView {
                        id: list
                        objectName: "list"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true
                        focus: true
                        spacing: 2
                        // The window's shortcuts move the cursor, so that
                        // they work wherever the keyboard is.
                        keyNavigationEnabled: false
                        boundsBehavior: Flickable.StopAtBounds
                        model: backend.connections
                        delegate: ConnectionRow {
                            onPicked: {
                                list.currentIndex = index
                                list.forceActiveFocus()
                            }
                            onOpened: {
                                list.currentIndex = index
                                win.openCurrent()
                            }
                        }

                        // An empty list says what to do, never nothing.
                        ColumnLayout {
                            anchors.centerIn: parent
                            width: Math.min(parent.width - 48, 420)
                            visible: list.count === 0
                            spacing: 8

                            Label {
                                objectName: "empty"
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: backend.connections.total === 0 ? qsTr("No connections yet") : qsTr("Nothing matches the search")
                                font.pixelSize: 20
                                wrapMode: Text.Wrap
                            }
                            Label {
                                Layout.fillWidth: true
                                visible: backend.connections.total === 0
                                horizontalAlignment: Text.AlignHCenter
                                text: qsTr("Press N to add a Mac, a Windows PC, another Omarchy machine, or a VNC server.")
                                color: win.dim
                                wrapMode: Text.Wrap
                            }
                        }
                    }

                    // Something went wrong outside a connection.
                    Label {
                        objectName: "notice"
                        Layout.fillWidth: true
                        visible: backend.notice !== ""
                        text: backend.notice
                        color: theme.colors.red
                        wrapMode: Text.Wrap
                        TapHandler { onTapped: backend.dismissNotice() }
                    }

                    KeyHints {
                        Layout.fillWidth: true
                        model: [
                            { keys: "Enter", action: qsTr("Connect") },
                            { keys: "N", action: qsTr("New") },
                            { keys: "E", action: qsTr("Edit") },
                            { keys: "D", action: qsTr("Delete") },
                            { keys: "/", action: qsTr("Search") },
                            { keys: "?", action: qsTr("Shortcuts") }
                        ]
                    }
                }
            }

            SessionPage {
                id: sessionPage
                onFullScreenToggled: win.toggleFullScreen()
            }
        }
    }

    EditorDialog {
        id: editor
        objectName: "editor"
        onSaved: id => {
            search.text = ""
            win.searching = false
            list.currentIndex = backend.connections.rowOf(id)
        }
    }

    Card {
        id: removal
        objectName: "removal"
        // The name is read as the card opens, as the row it names goes away.
        property string connectionId: ""
        property string name: ""

        title: qsTr("Delete %1?").arg(name)
        onAboutToShow: {
            connectionId = win.currentId()
            name = backend.connections.get(connectionId).title || ""
        }
        onOpened: removeButton.forceActiveFocus()
        onDismissed: close()

        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: 360
            text: qsTr("The connection and its saved password are removed.")
            color: win.dim
            wrapMode: Text.Wrap
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 6
            spacing: 8

            Item { Layout.fillWidth: true }
            CardButton {
                text: qsTr("Cancel")
                onClicked: removal.close()
            }
            CardButton {
                id: removeButton
                objectName: "removeButton"
                primary: true
                text: qsTr("Delete")
                onClicked: {
                    const row = list.currentIndex
                    backend.removeConnection(removal.connectionId)
                    list.currentIndex = Math.min(row, list.count - 1)
                    removal.close()
                }
            }
        }
    }

    QuestionDialog {
        id: question
        objectName: "question"
        // A card gives the keyboard back to whatever had it; by now that
        // may be the page that has just gone.
        onClosed: win.inSession ? sessionPage.takeKeyboard() : list.forceActiveFocus()
    }

    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 28
        Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.55) }
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            // A popup is not an Item and doesn't inherit the window's
            // mirroring, so its content opts in.
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Repeater {
                model: [
                    { keys: "Enter", action: qsTr("Connect") },
                    { keys: "N", action: qsTr("Add a connection") },
                    { keys: "E", action: qsTr("Edit the connection") },
                    { keys: "D", action: qsTr("Delete the connection") },
                    { keys: "/", action: qsTr("Search the connections") },
                    { keys: "?", action: qsTr("Show or hide the shortcuts") },
                    { keys: "Q", action: qsTr("Quit") },
                    { keys: "", action: "" },
                    { keys: "Shift + Esc", action: qsTr("Release or capture local shortcuts") },
                    { keys: "Right Ctrl + F", action: qsTr("Full screen, while connected") },
                    { keys: "Right Ctrl + D", action: qsTr("Disconnect") },
                    { keys: "Right Ctrl + Del", action: qsTr("Send Ctrl+Alt+Del") },
                    { keys: "Right ⌘", action: qsTr("Stands in for Right Ctrl on a Mac keyboard") }
                ]
                delegate: RowLayout {
                    required property var modelData
                    spacing: 24

                    Label {
                        Layout.preferredWidth: 140
                        text: modelData.keys
                        color: theme.accent
                        font.bold: true
                    }
                    Label { text: modelData.action }
                }
            }
        }
    }
}
