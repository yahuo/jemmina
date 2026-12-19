#include "sessioncontroller.h"

#include <QBuffer>
#include <QClipboard>
#include <QCryptographicHash>
#include <QGuiApplication>
#include <QImage>
#include <QMimeData>
#include <QPointer>

#include "log.h"
#include "macapps.h"

namespace {

// Copied text or an image larger than this, in bytes, stays on the machine it
// was copied on.
constexpr qsizetype largestSharedClipboard = 16 * 1024 * 1024;

// The image on the clipboard as a PNG: its own bytes when it is one, else
// encoded. Empty without an image, or when text was copied with it, which
// is what a session takes then.
QByteArray copiedPng(const QMimeData *data) {
    if (!data || data->hasText() || !(data->hasFormat("image/png") || data->hasImage()))
        return {};
    QByteArray png = data->data("image/png");
    if (png.isEmpty()) {
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        qvariant_cast<QImage>(data->imageData()).save(&buffer, "PNG");
    }
    return png;
}

} // namespace

SessionController::SessionController(const QString &id, ConnectionStore *connections, SecretStore *secrets,
                                     SessionFactory factory, QObject *sessionParent, QObject *parent)
    : QObject(parent), m_connections(connections), m_secrets(secrets), m_factory(std::move(factory)),
      m_sessionParent(sessionParent), m_sessionId(id) {
    snapshotConnection();

    // Dragging a window's edge passes through many sizes; the remote desktop
    // is resized once, to the one it ends on.
    m_viewportSettled.setSingleShot(true);
    m_viewportSettled.setInterval(300);
    connect(&m_viewportSettled, &QTimer::timeout, this, [this] {
        if (m_session)
            sendViewport();
    });
    connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, this, &SessionController::localClipboardChanged);
}

SessionController::~SessionController() {
    delete m_session;
}

QString SessionController::sessionTitle() const {
    return m_sessionId.isEmpty() ? QString() : m_title;
}

QString SessionController::sessionProtocol() const {
    return m_sessionId.isEmpty() ? QString() : m_protocol;
}

void SessionController::open() {
    m_skipSavedPassword = false;
    retry();
}

void SessionController::requestActivate() {
    emit activateRequested();
}

void SessionController::openApp(const QString &bundleId) {
    m_app = bundleId;
    if (m_session && m_session->state() == Session::Connected)
        bringAppUp();
}

void SessionController::retry() {
    if (m_sessionId.isEmpty() || !m_connections->find(m_sessionId))
        return;
    const bool asksAgain = m_skipSavedPassword;
    const QString id = m_sessionId;
    drop();
    m_sessionId = id;
    snapshotConnection();
    emit sessionChanged();

    const int opening = ++m_opening;
    if (asksAgain || m_protocol == "omarchy") {
        start({});
        return;
    }
    QPointer<SessionController> self(this);
    m_secrets->lookup(id, [self, opening, id](const QString &password) {
        if (self && opening == self->m_opening && id == self->m_sessionId && !self->m_session)
            self->start(password);
    });
}

void SessionController::start(const QString &password) {
    const auto *connection = m_connections->find(m_sessionId);
    if (!connection || connection->loginRevision != m_loginRevision) {
        closeSession("the connection was removed or its sign-in changed");
        return;
    }
    Session::Target target;
    if (!ConnectionStore::parseAddress(connection->address, &target.host, &target.port)
        || (m_protocol == "omarchy" && target.port != 0)) {
        closeSession("the address is not valid");
        return;
    }
    if (target.port == 0)
        target.port = ConnectionStore::defaultPort(connection->protocol);
    target.username = connection->username;
    target.domain = connection->domain;
    target.password = password;
    target.viewport = m_viewport;
    target.scale = m_scale;
    target.logTag = sessionLogTag(m_sessionId, m_protocol);

    m_session = m_factory(connection->protocol);
    if (!m_session) {
        emit noticeRequested(tr("Jemmina does not know the protocol of this connection."));
        closeSession("the protocol is unknown");
        return;
    }
    m_session->setParent(m_sessionParent ? m_sessionParent : this);
    m_typedUsername.clear();
    m_typedPassword.clear();
    m_remember = false;
    m_sharedText.clear();
    m_sharedImage.clear();
    connect(m_session, &Session::stateChanged, this, &SessionController::sessionStateChanged);
    connect(m_session, &Session::remoteClipboardChanged, this, &SessionController::remoteClipboardChanged);
    connect(m_session, &Session::remoteClipboardImageChanged, this, &SessionController::remoteClipboardImageChanged);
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

void SessionController::sessionStateChanged() {
    if (m_session->state() == Session::Connected) {
        const auto *connection = m_connections->find(m_sessionId);
        if (connection && connection->loginRevision == m_loginRevision) {
            if (m_remember && !m_typedPassword.isEmpty())
                m_secrets->store(m_sessionId, connection->title(), m_typedPassword);
            if (connection->username.isEmpty() && !m_typedUsername.isEmpty())
                m_connections->setUsername(m_sessionId, m_typedUsername);
            m_connections->touch(m_sessionId);
        }
        // The window may have settled on its size while this was connecting.
        sendViewport();
        localClipboardChanged();
        bringAppUp();
    } else if (m_session->state() == Session::Closed) {
        setQuestion({});
        m_skipSavedPassword = m_session->authFailed();
        // An ended session closes its window; a failed one stays, to say why.
        if (m_session->error().isEmpty())
            closeSession("the session ended without an error");
    }
}

// The Mac is told over ssh, beside the session. When that fails the desktop
// stays up as it is, and the log says why. A window that comes up smaller
// than the Mac's display, which is as large as this window, is made to fill
// it: with the keys macOS has for that, Fn Control F, typed in the session.
void SessionController::bringAppUp() {
    if (m_app.isEmpty())
        return;
    const QString tag = sessionLogTag(m_sessionId, m_protocol), app = m_app;
    m_app.clear();
    // ssh goes where the connection says now, which is no longer where this
    // desktop was opened once its sign-in has changed, and no Mac at all
    // once its protocol has.
    const auto *connection = m_connections->find(m_sessionId);
    if (!connection || connection->protocol != "applehp" || connection->loginRevision != m_loginRevision) {
        qCWarning(lcSession).noquote() << tag << "the Mac was not asked to bring up" << app
                                       << "because the connection was removed or changed";
        return;
    }
    const QPointer<Session> session = m_session;
    MacApps::open(*connection, app, this, [this, session, tag, app](const QString &problem, bool small) {
        if (!problem.isEmpty()) {
            qCWarning(lcSession).noquote() << tag << "the Mac did not bring up" << app << "because:" << problem;
            return;
        }
        // The desktop the application came up on, and still up.
        const bool fills = small && session && session == m_session && session->state() == Session::Connected;
        qCInfo(lcSession).noquote() << tag << "the Mac brought up" << app << (fills ? "and is told to fill its window" : "");
        if (!fills)
            return;
        // Fn, Control and F, by the keycodes XKB has for them.
        static const quint32 keys[] = {472, 37, 41};
        for (const quint32 key : keys)
            session->key(key, 0, true);
        for (int i = 2; i >= 0; --i)
            session->key(keys[i], 0, false);
    });
}

void SessionController::localClipboardChanged() {
    if (!m_session || m_session->state() != Session::Connected)
        return;
    const QClipboard *clipboard = QGuiApplication::clipboard();
    if (m_session->sharesImages()) {
        const QByteArray png = copiedPng(clipboard->mimeData());
        if (!png.isEmpty()) {
            const QByteArray digest = QCryptographicHash::hash(png, QCryptographicHash::Sha256);
            if (png.size() > largestSharedClipboard || digest == m_sharedImage)
                return;
            m_sharedImage = digest;
            m_sharedText.clear();
            m_session->setClipboardImage(png);
            return;
        }
    }
    const QString text = clipboard->text();
    if (text.isEmpty()) {
        m_sharedText.clear();
        m_sharedImage.clear();
        return;
    }
    if (text == m_sharedText || text.toUtf8().size() > largestSharedClipboard)
        return;
    m_sharedText = text;
    m_sharedImage.clear();
    m_session->setClipboardText(text);
}

void SessionController::remoteClipboardChanged(const QString &text) {
    if (text.isEmpty())
        return;
    m_sharedText = text;
    m_sharedImage.clear();
    QClipboard *clipboard = QGuiApplication::clipboard();
    if (clipboard->text() != text)
        clipboard->setText(text);
}

// The PNG as it came: an application that pastes images asks for it by that
// name, and nothing is decoded here to hold it.
void SessionController::remoteClipboardImageChanged(const QByteArray &png) {
    const QByteArray digest = QCryptographicHash::hash(png, QCryptographicHash::Sha256);
    if (png.isEmpty() || digest == m_sharedImage)
        return;
    m_sharedImage = digest;
    m_sharedText.clear();
    auto *data = new QMimeData;
    data->setData("image/png", png);
    QGuiApplication::clipboard()->setMimeData(data);
}

void SessionController::snapshotConnection() {
    if (m_sessionId.isEmpty())
        return;
    const auto *connection = m_connections->find(m_sessionId);
    if (!connection)
        return;
    m_title = connection->title();
    m_protocol = connection->protocol;
    m_loginRevision = connection->loginRevision;
}

void SessionController::sendViewport() {
    qCInfo(lcSession).noquote() << sessionLogTag(m_sessionId, m_protocol) << "viewport" << m_viewport << "scale" << m_scale;
    m_session->setViewport(m_viewport, m_scale);
}

void SessionController::closeSession(const QString &reason) {
    if (m_sessionId.isEmpty() && !m_session)
        return;
    qCInfo(lcSession).noquote() << sessionLogTag(m_sessionId, m_protocol) << "closing the window:"
                                << (reason.isEmpty() ? QStringLiteral("no reason given") : reason);
    drop();
    emit sessionChanged();
    emit closed();
}

void SessionController::drop() {
    ++m_opening;
    m_viewportSettled.stop();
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

void SessionController::answerCredentials(const QString &username, const QString &password, bool remember) {
    if (!m_session || m_question.value("kind") != "credentials")
        return;
    m_typedUsername = username;
    m_typedPassword = password;
    m_remember = remember;
    setQuestion({});
    m_session->answerCredentials(username, password);
}

void SessionController::answerCertificate(bool accept) {
    if (!m_session || m_question.value("kind") != "certificate")
        return;
    setQuestion({});
    m_session->answerCertificate(accept);
}

void SessionController::cancelQuestion() {
    if (!m_session || m_question.isEmpty())
        return;
    setQuestion({});
    m_session->cancelQuestion();
}

void SessionController::setViewport(int width, int height, qreal scale) {
    const QSize viewport(width, height);
    if (viewport == m_viewport && qFuzzyCompare(scale, m_scale))
        return;
    m_viewport = viewport;
    m_scale = scale;
    if (m_session)
        m_viewportSettled.start();
}

void SessionController::setQuestion(const QVariantMap &question) {
    if (question == m_question)
        return;
    m_question = question;
    emit questionChanged();
}
