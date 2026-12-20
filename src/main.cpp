// jemmina — a remote desktop client for macOS Screen Sharing, RDP and VNC.

#include <QGuiApplication>
#include <QIcon>
#include <QKeySequence>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include "backend.h"
#include "remoteview.h"
#include "theme.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    // Without a focused window, wl_data_device tells this app of no copy made
    // elsewhere, so text the remote desktop announces then looks new and is
    // copied over whatever the local app put there. The data-control protocol
    // keeps the local clipboard in view whatever has focus.
    qputenv("QT_WAYLAND_USE_DATA_CONTROL", "1");
    QGuiApplication app(argc, argv);
    app.setApplicationName("jemmina");
    app.setApplicationVersion("0.3.1");

    // Matches the window to jemmina.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The compiled-in copy covers
    // a run from build/, and needs qt6-svg's icon engine.
    app.setDesktopFileName("jemmina");
    app.setWindowIcon(QIcon::fromTheme("jemmina", QIcon(":/jemmina.svg")));

    // One Jemmina per user: they would each keep, and write over, the same
    // connections. A second start brings the running one's window forward
    // and quits; a socket left by a crash is taken over. The offscreen look
    // run (below) is a separate check and leaves a running Jemmina alone.
    const bool look = qEnvironmentVariableIsSet("OMARCHY_LOOK_SCREENSHOT");
    const QString socketName = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/jemmina.socket";
    QLocalServer instance;
    if (!look) {
        QLocalSocket running;
        running.connectToServer(socketName);
        if (running.waitForConnected(500)) {
            running.disconnectFromServer();
            return 0;
        }
        QLocalServer::removeServer(socketName);
        instance.listen(socketName);
    }

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    Backend backend;
    registerJemminaTypes();

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    QObject::connect(&instance, &QLocalServer::newConnection, &app, [&instance, &engine] {
        while (QLocalSocket *other = instance.nextPendingConnection())
            other->deleteLater();
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst())) {
            if (window->visibility() == QWindow::Minimized)
                window->showNormal();
            else
                window->show();
            window->raise();
            window->requestActivate();
        }
    });

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    return app.exec();
}
