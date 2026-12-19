#include "backend.h"

#include <QCommandLineParser>
#include <QGuiApplication>
#include <QStandardPaths>

#include "applehpsession.h"
#include "gliffsession.h"
#include "rdpsession.h"
#include "vncsession.h"

namespace {

QString configDirectory(const QString &given) {
    return given.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) : given;
}

Session *makeSession(const QString &protocol) {
    if (protocol == "applehp")
        return new AppleHpSession;
    if (protocol == "omarchy")
        return new GliffSession;
    if (protocol == "rdp")
        return new RdpSession;
    if (protocol == "vnc")
        return new VncSession;
    return nullptr;
}

} // namespace

Backend::Backend(const QString &directory, SecretStore *secrets, SessionFactory factory, const QString &launcherDirectory,
                 QObject *parent)
    : QObject(parent), m_connections(configDirectory(directory) + "/connections.json"),
      m_apps(&m_connections, launcherDirectory), m_secrets(secrets ? secrets : new KeyringSecrets(this)),
      m_factory(factory ? factory : makeSession) {
    connect(m_secrets, &SecretStore::failed, this,
            [this](const QString &message) { setNotice(tr("The keyring could not be used: %1").arg(message)); });
    connect(&m_connections, &ConnectionStore::errorChanged, this, [this] {
        if (!m_connections.error().isEmpty())
            setNotice(tr("The connections could not be saved: %1").arg(m_connections.error()));
    });
}

Backend::~Backend() {
    m_sessions.clear();
    qDeleteAll(findChildren<SessionController *>(Qt::FindDirectChildrenOnly));
    // Any session already closing outlives its controller until its thread ends.
    qDeleteAll(findChildren<Session *>(Qt::FindDirectChildrenOnly));
}

Backend::Launch Backend::launchFor(const QStringList &arguments) {
    QCommandLineParser parser;
    parser.addOptions({{"connect", QString(), "connection id"}, {"app", QString(), "bundle id"}});
    Launch launch;
    if (!parser.parse(arguments)) {
        launch.problem = parser.errorText();
        return launch;
    }
    launch.connection = parser.value("connect");
    launch.app = parser.value("app");
    if (!launch.app.isEmpty() && launch.connection.isEmpty())
        launch.problem = QStringLiteral("--app goes with --connect <connection id>.");
    else if (!launch.app.isEmpty() && !MacApps::validBundleId(launch.app))
        launch.problem = QStringLiteral("--app takes a bundle id, made of letters, digits, dots, hyphens and underscores.");
    return launch;
}

QByteArray Backend::Launch::message() const {
    return connection.toUtf8() + '\n' + app.toUtf8() + '\n';
}

Backend::Launch Backend::Launch::fromMessage(const QByteArray &message) {
    const QList<QByteArray> lines = message.split('\n');
    Launch launch;
    launch.connection = QString::fromUtf8(lines.value(0));
    launch.app = QString::fromUtf8(lines.value(1));
    if (!launch.app.isEmpty() && (launch.connection.isEmpty() || !MacApps::validBundleId(launch.app)))
        launch.problem = QStringLiteral("what was handed over names no application of a connection");
    return launch;
}

QList<QObject *> Backend::sessions() const {
    QList<QObject *> list;
    list.reserve(m_sessions.size());
    for (SessionController *controller : m_sessions)
        list.append(controller);
    return list;
}

SessionController *Backend::sessionFor(const QString &id) const {
    for (SessionController *controller : m_sessions)
        if (controller->sessionId() == id)
            return controller;
    return nullptr;
}

bool Backend::validAddress(const QString &protocol, const QString &address) const {
    QString host;
    int port;
    if (!ConnectionStore::parseAddress(address, &host, &port))
        return false;
    // Another Omarchy machine is reached through ssh, which takes a host or
    // a name from its own config, where a port belongs too.
    return protocol != "omarchy" || port == 0;
}

QString Backend::saveConnection(const QVariantMap &fields) {
    const QString protocol = fields.value("protocol").toString();
    if (!validAddress(protocol, fields.value("address").toString()))
        return {};
    const QString id = m_connections.save(fields);
    // ssh signs in to another Omarchy machine with its own keys.
    const QString password = fields.value("password").toString();
    if (!password.isEmpty() && protocol != "omarchy")
        m_secrets->store(id, m_connections.find(id)->title(), password);
    return id;
}

void Backend::removeConnection(const QString &id) {
    if (!m_connections.find(id))
        return;
    m_connections.remove(id);
    m_secrets->remove(id);
}

SessionController *Backend::open(const QString &id, const QString &app) {
    const auto *connection = m_connections.find(id);
    // Only a Mac has applications to bring up.
    if (!connection || (!app.isEmpty() && connection->protocol != "applehp"))
        return nullptr;
    if (auto *existing = sessionFor(id)) {
        if (!app.isEmpty())
            existing->openApp(app);
        existing->requestActivate();
        emit sessionActivated(existing);
        return existing;
    }

    auto *controller = new SessionController(id, &m_connections, m_secrets, m_factory, this, this);
    m_sessions.append(controller);
    connect(controller, &SessionController::noticeRequested, this, &Backend::setNotice);
    connect(controller, &SessionController::closed, this, [this, controller] {
        if (m_sessions.removeOne(controller)) {
            emit sessionsChanged();
            emit sessionClosed(controller);
        }
        controller->deleteLater();
    });
    emit sessionsChanged();
    // The window is made as this is heard, and a window takes its name for
    // the compositor (the Wayland app_id) from the application as it is made:
    // for a Mac's application, the name of that application's launcher.
    const QString usual = QGuiApplication::desktopFileName();
    if (!app.isEmpty())
        QGuiApplication::setDesktopFileName(MacApps::desktopFileName(id, app));
    emit sessionOpened(controller);
    QGuiApplication::setDesktopFileName(usual);
    if (!app.isEmpty())
        controller->openApp(app);
    controller->open();
    return m_sessions.contains(controller) ? controller : nullptr;
}

void Backend::dismissNotice() {
    setNotice({});
}

void Backend::setNotice(const QString &notice) {
    if (notice == m_notice)
        return;
    m_notice = notice;
    emit noticeChanged();
}
