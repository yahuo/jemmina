#pragma once

#include <QMutex>

#include "session.h"

struct rdp_context;
struct rdp_freerdp;
struct s_disp_client_context;

// RDP through FreeRDP 3, the library behind Remmina's RDP plugin.
class RdpSession : public Session {
    Q_OBJECT

public:
    explicit RdpSession(QObject *parent = nullptr);
    ~RdpSession() override;

    // The RDP scancode of an XKB keycode, with 0x100 set on the extended
    // keys, or 0 when it has none.
    static quint32 scancodeFor(quint32 keycode);
    // The desktop size asked for a viewport: within what RDP allows, and of
    // an even width, as the display channel demands.
    static QSize desktopSizeFor(const QSize &viewport);

    // What FreeRDP's callbacks reach, on the session's thread.
    bool authenticate(char **username, char **password, char **domain);
    quint32 verifyCertificate(const char *host, const char *fingerprint, bool changed);
    bool postConnect(rdp_freerdp *instance);
    bool paint(rdp_context *context);
    bool resizeDesktop(rdp_context *context);
    void channelConnected(const char *name, void *channel);
    void channelDisconnected(const char *name);
    void displayControlReady() { m_displayReady = true; }

protected:
    void run() override;
    void wake() override;

private:
    void send(rdp_context *context, const Input &input);
    void applyViewport(rdp_context *context);

    // A WinPR event: set by wake(), so run() leaves its wait.
    void *m_wake = nullptr;
    // The context while a connection is being made or served, for wake() to
    // abort a connect that is still under way.
    QMutex m_contextMutex;
    rdp_context *m_context = nullptr;

    // Used on run()'s thread only.
    bool m_asked = false;
    bool m_declined = false;
    Qt::MouseButtons m_buttons;
    QPoint m_wheelRest;
    s_disp_client_context *m_display = nullptr;
    bool m_displayReady = false;
    QSize m_wanted;
    qreal m_wantedScale = 1;
    QSize m_sent;
};
