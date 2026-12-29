#include "session.h"

#include <QPixmap>
#include <QThread>

#include "log.h"
#include "videoframe.h"

Session::Session(QObject *parent) : QObject(parent) {}

Session::~Session() {
    shutdown();
}

void Session::shutdown() {
    if (!m_thread)
        return;
    close();
    m_thread->wait();
    delete m_thread;
    m_thread = nullptr;
}

QImage Session::frame() const {
    QMutexLocker lock(&m_frameMutex);
    return m_frame;
}

std::shared_ptr<VideoFrame> Session::videoFrame() const {
    QMutexLocker lock(&m_frameMutex);
    return m_videoFrame;
}

QImage Session::snapshot(int longestSide) const {
    const std::shared_ptr<VideoFrame> video = videoFrame();
    return video ? video->toImage(longestSide, renderer().renderNode) : frame();
}

Session::Renderer Session::renderer() const {
    QMutexLocker lock(&m_frameMutex);
    return m_renderer;
}

void Session::setRenderer(const Renderer &renderer) {
    {
        QMutexLocker lock(&m_frameMutex);
        if (renderer == m_renderer)
            return;
        m_renderer = renderer;
    }
    rendererChanged();
}

void Session::setShown(bool shown) {
    if (m_shown.exchange(shown) != shown)
        shownChanged();
}

void Session::open(const Target &target) {
    if (m_thread)
        return;
    m_target = target;
    qCInfo(lcSession).noquote() << target.logTag << "opening, viewport" << target.viewport << "scale" << target.scale;
    m_thread = QThread::create([this] { run(); });
    connect(m_thread, &QThread::finished, this, &Session::finished);
    m_thread->start();
}

void Session::close() {
    if (m_stopping.exchange(true))
        return;
    qCInfo(lcSession).noquote() << m_target.logTag << "closing on request";
    {
        QMutexLocker lock(&m_questionMutex);
        m_questionAnswered.wakeAll();
    }
    if (m_thread)
        wake();
}

void Session::finished() {
    // Ending a session on purpose breaks its connection; that isn't an error.
    if (!stopping()) {
        QMutexLocker lock(&m_questionMutex);
        m_error = m_failure;
        m_authFailed = m_failureIsAuth;
    }
    if (stopping())
        qCInfo(lcSession).noquote() << m_target.logTag << "ended on request";
    else if (m_error.isEmpty())
        qCInfo(lcSession).noquote() << m_target.logTag << "ended by the remote side without an error";
    else
        qCInfo(lcSession).noquote() << m_target.logTag << "ended with an error:" << m_error;
    m_state = Closed;
    emit stateChanged();
}

void Session::enqueue(const Input &input) {
    if (m_state != Connected)
        return;
    {
        QMutexLocker lock(&m_inputMutex);
        // A pointer that only moved replaces the move before it, and a new
        // size or copied text the one before it, so a slow connection never
        // falls behind.
        if (!m_inputs.isEmpty()) {
            Input &last = m_inputs.last();
            const bool sameMove = input.type == last.type
                                  && ((input.type == Input::Pointer && last.buttons == input.buttons)
                                      || (input.type == Input::Drag && input.step == DragMove && last.step == DragMove));
            const bool replaces = input.type == last.type && (input.type == Input::Viewport || input.type == Input::Clipboard);
            if (sameMove || replaces) {
                last = input;
                return;
            }
        }
        m_inputs.append(input);
    }
    wake();
}

QList<Session::Input> Session::takeInputs() {
    QMutexLocker lock(&m_inputMutex);
    QList<Input> inputs;
    inputs.swap(m_inputs);
    return inputs;
}

void Session::pointer(const QPoint &position, Qt::MouseButtons buttons) {
    Input input;
    input.type = Input::Pointer;
    input.position = position;
    input.buttons = buttons;
    input.frameTag = m_frameTag;
    enqueue(input);
}

void Session::wheel(const QPoint &position, const QPoint &angleDelta) {
    Input input;
    input.type = Input::Wheel;
    input.position = position;
    input.delta = angleDelta;
    input.frameTag = m_frameTag;
    enqueue(input);
}

void Session::key(quint32 keycode, quint32 keysym, bool down) {
    Input input;
    input.type = Input::Key;
    input.keycode = keycode;
    input.keysym = keysym;
    input.down = down;
    enqueue(input);
}

void Session::setViewport(const QSize &pixels, qreal scale) {
    Input input;
    input.type = Input::Viewport;
    input.viewport = pixels;
    input.scale = scale;
    enqueue(input);
}

void Session::setClipboardText(const QString &text) {
    Input input;
    input.type = Input::Clipboard;
    input.text = text;
    enqueue(input);
}

void Session::setClipboardImage(const QByteArray &png) {
    Input input;
    input.type = Input::Clipboard;
    input.image = png;
    enqueue(input);
}

void Session::drag(DragStep step, const QPoint &position, const QStringList &files) {
    Input input;
    input.type = Input::Drag;
    input.step = step;
    input.position = position;
    input.files = files;
    input.frameTag = m_frameTag;
    enqueue(input);
}

QImage Session::opaqueCopy(const uchar *pixels, int width, int height, qsizetype stride) {
    QImage image(width, height, QImage::Format_RGB32);
    if (image.isNull())
        return image;
    for (int y = 0; y < height; ++y) {
        const auto *from = reinterpret_cast<const quint32 *>(pixels + y * stride);
        auto *to = reinterpret_cast<quint32 *>(image.scanLine(y));
        for (int x = 0; x < width; ++x)
            to[x] = from[x] | 0xff000000u;
    }
    return image;
}

void Session::publish(const QImage &frame, quint64 tag) {
    std::shared_ptr<VideoFrame> replaced;
    {
        QMutexLocker lock(&m_frameMutex);
        m_frame = frame;
        replaced.swap(m_videoFrame);
    }
    announce(frame.size(), tag);
}

void Session::publish(std::shared_ptr<VideoFrame> frame, const QSize &size, quint64 tag) {
    {
        QMutexLocker lock(&m_frameMutex);
        m_frame = QImage();
        frame.swap(m_videoFrame);
    }
    announce(size, tag);
}

void Session::announce(const QSize &size, quint64 tag) {
    QMetaObject::invokeMethod(this, [this, size, tag] {
        if (size != m_remoteSize) {
            m_remoteSize = size;
            emit remoteSizeChanged();
        }
        m_frameTag = tag;
        emit frameChanged();
    }, Qt::QueuedConnection);
}

void Session::connected() {
    QMetaObject::invokeMethod(this, [this] {
        if (m_state != Connecting)
            return;
        qCInfo(lcSession).noquote() << m_target.logTag << "connected";
        m_state = Connected;
        emit stateChanged();
    }, Qt::QueuedConnection);
}

void Session::remoteClipboard(const QString &text) {
    QMetaObject::invokeMethod(this, [this, text] {
        if (m_state == Connected)
            emit remoteClipboardChanged(text);
    }, Qt::QueuedConnection);
}

void Session::remoteClipboardImage(const QByteArray &png) {
    QMetaObject::invokeMethod(this, [this, png] {
        if (m_state == Connected)
            emit remoteClipboardImageChanged(png);
    }, Qt::QueuedConnection);
}

void Session::remoteCursor(const QImage &image, const QPoint &hotspot) {
    // A pixmap is the GUI thread's to make.
    QMetaObject::invokeMethod(this, [this, image, hotspot] {
        m_hasCursor = !image.isNull();
        m_cursor = m_hasCursor ? QCursor(QPixmap::fromImage(image), hotspot.x(), hotspot.y()) : QCursor();
        emit cursorChanged();
    }, Qt::QueuedConnection);
}

void Session::remoteCursorShown(bool shown) {
    QMetaObject::invokeMethod(this, [this, shown] {
        m_cursorHidden = !shown;
        emit cursorChanged();
    }, Qt::QueuedConnection);
}

void Session::fail(const QString &error, bool authFailed) {
    QMutexLocker lock(&m_questionMutex);
    // The first failure is the cause; what follows it is the fallout.
    if (!m_failure.isEmpty())
        return;
    m_failure = error;
    m_failureIsAuth = authFailed;
    qCInfo(lcSession).noquote() << m_target.logTag << (authFailed ? "failed, sign-in refused:" : "failed:") << error;
}

bool Session::askCredentials(bool needsUsername, QString *username, QString *password) {
    QMutexLocker lock(&m_questionMutex);
    if (stopping())
        return false;
    m_asking = true;
    emit credentialsRequested(needsUsername, *username);
    while (m_asking && !stopping())
        m_questionAnswered.wait(&m_questionMutex);
    if (m_asking || !m_accepted) {
        m_asking = false;
        return false;
    }
    *username = m_answerUsername;
    *password = m_answerPassword;
    return true;
}

bool Session::askCertificate(const QString &host, const QString &fingerprint, bool changed) {
    QMutexLocker lock(&m_questionMutex);
    if (stopping())
        return false;
    m_asking = true;
    emit certificateRequested(host, fingerprint, changed);
    while (m_asking && !stopping())
        m_questionAnswered.wait(&m_questionMutex);
    if (m_asking) {
        m_asking = false;
        return false;
    }
    return m_accepted;
}

void Session::answerCredentials(const QString &username, const QString &password) {
    QMutexLocker lock(&m_questionMutex);
    if (!m_asking)
        return;
    m_answerUsername = username;
    m_answerPassword = password;
    m_accepted = true;
    m_asking = false;
    m_questionAnswered.wakeAll();
}

void Session::answerCertificate(bool accept) {
    QMutexLocker lock(&m_questionMutex);
    if (!m_asking)
        return;
    m_accepted = accept;
    m_asking = false;
    m_questionAnswered.wakeAll();
}

void Session::cancelQuestion() {
    QMutexLocker lock(&m_questionMutex);
    if (!m_asking)
        return;
    m_accepted = false;
    m_asking = false;
    m_questionAnswered.wakeAll();
}
