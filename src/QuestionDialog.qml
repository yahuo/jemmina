import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// What a server asks on the way in: who is signing in, or whether its
// certificate is to be trusted. Escape declines, which ends the connection
// and changes nothing.
Card {
    id: dialog

    property QtObject controller: null

    readonly property var question: controller ? controller.question : ({})
    readonly property string kind: question.kind || ""
    // What the card shows, kept while it fades out after the answer.
    property string shown: ""

    readonly property color faded: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.6)

    function submit() {
        if (!controller)
            return
        if (shown === "credentials")
            controller.answerCredentials(usernameField.text, passwordField.text, rememberBox.checked)
        else
            controller.answerCertificate(true)
    }

    onKindChanged: {
        if (kind === "") {
            close()
            return
        }
        shown = kind
        usernameField.text = question.username || ""
        passwordField.text = ""
        rememberBox.checked = true
        open()
    }
    onOpened: {
        if (shown === "certificate")
            trustButton.forceActiveFocus()
        else if (usernameField.visible && usernameField.text === "")
            usernameField.forceActiveFocus()
        else
            passwordField.forceActiveFocus()
    }
    onDismissed: if (controller) controller.cancelQuestion()

    title: shown === "certificate"
        ? (question.changed ? qsTr("The certificate has changed") : qsTr("Unknown certificate"))
        : qsTr("Sign in to %1").arg(controller ? controller.sessionTitle : "")

    // Who is signing in.
    Field {
        id: usernameField
        objectName: "questionUsername"
        Layout.fillWidth: true
        implicitWidth: 360
        visible: dialog.shown === "credentials" && dialog.question.needsUsername === true
        placeholderText: qsTr("User name")
        inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
        onAccepted: passwordField.forceActiveFocus()
    }
    Field {
        id: passwordField
        objectName: "questionPassword"
        Layout.fillWidth: true
        implicitWidth: 360
        visible: dialog.shown === "credentials"
        echoMode: TextInput.Password
        placeholderText: qsTr("Password")
        onAccepted: dialog.submit()
    }
    CheckBox {
        id: rememberBox
        objectName: "questionRemember"
        visible: dialog.shown === "credentials"
        text: qsTr("Remember the password")
    }

    // Whether the server is the one it says it is.
    Label {
        Layout.fillWidth: true
        Layout.maximumWidth: 420
        visible: dialog.shown === "certificate"
        text: dialog.question.changed
            ? qsTr("%1 presents a different certificate than the one trusted before. Someone may be intercepting the connection.").arg(dialog.question.host || "")
            : qsTr("%1 presents a certificate that no authority vouches for. Trust it if its fingerprint is the one you expect.").arg(dialog.question.host || "")
        color: dialog.question.changed ? theme.colors.red : theme.foreground
        wrapMode: Text.Wrap
    }
    Label {
        Layout.fillWidth: true
        Layout.maximumWidth: 420
        visible: dialog.shown === "certificate"
        text: dialog.question.fingerprint || ""
        color: dialog.faded
        font.family: "monospace"
        font.pixelSize: 12
        wrapMode: Text.WrapAnywhere
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: 6
        spacing: 8

        Item { Layout.fillWidth: true }
        CardButton {
            text: qsTr("Cancel")
            onClicked: if (dialog.controller) dialog.controller.cancelQuestion()
        }
        CardButton {
            id: trustButton
            objectName: "questionAccept"
            primary: true
            text: dialog.shown === "certificate" ? qsTr("Trust") : qsTr("Connect")
            onClicked: dialog.submit()
        }
    }
}
