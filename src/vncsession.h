#pragma once

#include "session.h"

struct _rfbClient;

// VNC through libvncclient, the library behind Remmina's VNC plugin.
class VncSession : public Session {
    Q_OBJECT

public:
    explicit VncSession(QObject *parent = nullptr);
    ~VncSession() override;

protected:
    void run() override;
    void wake() override;

private:
    bool allocate(_rfbClient *client);
    char *password();
    void *credential(int type);
    void send(_rfbClient *client, const Input &input);
    void sendClipboard(_rfbClient *client);
    void answerClipboardCaps(_rfbClient *client);

    // An eventfd: written by wake(), so run() leaves poll().
    int m_wake = -1;
    QImage m_buffer;
    bool m_askedForPassword = false;
    bool m_declined = false;
    QPoint m_position;
    int m_buttons = 0;
    QPoint m_wheelRest;
    QString m_clipboardText;
    bool m_clipboardCapsSent = false;
};
