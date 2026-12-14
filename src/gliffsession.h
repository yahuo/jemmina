#pragma once

#include <QMutex>
#include <QPointF>
#include <QSet>
#include <QWaitCondition>
#include <cmath>
#include <memory>

#include "session.h"

class GliffDecoder;

// Remote Omarchy desktop over SSH (omacom/gliff v1 protocol), through the Rust
// protocol bridge and FFmpeg's H.264 decoder.
class GliffSession : public Session {
    Q_OBJECT

public:
    struct Resize {
        quint32 width = 0;
        quint32 height = 0;
        float scale = 1.0f;
        bool valid() const { return width > 0 && height > 0; }
        bool operator==(const Resize &other) const {
            return width == other.width && height == other.height && std::abs(scale - other.scale) < 0.01f;
        }
    };

    static QString destinationFor(const QString &host, const QString &username);
    static Resize resizeFor(const QSize &pixels, qreal scale);
    static quint32 evdevKeycodeFor(quint32 xkbKeycode);
    static QPointF toLogical(const QPoint &pixelPos, quint32 scaleMilli);

    explicit GliffSession(QObject *parent = nullptr);
    ~GliffSession() override;

protected:
    void run() override;
    void wake() override;

private:
    void stateChanged(int state, int errorCode, const char *message);
    void streamConfig(int codec, int chroma, quint32 width, quint32 height, quint32 scaleMilli, quint32 viewWidth,
                      quint32 viewHeight, const uchar *extradata, int extradataLen, const uchar *auxExtradata,
                      int auxExtradataLen);
    void videoFrame(quint64 frameId, bool keyframe, const uchar *mainData, int mainLen, const uchar *auxData,
                    int auxLen);
    void send(quint64 handle, const Input &input);
    void maybeSendResize(quint64 handle, const QSize &pixels, qreal scale);
    void syncPointer(quint64 handle, const QPoint &pixelPos, quint64 frameTag);

    // Guards what the bridge's worker thread and run() share, and wakes run().
    QMutex m_mutex;
    QWaitCondition m_woken;
    bool m_wake = false;
    bool m_ended = false;
    bool m_wasConnected = false;
    bool m_sentInitialResize = false;
    QSize m_streamSize;
    QSize m_viewSize;
    // Scale announced in the latest StreamConfig (for resize gating).
    quint32 m_configScaleMilli = 1000;
    quint64 m_handle = 0;

    // Read on the GUI thread when the session is made.
    QByteArray m_keymap;

    // Used on the bridge's worker thread only, and freed after the bridge stops.
    std::unique_ptr<GliffDecoder> m_decoder;
    quint32 m_pendingScaleMilli = 1000;
    bool m_waitingForKey = false;
    int m_errorsInARow = 0;

    // Used on run()'s thread only.
    Resize m_sentResize;
    Qt::MouseButtons m_buttons;
    QPointF m_lastPointer;
    bool m_hasPointer = false;
    QSet<quint32> m_pressedKeys;
};
