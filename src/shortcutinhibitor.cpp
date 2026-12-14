#include "shortcutinhibitor.h"

#include <QGuiApplication>
#include <QWindow>
#include <cstring>
#include <qpa/qplatformnativeinterface.h>
#include <wayland-client.h>

#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"

namespace {

void announced(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
    if (strcmp(interface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0)
        *static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1 **>(data) =
            static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1 *>(
                wl_registry_bind(registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
}

void withdrawn(void *, wl_registry *, uint32_t) {}

// The compositor's inhibit manager, looked up once; null when it has none.
zwp_keyboard_shortcuts_inhibit_manager_v1 *manager(wl_display *display) {
    static zwp_keyboard_shortcuts_inhibit_manager_v1 *found = nullptr;
    static bool looked = false;
    if (looked)
        return found;
    looked = true;
    // On a queue of its own, so that waiting for the answer runs none of the
    // events Qt is waiting for.
    wl_event_queue *queue = wl_display_create_queue(display);
    auto *wrapped = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapped), queue);
    wl_registry *registry = wl_display_get_registry(wrapped);
    wl_proxy_wrapper_destroy(wrapped);
    static const wl_registry_listener listener = {announced, withdrawn};
    wl_registry_add_listener(registry, &listener, &found);
    wl_display_roundtrip_queue(display, queue);
    wl_registry_destroy(registry);
    // What it makes from here on belongs with Qt's own objects.
    if (found)
        wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(found), nullptr);
    wl_event_queue_destroy(queue);
    return found;
}

} // namespace

ShortcutInhibitor::~ShortcutInhibitor() {
    if (m_inhibitor) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(m_inhibitor);
        if (m_display)
            wl_display_flush(m_display);
    }
}

void ShortcutInhibitor::setInhibited(QWindow *window, bool inhibited) {
    if (inhibited == (m_inhibitor != nullptr))
        return;
    if (!inhibited) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(m_inhibitor);
        m_inhibitor = nullptr;
        if (m_display) {
            wl_display_flush(m_display);
            m_display = nullptr;
        }
        return;
    }
    if (!QGuiApplication::platformName().startsWith("wayland"))
        return;
    QPlatformNativeInterface *native = QGuiApplication::platformNativeInterface();
    auto *display = static_cast<wl_display *>(native->nativeResourceForIntegration("wl_display"));
    auto *seat = static_cast<wl_seat *>(native->nativeResourceForIntegration("wl_seat"));
    auto *surface = static_cast<wl_surface *>(native->nativeResourceForWindow("surface", window));
    if (!display || !seat || !surface)
        return;
    if (auto *inhibitManager = manager(display)) {
        m_inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(inhibitManager, surface, seat);
        if (m_inhibitor) {
            m_display = display;
            wl_display_flush(display);
        }
    }
}
