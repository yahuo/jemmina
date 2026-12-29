#pragma once

#include <QCursor>
#include <QImage>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QPoint>
#include <QSize>
#include <QStringList>
#include <QWaitCondition>
#include <atomic>
#include <memory>

class QThread;
struct VideoFrame;

// One connection to a remote desktop. Each protocol runs on a thread of its
// own in run(); the window talks to it through this class only: frames come
// out, input goes in, and a question the server asks (a password, an unknown
// certificate) waits for the window's answer.
class Session : public QObject {
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    Q_PROPERTY(QSize remoteSize READ remoteSize NOTIFY remoteSizeChanged)

public:
    enum State { Connecting, Connected, Closed };
    Q_ENUM(State)

    struct Target {
        QString host;
        int port = 0;
        QString username;
        QString password;
        QString domain;
        // The size the remote desktop is shown at, in device pixels, and the
        // display's scale, for protocols that can size the desktop to fit.
        QSize viewport;
        qreal scale = 1;
        // What this session's log lines start with (see sessionLogTag).
        QString logTag;
    };

    explicit Session(QObject *parent = nullptr);
    ~Session() override;

    State state() const { return m_state; }
    QString error() const { return m_error; }
    // The server turned the name or password down, so asking again is worth it.
    bool authFailed() const { return m_authFailed; }
    QSize remoteSize() const { return m_remoteSize; }
    // Whether the server said it runs Linux (or another Unix), once connected.
    virtual bool remoteRunsLinux() const { return false; }
    // The latest picture of the remote desktop. Safe from any thread.
    QImage frame() const;
    // The latest picture when it came as a video frame for the GPU to draw
    // (see VideoNode) and not as an image. Safe from any thread.
    std::shared_ptr<VideoFrame> videoFrame() const;
    // The latest picture as an image, whichever way it came; a video frame is
    // shrunk to `longestSide`. It needs no window, and outlives the connection.
    QImage snapshot(int longestSide) const;

    // What the view showing this session draws with: OpenGL or not, whether
    // that takes DMA-BUFs, and the GPU it runs on, as its DRM render node.
    struct Renderer {
        bool openGl = false;
        bool dmaBuf = false;
        QByteArray renderNode;
        bool operator==(const Renderer &other) const {
            return openGl == other.openGl && dmaBuf == other.dmaBuf && renderNode == other.renderNode;
        }
    };
    void setRenderer(const Renderer &renderer);
    // Whether the view's window is shown at all: what nobody sees need not
    // be decoded.
    void setShown(bool shown);

    // The remote pointer's shape, for the view to wear, when the session
    // brings one.
    bool hasCursor() const { return m_hasCursor || m_cursorHidden; }
    QCursor cursor() const { return m_cursorHidden ? QCursor(Qt::BlankCursor) : m_cursor; }

    void open(const Target &target);
    // Asks the session to end; Closed follows once its thread has.
    void close();

    // Input, in the remote desktop's pixels. A keycode is the XKB one (evdev
    // plus 8) and a keysym the X11 one; either may be 0 when unknown.
    void pointer(const QPoint &position, Qt::MouseButtons buttons);
    void wheel(const QPoint &position, const QPoint &angleDelta);
    void key(quint32 keycode, quint32 keysym, bool down);
    void setViewport(const QSize &pixels, qreal scale);
    // Text copied on this machine, for the remote desktop's clipboard.
    void setClipboardText(const QString &text);
    // An image copied on this machine, as a PNG, for a session that shares them.
    virtual bool sharesImages() const { return false; }
    void setClipboardImage(const QByteArray &png);

    // Files dragged from this machine over the remote desktop, for a session
    // that takes them: they enter (their paths), move, and then leave or are
    // dropped (their paths again). Positions are in the remote desktop's pixels.
    enum DragStep { DragEnter, DragMove, DragLeave, Drop };
    virtual bool takesFiles() const { return false; }
    void drag(DragStep step, const QPoint &position = {}, const QStringList &files = {});

    void answerCredentials(const QString &username, const QString &password);
    void answerCertificate(bool accept);
    void cancelQuestion();

signals:
    void stateChanged();
    void frameChanged();
    void remoteSizeChanged();
    void cursorChanged();
    // Text copied on the remote desktop.
    void remoteClipboardChanged(const QString &text);
    // An image copied on the remote desktop, as a PNG.
    void remoteClipboardImageChanged(const QByteArray &png);
    void credentialsRequested(bool needsUsername, const QString &username);
    void certificateRequested(const QString &host, const QString &fingerprint, bool changed);

protected:
    struct Input {
        enum Type { Pointer, Wheel, Key, Viewport, Clipboard, Drag } type;
        QPoint position;
        Qt::MouseButtons buttons;
        QPoint delta;
        quint32 keycode = 0;
        quint32 keysym = 0;
        bool down = false;
        QSize viewport;
        qreal scale = 1;
        quint64 frameTag = 0;
        // What was copied: text, or with an image its PNG and no text.
        QString text;
        QByteArray image;
        DragStep step = DragEnter;
        QStringList files;
    };

    // The session's thread: connect, serve until stopping() or the server
    // ends it, clean up, and return.
    virtual void run() = 0;
    // Called from any thread after input arrived or the session was asked to
    // stop: makes run() look at takeInputs() and stopping() soon.
    virtual void wake() = 0;

    const Target &target() const { return m_target; }
    bool stopping() const { return m_stopping.load(); }
    QList<Input> takeInputs();
    // Safe from any thread.
    Renderer renderer() const;
    bool shown() const { return m_shown.load(); }
    // Called on the GUI thread once either of those changed.
    virtual void rendererChanged() {}
    virtual void shownChanged() {}

    // A frame from 32-bit pixels in QImage::Format_RGB32's byte order whose
    // fourth byte is whatever the protocol left there. Copied, as the
    // protocol goes on drawing into its buffer, and made opaque: drawn with
    // that byte as its alpha, the desktop would let the window behind show.
    static QImage opaqueCopy(const uchar *pixels, int width, int height, qsizetype stride);

    // These are for run(), on the session's thread. `tag` is applied on the GUI
    // thread together with `remoteSize`, and carried back on pointer/wheel inputs.
    void publish(const QImage &frame, quint64 tag = 0);
    void publish(std::shared_ptr<VideoFrame> frame, const QSize &size, quint64 tag = 0);
    void connected();
    void remoteClipboard(const QString &text);
    void remoteClipboardImage(const QByteArray &png);
    // The remote pointer's picture, premultiplied, or a null one for the
    // plain arrow; and whether the remote desktop shows its pointer at all.
    void remoteCursor(const QImage &image, const QPoint &hotspot);
    void remoteCursorShown(bool shown);
    void fail(const QString &error, bool authFailed = false);
    // Block until the window answers; false when it declined or the session
    // is stopping.
    bool askCredentials(bool needsUsername, QString *username, QString *password);
    bool askCertificate(const QString &host, const QString &fingerprint, bool changed);

    // Every subclass calls this first thing in its destructor, while its own
    // members run() uses are still alive.
    void shutdown();

private:
    void enqueue(const Input &input);
    void finished();
    void announce(const QSize &size, quint64 tag);

    Target m_target;
    QThread *m_thread = nullptr;
    State m_state = Connecting;
    QString m_error;
    bool m_authFailed = false;
    QSize m_remoteSize;
    quint64 m_frameTag = 0;
    std::atomic<bool> m_stopping{false};
    std::atomic<bool> m_shown{true};
    QCursor m_cursor;
    bool m_hasCursor = false;
    bool m_cursorHidden = false;

    // Guards the latest picture, which is an image or a video frame, and the
    // renderer.
    mutable QMutex m_frameMutex;
    QImage m_frame;
    std::shared_ptr<VideoFrame> m_videoFrame;
    Renderer m_renderer;

    QMutex m_inputMutex;
    QList<Input> m_inputs;

    QMutex m_questionMutex;
    QWaitCondition m_questionAnswered;
    bool m_asking = false;
    bool m_accepted = false;
    QString m_answerUsername;
    QString m_answerPassword;
    // What run() reported, read once its thread has ended.
    QString m_failure;
    bool m_failureIsAuth = false;
};
