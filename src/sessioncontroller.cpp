#include "sessioncontroller.h"

#include <QBuffer>
#include <QClipboard>
#include <QCryptographicHash>
#include <QGuiApplication>
#include <QImage>
#include <QMimeData>
#include <QPointer>
#include <QUrl>
#include <algorithm>

#include "log.h"

namespace {

// Copied text or an image larger than this, in bytes, stays on the machine it
// was copied on.
constexpr qsizetype largestSharedClipboard = 16 * 1024 * 1024;

// Files copied in a file manager carry file:// URLs (or gnome-copied-files)
// alongside plain-text paths; no session shares clipboard files, so they stay
// local rather than landing on the remote desktop as plain text.
bool hasCopiedFiles(const QMimeData *data) {
    if (!data)
        return false;
    if (data->hasFormat("x-special/gnome-copied-files"))
        return true;
    if (!data->hasUrls())
        return false;
    const QList<QUrl> urls = data->urls();
    return std::any_of(urls.cbegin(), urls.cend(), [](const QUrl &url) { return url.isLocalFile(); });
}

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
    m_thumbnailTimer.setSingleShot(true);
    connect(&m_thumbnailTimer, &QTimer::timeout, this, &SessionController::captureThumbnail);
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
    m_connectedOnce = false;
    m_thumbnailTried = false;
    m_sharedText.clear();
    m_sharedImage.clear();
    connect(m_session, &Session::stateChanged, this, &SessionController::sessionStateChanged);
    connect(m_session, &Session::frameChanged, this, &SessionController::sessionFrameChanged);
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
        m_connectedOnce = true;
        const auto *connection = m_connections->find(m_sessionId);
        if (connection && connection->loginRevision == m_loginRevision) {
            if (m_remember && !m_typedPassword.isEmpty())
                m_secrets->store(m_sessionId, connection->title(), m_typedPassword);
            if (connection->username.isEmpty() && !m_typedUsername.isEmpty())
                m_connections->setUsername(m_sessionId, m_typedUsername);
            m_connections->setRunsLinux(m_sessionId, m_session->remoteRunsLinux());
            m_connections->touch(m_sessionId);
        }
        // The window may have settled on its size while this was connecting.
        sendViewport();
        localClipboardChanged();
        if (!m_session->frame().isNull() || m_session->videoFrame())
            m_thumbnailTimer.start(150);
    } else if (m_session->state() == Session::Closed) {
        m_thumbnailTimer.stop();
        captureThumbnail();
        m_connectedOnce = false;
        m_thumbnailTried = false;
        setQuestion({});
        m_skipSavedPassword = m_session->authFailed();
        // An ended session closes its window; a failed one stays, to say why.
        if (m_session->error().isEmpty())
            closeSession("the session ended without an error");
    }
}

void SessionController::localClipboardChanged() {
    if (!m_session || m_session->state() != Session::Connected)
        return;
    const QClipboard *clipboard = QGuiApplication::clipboard();
    const QMimeData *data = clipboard->mimeData();
    if (hasCopiedFiles(data)) {
        m_sharedText.clear();
        m_sharedImage.clear();
        return;
    }
    if (m_session->sharesImages()) {
        const QByteArray png = copiedPng(data);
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
    m_thumbnailTimer.stop();
    captureThumbnail();
    m_connectedOnce = false;
    m_thumbnailTried = false;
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

void SessionController::sessionFrameChanged() {
    if (!m_connectedOnce || m_thumbnailTried || m_thumbnailTimer.isActive() || !m_session)
        return;
    if (!m_session->frame().isNull() || m_session->videoFrame())
        m_thumbnailTimer.start(150);
}

// Once shortly after the first frame, in case the app never gets to close the
// session, and once more as it closes.
void SessionController::captureThumbnail() {
    if (!m_connectedOnce || !m_session)
        return;
    const auto *connection = m_connections->find(m_sessionId);
    if (!connection || connection->loginRevision != m_loginRevision)
        return;
    // Tried is enough: a picture that cannot be had is not asked for on every frame.
    m_thumbnailTried = true;
    m_connections->saveThumbnail(m_sessionId, m_session->snapshot(ConnectionStore::maxThumbnailSide));
}

void SessionController::setQuestion(const QVariantMap &question) {
    if (question == m_question)
        return;
    m_question = question;
    emit questionChanged();
}
