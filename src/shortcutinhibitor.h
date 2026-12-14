#pragma once

class QWindow;
struct wl_display;
struct zwp_keyboard_shortcuts_inhibitor_v1;

// Has the Wayland compositor leave its own shortcuts alone for a window, so
// that Super and its combinations reach the remote desktop, where they are
// Command on a Mac and the Windows key on Windows. Elsewhere it does nothing.
class ShortcutInhibitor {
public:
    ~ShortcutInhibitor();

    void setInhibited(QWindow *window, bool inhibited);
    bool inhibited() const { return m_inhibitor != nullptr; }

private:
    wl_display *m_display = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1 *m_inhibitor = nullptr;
};
