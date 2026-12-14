import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Window
import Jemmina

// One independent window per remote desktop session.
ApplicationWindow {
    id: sessionWin

    property QtObject controller: null
    property bool finishing: false

    signal finished()

    width: 1100
    height: 720
    minimumWidth: 640
    minimumHeight: 460
    visible: true
    transientParent: null
    title: controller && controller.sessionTitle !== "" ? controller.sessionTitle + " – Jemmina" : "Jemmina"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property bool connected: controller !== null && controller.session !== null
                                      && controller.session.state === Session.Connected
    readonly property bool dialogOpen: question.opened

    function toggleFullScreen() {
        if (sessionWin.visibility === Window.FullScreen)
            sessionWin.showNormal()
        else
            sessionWin.showFullScreen()
    }

    function activateWindow() {
        if (sessionWin.visibility === Window.Minimized)
            sessionWin.showNormal()
        else if (!sessionWin.visible)
            sessionWin.show()
        sessionWin.raise()
        sessionWin.requestActivate()
    }

    function finish() {
        if (finishing)
            return
        finishing = true
        finished()
        sessionWin.close()
        sessionWin.destroy()
    }

    Component.onCompleted: {
        if (!question.opened)
            sessionPage.takeKeyboard()
    }

    onConnectedChanged: {
        if (connected && !question.opened)
            sessionPage.takeKeyboard()
    }

    onClosing: {
        if (finishing)
            return
        finishing = true
        finished()
        if (controller)
            controller.closeSession("the window was closed")
        sessionWin.destroy()
    }

    Connections {
        target: sessionWin.controller
        function onClosed() { sessionWin.finish() }
        function onActivateRequested() { sessionWin.activateWindow() }
    }

    // Until the desktop is up, the keys are still the window's.
    Shortcut {
        sequence: "Escape"
        enabled: !sessionWin.connected && !sessionWin.dialogOpen
        onActivated: if (sessionWin.controller) sessionWin.controller.closeSession("Esc before the desktop was up")
    }
    Shortcut {
        sequence: "R"
        enabled: !sessionWin.dialogOpen && sessionWin.controller !== null
                 && sessionWin.controller.session !== null
                 && sessionWin.controller.session.state === Session.Closed
        onActivated: sessionWin.controller.retry()
    }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: sessionWin.rightToLeft
        LayoutMirroring.childrenInherit: true

        SessionPage {
            id: sessionPage
            anchors.fill: parent
            controller: sessionWin.controller
            onFullScreenToggled: sessionWin.toggleFullScreen()
        }
    }

    QuestionDialog {
        id: question
        objectName: "question"
        controller: sessionWin.controller
        onClosed: if (!sessionWin.finishing) sessionPage.takeKeyboard()
    }
}
