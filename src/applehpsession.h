#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QWaitCondition>

#include "session.h"

struct AppleHPDecoder;

// macOS Screen Sharing in High Performance mode (HEVC), through the bridge
// and decoder of remmina-plugin-applehp.
class AppleHpSession : public Session {
    Q_OBJECT

public:
    // The virtual display asked of the Mac for a viewport: its size in
    // points, its density (1 or 2), and the longest side it may grow to.
    struct Display {
        int width = 0;
        int height = 0;
        int density = 1;
        int maxSide = 0;
        bool valid() const { return width > 0 && height > 0; }
        bool operator==(const Display &other) const {
            return width == other.width && height == other.height && density == other.density;
        }
    };
    static Display displayFor(const QSize &pixels, qreal scale, int largestScreenSide);

    explicit AppleHpSession(QObject *parent = nullptr);
    ~AppleHpSession() override;

protected:
    void run() override;
    void wake() override;

private:
    void stateChanged(int state, int errorCode, const char *message);
    void videoFormat(int codec, int chromaFormat, int hdr, const uchar *parameterSets, int size);
    void videoUnit(const uchar *data, int size, bool sync, bool discontinuity);
    void mediaStopped(int errorCode, const char *message);
    void send(quint64 handle, const Input &input);

    // Guards what the bridge's threads and run() share, and wakes run().
    QMutex m_mutex;
    QWaitCondition m_woken;
    bool m_wake = false;
    bool m_ended = false;
    bool m_reachedLogin = false;
    bool m_wasConnected = false;
    // The Mac's framebuffer in points, which is what the pointer is sent in.
    QSize m_framebuffer;
    QSize m_frame;
    quint64 m_handle = 0;

    // Used on the bridge's video thread only, and freed after the bridge.
    AppleHPDecoder *m_decoder = nullptr;
    bool m_waitingForSync = true;
    int m_errorsInARow = 0;

    // Read on the GUI thread when the session is made.
    int m_largestScreenSide = 0;

    // Used on run()'s thread only.
    Display m_display;
    int m_buttons = 0;
    int m_clicks = 0;
    int m_lastButton = 0;
    QPoint m_lastClick;
    QElapsedTimer m_sinceClick;
};
