#pragma once

#include <QHash>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSet>

#include "session.h"
#include "shortcutinhibitor.h"

// The remote desktop in the window: draws the session's latest frame, fitted
// to the item, and sends the pointer, the keyboard and dropped files to the
// session. It wears the remote pointer's shape when the session brings one.
class RemoteView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(Session *session READ session WRITE setSession NOTIFY sessionChanged)
    // True while the host key (Right Ctrl, or Right Command) is down: the
    // keys pressed with it are the window's own (see hostKeyPressed), not
    // the remote desktop's.
    Q_PROPERTY(bool hostKeyHeld READ hostKeyHeld NOTIFY hostKeyHeldChanged)
    // True after Shift+Esc hands shortcuts back to the local compositor, until
    // the user clicks the remote desktop or presses Shift+Esc again.
    Q_PROPERTY(bool shortcutsReleased READ shortcutsReleased NOTIFY shortcutsReleasedChanged)

public:
    explicit RemoteView(QQuickItem *parent = nullptr);

    Session *session() const { return m_session; }
    void setSession(Session *session);
    bool hostKeyHeld() const { return m_hostKeyHeld; }
    bool shortcutsReleased() const { return m_shortcutsReleased; }

    // The X11 keysym for a key event that didn't bring one.
    static quint32 keysymFor(int key, const QString &text);
    // Where the frame is drawn in an item of this size, in the item's units.
    static QRectF fit(const QSizeF &item, const QSize &frame, qreal devicePixelRatio);

    // The one combination a desktop never lets through to a window.
    Q_INVOKABLE void sendCtrlAltDelete();
    Q_INVOKABLE void toggleShortcutsReleased();

signals:
    void sessionChanged();
    void hostKeyHeldChanged();
    void shortcutsReleasedChanged();
    void hostKeyPressed(int key);

protected:
    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *data) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData &data) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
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
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    bool live() const;
    // Tells the session how its frames are drawn here, and whether the
    // window is shown at all.
    void describeWindow();
    void updateCursor();
    QPoint toRemote(const QPointF &position) const;
    void sendKey(QKeyEvent *event, bool down);
    void releaseKeys(bool swallowFutureReleases = false);
    void releaseButtons(bool swallowFutureReleases = false);
    void setHostKeyHeld(bool held);
    void setShortcutsReleased(bool released);
    void updateGrab();

    QPointer<Session> m_session;
    // The window this is in, whose events tell when it is hidden and shown.
    QPointer<QQuickWindow> m_watched;
    bool m_wasVisible = false;
    bool m_frameChanged = false;
    bool m_hostKeyHeld = false;
    bool m_shortcutsReleased = false;
    bool m_altGrHeld = false;
    Qt::MouseButtons m_buttons;
    Qt::MouseButtons m_swallowedButtons;
    QPoint m_lastPointer;
    // The keys that are down on the remote desktop, mapping (keycode, keysym)
    // to a token identifying the physical key, to release on focus loss or
    // shortcut release.
    QHash<QPair<quint32, quint32>, quint64> m_down;
    // Key tokens whose presses were consumed locally (by Shift+Esc or while
    // shortcuts are released), so their repeats and releases never leak.
    QSet<quint64> m_swallowedKeys;
    ShortcutInhibitor m_inhibitor;
};

// Makes RemoteView and Session known to QML, as the module Jemmina.
void registerJemminaTypes();
