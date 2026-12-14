#include "backend.h"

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

Backend::Backend(const QString &directory, SecretStore *secrets, SessionFactory factory, QObject *parent)
    : QObject(parent), m_connections(configDirectory(directory) + "/connections.json"),
      m_secrets(secrets ? secrets : new KeyringSecrets(this)), m_factory(factory ? factory : makeSession) {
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

SessionController *Backend::open(const QString &id) {
    if (!m_connections.find(id))
        return nullptr;
    if (auto *existing = sessionFor(id)) {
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
    emit sessionOpened(controller);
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
