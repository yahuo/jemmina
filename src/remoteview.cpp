#include "remoteview.h"

#include <QMimeData>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QtQml>

#include "videoframe.h"
#include "videonode.h"

namespace {

// The host key, by XKB keycode (evdev's plus 8) and by keysym: Right Ctrl,
// and Right Command, for a Mac's keyboard has no Right Ctrl.
bool isHostKey(quint32 keycode, quint32 keysym) {
    return keycode == 105 || keycode == 134 || keysym == 0xffe4 || keysym == 0xffec || keysym == 0xffe8;
}

// Shift+Esc hands shortcuts back to the local compositor (and takes them back
// on a second press), matching Omarchy's Remote Omarchy (gliff).
bool isReleaseShortcut(const QKeyEvent *event) {
    if (event->key() != Qt::Key_Escape)
        return false;
    const Qt::KeyboardModifiers mods =
        event->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
    return mods == Qt::ShiftModifier;
}

bool isUnmodified(const QKeyEvent *event) {
    return (event->modifiers()
            & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier | Qt::GroupSwitchModifier))
           == Qt::NoModifier;
}

bool isAltGr(int key, quint32 keysym) {
    return key == Qt::Key_AltGr || keysym == 0xfe03;
}

// Identifies a physical key across press/repeat/release even when modifiers
// change the Qt key, falling back to the Qt key when no scan code is present.
quint64 keyToken(const QKeyEvent *event) {
    if (const quint32 code = event->nativeScanCode())
        return code;
    return (quint64(1) << 32) | quint32(event->key());
}

// The files of this machine among what is being dragged.
QStringList localFiles(const QMimeData *data) {
    QStringList files;
    if (data->hasUrls()) {
        for (const QUrl &url : data->urls())
            if (url.isLocalFile())
                files << url.toLocalFile();
    }
    return files;
}

} // namespace

void registerJemminaTypes() {
    qmlRegisterType<RemoteView>("Jemmina", 1, 0, "RemoteView");
    qmlRegisterUncreatableType<Session>("Jemmina", 1, 0, "Session", "Sessions are opened by the backend");
}

RemoteView::RemoteView(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    setFlag(ItemAcceptsDrops);
    setAcceptedMouseButtons(Qt::AllButtons);
    setAcceptHoverEvents(true);
}

void RemoteView::setSession(Session *session) {
    if (session == m_session)
        return;
    if (m_session)
        m_session->disconnect(this);
    releaseKeys();
    releaseButtons();
    m_swallowedKeys.clear();
    m_swallowedButtons = {};
    m_lastPointer = {};
    m_altGrHeld = false;
    setHostKeyHeld(false);
    setShortcutsReleased(false);
    m_session = session;
    if (session) {
        connect(session, &Session::frameChanged, this, [this] {
            m_frameChanged = true;
            update();
        });
        connect(session, &Session::stateChanged, this, [this] {
            if (!live()) {
                m_down.clear();
                m_swallowedKeys.clear();
                m_buttons = {};
                m_swallowedButtons = {};
                m_altGrHeld = false;
                setHostKeyHeld(false);
                setShortcutsReleased(false);
            }
            updateGrab();
            updateCursor();
        });
        connect(session, &Session::cursorChanged, this, &RemoteView::updateCursor);
    }
    describeWindow();
    updateGrab();
    updateCursor();
    m_frameChanged = true;
    update();
    emit sessionChanged();
}

bool RemoteView::live() const {
    return m_session && m_session->state() == Session::Connected;
}

QRectF RemoteView::fit(const QSizeF &item, const QSize &frame, qreal devicePixelRatio) {
    if (frame.isEmpty() || item.isEmpty())
        return {};
    // A frame as large as the item, pixel for pixel, fills it exactly.
    const QSizeF natural = QSizeF(frame) / devicePixelRatio;
    const qreal scale = qMin(item.width() / natural.width(), item.height() / natural.height());
    const QSizeF size = natural * scale;
    return QRectF(QPointF((item.width() - size.width()) / 2, (item.height() - size.height()) / 2), size);
}

// The frame is an image, drawn as a texture made of it, or a video frame as
// its decoder left it, which a VideoNode draws itself.
QSGNode *RemoteView::updatePaintNode(QSGNode *node, UpdatePaintNodeData *) {
    const std::shared_ptr<VideoFrame> video = m_session ? m_session->videoFrame() : nullptr;
    const QImage frame = m_session && !video ? m_session->frame() : QImage();
    const qreal ratio = window()->effectiveDevicePixelRatio();
    auto *videoNode = dynamic_cast<VideoNode *>(node);
    const bool drawsVideo = video && window()->rendererInterface()->graphicsApi() == QSGRendererInterface::OpenGL;
    if (node && (drawsVideo != bool(videoNode) || (!drawsVideo && frame.isNull()))) {
        delete node;
        node = videoNode = nullptr;
    }
    if (drawsVideo) {
        if (!videoNode)
            videoNode = new VideoNode(window());
        const QSize shape(video->frame.width, video->frame.height);
        const QRectF area = fit(size(), shape, ratio);
        videoNode->setFrame(video);
        videoNode->setRect(area, qAbs(area.width() * ratio - shape.width()) >= 1);
        videoNode->markDirty(QSGNode::DirtyMaterial);
        return videoNode;
    }
    if (frame.isNull())
        return nullptr;
    auto *image = static_cast<QSGImageNode *>(node);
    if (!image) {
        image = window()->createImageNode();
        image->setOwnsTexture(true);
        m_frameChanged = true;
    }
    if (m_frameChanged) {
        image->setTexture(window()->createTextureFromImage(frame));
        m_frameChanged = false;
    }
    const QRectF area = fit(size(), frame.size(), ratio);
    image->setRect(area);
    // Pixel for pixel when the frame fits as it is, smoothed when scaled.
    const bool exact = qAbs(area.width() * ratio - frame.width()) < 1;
    image->setFiltering(exact ? QSGTexture::Nearest : QSGTexture::Linear);
    return image;
}

void RemoteView::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) {
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    update();
}

void RemoteView::itemChange(ItemChange change, const ItemChangeData &data) {
    QQuickItem::itemChange(change, data);
    if (change != ItemSceneChange)
        return;
    if (m_watched)
        m_watched->removeEventFilter(this);
    m_watched = data.window;
    m_wasVisible = false;
    if (m_watched)
        m_watched->installEventFilter(this);
    describeWindow();
}

// The window says nothing when it is covered or uncovered but this.
bool RemoteView::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::Expose || event->type() == QEvent::WindowStateChange || event->type() == QEvent::Show
        || event->type() == QEvent::Hide)
        QMetaObject::invokeMethod(this, &RemoteView::describeWindow, Qt::QueuedConnection);
    return QQuickItem::eventFilter(watched, event);
}

void RemoteView::describeWindow() {
    if (!m_session)
        return;
    const QQuickWindow *shownIn = window();
    if (shownIn)
        m_session->setRenderer(VideoNode::renderer(shownIn));
    if (shownIn && shownIn->isVisible())
        m_wasVisible = true;
    // Only a window that was shown can be hidden: closed, minimized, or covered
    // so that the compositor stopped asking for its frames.
    m_session->setShown(!shownIn || !m_wasVisible
                        || (shownIn->isVisible() && shownIn->isExposed() && shownIn->visibility() != QWindow::Minimized));
}

void RemoteView::updateCursor() {
    if (live() && !m_shortcutsReleased && m_session->hasCursor())
        setCursor(m_session->cursor());
    else
        unsetCursor();
}

QPoint RemoteView::toRemote(const QPointF &position) const {
    const QSize remote = m_session->remoteSize();
    const qreal ratio = window() ? window()->effectiveDevicePixelRatio() : 1;
    const QRectF area = fit(size(), remote, ratio);
    if (area.isEmpty())
        return {};
    const int x = int((position.x() - area.x()) / area.width() * remote.width());
    const int y = int((position.y() - area.y()) / area.height() * remote.height());
    return QPoint(qBound(0, x, remote.width() - 1), qBound(0, y, remote.height() - 1));
}

bool RemoteView::event(QEvent *event) {
    // Every key belongs to the remote desktop while it is connected, so the
    // window's shortcuts never take one first.
    if (event->type() == QEvent::ShortcutOverride && live()) {
        event->accept();
        return true;
    }
    return QQuickItem::event(event);
}

void RemoteView::sendKey(QKeyEvent *event, bool down) {
    if (!live()) {
        event->ignore();
        return;
    }
    const quint32 keycode = event->nativeScanCode();
    quint32 keysym = event->nativeVirtualKey();
    if (!keysym)
        keysym = keysymFor(event->key(), event->text());

    // A key held down repeats as presses; the release comes once, at the end.
    // Ignore auto-repeat releases before touching swallowed-key state so a
    // locally held key stays swallowed across recapture.
    if (!down && event->isAutoRepeat())
        return;
    if (isAltGr(event->key(), keysym))
        m_altGrHeld = down;
    const quint64 token = keyToken(event);
    if (!m_hostKeyHeld && down && isReleaseShortcut(event)) {
        if (!event->isAutoRepeat()) {
            m_swallowedKeys.insert(token);
            setShortcutsReleased(!m_shortcutsReleased);
        }
        return;
    }
    if (m_shortcutsReleased) {
        if (down) {
            m_swallowedKeys.insert(token);
            if (!event->isAutoRepeat() && isUnmodified(event) && !m_altGrHeld)
                emit hostKeyPressed(event->key());
        } else {
            m_swallowedKeys.remove(token);
        }
        return;
    }
    if (isHostKey(keycode, keysym)) {
        setHostKeyHeld(down);
        return;
    }
    if (m_hostKeyHeld) {
        if (down) {
            m_swallowedKeys.insert(token);
            if (!event->isAutoRepeat())
                emit hostKeyPressed(event->key());
        } else {
            m_swallowedKeys.remove(token);
        }
        return;
    }
    if (down && event->isAutoRepeat() && m_swallowedKeys.contains(token))
        return;
    if (!down && m_swallowedKeys.remove(token))
        return;
    if (down) {
        m_swallowedKeys.remove(token);
        m_down.insert({keycode, keysym}, token);
    } else {
        m_down.remove({keycode, keysym});
    }
    m_session->key(keycode, keysym, down);
}

void RemoteView::keyPressEvent(QKeyEvent *event) {
    sendKey(event, true);
}

void RemoteView::keyReleaseEvent(QKeyEvent *event) {
    sendKey(event, false);
}

void RemoteView::releaseKeys(bool swallowFutureReleases) {
    if (live()) {
        for (auto it = m_down.cbegin(); it != m_down.cend(); ++it) {
            m_session->key(it.key().first, it.key().second, false);
            if (swallowFutureReleases)
                m_swallowedKeys.insert(it.value());
        }
    }
    m_down.clear();
}

void RemoteView::releaseButtons(bool swallowFutureReleases) {
    if (live() && m_buttons != Qt::NoButton) {
        m_session->pointer(m_lastPointer, Qt::NoButton);
        if (swallowFutureReleases)
            m_swallowedButtons |= m_buttons;
    }
    m_buttons = {};
}

void RemoteView::setHostKeyHeld(bool held) {
    if (held == m_hostKeyHeld)
        return;
    m_hostKeyHeld = held;
    emit hostKeyHeldChanged();
}

void RemoteView::setShortcutsReleased(bool released) {
    if (released == m_shortcutsReleased)
        return;
    if (released) {
        releaseKeys(true);
        releaseButtons(true);
        setHostKeyHeld(false);
    }
    m_shortcutsReleased = released;
    updateGrab();
    updateCursor();
    emit shortcutsReleasedChanged();
}

void RemoteView::toggleShortcutsReleased() {
    if (live())
        setShortcutsReleased(!m_shortcutsReleased);
}

void RemoteView::focusInEvent(QFocusEvent *event) {
    QQuickItem::focusInEvent(event);
    updateGrab();
}

void RemoteView::focusOutEvent(QFocusEvent *event) {
    // Otherwise a key held while the window lost the keyboard stays down there.
    releaseKeys();
    m_swallowedKeys.clear();
    m_swallowedButtons = {};
    m_altGrHeld = false;
    setHostKeyHeld(false);
    QQuickItem::focusOutEvent(event);
    updateGrab();
}

// While the remote desktop has the keyboard, the compositor is asked to
// leave its own shortcuts alone (Super and the rest), so they reach it.
void RemoteView::updateGrab() {
    if (window())
        m_inhibitor.setInhibited(window(), live() && hasActiveFocus() && !m_shortcutsReleased);
}

void RemoteView::sendCtrlAltDelete() {
    if (!live())
        return;
    // Left Ctrl, Left Alt and Delete, as (XKB keycode, keysym).
    static const QPair<quint32, quint32> keys[] = {{37, 0xffe3}, {64, 0xffe9}, {119, 0xffff}};
    for (const auto &key : keys)
        m_session->key(key.first, key.second, true);
    for (auto key = std::rbegin(keys); key != std::rend(keys); ++key)
        m_session->key(key->first, key->second, false);
}

void RemoteView::mousePressEvent(QMouseEvent *event) {
    forceActiveFocus(Qt::MouseFocusReason);
    if (!live())
        return;
    if (m_shortcutsReleased) {
        m_swallowedButtons |= event->button();
        setShortcutsReleased(false);
        return;
    }
    m_swallowedButtons &= ~event->button();
    m_buttons = event->buttons() & ~m_swallowedButtons;
    m_lastPointer = toRemote(event->position());
    m_session->pointer(m_lastPointer, m_buttons);
}

void RemoteView::mouseMoveEvent(QMouseEvent *event) {
    if (live() && !m_shortcutsReleased) {
        m_lastPointer = toRemote(event->position());
        m_session->pointer(m_lastPointer, m_buttons);
    }
}

void RemoteView::mouseReleaseEvent(QMouseEvent *event) {
    m_swallowedButtons &= ~event->button();
    if (!live() || m_shortcutsReleased)
        return;
    const Qt::MouseButtons buttons = event->buttons() & ~m_swallowedButtons;
    if (m_buttons == buttons)
        return;
    m_buttons = buttons;
    m_lastPointer = toRemote(event->position());
    m_session->pointer(m_lastPointer, m_buttons);
}

void RemoteView::hoverMoveEvent(QHoverEvent *event) {
    if (live() && !m_shortcutsReleased) {
        m_lastPointer = toRemote(event->position());
        m_session->pointer(m_lastPointer, m_buttons);
    }
}

void RemoteView::wheelEvent(QWheelEvent *event) {
    if (live() && !m_shortcutsReleased)
        m_session->wheel(toRemote(event->position()), event->angleDelta());
}

// Files dragged in from this machine are the session's to take: it hears
// where they are until they leave or are dropped.
void RemoteView::dragEnterEvent(QDragEnterEvent *event) {
    const QStringList files = live() && m_session->takesFiles() ? localFiles(event->mimeData()) : QStringList();
    if (files.isEmpty()) {
        event->ignore();
        return;
    }
    event->setDropAction(Qt::CopyAction);
    event->accept();
    m_session->drag(Session::DragEnter, toRemote(event->position()), files);
}

void RemoteView::dragMoveEvent(QDragMoveEvent *event) {
    event->setDropAction(Qt::CopyAction);
    event->accept();
    if (live())
        m_session->drag(Session::DragMove, toRemote(event->position()));
}

void RemoteView::dragLeaveEvent(QDragLeaveEvent *) {
    if (live())
        m_session->drag(Session::DragLeave);
}

void RemoteView::dropEvent(QDropEvent *event) {
    event->setDropAction(Qt::CopyAction);
    event->accept();
    if (live())
        m_session->drag(Session::Drop, toRemote(event->position()), localFiles(event->mimeData()));
}

quint32 RemoteView::keysymFor(int key, const QString &text) {
    // The keys without text, by the X11 keysym each has.
    static const QHash<int, quint32> named = {
        {Qt::Key_Backspace, 0xff08}, {Qt::Key_Tab, 0xff09},       {Qt::Key_Backtab, 0xfe20},  {Qt::Key_Return, 0xff0d},
        {Qt::Key_Enter, 0xff8d},     {Qt::Key_Escape, 0xff1b},    {Qt::Key_Delete, 0xffff},   {Qt::Key_Insert, 0xff63},
        {Qt::Key_Home, 0xff50},      {Qt::Key_End, 0xff57},       {Qt::Key_PageUp, 0xff55},   {Qt::Key_PageDown, 0xff56},
        {Qt::Key_Left, 0xff51},      {Qt::Key_Up, 0xff52},        {Qt::Key_Right, 0xff53},    {Qt::Key_Down, 0xff54},
        {Qt::Key_Shift, 0xffe1},     {Qt::Key_Control, 0xffe3},   {Qt::Key_Alt, 0xffe9},      {Qt::Key_AltGr, 0xfe03},
        {Qt::Key_Meta, 0xffeb},      {Qt::Key_Super_L, 0xffeb},   {Qt::Key_Super_R, 0xffec},  {Qt::Key_Menu, 0xff67},
        {Qt::Key_CapsLock, 0xffe5},  {Qt::Key_NumLock, 0xff7f},   {Qt::Key_ScrollLock, 0xff14}, {Qt::Key_Pause, 0xff13},
        {Qt::Key_Print, 0xff61},     {Qt::Key_Space, 0x0020},
    };
    if (const quint32 keysym = named.value(key))
        return keysym;
    if (key >= Qt::Key_F1 && key <= Qt::Key_F35)
        return 0xffbe + (key - Qt::Key_F1);
    // A character is its own keysym in Latin-1, and its code point plus
    // 0x01000000 beyond it.
    if (!text.isEmpty()) {
        const char32_t character = text.toUcs4().constFirst();
        if (character >= 0x20 && character <= 0x7e)
            return character;
        if (character >= 0xa0 && character <= 0xff)
            return character;
        if (character > 0xff)
            return 0x01000000 | character;
    }
    // With Ctrl down a letter's text is a control character: go by the key.
    if (key >= Qt::Key_A && key <= Qt::Key_Z)
        return 'a' + (key - Qt::Key_A);
    if (key >= 0x20 && key <= 0x7e)
        return key;
    return 0;
}
