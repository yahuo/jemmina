#include "remoteview.h"

#include <QQuickWindow>
#include <QSGImageNode>
#include <QtQml>

namespace {

// The host key, by XKB keycode (evdev's plus 8) and by keysym: Right Ctrl,
// and Right Command, for a Mac's keyboard has no Right Ctrl.
bool isHostKey(quint32 keycode, quint32 keysym) {
    return keycode == 105 || keycode == 134 || keysym == 0xffe4 || keysym == 0xffec || keysym == 0xffe8;
}

} // namespace

void registerJemminaTypes() {
    qmlRegisterType<RemoteView>("Jemmina", 1, 0, "RemoteView");
    qmlRegisterUncreatableType<Session>("Jemmina", 1, 0, "Session", "Sessions are opened by the backend");
}

RemoteView::RemoteView(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    setAcceptedMouseButtons(Qt::AllButtons);
    setAcceptHoverEvents(true);
}

void RemoteView::setSession(Session *session) {
    if (session == m_session)
        return;
    if (m_session)
        m_session->disconnect(this);
    releaseKeys();
    m_buttons = {};
    setHostKeyHeld(false);
    m_session = session;
    if (session) {
        connect(session, &Session::frameChanged, this, [this] {
            m_frameChanged = true;
            update();
        });
        connect(session, &Session::stateChanged, this, [this] {
            if (!live()) {
                m_down.clear();
                setHostKeyHeld(false);
            }
            updateGrab();
        });
    }
    updateGrab();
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

QSGNode *RemoteView::updatePaintNode(QSGNode *node, UpdatePaintNodeData *) {
    const QImage frame = m_session ? m_session->frame() : QImage();
    if (frame.isNull()) {
        delete node;
        return nullptr;
    }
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
    const qreal ratio = window()->effectiveDevicePixelRatio();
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

    if (isHostKey(keycode, keysym)) {
        setHostKeyHeld(down);
        return;
    }
    if (m_hostKeyHeld) {
        if (down && !event->isAutoRepeat())
            emit hostKeyPressed(event->key());
        return;
    }
    // A key held down repeats as presses; the release comes once, at the end.
    if (!down && event->isAutoRepeat())
        return;
    if (down)
        m_down.insert({keycode, keysym});
    else
        m_down.remove({keycode, keysym});
    m_session->key(keycode, keysym, down);
}

void RemoteView::keyPressEvent(QKeyEvent *event) {
    sendKey(event, true);
}

void RemoteView::keyReleaseEvent(QKeyEvent *event) {
    sendKey(event, false);
}

void RemoteView::releaseKeys() {
    if (live())
        for (const auto &key : std::as_const(m_down))
            m_session->key(key.first, key.second, false);
    m_down.clear();
}

void RemoteView::setHostKeyHeld(bool held) {
    if (held == m_hostKeyHeld)
        return;
    m_hostKeyHeld = held;
    emit hostKeyHeldChanged();
}

void RemoteView::focusInEvent(QFocusEvent *event) {
    QQuickItem::focusInEvent(event);
    updateGrab();
}

void RemoteView::focusOutEvent(QFocusEvent *event) {
    // Otherwise a key held while the window lost the keyboard stays down there.
    releaseKeys();
    setHostKeyHeld(false);
    QQuickItem::focusOutEvent(event);
    updateGrab();
}

// While the remote desktop has the keyboard, the compositor is asked to
// leave its own shortcuts alone (Super and the rest), so they reach it.
void RemoteView::updateGrab() {
    if (window())
        m_inhibitor.setInhibited(window(), live() && hasActiveFocus());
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
    m_buttons = event->buttons();
    m_session->pointer(toRemote(event->position()), m_buttons);
}

void RemoteView::mouseMoveEvent(QMouseEvent *event) {
    if (live())
        m_session->pointer(toRemote(event->position()), m_buttons);
}

void RemoteView::mouseReleaseEvent(QMouseEvent *event) {
    if (!live())
        return;
    m_buttons = event->buttons();
    m_session->pointer(toRemote(event->position()), m_buttons);
}

void RemoteView::hoverMoveEvent(QHoverEvent *event) {
    if (live())
        m_session->pointer(toRemote(event->position()), m_buttons);
}

void RemoteView::wheelEvent(QWheelEvent *event) {
    if (live())
        m_session->wheel(toRemote(event->position()), event->angleDelta());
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
