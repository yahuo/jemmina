import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Adds a connection, or changes one: its protocol, where it goes, and who
// signs in. A password typed here goes to the keyring.
Card {
    id: editor

    property string connectionId: ""
    property string protocol: "applehp"
    // Another Omarchy machine is signed in to by ssh, with its own keys.
    readonly property bool takesPassword: protocol !== "omarchy"
    // Set once Save found the address wanting, and cleared as it is fixed.
    property bool addressRefused: false
    readonly property color faded: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)

    signal saved(string id)

    function edit(id) {
        const connection = id !== "" ? backend.connections.get(id) : {}
        connectionId = connection.id || ""
        protocol = connection.protocol || "applehp"
        nameField.text = connection.name || ""
        addressField.text = connection.address || ""
        usernameField.text = connection.username || ""
        domainField.text = connection.domain || ""
        passwordField.text = ""
        addressRefused = false
        open()
    }

    function submit() {
        const id = backend.saveConnection({
            id: connectionId,
            name: nameField.text,
            protocol: protocol,
            address: addressField.text,
            username: usernameField.text,
            domain: protocol === "rdp" ? domainField.text : "",
            password: takesPassword ? passwordField.text : ""
        })
        if (id === "") {
            addressRefused = true
            addressField.forceActiveFocus()
            return
        }
        saved(id)
        close()
    }

    title: connectionId === "" ? qsTr("New connection") : qsTr("Edit connection")
    onOpened: (connectionId === "" ? addressField : nameField).forceActiveFocus()
    onDismissed: close()

    RowLayout {
        Layout.fillWidth: true
        spacing: 8

        Repeater {
            model: [
                { id: "applehp", label: qsTr("Mac") },
                // Names, the same in every language.
                { id: "rdp", label: "RDP" },
                { id: "vnc", label: "VNC" },
                { id: "omarchy", label: "Omarchy" }
            ]
            delegate: CardButton {
                required property var modelData

                objectName: "protocol-" + modelData.id
                Layout.fillWidth: true
                text: modelData.label
                primary: editor.protocol === modelData.id
                onClicked: {
                    editor.protocol = modelData.id
                    editor.addressRefused = false
                }
            }
        }
    }

    Label {
        Layout.fillWidth: true
        Layout.maximumWidth: 400
        text: editor.protocol === "applehp" ? qsTr("macOS Screen Sharing in High Performance mode.")
            : editor.protocol === "rdp" ? qsTr("Windows Remote Desktop, and other RDP servers.")
            : editor.protocol === "omarchy" ? qsTr("Another Omarchy machine, over SSH with your keys. It opens in Remote Omarchy, a window of its own.")
            : qsTr("Any VNC server.")
        color: editor.faded
        font.pixelSize: 12
        wrapMode: Text.Wrap
    }

    // The fields, each named beside it.
    GridLayout {
        Layout.fillWidth: true
        columns: 2
        columnSpacing: 16
        rowSpacing: 10

        Label {
            text: qsTr("Address")
            color: editor.faded
        }
        Field {
            id: addressField
            objectName: "addressField"
            Layout.fillWidth: true
            Layout.preferredWidth: 320
            placeholderText: editor.protocol === "omarchy" ? qsTr("A host, or a name from ~/.ssh/config") : qsTr("A host, or host:port")
            refused: editor.addressRefused
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
            onTextEdited: editor.addressRefused = false
            onAccepted: editor.submit()
        }

        Label {
            text: qsTr("Name")
            color: editor.faded
        }
        Field {
            id: nameField
            objectName: "nameField"
            Layout.fillWidth: true
            placeholderText: qsTr("Optional")
            onAccepted: editor.submit()
        }

        Label {
            text: qsTr("User name")
            color: editor.faded
        }
        Field {
            id: usernameField
            objectName: "usernameField"
            Layout.fillWidth: true
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
            onAccepted: editor.submit()
        }

        Label {
            visible: domainField.visible
            text: qsTr("Domain")
            color: editor.faded
        }
        Field {
            id: domainField
            objectName: "domainField"
            Layout.fillWidth: true
            visible: editor.protocol === "rdp"
            placeholderText: qsTr("Optional")
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
            onAccepted: editor.submit()
        }

        Label {
            visible: editor.takesPassword
            text: qsTr("Password")
            color: editor.faded
        }
        Field {
            id: passwordField
            objectName: "passwordField"
            Layout.fillWidth: true
            visible: editor.takesPassword
            echoMode: TextInput.Password
            placeholderText: editor.connectionId === "" ? qsTr("Kept in the keyring") : qsTr("Unchanged")
            onAccepted: editor.submit()
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 6
        spacing: 8

        Item { Layout.fillWidth: true }
        CardButton {
            text: qsTr("Cancel")
            onClicked: editor.close()
        }
        CardButton {
            objectName: "saveButton"
            primary: true
            text: qsTr("Save")
            onClicked: editor.submit()
        }
    }
}
