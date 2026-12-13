#include "backend.h"

#include <QProcess>
#include <QStandardPaths>

#include "applehpsession.h"
#include "rdpsession.h"
#include "vncsession.h"

namespace {

QString configDirectory(const QString &given) {
    return given.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) : given;
}

Session *makeSession(const QString &protocol) {
    if (protocol == "applehp")
        return new AppleHpSession;
    if (protocol == "rdp")
        return new RdpSession;
    if (protocol == "vnc")
        return new VncSession;
    return nullptr;
}

} // namespace

Backend::Backend(const QString &directory, SecretStore *secrets, SessionFactory factory, Launcher launcher, QObject *parent)
    : QObject(parent), m_connections(configDirectory(directory) + "/connections.json"),
      m_secrets(secrets ? secrets : new KeyringSecrets(this)), m_factory(factory ? factory : makeSession),
      m_launcher(launcher ? launcher : [](const QString &program, const QStringList &arguments) {
          return QProcess::startDetached(program, arguments);
      }) {
    connect(m_secrets, &SecretStore::failed, this,
            [this](const QString &message) { setNotice(tr("The keyring could not be used: %1").arg(message)); });
    connect(&m_connections, &ConnectionStore::errorChanged, this, [this] {
        if (!m_connections.error().isEmpty())
            setNotice(tr("The connections could not be saved: %1").arg(m_connections.error()));
    });
    // Dragging a window's edge passes through many sizes; the remote desktop
    // is resized once, to the one it ends on.
    m_viewportSettled.setSingleShot(true);
    m_viewportSettled.setInterval(300);
    connect(&m_viewportSettled, &QTimer::timeout, this, [this] {
        if (m_session)
            m_session->setViewport(m_viewport, m_scale);
    });
}

Backend::~Backend() {
    delete m_session;
}

QString Backend::sessionTitle() const {
    const auto *connection = m_connections.find(m_sessionId);
    return connection ? connection->title() : QString();
}

QString Backend::sessionProtocol() const {
    const auto *connection = m_connections.find(m_sessionId);
    return connection ? connection->protocol : QString();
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

void Backend::open(const QString &id) {
    const auto *connection = m_connections.find(id);
    if (!connection)
        return;
    if (connection->protocol == "omarchy") {
        openRemoteOmarchy(*connection);
        return;
    }
    drop();
    m_sessionId = id;
    m_skipSavedPassword = false;
    emit sessionChanged();
    retry();
}

// Omarchy's own remote desktop is gliff, which comes as a program and not as
// a library: the connection opens in its window, beside this one.
void Backend::openRemoteOmarchy(const ConnectionStore::Connection &connection) {
    QString host;
    int port;
    if (!ConnectionStore::parseAddress(connection.address, &host, &port) || connection.username.startsWith('-'))
        return;
    const QString destination = connection.username.isEmpty() ? host : connection.username + "@" + host;
    if (m_launcher("gliff", {destination}))
        m_connections.touch(connection.id);
    else
        setNotice(tr("Remote Omarchy could not be started. Install it with: omarchy pkg add gliff"));
}

void Backend::retry() {
    if (!m_connections.find(m_sessionId))
        return;
    const bool asksAgain = m_skipSavedPassword;
    const QString id = m_sessionId;
    drop();
    m_sessionId = id;
    emit sessionChanged();

    const int opening = ++m_opening;
    if (asksAgain) {
        start({});
        return;
    }
    m_secrets->lookup(id, [this, opening, id](const QString &password) {
        if (opening == m_opening && id == m_sessionId && !m_session)
            start(password);
    });
}

void Backend::start(const QString &password) {
    const auto *connection = m_connections.find(m_sessionId);
    if (!connection)
        return;
    Session::Target target;
    if (!ConnectionStore::parseAddress(connection->address, &target.host, &target.port))
        return;
    if (target.port == 0)
        target.port = ConnectionStore::defaultPort(connection->protocol);
    target.username = connection->username;
    target.domain = connection->domain;
    target.password = password;
    target.viewport = m_viewport;
    target.scale = m_scale;

    m_session = m_factory(connection->protocol);
    if (!m_session) {
        setNotice(tr("Jemmina does not know the protocol of this connection."));
        m_sessionId.clear();
        emit sessionChanged();
        return;
    }
    m_session->setParent(this);
    m_typedUsername.clear();
    m_typedPassword.clear();
    m_remember = false;
    connect(m_session, &Session::stateChanged, this, &Backend::sessionStateChanged);
    connect(m_session, &Session::credentialsRequested, this, [this](bool needsUsername, const QString &username) {
        setQuestion({{"kind", "credentials"}, {"needsUsername", needsUsername}, {"username", username}});
    });
    connect(m_session, &Session::certificateRequested, this,
            [this](const QString &host, const QString &fingerprint, bool changed) {
                setQuestion({{"kind", "certificate"}, {"host", host}, {"fingerprint", fingerprint}, {"changed", changed}});
            });
    emit sessionChanged();
    m_session->open(target);
}

void Backend::sessionStateChanged() {
    if (m_session->state() == Session::Connected) {
        const auto *connection = m_connections.find(m_sessionId);
        // Only what got the user in is worth keeping.
        if (connection && m_remember && !m_typedPassword.isEmpty())
            m_secrets->store(m_sessionId, connection->title(), m_typedPassword);
        if (connection && connection->username.isEmpty() && !m_typedUsername.isEmpty())
            m_connections.setUsername(m_sessionId, m_typedUsername);
        m_connections.touch(m_sessionId);
        // The window may have settled on its size while this was connecting.
        m_session->setViewport(m_viewport, m_scale);
    } else if (m_session->state() == Session::Closed) {
        setQuestion({});
        m_skipSavedPassword = m_session->authFailed();
        // An ended session goes back to the list; a failed one stays, to say why.
        if (m_session->error().isEmpty())
            closeSession();
    }
}

void Backend::closeSession() {
    if (m_sessionId.isEmpty() && !m_session)
        return;
    drop();
    emit sessionChanged();
}

void Backend::drop() {
    ++m_opening;
    setQuestion({});
    m_sessionId.clear();
    if (!m_session)
        return;
    Session *session = m_session;
    m_session = nullptr;
    session->disconnect(this);
    // Deleting it waits for its thread, so that happens once the thread is done.
    if (session->state() == Session::Closed) {
        session->deleteLater();
    } else {
        connect(session, &Session::stateChanged, session, [session] {
            if (session->state() == Session::Closed)
                session->deleteLater();
        });
        session->close();
    }
}

void Backend::answerCredentials(const QString &username, const QString &password, bool remember) {
    if (!m_session || m_question.value("kind") != "credentials")
        return;
    m_typedUsername = username;
    m_typedPassword = password;
    m_remember = remember;
    setQuestion({});
    m_session->answerCredentials(username, password);
}

void Backend::answerCertificate(bool accept) {
    if (!m_session || m_question.value("kind") != "certificate")
        return;
    setQuestion({});
    m_session->answerCertificate(accept);
}

void Backend::cancelQuestion() {
    if (!m_session || m_question.isEmpty())
        return;
    setQuestion({});
    m_session->cancelQuestion();
}

void Backend::setViewport(int width, int height, qreal scale) {
    const QSize viewport(width, height);
    if (viewport == m_viewport && qFuzzyCompare(scale, m_scale))
        return;
    m_viewport = viewport;
    m_scale = scale;
    m_viewportSettled.start();
}

void Backend::dismissNotice() {
    setNotice({});
}

void Backend::setQuestion(const QVariantMap &question) {
    if (question == m_question)
        return;
    m_question = question;
    emit questionChanged();
}

void Backend::setNotice(const QString &notice) {
    if (notice == m_notice)
        return;
    m_notice = notice;
    emit noticeChanged();
}
