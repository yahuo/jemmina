#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QWaitCondition>
#include <memory>

#include "session.h"
#include "videoframe.h"

class AudioPlayer;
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

    // What a frame of this size is published with, so that a position sent
    // later is read against the frame it was seen on, not a newer one.
    static quint64 frameTag(const QSize &frame);
    // A position in the pixels of the frame `tag` names (or of `frame`, the
    // latest, without a tag), as the point of the Mac's framebuffer it is.
    static QPoint toMac(const QPoint &position, quint64 tag, const QSize &frame, const QSize &framebuffer);

    explicit AppleHpSession(QObject *parent = nullptr);
    ~AppleHpSession() override;

    bool sharesImages() const override { return true; }
    bool takesFiles() const override { return true; }

protected:
    void run() override;
    void wake() override;
    void rendererChanged() override;
    void shownChanged() override;

private:
    void stateChanged(int state, int errorCode, const char *message);
    void videoFormat(int codec, int chromaFormat, int hdr, const uchar *parameterSets, int size);
    void videoUnit(const uchar *data, int size, bool sync, bool discontinuity);
    void mediaStopped(int errorCode, const char *message);
    void openDecoder();
    void requestKeyframe();
    void send(quint64 handle, const Input &input);
    void sendPointer(quint64 handle, const QPoint &position, int buttons);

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
    // The stream's format, kept to open the decoder again another way: when
    // the view cannot draw what it decodes, or draws with something else now.
    int m_codec = 0;
    int m_chromaFormat = 0;
    int m_hdr = 0;
    QByteArray m_parameterSets;
    bool m_importFailed = false;
    bool m_drawFailed = false;
    // Units went undecoded while the window was not shown.
    bool m_skipped = false;
    std::atomic<bool> m_rendererChanged{false};
    const std::shared_ptr<VideoFrame::Feedback> m_feedback = std::make_shared<VideoFrame::Feedback>();

    // Used on the bridge's audio thread only, and freed after the bridge.
    std::unique_ptr<AudioPlayer> m_audio;

    // Read on the GUI thread when the session is made.
    int m_largestScreenSide = 0;

    // Used on run()'s thread only.
    Display m_display;
    // The drag of files over the Mac, when it takes one, and where the
    // pointer was last sent.
    qint64 m_drag = 0;
    QPoint m_pointer;
    int m_buttons = 0;
    int m_clicks = 0;
    int m_lastButton = 0;
    QPoint m_lastClick;
    QElapsedTimer m_sinceClick;
};
