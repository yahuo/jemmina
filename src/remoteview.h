#pragma once

#include <QPointer>
#include <QQuickItem>
#include <QSet>

#include "session.h"
#include "shortcutinhibitor.h"

// The remote desktop in the window: draws the session's latest frame, fitted
// to the item, and sends the pointer and keyboard to the session.
class RemoteView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(Session *session READ session WRITE setSession NOTIFY sessionChanged)
    // True while the host key (Right Ctrl, or Right Command) is down: the
    // keys pressed with it are the window's own (see hostKeyPressed), not
    // the remote desktop's.
    Q_PROPERTY(bool hostKeyHeld READ hostKeyHeld NOTIFY hostKeyHeldChanged)

public:
    explicit RemoteView(QQuickItem *parent = nullptr);

    Session *session() const { return m_session; }
    void setSession(Session *session);
    bool hostKeyHeld() const { return m_hostKeyHeld; }

    // The X11 keysym for a key event that didn't bring one.
    static quint32 keysymFor(int key, const QString &text);
    // Where the frame is drawn in an item of this size, in the item's units.
    static QRectF fit(const QSizeF &item, const QSize &frame, qreal devicePixelRatio);

    // The one combination a desktop never lets through to a window.
    Q_INVOKABLE void sendCtrlAltDelete();

signals:
    void sessionChanged();
    void hostKeyHeldChanged();
    void hostKeyPressed(int key);

protected:
    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *data) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    bool event(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void hoverMoveEvent(QHoverEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;

private:
    bool live() const;
    QPoint toRemote(const QPointF &position) const;
    void sendKey(QKeyEvent *event, bool down);
    void releaseKeys();
    void setHostKeyHeld(bool held);
    void updateGrab();

    QPointer<Session> m_session;
    bool m_frameChanged = false;
    bool m_hostKeyHeld = false;
    Qt::MouseButtons m_buttons;
    // The keys that are down on the remote desktop, as (keycode, keysym), to
    // let go of when the window loses the keyboard.
    QSet<QPair<quint32, quint32>> m_down;
    ShortcutInhibitor m_inhibitor;
};

// Makes RemoteView and Session known to QML, as the module Jemmina.
void registerJemminaTypes();
