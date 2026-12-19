#include <QBuffer>
#include <QCborArray>
#include <QClipboard>
#include <QCborValue>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMimeData>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickStyle>
#include <QQuickView>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>

#include "bridge_types.h"
}

#include "applehpsession.h"
#include "audioplayer.h"
#include "backend.h"
#include "gliffsession.h"
#include "rdpsession.h"
#include "remoteview.h"
#include "theme.h"
#include "translator.h"
#include "videoframe.h"
#include "videonode.h"
#include "vncsession.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

void collectTexts(QQuickItem *from, QStringList *texts) {
    if (!from || !from->isVisible())
        return;
    const QVariant text = from->property("text");
    if (text.isValid() && !text.toString().isEmpty())
        *texts << text.toString();
    for (auto *child : from->childItems())
        collectTexts(child, texts);
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

// Passwords in memory, answered a turn of the event loop later, as the
// keyring's are.
class MemorySecrets : public SecretStore {
public:
    QHash<QString, QString> passwords;

    void lookup(const QString &id, std::function<void(const QString &)> answer) override {
        QTimer::singleShot(0, this, [this, id, answer] { answer(passwords.value(id)); });
    }
    void store(const QString &id, const QString &, const QString &password) override { passwords[id] = password; }
    void remove(const QString &id) override { passwords.remove(id); }
};

// A session that does what the test planned: asks who is signing in, fails,
// or connects, shows a frame, and keeps the input it is sent.
struct FakePlan {
    bool asks = false;
    bool showsCertificate = false;
    QString error;
    bool authFailed = false;
    // Takes copied images and dropped files, as a Mac's session does.
    bool mac = false;
};

class FakeSession : public Session {
public:
    explicit FakeSession(const FakePlan &plan) : m_plan(plan) {}
    ~FakeSession() override { shutdown(); }

    Target opened() const { return target(); }
    // Something copied on the remote desktop.
    void copyOnRemote(const QString &text) { remoteClipboard(text); }
    void copyImageOnRemote(const QByteArray &png) { remoteClipboardImage(png); }
    // The remote pointer changes its shape, or is hidden and shown.
    void pointOnRemote(const QImage &image, const QPoint &hotspot) { remoteCursor(image, hotspot); }
    void showPointerOnRemote(bool shown) { remoteCursorShown(shown); }
    // A frame as a decoder left it, in place of an image.
    void show(const std::shared_ptr<VideoFrame> &frame) {
        publish(frame, QSize(frame->frame.width, frame->frame.height));
    }
    bool sharesImages() const override { return m_plan.mac; }
    bool takesFiles() const override { return m_plan.mac; }
    // What the view told of its window.
    bool isShown() const { return shown(); }
    Renderer drawnWith() const { return renderer(); }
    QString answeredUsername() const {
        QMutexLocker lock(&m_mutex);
        return m_username;
    }
    QString answeredPassword() const {
        QMutexLocker lock(&m_mutex);
        return m_password;
    }
    // The input received, one line each: "key <keycode> <keysym> <down>",
    // "pointer <x> <y> <buttons>", "viewport <width>x<height>", "clipboard <text>",
    // "clipboard image <bytes>", "drag <step> <x> <y> <files>".
    QStringList seen() const {
        QMutexLocker lock(&m_mutex);
        return m_seen;
    }

protected:
    void run() override {
        if (m_plan.showsCertificate && !askCertificate("studio.local", "bc:6a:bb:06:41:0d:3e:42:f7:09:81:08:71:8a:c7:90", false))
            return;
        if (m_plan.asks) {
            QString username = target().username, password = target().password;
            if (!askCredentials(true, &username, &password))
                return;
            QMutexLocker lock(&m_mutex);
            m_username = username;
            m_password = password;
        }
        if (!m_plan.error.isEmpty()) {
            fail(m_plan.error, m_plan.authFailed);
            return;
        }
        QImage frame(64, 48, QImage::Format_RGB32);
        frame.fill(Qt::red);
        publish(frame);
        connected();
        QMutexLocker lock(&m_mutex);
        while (!stopping()) {
            if (!m_wake) {
                m_woken.wait(&m_mutex);
                continue;
            }
            m_wake = false;
            for (const Input &input : takeInputs()) {
                if (input.type == Input::Key)
                    m_seen << QString("key %1 %2 %3").arg(input.keycode).arg(input.keysym).arg(input.down);
                else if (input.type == Input::Pointer)
                    m_seen << QString("pointer %1 %2 %3").arg(input.position.x()).arg(input.position.y()).arg(int(input.buttons));
                else if (input.type == Input::Viewport)
                    m_seen << QString("viewport %1x%2").arg(input.viewport.width()).arg(input.viewport.height());
                else if (input.type == Input::Clipboard)
                    m_seen << (input.image.isEmpty() ? "clipboard " + input.text
                                                     : QString("clipboard image %1").arg(input.image.size()));
                else if (input.type == Input::Drag)
                    m_seen << QString("drag %1 %2 %3 %4").arg(input.step).arg(input.position.x()).arg(input.position.y())
                                  .arg(input.files.join(','));
            }
        }
    }
    void wake() override {
        QMutexLocker lock(&m_mutex);
        m_wake = true;
        m_woken.wakeAll();
    }

private:
    FakePlan m_plan;
    mutable QMutex m_mutex;
    QWaitCondition m_woken;
    bool m_wake = false;
    QString m_username;
    QString m_password;
    QStringList m_seen;
};

// The fakevnc built beside the tests, listening on a port of its own.
class FakeVnc {
public:
    // `latin1` leaves the extended clipboard out, as older servers do.
    explicit FakeVnc(const QString &password = {}, bool latin1 = false) {
        // A port nothing else has: ask for any, and hand it on.
        QTcpServer probe;
        probe.listen(QHostAddress::LocalHost);
        port = probe.serverPort();
        probe.close();
        QStringList arguments{QString::number(port)};
        if (!password.isEmpty())
            arguments << password;
        m_process.setProcessChannelMode(QProcess::SeparateChannels);
        if (latin1) {
            QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
            environment.insert("FAKEVNC_LATIN1", "1");
            m_process.setProcessEnvironment(environment);
        }
        m_process.start(QCoreApplication::applicationDirPath() + "/fakevnc", arguments);
    }
    ~FakeVnc() {
        m_process.kill();
        m_process.waitForFinished();
    }

    // What the server has printed so far.
    QString output() {
        m_output += QString::fromUtf8(m_process.readAllStandardOutput());
        return m_output;
    }
    bool ready() {
        m_process.waitForReadyRead(50);
        return output().contains("ready");
    }

    int port = 0;

private:
    QProcess m_process;
    QString m_output;
};

// A Mac behind an ssh that goes nowhere: a script, first on the PATH, that
// keeps the arguments of each call as a line of "calls" and what it was fed as
// "script", and answers with what the test left beside it: "apps" when asked
// for the applications, "icon" when asked for one's icon, "window" when told to
// bring one up, and "refusal", what ssh says as it fails.
class FakeMac {
public:
    FakeMac() : m_path(qgetenv("PATH")) {
        write(dir.filePath("ssh"), "#!/bin/bash\n"
                                   "cd \"$(dirname \"$0\")\"\n"
                                   "printf '%s\\n' \"$*\" >> calls\n"
                                   "cat > script\n"
                                   "if [ -f refusal ]; then cat refusal >&2; exit 255; fi\n"
                                   "case \"$*\" in\n"
                                   "*'/bin/sh -s -- open '*) [ -f window ] && cat window ;;\n"
                                   "*'/bin/sh -s -- '*) [ -f icon ] && cat icon ;;\n"
                                   "*'/bin/sh -s') cat apps ;;\n"
                                   "esac\n"
                                   "exit 0\n");
        QFile::setPermissions(dir.filePath("ssh"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv("PATH", dir.path().toUtf8() + ':' + m_path);
    }
    ~FakeMac() { qputenv("PATH", m_path); }

    QStringList calls() const {
        QFile file(dir.filePath("calls"));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts)
                                              : QStringList();
    }

    QTemporaryDir dir;

private:
    QByteArray m_path;
};

// What ssh is called with to run a command on the Mac of "ada" at "studio.local".
QString sshTo(const QString &command) {
    return "-T -o BatchMode=yes -o ConnectTimeout=5 -- ada@studio.local " + command;
}

Session::Target vncTarget(int port, const QString &password = {}) {
    Session::Target target;
    target.host = "127.0.0.1";
    target.port = port;
    target.password = password;
    return target;
}

// Encodes one YUV420P plane triple into an Annex-B H.264 IDR access unit.
QByteArray encodeH264Plane(int width, int height, const std::vector<uint8_t> &y, const std::vector<uint8_t> &u,
                           const std::vector<uint8_t> &v) {
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec)
        return {};
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    QByteArray out;
    if (ctx && frame && pkt) {
        ctx->width = width;
        ctx->height = height;
        ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        ctx->time_base = {1, 60};
        ctx->framerate = {60, 1};
        ctx->gop_size = 1;
        ctx->max_b_frames = 0;
        ctx->color_range = AVCOL_RANGE_MPEG;
        ctx->colorspace = AVCOL_SPC_BT709;
        av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(ctx->priv_data, "crf", "0", 0);
        if (avcodec_open2(ctx, codec, nullptr) >= 0) {
            frame->format = AV_PIX_FMT_YUV420P;
            frame->width = width;
            frame->height = height;
            frame->pts = 0;
            if (av_frame_get_buffer(frame, 32) >= 0) {
                for (int row = 0; row < height; ++row)
                    std::memcpy(frame->data[0] + row * frame->linesize[0], y.data() + size_t(row) * size_t(width), size_t(width));
                for (int row = 0; row < height / 2; ++row) {
                    std::memcpy(frame->data[1] + row * frame->linesize[1], u.data() + size_t(row) * size_t(width / 2), size_t(width / 2));
                    std::memcpy(frame->data[2] + row * frame->linesize[2], v.data() + size_t(row) * size_t(width / 2), size_t(width / 2));
                }
                if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_send_frame(ctx, nullptr) >= 0) {
                    while (avcodec_receive_packet(ctx, pkt) >= 0) {
                        out.append(reinterpret_cast<const char *>(pkt->data), pkt->size);
                        av_packet_unref(pkt);
                    }
                }
            }
        }
    }
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    return out;
}

// NAL units between start codes, as the Mac's video comes: each behind its
// length, four bytes, big-endian.
QByteArray lengthPrefixed(const uint8_t *data, int size) {
    QByteArray out;
    int start = -1;
    auto unit = [&](int end) {
        if (start < 0 || end <= start)
            return;
        const quint32 length = qToBigEndian(quint32(end - start));
        out.append(reinterpret_cast<const char *>(&length), 4);
        out.append(reinterpret_cast<const char *>(data + start), end - start);
    };
    for (int i = 0; i + 3 <= size;) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            // A zero before the start code is the code's own.
            unit(i > 0 && data[i - 1] == 0 ? i - 1 : i);
            start = i += 3;
        } else {
            ++i;
        }
    }
    unit(size);
    return out;
}

// One HEVC keyframe, red in its top left and bottom right quarters and blue
// in the others, as the bridge hands video out: the parameter sets, then the
// frame's units. Empty when this FFmpeg has no HEVC encoder.
struct HevcPicture {
    QByteArray parameterSets;
    QByteArray unit;
};

HevcPicture encodeHevcPicture(int width, int height, AVPixelFormat format) {
    // BT.709 limited-range YUV for pure red and blue.
    static const uint8_t red[3] = {63, 102, 240}, blue[3] = {32, 240, 118};
    HevcPicture picture;
    const AVCodec *codec = avcodec_find_encoder_by_name("libx265");
    if (!codec)
        return picture;
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    ctx->width = width;
    ctx->height = height;
    ctx->pix_fmt = format;
    ctx->time_base = {1, 60};
    ctx->framerate = {60, 1};
    // Not 1: a stream of keyframes alone is in a profile of its own, which
    // few GPUs decode.
    ctx->gop_size = 60;
    ctx->max_b_frames = 0;
    ctx->color_range = AVCOL_RANGE_MPEG;
    ctx->colorspace = AVCOL_SPC_BT709;
    ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
    av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
    av_opt_set(ctx->priv_data, "x265-params", "log-level=none:qp=4", 0);
    frame->format = format;
    frame->width = width;
    frame->height = height;
    frame->pts = 0;
    if (avcodec_open2(ctx, codec, nullptr) >= 0 && av_frame_get_buffer(frame, 0) >= 0) {
        for (int plane = 0; plane < 3; ++plane) {
            const bool half = plane && format == AV_PIX_FMT_YUV420P;
            const int columns = half ? width / 2 : width, rows = half ? height / 2 : height;
            for (int row = 0; row < rows; ++row)
                for (int column = 0; column < columns; ++column)
                    frame->data[plane][row * frame->linesize[plane] + column] =
                        (column < columns / 2) == (row < rows / 2) ? red[plane] : blue[plane];
        }
        if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_send_frame(ctx, nullptr) >= 0) {
            QByteArray units;
            while (avcodec_receive_packet(ctx, pkt) >= 0) {
                units.append(reinterpret_cast<const char *>(pkt->data), pkt->size);
                av_packet_unref(pkt);
            }
            picture.parameterSets = lengthPrefixed(ctx->extradata, ctx->extradata_size);
            picture.unit = lengthPrefixed(reinterpret_cast<const uint8_t *>(units.constData()), int(units.size()));
        }
    }
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    return picture;
}

// Encodes a 64x48 test image as gliff H.264 payload(s).
// Single420 paints red on the left and blue on the right. Dual420 paints a
// 2x2 sub-block chroma pattern (even/even=red, even/odd=green, odd rows=blue)
// so both aux.UV (odd columns) and aux.Y (odd rows) recombination are verified.
void encodeGliffTestFrame(bool dual, int width, int height, QByteArray *mainOut, QByteArray *auxOut) {
    // BT.709 limited-range YUV for pure red, green, and blue.
    const uint8_t redY = 63, redU = 102, redV = 240;
    const uint8_t greenY = 173, greenU = 42, greenV = 26;
    const uint8_t blueY = 32, blueU = 240, blueV = 118;

    const size_t n = size_t(width) * size_t(height);
    std::vector<uint8_t> y444(n), u444(n), v444(n);
    for (int row = 0; row < height; ++row) {
        for (int col = 0; col < width; ++col) {
            const size_t idx = size_t(row) * size_t(width) + size_t(col);
            if (!dual) {
                const bool left = col < width / 2;
                y444[idx] = left ? redY : blueY;
                u444[idx] = left ? redU : blueU;
                v444[idx] = left ? redV : blueV;
            } else if ((row & 1) == 1) {
                y444[idx] = blueY;
                u444[idx] = blueU;
                v444[idx] = blueV;
            } else if ((col & 1) == 1) {
                y444[idx] = greenY;
                u444[idx] = greenU;
                v444[idx] = greenV;
            } else {
                y444[idx] = redY;
                u444[idx] = redU;
                v444[idx] = redV;
            }
        }
    }

    const size_t cn = size_t(width / 2) * size_t(height / 2);
    std::vector<uint8_t> mainU(cn), mainV(cn);
    for (int by = 0; by < height / 2; ++by) {
        for (int bx = 0; bx < width / 2; ++bx) {
            const size_t src = size_t(2 * by) * size_t(width) + size_t(2 * bx);
            const size_t dst = size_t(by) * size_t(width / 2) + size_t(bx);
            mainU[dst] = u444[src];
            mainV[dst] = v444[src];
        }
    }
    *mainOut = encodeH264Plane(width, height, y444, mainU, mainV);
    auxOut->clear();
    if (!dual)
        return;

    std::vector<uint8_t> auxY(n), auxU(cn), auxV(cn);
    const int halfH = height / 2;
    for (int by = 0; by < halfH; ++by) {
        std::memcpy(auxY.data() + size_t(by) * size_t(width), u444.data() + size_t(2 * by + 1) * size_t(width), size_t(width));
        std::memcpy(auxY.data() + size_t(halfH + by) * size_t(width), v444.data() + size_t(2 * by + 1) * size_t(width), size_t(width));
        for (int bx = 0; bx < width / 2; ++bx) {
            const size_t src = size_t(2 * by) * size_t(width) + size_t(2 * bx + 1);
            const size_t dst = size_t(by) * size_t(width / 2) + size_t(bx);
            auxU[dst] = u444[src];
            auxV[dst] = v444[src];
        }
    }
    *auxOut = encodeH264Plane(width, height, auxY, auxU, auxV);
}

// A minimal in-process gliff v1 server over TCP for end-to-end GliffSession tests.
class FakeGliffServer : public QObject {
public:
    FakeGliffServer(bool dual, quint32 scaleMilli = 2000, const QString &failMessage = {})
        : m_dual(dual), m_scaleMilli(scaleMilli), m_failMessage(failMessage) {
        m_server.listen(QHostAddress::LocalHost);
        port = m_server.serverPort();
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            m_socket = m_server.nextPendingConnection();
            connect(m_socket, &QTcpSocket::readyRead, this, &FakeGliffServer::onReadyRead);
        });
    }

    int port = 0;
    QStringList seen;

    void sendStreamConfig(int width, int height, quint32 scaleMilli) {
        if (!m_socket)
            return;
        sendFrame(QCborArray{
            1,
            QCborArray{1, m_dual ? 1 : 2, 1, width, height, qint64(scaleMilli), QByteArray(),
                       QCborValue(QCborValue::Null), width, height, 60},
        });
    }

    void sendVideoFrame(quint64 frameId, int width, int height) {
        if (!m_socket)
            return;
        QByteArray mainData, auxData;
        encodeGliffTestFrame(m_dual, width, height, &mainData, &auxData);
        sendFrame(QCborArray{2, QCborArray{qint64(frameId), 1000, true, QCborArray{}, mainData.size(), auxData.size()}},
                  mainData, auxData);
    }

    // The remote selection changed to one with `mimeTypes`.
    void offerClipboard(quint32 serial, const QStringList &mimeTypes) {
        sendFrame(QCborArray{5, QCborArray{qint64(serial), QCborArray::fromStringList(mimeTypes), QCborArray{}}});
    }

    // A remote application pastes `mimeType` from the client's offer `serial`.
    void requestClipboard(quint32 id, quint32 serial, const QString &mimeType) {
        sendFrame(QCborArray{6, QCborArray{qint64(id), qint64(serial), QCborArray{0, QCborArray{mimeType}}}});
    }

    // What the remote selection holds, served in one chunk.
    QByteArray clipboardText;

private:
    void sendFrame(const QCborArray &msg, const QByteArray &p1 = {}, const QByteArray &p2 = {}) {
        const QByteArray body = msg.toCborValue().toCbor();
        QByteArray header(8, '\0');
        qToLittleEndian(quint32(body.size()), header.data());
        qToLittleEndian(quint32(p1.size() + p2.size()), header.data() + 4);
        m_socket->write(header);
        m_socket->write(body);
        if (!p1.isEmpty())
            m_socket->write(p1);
        if (!p2.isEmpty())
            m_socket->write(p2);
        m_socket->flush();
    }

    void onReadyRead() {
        m_buf.append(m_socket->readAll());
        while (m_buf.size() >= 8) {
            const quint32 bodyLen = qFromLittleEndian<quint32>(m_buf.constData());
            const quint32 payloadLen = qFromLittleEndian<quint32>(m_buf.constData() + 4);
            if (qsizetype(m_buf.size()) < qsizetype(8 + bodyLen + payloadLen))
                return;
            const QByteArray body = m_buf.mid(8, qsizetype(bodyLen));
            const QByteArray payload = m_buf.mid(8 + qsizetype(bodyLen), qsizetype(payloadLen));
            m_buf.remove(0, qsizetype(8 + bodyLen + payloadLen));

            const QCborArray outer = QCborValue::fromCbor(body).toArray();
            const qint64 variant = outer.at(0).toInteger(-1);
            const QCborArray fields = outer.at(1).toArray();
            if (variant == 0) {
                seen << "hello";
                if (!m_failMessage.isEmpty()) {
                    sendFrame(QCborArray{9, QCborArray{256, m_failMessage, 1}});
                    return;
                }
                sendFrame(QCborArray{
                    0,
                    QCborArray{
                        1,
                        QCborArray{true, QStringLiteral("HEADLESS-1")},
                        QCborArray{QCborArray{QStringLiteral("HEADLESS-1"), 64, 48, qint64(m_scaleMilli)}},
                        QCborArray{},
                    },
                });
                sendFrame(QCborArray{12, QCborArray{42}});
                sendFrame(QCborArray{
                    1,
                    QCborArray{1, m_dual ? 1 : 2, 1, 64, 48, qint64(m_scaleMilli), QByteArray(),
                               QCborValue(QCborValue::Null), 64, 48, 60},
                });
                QByteArray mainData, auxData;
                encodeGliffTestFrame(m_dual, 64, 48, &mainData, &auxData);
                sendFrame(QCborArray{2, QCborArray{1, 1000, true, QCborArray{}, mainData.size(), auxData.size()}},
                          mainData, auxData);
            } else if (variant == 1) {
                seen << QString("resize %1 %2 %3")
                            .arg(fields.at(0).toInteger())
                            .arg(fields.at(1).toInteger())
                            .arg(qRound(fields.at(2).toDouble() * 100));
            } else if (variant == 2) {
                seen << QString("key %1 %2").arg(fields.at(0).toInteger()).arg(fields.at(1).toBool() ? 1 : 0);
            } else if (variant == 3) {
                seen << QString("motion %1 %2")
                            .arg(qRound(fields.at(0).toDouble()))
                            .arg(qRound(fields.at(1).toDouble()));
            } else if (variant == 4) {
                seen << QString("button %1 %2").arg(fields.at(0).toInteger()).arg(fields.at(1).toBool() ? 1 : 0);
            } else if (variant == 5) {
                seen << QString("axis %1 %2 %3 %4")
                            .arg(fields.at(0).toInteger())
                            .arg(qRound(fields.at(1).toDouble()))
                            .arg(fields.at(2).isNull() ? QStringLiteral("none") : QString::number(fields.at(2).toInteger()))
                            .arg(fields.at(3).toBool() ? 1 : 0);
            } else if (variant == 6) {
                seen << QString("frameack %1").arg(fields.at(0).toInteger());
            } else if (variant == 8) {
                QStringList mimeTypes;
                for (const QCborValue &m : fields.at(1).toArray())
                    mimeTypes << m.toString();
                seen << QString("offer %1 %2 seen %3")
                            .arg(fields.at(0).toInteger())
                            .arg(mimeTypes.join(','))
                            .arg(fields.at(3).toInteger(-1));
            } else if (variant == 9) {
                const qint64 id = fields.at(0).toInteger();
                seen << QString("request %1 %2 %3")
                            .arg(id)
                            .arg(fields.at(1).toInteger())
                            .arg(fields.at(2).toArray().at(1).toArray().at(0).toString());
                sendFrame(QCborArray{7, QCborArray{id, 0, clipboardText.size(), false}}, clipboardText);
                sendFrame(QCborArray{7, QCborArray{id, clipboardText.size(), 0, true}});
            } else if (variant == 10) {
                const qint64 id = fields.at(0).toInteger();
                m_pasted[id] += payload;
                if (fields.at(3).toBool())
                    seen << QString("pasted %1 %2").arg(id).arg(QString::fromUtf8(m_pasted.take(id)));
            } else if (variant == 13) {
                seen << QString("ack %1 %2").arg(fields.at(0).toInteger()).arg(fields.at(1).toInteger());
            } else if (variant == 14) {
                seen << QString("abort %1").arg(fields.at(0).toInteger());
            } else if (variant == 12) {
                seen << "bye";
            } else if (variant == 16) {
                seen << QString("pong %1").arg(fields.at(0).toInteger());
            }
        }
    }

    bool m_dual;
    quint32 m_scaleMilli;
    QString m_failMessage;
    QTcpServer m_server;
    QTcpSocket *m_socket = nullptr;
    QByteArray m_buf;
    QHash<qint64, QByteArray> m_pasted;
};

// All open session windows (every top-level QQuickWindow other than the main list).
QList<QQuickWindow *> sessionWindows(QWindow *mainWindow) {
    QList<QQuickWindow *> result;
    for (QWindow *w : QGuiApplication::topLevelWindows()) {
        if (w == mainWindow)
            continue;
        if (auto *quick = qobject_cast<QQuickWindow *>(w); quick && quick->property("controller").isValid())
            result << quick;
    }
    return result;
}

QQuickWindow *windowFor(QWindow *mainWindow, SessionController *controller) {
    for (QQuickWindow *w : sessionWindows(mainWindow))
        if (w->property("controller").value<QObject *>() == controller)
            return w;
    return nullptr;
}

// A key press or release as the desktop delivers one, with the XKB keycode
// QTest's own key events lack.
void sendNativeKey(QWindow *window, QEvent::Type type, int key, quint32 keycode, quint32 keysym,
                   Qt::KeyboardModifiers modifiers = Qt::NoModifier, bool autoRepeat = false) {
    QKeyEvent event(type, key, modifiers, keycode, keysym, 0, {}, autoRepeat);
    QCoreApplication::sendEvent(window, &event);
}

} // namespace

class JemminaTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        registerJemminaTypes();
    }

    void connectionsSurviveARestart() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        QString studio;
        {
            Backend backend(dir.path(), &secrets);
            backend.saveConnection({{"name", "Windows"}, {"protocol", "rdp"}, {"address", "10.0.0.5:3390"}, {"domain", "CORP"}});
            studio = backend.saveConnection(
                {{"name", "studio"}, {"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}, {"password", "secret"}});
            QVERIFY(!studio.isEmpty());
        }
        // The password went to the keyring, and nowhere near the file.
        QCOMPARE(secrets.passwords.value(studio), QString("secret"));
        QFile file(dir.path() + "/connections.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(!file.readAll().contains("secret"));

        Backend backend(dir.path(), &secrets);
        ConnectionStore *connections = backend.connections();
        QCOMPARE(connections->count(), 2);
        // Sorted by title, whatever its case.
        QCOMPARE(connections->idAt(0), studio);
        QCOMPARE(connections->get(studio).value("username").toString(), QString("ada"));
        QCOMPARE(connections->get(connections->idAt(1)).value("domain").toString(), QString("CORP"));
    }

    void anAddressNamesAHostAndMaybeAPort_data() {
        QTest::addColumn<QString>("address");
        QTest::addColumn<bool>("valid");
        QTest::addColumn<QString>("host");
        QTest::addColumn<int>("port");
        QTest::newRow("name") << "studio.local" << true << "studio.local" << 0;
        QTest::newRow("port") << " 10.0.0.5:3390 " << true << "10.0.0.5" << 3390;
        QTest::newRow("ipv6") << "fe80::1" << true << "fe80::1" << 0;
        QTest::newRow("ipv6 port") << "[::1]:5901" << true << "::1" << 5901;
        QTest::newRow("empty") << "" << false << "" << 0;
        QTest::newRow("no port") << "host:" << false << "" << 0;
        QTest::newRow("not a port") << "host:vnc" << false << "" << 0;
        QTest::newRow("port too large") << "host:70000" << false << "" << 0;
        QTest::newRow("two words") << "my host" << false << "" << 0;
        QTest::newRow("an option") << "-oProxyCommand=id" << false << "" << 0;
    }

    void anAddressNamesAHostAndMaybeAPort() {
        QFETCH(QString, address);
        QFETCH(bool, valid);
        QString host;
        int port = 0;
        QCOMPARE(ConnectionStore::parseAddress(address, &host, &port), valid);
        if (valid) {
            QTEST(host, "host");
            QTEST(port, "port");
        }
    }

    void anAddressThatIsNoneIsNotSaved() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        Backend backend(dir.path(), &secrets);
        QVERIFY(backend.saveConnection({{"protocol", "vnc"}, {"address", "host:port"}}).isEmpty());
        QCOMPARE(backend.connections()->total(), 0);
    }

    void anotherOmarchyOpensInTheWindow() {
        // Another Omarchy machine connects through the embedded gliff bridge
        // in the same window, using SSH keys rather than the keyring.
        QTemporaryDir dir;
        MemorySecrets secrets;
        QList<FakeSession *> made;
        QStringList protocols;
        Backend backend(dir.path(), &secrets, [&](const QString &protocol) {
            protocols << protocol;
            return made.emplaceBack(new FakeSession({}));
        });
        const QString desk = backend.saveConnection(
            {{"name", "Desk"}, {"protocol", "omarchy"}, {"address", "desk.local"}, {"username", "ada"}, {"password", "unused"}});
        const QString alias = backend.saveConnection({{"protocol", "omarchy"}, {"address", "homelab"}});
        // ssh signs in with its keys, and takes a port from its own config.
        QVERIFY(secrets.passwords.isEmpty());
        QVERIFY(backend.saveConnection({{"protocol", "omarchy"}, {"address", "desk.local:2222"}}).isEmpty());

        auto *first = backend.open(desk);
        QVERIFY(first);
        QCOMPARE(first->sessionId(), desk);
        QCOMPARE(first->sessionProtocol(), QString("omarchy"));
        QTRY_VERIFY(first->session() && first->session()->state() == Session::Connected);
        QCOMPARE(protocols, QStringList{"omarchy"});
        const Session::Target deskTarget = made.first()->opened();
        QCOMPARE(deskTarget.host, QString("desk.local"));
        QCOMPARE(deskTarget.port, 0);
        QCOMPARE(deskTarget.username, QString("ada"));
        QVERIFY(deskTarget.password.isEmpty());
        QVERIFY(backend.connections()->find(desk)->lastUsed > 0);
        QVERIFY(backend.notice().isEmpty());

        auto *second = backend.open(alias);
        QVERIFY(second && second != first);
        QTRY_COMPARE(made.size(), 2);
        QTRY_VERIFY(second->session() && second->session()->state() == Session::Connected);
        QCOMPARE(made.last()->opened().host, QString("homelab"));
        QCOMPARE(made.last()->opened().port, 0);
        QVERIFY(made.last()->opened().username.isEmpty());

        second->closeSession();
        QVERIFY(!backend.sessionFor(alias));
        QCOMPARE(backend.sessionFor(desk), first);
        QCOMPARE(first->session()->state(), Session::Connected);
        first->closeSession();
        QVERIFY(backend.controllers().isEmpty());
    }

    void searchNarrowsTheList() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        Backend backend(dir.path(), &secrets);
        backend.saveConnection({{"name", "studio"}, {"protocol", "applehp"}, {"address", "studio.local"}});
        backend.saveConnection({{"name", "Windows"}, {"protocol", "rdp"}, {"address", "10.0.0.5"}});
        backend.saveConnection({{"protocol", "vnc"}, {"address", "pi.local:5901"}});

        ConnectionStore *connections = backend.connections();
        connections->setFilter("LOCAL");
        QCOMPARE(connections->count(), 2);
        QCOMPARE(connections->total(), 3);
        connections->setFilter("rdp");
        QCOMPARE(connections->count(), 1);
        // A connection without a name goes by its address.
        connections->setFilter("pi");
        QCOMPARE(connections->get(connections->idAt(0)).value("title").toString(), QString("pi.local:5901"));
    }

    void removingAConnectionForgetsItsPassword() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        Backend backend(dir.path(), &secrets);
        const QString id = backend.saveConnection({{"protocol", "vnc"}, {"address", "pi.local"}, {"password", "raspberry"}});
        QVERIFY(secrets.passwords.contains(id));
        backend.removeConnection(id);
        QCOMPARE(backend.connections()->total(), 0);
        QVERIFY(!secrets.passwords.contains(id));
    }

    void openingUsesTheSavedPassword() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession({})); });
        const QString id = backend.saveConnection(
            {{"protocol", "rdp"}, {"address", "10.0.0.5"}, {"username", "ada"}, {"domain", "CORP"}, {"password", "secret"}});

        SessionController *controller = backend.open(id);
        QVERIFY(controller);
        controller->setViewport(1600, 900, 2);
        QCOMPARE(controller->sessionId(), id);
        QTRY_VERIFY(controller->session());
        QTRY_COMPARE(controller->session()->state(), Session::Connected);
        const Session::Target target = made.first()->opened();
        QCOMPARE(target.host, QString("10.0.0.5"));
        QCOMPARE(target.port, 3389);
        QCOMPARE(target.username, QString("ada"));
        QCOMPARE(target.domain, QString("CORP"));
        QCOMPARE(target.password, QString("secret"));
        QCOMPARE(target.viewport, QSize(1600, 900));
        QVERIFY(backend.connections()->find(id)->lastUsed > 0);

        // The window's later sizes follow, once they have settled.
        controller->setViewport(1000, 700, 2);
        QTRY_VERIFY(made.first()->seen().contains("viewport 1000x700"));

        QPointer<Session> liveSession(controller->session());
        controller->closeSession();
        QVERIFY(backend.controllers().isEmpty());
        QVERIFY(!backend.sessionFor(id));
        QTRY_VERIFY(!liveSession);
    }

    void whatTheUserTypedIsKeptOnceItWorked() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakePlan plan;
        plan.asks = true;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession(plan)); });
        const QString id = backend.saveConnection({{"protocol", "applehp"}, {"address", "studio.local"}});

        SessionController *controller = backend.open(id);
        QVERIFY(controller);
        QTRY_COMPARE(controller->question().value("kind").toString(), QString("credentials"));
        QVERIFY(controller->question().value("needsUsername").toBool());
        controller->answerCredentials("ada", "secret", true);
        QVERIFY(controller->question().isEmpty());
        QTRY_COMPARE(controller->session()->state(), Session::Connected);
        QCOMPARE(made.first()->answeredPassword(), QString("secret"));
        QCOMPARE(secrets.passwords.value(id), QString("secret"));
        QCOMPARE(backend.connections()->find(id)->username, QString("ada"));
    }

    void decliningToSignInGoesBackToTheList() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakePlan plan;
        plan.asks = true;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return new FakeSession(plan); });
        const QString id = backend.saveConnection({{"protocol", "vnc"}, {"address", "pi.local"}});

        SessionController *controller = backend.open(id);
        QVERIFY(controller);
        QTRY_COMPARE(controller->question().value("kind").toString(), QString("credentials"));
        controller->cancelQuestion();
        QTRY_VERIFY(backend.controllers().isEmpty());
        QVERIFY(secrets.passwords.isEmpty());
    }

    void aPasswordTurnedDownIsAskedForAgain() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakePlan plan;
        plan.error = "The server turned the password down.";
        plan.authFailed = true;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession(plan)); });
        const QString id = backend.saveConnection({{"protocol", "vnc"}, {"address", "pi.local"}, {"password", "stale"}});

        SessionController *controller = backend.open(id);
        QVERIFY(controller);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Closed);
        // A failure stays on screen, to say why.
        QCOMPARE(controller->sessionId(), id);
        QCOMPARE(controller->session()->error(), plan.error);
        QCOMPARE(made.first()->opened().password, QString("stale"));

        // The next try leaves the stale password out, so the session asks.
        plan = FakePlan();
        controller->retry();
        QTRY_COMPARE(made.size(), 2);
        QCOMPARE(made.last()->opened().password, QString());
        QTRY_COMPARE(controller->session()->state(), Session::Connected);
    }

    void multipleSessionsRunAndCloseIndependently() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakePlan macPlan;
        macPlan.asks = true;
        FakePlan winPlan;
        winPlan.asks = true;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &protocol) {
            return made.emplaceBack(new FakeSession(protocol == "applehp" ? macPlan : winPlan));
        });
        const QString mac = backend.saveConnection({{"name", "Mac"}, {"protocol", "applehp"}, {"address", "mac.local"}});
        const QString win = backend.saveConnection({{"name", "Windows"}, {"protocol", "rdp"}, {"address", "win.local"}});

        QSignalSpy activated(&backend, &Backend::sessionActivated);
        SessionController *macController = backend.open(mac);
        SessionController *winController = backend.open(win);
        QVERIFY(macController && winController && macController != winController);
        QCOMPARE(backend.controllers().size(), 2);

        // Opening an already-open connection activates it instead of starting a second session.
        QSignalSpy macActivateRequested(macController, &SessionController::activateRequested);
        QCOMPARE(backend.open(mac), macController);
        QCOMPARE(backend.controllers().size(), 2);
        QCOMPARE(activated.size(), 1);
        QCOMPARE(macActivateRequested.size(), 1);

        QTRY_COMPARE(macController->question().value("kind").toString(), QString("credentials"));
        QTRY_COMPARE(winController->question().value("kind").toString(), QString("credentials"));
        QCOMPARE(made.size(), 2);

        // Each session answers its own credentials without disturbing the other.
        macController->answerCredentials("ada", "mac-pass", true);
        QTRY_COMPARE(macController->session()->state(), Session::Connected);
        QCOMPARE(winController->question().value("kind").toString(), QString("credentials"));

        winController->answerCredentials("bob", "win-pass", true);
        QTRY_COMPARE(winController->session()->state(), Session::Connected);
        QCOMPARE(made[0]->answeredUsername(), QString("ada"));
        QCOMPARE(made[0]->answeredPassword(), QString("mac-pass"));
        QCOMPARE(made[1]->answeredUsername(), QString("bob"));
        QCOMPARE(made[1]->answeredPassword(), QString("win-pass"));

        // Closing one session reclaims only that session; the other stays alive.
        QPointer<SessionController> macCtrlGuard(macController);
        QPointer<Session> macSessionGuard(macController->session());
        QPointer<SessionController> winCtrlGuard(winController);
        QPointer<Session> winSessionGuard(winController->session());

        macController->closeSession();
        QCOMPARE(backend.controllers().size(), 1);
        QVERIFY(!backend.sessionFor(mac));
        QCOMPARE(backend.sessionFor(win), winController);
        QTRY_VERIFY(!macCtrlGuard && !macSessionGuard);
        QVERIFY(winCtrlGuard && winSessionGuard);
        QCOMPARE(winController->session()->state(), Session::Connected);

        winController->closeSession();
        QVERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(!winCtrlGuard && !winSessionGuard);

        // Editing a connection's address during async password lookup aborts the
        // pending open rather than sending the old host's password to the new host.
        const QString pendingId = backend.saveConnection(
            {{"protocol", "rdp"}, {"address", "old.local"}, {"username", "alice"}, {"password", "old-pass"}});
        const int madeBefore = made.size();
        SessionController *pendingCtrl = backend.open(pendingId);
        QVERIFY(pendingCtrl && !pendingCtrl->session());
        QCOMPARE(backend.saveConnection({{"id", pendingId}, {"protocol", "rdp"}, {"address", "new.local"}, {"username", "alice"}}),
                 pendingId);
        QTRY_VERIFY(backend.controllers().isEmpty());
        QCOMPARE(made.size(), madeBefore);

        // Editing a connection's address while its session is waiting for credentials
        // keeps the live session's original title and avoids saving its credentials
        // under the edited target.
        const QString hostId = backend.saveConnection({{"protocol", "applehp"}, {"address", "old.local"}});
        SessionController *hostCtrl = backend.open(hostId);
        QVERIFY(hostCtrl);
        QTRY_COMPARE(hostCtrl->question().value("kind").toString(), QString("credentials"));
        QCOMPARE(hostCtrl->sessionTitle(), QString("old.local"));

        backend.saveConnection({{"id", hostId}, {"protocol", "applehp"}, {"address", "new.local"}});
        QCOMPARE(hostCtrl->sessionTitle(), QString("old.local"));
        hostCtrl->answerCredentials("eve", "old-pass", true);
        QTRY_COMPARE(hostCtrl->session()->state(), Session::Connected);
        QVERIFY(!secrets.passwords.contains(hostId));
        QVERIFY(backend.connections()->find(hostId)->username.isEmpty());
        QCOMPARE(backend.connections()->find(hostId)->lastUsed, 0);
        hostCtrl->closeSession();
        QVERIFY(backend.controllers().isEmpty());
    }

    void editingLoginWhileConnecting_data() {
        QTest::addColumn<QString>("field");
        QTest::newRow("user") << QString("username");
        QTest::newRow("domain") << QString("domain");
        QTest::newRow("password") << QString("password");
    }

    void editingLoginWhileConnecting() {
        QFETCH(QString, field);
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakePlan plan;
        plan.asks = true;
        int starts = 0;
        Backend backend(dir.path(), &secrets, [&](const QString &) {
            ++starts;
            return new FakeSession(plan);
        });
        QVariantMap fields{{"protocol", "rdp"}, {"address", "desk.local"}, {"username", "ada"}, {"domain", "LAB"}};
        const QString id = backend.saveConnection(fields);
        fields["id"] = id;

        // An edited login invalidates the pending keyring lookup.
        QVERIFY(backend.open(id));
        fields[field] = "changed";
        backend.saveConnection(fields);
        QTRY_VERIFY(backend.controllers().isEmpty());
        QCOMPARE(starts, 0);

        // A successful sign-in in an older window cannot replace the edited credentials.
        auto *controller = backend.open(id);
        QVERIFY(controller);
        QTRY_COMPARE(controller->question().value("kind").toString(), QString("credentials"));
        fields[field] = "latest";
        backend.saveConnection(fields);
        controller->answerCredentials("ada", "old-password", true);
        QTRY_COMPARE(controller->session()->state(), Session::Connected);
        QCOMPARE(secrets.passwords.value(id), fields.value("password").toString());
        QCOMPARE(backend.connections()->find(id)->lastUsed, 0);
    }

    void theCommandLineAsksForAConnectionAndAnApplication() {
        const Backend::Launch nothing = Backend::launchFor({"jemmina"});
        QVERIFY(nothing.problem.isEmpty() && nothing.connection.isEmpty() && nothing.app.isEmpty());

        const Backend::Launch app = Backend::launchFor({"jemmina", "--connect", "studio", "--app", "com.apple.Safari"});
        QVERIFY(app.problem.isEmpty());
        QCOMPARE(app.connection, QString("studio"));
        QCOMPARE(app.app, QString("com.apple.Safari"));

        // An application is one of a connection, and named by a bundle id:
        // anything else would be handed to the Mac's shell as it is.
        QVERIFY(!Backend::launchFor({"jemmina", "--app", "com.apple.Safari"}).problem.isEmpty());
        QVERIFY(!Backend::launchFor({"jemmina", "--connect", "studio", "--app", "Safari; rm -rf ~"}).problem.isEmpty());
        QVERIFY(!Backend::launchFor({"jemmina", "--frobnicate"}).problem.isEmpty());
    }

    void aBundleIdIsLettersDigitsDotsHyphensAndUnderscores_data() {
        QTest::addColumn<QString>("bundleId");
        QTest::addColumn<bool>("valid");
        QTest::newRow("safari") << "com.apple.Safari" << true;
        QTest::newRow("hyphen and digits") << "com.1password-7.app" << true;
        QTest::newRow("empty") << "" << false;
        QTest::newRow("a command") << "com.apple.Safari;id" << false;
        QTest::newRow("a substitution") << "$(id)" << false;
        QTest::newRow("a space") << "com.apple.Safari -n" << false;
        QTest::newRow("a line") << "com.apple.Safari\n" << false;
        QTest::newRow("an underscore") << "com.apple.Image_Capture" << true;
        QTest::newRow("another script") << QString::fromUtf8("com.apple.Sáfari") << false;
    }

    void aBundleIdIsLettersDigitsDotsHyphensAndUnderscores() {
        QFETCH(QString, bundleId);
        QTEST(MacApps::validBundleId(bundleId), "valid");
    }

    void connectOpensTheConnectionInPlaceOfTheList() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        MemorySecrets secrets;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession({})); });
        backend.saveConnection({{"name", "Windows"}, {"protocol", "rdp"}, {"address", "10.0.0.5"}});
        const QString studio = backend.saveConnection({{"name", "studio"}, {"protocol", "applehp"}, {"address", "studio.local"}});

        const Backend::Launch launch = Backend::launchFor({"jemmina", "--connect", studio});
        QVERIFY(launch.problem.isEmpty());

        // As main() goes about it: the list is loaded, as it makes the
        // windows, but not shown. The one window then closing would quit.
        QGuiApplication::setQuitOnLastWindowClosed(false);
        const auto restore = qScopeGuard([] { QGuiApplication::setQuitOnLastWindowClosed(true); });
        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.setInitialProperties({{"visible", false}});
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *list = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(list);

        SessionController *controller = backend.open(launch.connection, launch.app);
        QVERIFY(controller);
        QCOMPARE(controller->sessionId(), studio);
        QQuickWindow *window = windowFor(list, controller);
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QVERIFY(!list->isVisible());
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        QCOMPARE(made.size(), 1);
        QCOMPARE(made.first()->opened().host, QString("studio.local"));

        // A connection there is none of opens nothing.
        QVERIFY(!backend.open("gone"));
        QCOMPARE(backend.controllers().size(), 1);
        QCOMPARE(sessionWindows(list).size(), 1);

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void aMacBringsAnApplicationUpOnceItsDesktopIs() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        FakePlan plan;
        plan.asks = true;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession(plan)); });
        // The port is Screen Sharing's, and none of ssh's; who signs in is
        // only typed on the way in.
        const QString studio = backend.saveConnection({{"protocol", "applehp"}, {"address", "studio.local:5901"}});
        const Backend::Launch launch = Backend::launchFor({"jemmina", "--connect", studio, "--app", "com.apple.Safari"});
        QVERIFY(launch.problem.isEmpty());

        SessionController *controller = backend.open(launch.connection, launch.app);
        QVERIFY(controller);
        QTRY_COMPARE(controller->question().value("kind").toString(), QString("credentials"));
        // Nothing is asked of the Mac before its desktop is up.
        QVERIFY(controller->findChildren<QProcess *>().isEmpty());
        controller->answerCredentials("ada", "secret", false);
        QTRY_COMPARE(controller->session()->state(), Session::Connected);

        // Once, as that user at that host, and without a question: ssh fails
        // rather than ask for a password, and soon when nothing answers.
        QTRY_COMPARE(mac.calls(), QStringList{sshTo("/bin/sh -s -- open com.apple.Safari")});
        QTRY_VERIFY(controller->findChildren<QProcess *>().isEmpty());
        controller->setViewport(1600, 900, 2);
        QTRY_VERIFY(made.first()->seen().contains("viewport 1600x900"));
        QVERIFY(controller->findChildren<QProcess *>().isEmpty());
        QCOMPARE(mac.calls().size(), 1);

        // Asked for another application of the Mac, the session it has is
        // shown, and the Mac told at once.
        QSignalSpy activated(controller, &SessionController::activateRequested);
        QCOMPARE(backend.open(studio, "com.apple.Notes"), controller);
        QCOMPARE(activated.size(), 1);
        QCOMPARE(made.size(), 1);
        QTRY_COMPARE(mac.calls(), (QStringList{sshTo("/bin/sh -s -- open com.apple.Safari"), sshTo("/bin/sh -s -- open com.apple.Notes")}));
        QTRY_VERIFY(controller->findChildren<QProcess *>().isEmpty());

        // Only a Mac has applications.
        const QString windows = backend.saveConnection({{"protocol", "rdp"}, {"address", "10.0.0.5"}});
        QVERIFY(!backend.open(windows, "com.apple.Safari"));
        QVERIFY(!backend.sessionFor(windows));
    }

    void aMacThatTurnsSshAwayKeepsItsSession() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        QVERIFY(write(mac.dir.filePath("refusal"), "Warning: Permanently added 'studio.local' to the list of known hosts.\n"
                                                   "ada@studio.local: Permission denied (publickey,password).\n"));
        Backend backend(dir.path(), &secrets, [](const QString &) { return new FakeSession({}); });
        const QString studio = backend.saveConnection(
            {{"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}, {"password", "secret"}});

        // The log says why, in ssh's last words, and names nobody.
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("the Mac did not bring up com\\.apple\\.Safari because: "
                                                              "studio\\.local: Permission denied \\(publickey,password\\)\\.$"));
        SessionController *controller = backend.open(studio, "com.apple.Safari");
        QVERIFY(controller);
        QTRY_COMPARE(mac.calls().size(), 1);
        // The log has it once ssh is done with.
        QTRY_VERIFY(controller->findChildren<QProcess *>().isEmpty());
        QCOMPARE(backend.sessionFor(studio), controller);
        QCOMPARE(controller->session()->state(), Session::Connected);
        QVERIFY(controller->session()->error().isEmpty());
        QVERIFY(backend.notice().isEmpty());
        QCOMPARE(mac.calls().size(), 1);
    }

    void whatIsNoBundleIdNeverReachesSsh() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        Backend backend(dir.path(), &secrets, [](const QString &) { return new FakeSession({}); });
        const QString studio = backend.saveConnection(
            {{"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}, {"password", "secret"}});

        // The command line turns it down before anything is opened.
        QVERIFY(!Backend::launchFor({"jemmina", "--connect", studio, "--app", "com.apple.Safari;id"}).problem.isEmpty());

        // And should one come another way, the session says so and leaves
        // ssh alone: the refusal is logged as the desktop comes up.
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("because: it is not a bundle id$"));
        SessionController *controller = backend.open(studio, "com.apple.Safari;id");
        QVERIFY(controller);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        QVERIFY(controller->findChildren<QProcess *>().isEmpty());
        QVERIFY(mac.calls().isEmpty());
        QCOMPARE(backend.sessionFor(studio), controller);
    }

    void aMacWhoseSignInChangedIsNotAskedForAnApplication() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        Backend backend(dir.path(), &secrets, [](const QString &) { return new FakeSession({}); });
        const QString studio = backend.saveConnection(
            {{"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}, {"password", "secret"}});
        SessionController *controller = backend.open(studio);
        QVERIFY(controller);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);

        // The connection names another Mac now, while the desktop of the one
        // it named is still up: ssh would go to the wrong one, so it is left
        // alone, and the log says so.
        backend.saveConnection({{"id", studio}, {"protocol", "applehp"}, {"address", "attic.local"}, {"username", "ada"}});
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("the Mac was not asked to bring up com\\.apple\\.Safari "
                                                              "because the connection was removed or changed$"));
        QCOMPARE(backend.open(studio, "com.apple.Safari"), controller);
        QVERIFY(controller->findChildren<QProcess *>().isEmpty());
        QVERIFY(mac.calls().isEmpty());
        QCOMPARE(controller->session()->state(), Session::Connected);
    }

    void anApplicationAskedForIsDroppedOnceTheConnectionIsNoMacs() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        FakePlan plan;
        plan.error = "The Mac did not answer.";
        Backend backend(dir.path(), &secrets, [&](const QString &) { return new FakeSession(plan); });
        const QString studio = backend.saveConnection(
            {{"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}, {"password", "secret"}});

        // The Mac's desktop never came up, so the application still waits
        // when the connection is made a VNC server's and tried again.
        SessionController *controller = backend.open(studio, "com.apple.Safari");
        QVERIFY(controller);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Closed);
        backend.saveConnection({{"id", studio}, {"protocol", "vnc"}, {"address", "studio.local"}, {"username", "ada"}});
        plan = FakePlan();
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("the Mac was not asked to bring up com\\.apple\\.Safari "
                                                              "because the connection was removed or changed$"));
        controller->retry();
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        QVERIFY(controller->findChildren<QProcess *>().isEmpty());
        QVERIFY(mac.calls().isEmpty());
    }

    void aSecondStartHandsOverWhatItWasStartedFor() {
        // What the second Jemmina writes to the first one's socket, and what
        // the first makes of it.
        const Backend::Launch asked = Backend::launchFor({"jemmina", "--connect", "studio", "--app", "com.apple.Safari"});
        const Backend::Launch heard = Backend::Launch::fromMessage(asked.message());
        QCOMPARE(heard.connection, QString("studio"));
        QCOMPARE(heard.app, QString("com.apple.Safari"));
        QVERIFY(heard.problem.isEmpty());

        // Started for nothing, it asks for the list; so does a Jemmina from
        // before this, which says nothing at all.
        QVERIFY(Backend::Launch::fromMessage(Backend::launchFor({"jemmina"}).message()).connection.isEmpty());
        QVERIFY(Backend::Launch::fromMessage({}).connection.isEmpty());

        // What could not have come from a command line is not acted on.
        QVERIFY(!Backend::Launch::fromMessage("studio\ncom.apple.Safari;id\n").problem.isEmpty());
        QVERIFY(!Backend::Launch::fromMessage("\ncom.apple.Safari\n").problem.isEmpty());
    }

    void aMacsApplicationGetsAWindowByItsLaunchersName() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        Backend backend(dir.path(), &secrets, [](const QString &) { return new FakeSession({}); });
        const QString studio = backend.saveConnection(
            {{"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}, {"password", "secret"}});
        const QString windows = backend.saveConnection({{"protocol", "rdp"}, {"address", "10.0.0.5"}, {"password", "secret"}});

        // A window takes its name for the compositor as it is made, which is
        // as the session is announced: the launcher's then, and Jemmina's
        // again right after, for every other window.
        const QString usual = QGuiApplication::desktopFileName();
        QStringList names;
        connect(&backend, &Backend::sessionOpened, this, [&] { names << QGuiApplication::desktopFileName(); });
        QVERIFY(backend.open(studio, "com.apple.Safari"));
        QCOMPARE(QGuiApplication::desktopFileName(), usual);
        QVERIFY(backend.open(windows));
        QCOMPARE(names, (QStringList{MacApps::desktopFileName(studio, "com.apple.Safari"), usual}));
    }

    void aMacsApplicationThatComesUpSmallIsMadeToFillTheDisplay() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession({})); });
        const QString studio = backend.saveConnection(
            {{"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}, {"password", "secret"}});

        // The Mac says the window leaves room: Fn, Control and F go down in
        // the session, and come up the other way round.
        QVERIFY(write(mac.dir.filePath("window"), "small\n"));
        SessionController *controller = backend.open(studio, "com.apple.Safari");
        QVERIFY(controller);
        QTRY_COMPARE(mac.calls(), QStringList{sshTo("/bin/sh -s -- open com.apple.Safari")});
        const QStringList fill = {"key 472 0 1", "key 37 0 1", "key 41 0 1", "key 41 0 0", "key 37 0 0", "key 472 0 0"};
        QTRY_VERIFY(made.first()->seen().contains(fill.last()));
        QStringList keys;
        for (const QString &line : made.first()->seen())
            if (line.startsWith("key "))
                keys << line;
        QCOMPARE(keys, fill);

        // A window that fills the display already is left as it is.
        QVERIFY(write(mac.dir.filePath("window"), "filled\n"));
        QCOMPARE(backend.open(studio, "com.apple.Notes"), controller);
        QTRY_COMPARE(mac.calls().size(), 2);
        QTRY_VERIFY(controller->findChildren<QProcess *>().isEmpty());
        keys.clear();
        for (const QString &line : made.first()->seen())
            if (line.startsWith("key "))
                keys << line;
        QCOMPARE(keys, fill);
    }

    void aMacListsItsApplicationsByName() {
        const QList<MacApps::App> apps = MacApps::parse("Last login: Sat Dec 19 on ttys003\n"
                                                        "com.apple.Safari\tSafari\n"
                                                        "com.microsoft.VSCode\tCode\r\n"
                                                        "com.apple.dt.Xcode\tXcode\n"
                                                        "com.apple.dt.Xcode\tXcode-beta\n"
                                                        "com.bad;id\tBad\n"
                                                        "com.no.name\t\n"
                                                        "cn.wps.office\tWPS Office \xe5\x8a\x9e\xe5\x85\xac\n"
                                                        "com.apple.calculator\tcalculator\n");
        QStringList listed;
        for (const MacApps::App &app : apps)
            listed << app.bundleId + ' ' + app.name;
        // Sorted by name whatever its case; what the shell said on the way
        // in, an id the shell could not be handed back, a second application
        // of an id, and one without a name are left out.
        QCOMPARE(listed, (QStringList{"com.apple.calculator calculator", "com.microsoft.VSCode Code", "com.apple.Safari Safari",
                                      QString::fromUtf8("cn.wps.office WPS Office 办公"), "com.apple.dt.Xcode Xcode"}));
    }

    void anApplicationPickedGetsALauncher() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        FakeMac mac;
        QVERIFY(write(mac.dir.filePath("apps"), "com.apple.Safari\tSafari\n"
                                                "com.apple.Notes\tNotes\n"
                                                "com.apple.finder\tFinder\n"));
        // An icon, after what the Mac's shell said on its way in.
        QImage picture(8, 8, QImage::Format_RGB32);
        picture.fill(Qt::blue);
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly) && picture.save(&buffer, "PNG"));
        QVERIFY(write(mac.dir.filePath("icon"), "Last login: Sat Dec 19\n" + png));

        const QString launchers = dir.path() + "/applications";
        Backend backend(dir.path(), &secrets, {}, launchers);
        const QString studio = backend.saveConnection(
            {{"name", "studio"}, {"protocol", "applehp"}, {"address", "studio.local:5901"}, {"username", "ada"}});
        MacApps *apps = backend.apps();

        // The Mac is asked without the window waiting for it.
        apps->load(studio);
        QVERIFY(apps->busy());
        QCOMPARE(apps->count(), 0);
        QTRY_VERIFY(!apps->busy());
        QVERIFY(apps->error().isEmpty());
        QCOMPARE(mac.calls(), QStringList{sshTo("/bin/sh -s")});
        QCOMPARE(apps->count(), 3);
        QCOMPARE(apps->data(apps->index(0), MacApps::NameRole).toString(), QString("Finder"));
        QCOMPARE(apps->data(apps->index(2), MacApps::BundleIdRole).toString(), QString("com.apple.Safari"));

        // The list is narrowed by a name, or by a bundle id, in any case.
        apps->setFilter("NOTE");
        QCOMPARE(apps->count(), 1);
        QCOMPARE(apps->data(apps->index(0), MacApps::NameRole).toString(), QString("Notes"));
        apps->setFilter("apple.f");
        QCOMPARE(apps->count(), 1);
        QCOMPARE(apps->data(apps->index(0), MacApps::NameRole).toString(), QString("Finder"));
        apps->setFilter("zzz");
        QCOMPARE(apps->count(), 0);
        apps->add(0);
        QVERIFY(!apps->busy());
        apps->setFilter("saf");
        QCOMPARE(apps->count(), 1);

        // The one picked gets a launcher that opens the Mac with it up, under
        // its own name and icon, and that the compositor matches its window to.
        apps->add(0);
        QVERIFY(apps->busy());
        QTRY_VERIFY(!apps->busy());
        QVERIFY(apps->error().isEmpty());
        QCOMPARE(apps->added(), QString("Safari"));
        QCOMPARE(mac.calls().last(), sshTo("/bin/sh -s -- com.apple.Safari"));
        const QString name = MacApps::desktopFileName(studio, "com.apple.Safari");
        QCOMPARE(name, "jemmina-" + studio + "-com.apple.Safari");
        QFile icon(launchers + "/icons/" + name + ".png");
        QVERIFY(icon.open(QIODevice::ReadOnly));
        QCOMPARE(icon.readAll(), png);
        QFile launcher(launchers + '/' + name + ".desktop");
        QVERIFY(launcher.open(QIODevice::ReadOnly));
        QStringList entry = QString::fromUtf8(launcher.readAll()).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(entry.first(), QString("[Desktop Entry]"));
        QVERIFY(entry.contains("Type=Application"));
        QVERIFY(entry.contains("Name=Safari"));
        QVERIFY(entry.contains("Exec=jemmina --connect " + studio + " --app com.apple.Safari"));
        QVERIFY(entry.contains("Icon=" + icon.fileName()));
        QVERIFY(entry.contains("StartupWMClass=" + name));
        // What it runs is what the command line takes.
        const Backend::Launch launch = Backend::launchFor(entry.filter("Exec=").first().mid(5).split(' '));
        QVERIFY(launch.problem.isEmpty());
        QCOMPARE(launch.connection, studio);
        QCOMPARE(launch.app, QString("com.apple.Safari"));

        // An application whose icon the Mac could not hand over takes Jemmina's.
        QVERIFY(QFile::remove(mac.dir.filePath("icon")));
        apps->setFilter("notes");
        apps->add(0);
        QTRY_COMPARE(apps->added(), QString("Notes"));
        QFile plain(launchers + '/' + MacApps::desktopFileName(studio, "com.apple.Notes") + ".desktop");
        QVERIFY(plain.open(QIODevice::ReadOnly));
        entry = QString::fromUtf8(plain.readAll()).split('\n', Qt::SkipEmptyParts);
        QVERIFY(entry.contains("Name=Notes"));
        QVERIFY(entry.contains("Icon=jemmina"));
        QVERIFY(!QFile::exists(apps->iconPath(studio, "com.apple.Notes")));

        // A Mac that turns ssh away is not waited for: the list says why, in
        // ssh's last words, and what ssh needs.
        QVERIFY(write(mac.dir.filePath("refusal"), "no such identity: /home/ada/.ssh/id_ed25519: No such file or directory\n"
                                                   "ada@studio.local: Permission denied (publickey,password).\n"));
        apps->load(studio);
        QTRY_VERIFY(!apps->busy());
        QCOMPARE(apps->count(), 0);
        QVERIFY(apps->added().isEmpty());
        QVERIFY(apps->error().startsWith(
            "The Mac could not be asked over ssh: ada@studio.local: Permission denied (publickey,password).\n"));
        QVERIFY(apps->error().contains("Remote Login"));
    }

    void vncShowsTheDesktopAndTakesInput() {
        FakeVnc server;
        QTRY_VERIFY_WITH_TIMEOUT(server.ready(), 5000);

        VncSession session;
        session.open(vncTarget(server.port));
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Connected, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(session.remoteSize(), QSize(64, 48), 5000);
        // Red on the left and blue on the right, not the other way round.
        QTRY_COMPARE_WITH_TIMEOUT(session.frame().pixelColor(4, 4), QColor(255, 0, 0), 5000);
        QCOMPARE(session.frame().pixelColor(60, 4), QColor(0, 0, 255));
        // Opaque, whatever VNC left in each pixel's spare byte: drawn with
        // that as its alpha, the window behind would show through.
        QCOMPARE(qAlpha(*reinterpret_cast<const QRgb *>(session.frame().constBits())), 255);

        session.key(38, 'a', true);
        session.key(38, 'a', false);
        session.pointer(QPoint(10, 20), Qt::LeftButton);
        session.pointer(QPoint(10, 20), Qt::NoButton);
        QTRY_VERIFY_WITH_TIMEOUT(server.ready() && server.output().contains("pointer 10 20 0"), 5000);
        QVERIFY(server.output().contains("key 97 1\nkey 97 0\n"));
        QVERIFY(server.output().contains("pointer 10 20 1\n"));

        session.close();
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 5000);
        QVERIFY(session.error().isEmpty());
    }

    void vncSharesClipboardText() {
        FakeVnc server;
        QTRY_VERIFY_WITH_TIMEOUT(server.ready(), 5000);
        VncSession session;
        QSignalSpy copied(&session, &Session::remoteClipboardChanged);
        session.open(vncTarget(server.port));
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Connected, 5000);

        // The extended clipboard carries any text, as UTF-8, both ways.
        session.setClipboardText(QString::fromUtf8("\u4f60\u597d \u2713"));
        QTRY_VERIFY_WITH_TIMEOUT(server.ready() && server.output().contains(QString::fromUtf8("utf8 \u4f60\u597d \u2713\n")), 5000);
        session.key(96, 0xffc9, true);
        QTRY_COMPARE_WITH_TIMEOUT(copied.size(), 1, 5000);
        QCOMPARE(copied.first().first().toString(), QString::fromUtf8("caf\u00e9 \u2713\nok"));
        QVERIFY(!server.output().contains("latin1"));
    }

    void vncSharesLatin1TextWithOlderServers() {
        FakeVnc server({}, true);
        QTRY_VERIFY_WITH_TIMEOUT(server.ready(), 5000);
        VncSession session;
        QSignalSpy copied(&session, &Session::remoteClipboardChanged);
        session.open(vncTarget(server.port));
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Connected, 5000);

        // Text Latin-1 can't carry stays here; the rest goes.
        session.setClipboardText(QString::fromUtf8("\u4f60\u597d"));
        // A key between the two, so the second doesn't replace the first.
        session.key(38, 'a', true);
        session.setClipboardText(QString::fromUtf8("caf\u00e9"));
        QTRY_VERIFY_WITH_TIMEOUT(server.ready() && server.output().contains(QString::fromUtf8("latin1 caf\u00e9\n")), 5000);
        QCOMPARE(server.output().count("latin1"), 1);
        QVERIFY(!server.output().contains("utf8"));
        session.key(96, 0xffc9, true);
        QTRY_COMPARE_WITH_TIMEOUT(copied.size(), 1, 5000);
        QCOMPARE(copied.first().first().toString(), QString::fromUtf8("caf\u00e9\nok"));
    }

    void vncAsksForThePasswordTheServerWants() {
        FakeVnc server("opensesame");
        QTRY_VERIFY_WITH_TIMEOUT(server.ready(), 5000);

        // A saved password that is wrong is turned down, and says so.
        VncSession stale;
        stale.open(vncTarget(server.port, "wrong"));
        QTRY_COMPARE_WITH_TIMEOUT(stale.state(), Session::Closed, 5000);
        QVERIFY(stale.authFailed());
        QVERIFY(!stale.error().isEmpty());

        // Without one the session asks, and the answer gets it in.
        VncSession session;
        QSignalSpy asked(&session, &Session::credentialsRequested);
        session.open(vncTarget(server.port));
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 1, 5000);
        QCOMPARE(asked.first().first().toBool(), false);
        session.answerCredentials({}, "opensesame");
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Connected, 5000);
    }

    void vncSaysWhenNothingAnswers() {
        // A port that was free a moment ago, with nothing listening on it.
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost));
        const int port = probe.serverPort();
        probe.close();

        VncSession session;
        session.open(vncTarget(port));
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 15000);
        QVERIFY(!session.error().isEmpty());
        QVERIFY(!session.authFailed());
    }

    void macSaysWhenNothingAnswers() {
        // The bridge from remmina-plugin-applehp is linked in and reports
        // back: with nothing listening, the session ends with a reason.
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost));
        const int port = probe.serverPort();
        probe.close();

        AppleHpSession session;
        Session::Target target = vncTarget(port, "secret");
        target.username = "ada";
        target.viewport = QSize(1600, 900);
        session.open(target);
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 30000);
        QVERIFY2(!session.error().isEmpty(), "a refused connection has to say why");
        QVERIFY(!session.authFailed());
    }

    void rdpSaysWhenNothingAnswers() {
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost));
        const int port = probe.serverPort();
        probe.close();

        RdpSession session;
        Session::Target target = vncTarget(port, "secret");
        target.username = "ada";
        session.open(target);
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 30000);
        QVERIFY2(!session.error().isEmpty(), "a refused connection has to say why");
        QVERIFY(!session.authFailed());
    }

    void rdpKeysGoByTheirPlaceOnTheKeyboard() {
        // XKB keycodes are evdev's plus 8: A, Right Ctrl, the Left arrow.
        QCOMPARE(RdpSession::scancodeFor(38), quint32(0x1e));
        QCOMPARE(RdpSession::scancodeFor(105), quint32(0x11d));
        QCOMPARE(RdpSession::scancodeFor(113), quint32(0x14b));
        QCOMPARE(RdpSession::scancodeFor(0), quint32(0));
    }

    void rdpClipboardTextIsUtf16WithCrlf() {
        const QString text = QString::fromUtf8("a\n\u4f60\r\nb");
        const QByteArray wire = RdpSession::clipboardToRdp(text);
        QCOMPARE(wire, QByteArray("a\0\r\0\n\0\x60\x4f\r\0\n\0b\0\0\0", 16));
        QCOMPARE(RdpSession::clipboardFromRdp(wire), QString::fromUtf8("a\n\u4f60\nb"));
        // What follows the NUL, and a stray last byte, are not text.
        QCOMPARE(RdpSession::clipboardFromRdp(QByteArray("o\0k\0\0\0x\0y", 9)), QString("ok"));
        QCOMPARE(RdpSession::clipboardFromRdp({}), QString());
    }

    void clipboardTextGoesBothWaysWithoutEcho() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession({})); });
        const QString id = backend.saveConnection({{"protocol", "vnc"}, {"address", "pi.local"}});
        QClipboard *clipboard = QGuiApplication::clipboard();
        clipboard->setText("before");

        SessionController *controller = backend.open(id);
        QTRY_VERIFY(controller->session());
        QTRY_COMPARE(controller->session()->state(), Session::Connected);
        FakeSession *session = made.first();
        // What was copied before connecting goes once it has.
        QTRY_VERIFY(session->seen().contains("clipboard before"));

        clipboard->setText(QString::fromUtf8("\u4f60\u597d"));
        QTRY_VERIFY(session->seen().contains(QString::fromUtf8("clipboard \u4f60\u597d")));

        // Text from the remote desktop is copied here, and not sent back.
        session->copyOnRemote("from afar");
        QTRY_COMPARE(clipboard->text(), QString("from afar"));
        session->setClipboardText("marker");
        QTRY_VERIFY(session->seen().contains("clipboard marker"));
        QVERIFY(!session->seen().contains("clipboard from afar"));

        // Nothing but text, and nothing empty, is shared.
        clipboard->clear();
        session->setClipboardText("marker 2");
        QTRY_VERIFY(session->seen().contains("clipboard marker 2"));
        QCOMPARE(session->seen().filter("clipboard").size(), 4);

        controller->closeSession();
    }

    void gliffHelpersMapAddressesInputAndResize() {
        QCOMPARE(GliffSession::destinationFor("desk.local", ""), QString("desk.local"));
        QCOMPARE(GliffSession::destinationFor("desk.local", "ada"), QString("ada@desk.local"));
        QCOMPARE(GliffSession::evdevKeycodeFor(38), quint32(30));
        QCOMPARE(GliffSession::evdevKeycodeFor(9), quint32(1));
        QCOMPARE(GliffSession::evdevKeycodeFor(8), quint32(0));
        QCOMPARE(GliffSession::evdevKeycodeFor(0), quint32(0));
        QCOMPARE(GliffSession::toLogical(QPoint(40, 20), 2000), QPointF(20.0, 10.0));
        QCOMPARE(GliffSession::toLogical(QPoint(40, 20), 1000), QPointF(40.0, 20.0));

        QVERIFY(!GliffSession::resizeFor(QSize(40, 40), 1.0).valid());
        const auto resized = GliffSession::resizeFor(QSize(1921, 1081), 1.5);
        QCOMPARE(resized.width, quint32(1920));
        QCOMPARE(resized.height, quint32(1080));
        QVERIFY(qAbs(resized.scale - 1.5f) < 0.001f);
        const auto clamped = GliffSession::resizeFor(QSize(5000, 3000), 10.0);
        QCOMPARE(clamped.width, quint32(3840));
        QCOMPARE(clamped.height, quint32(2160));
        QVERIFY(qAbs(clamped.scale - 4.0f) < 0.001f);
    }

    void gliffSaysWhenNothingAnswers() {
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost));
        const int port = probe.serverPort();
        probe.close();

        GliffSession session;
        session.open(vncTarget(port));
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 15000);
        QVERIFY2(!session.error().isEmpty(), "a refused connection has to say why");
        QVERIFY(!session.authFailed());
    }

    void gliffShowsTheDesktopAndTakesInput_data() {
        QTest::addColumn<bool>("dual");
        QTest::newRow("single420") << false;
        QTest::newRow("dual420") << true;
    }

    void gliffShowsTheDesktopAndTakesInput() {
        QFETCH(bool, dual);
        FakeGliffServer server(dual, 2000);

        GliffSession session;
        Session::Target target = vncTarget(server.port);
        target.viewport = QSize(1280, 720);
        target.scale = 1.5;
        session.open(target);

        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Connected, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(session.remoteSize(), QSize(64, 48), 5000);

        const QImage frame = session.frame();
        if (!dual) {
            const QColor left = frame.pixelColor(8, 24);
            const QColor right = frame.pixelColor(56, 24);
            QVERIFY2(left.red() > 220 && left.green() < 35 && left.blue() < 35,
                     qPrintable(QString("expected red on left, got %1").arg(left.name())));
            QVERIFY2(right.blue() > 220 && right.red() < 35 && right.green() < 35,
                     qPrintable(QString("expected blue on right, got %1").arg(right.name())));
        } else {
            const QColor evenEven = frame.pixelColor(8, 24);
            const QColor evenOdd = frame.pixelColor(9, 24);
            const QColor oddEven = frame.pixelColor(8, 25);
            const QColor oddOdd = frame.pixelColor(9, 25);
            QVERIFY2(evenEven.red() > 220 && evenEven.green() < 35 && evenEven.blue() < 35,
                     qPrintable(QString("expected red at even/even, got %1").arg(evenEven.name())));
            QVERIFY2(evenOdd.green() > 220 && evenOdd.red() < 35 && evenOdd.blue() < 35,
                     qPrintable(QString("expected green at even/odd (aux.UV), got %1").arg(evenOdd.name())));
            QVERIFY2(oddEven.blue() > 220 && oddEven.red() < 35 && oddEven.green() < 35,
                     qPrintable(QString("expected blue at odd/even (aux.Y), got %1").arg(oddEven.name())));
            QVERIFY2(oddOdd.blue() > 220 && oddOdd.red() < 35 && oddOdd.green() < 35,
                     qPrintable(QString("expected blue at odd/odd (aux.Y), got %1").arg(oddOdd.name())));
        }
        QCOMPARE(qAlpha(*reinterpret_cast<const QRgb *>(frame.constBits())), 255);

        // Input goes over the wire: evdev keys (deduplicating auto-repeat),
        // logical pointer coordinates (pixels / scale), buttons, wheel, resize.
        session.key(38, 'a', true);
        session.key(38, 'a', true);
        session.key(38, 'a', false);
        session.pointer(QPoint(20, 40), Qt::LeftButton);
        session.pointer(QPoint(20, 40), Qt::NoButton);
        session.wheel(QPoint(20, 40), QPoint(0, 120));
        session.setViewport(QSize(1600, 900), 2.0);

        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("resize 1600 900 200"), 5000);
        QVERIFY(server.seen.contains("hello"));
        QVERIFY(server.seen.contains("pong 42"));
        QVERIFY(server.seen.contains("frameack 1"));
        QVERIFY(server.seen.contains("resize 1280 720 150"));
        QCOMPARE(server.seen.count("key 30 1"), 1);
        QCOMPARE(server.seen.count("key 30 0"), 1);
        QVERIFY(server.seen.contains("motion 10 20"));
        QVERIFY(server.seen.contains("button 272 1"));
        QVERIFY(server.seen.contains("button 272 0"));
        QVERIFY(server.seen.contains("axis 0 -15 -1 0"));

        session.close();
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 5000);
        QVERIFY(session.error().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("bye"), 5000);
    }

    void gliffPointerUsesPublishedFrameScale() {
        FakeGliffServer server(false, 2000);
        GliffSession session;
        session.open(vncTarget(server.port));
        QTRY_COMPARE_WITH_TIMEOUT(session.remoteSize(), QSize(64, 48), 5000);

        // Announce a new scale without sending its frame yet: pointer mapping
        // must keep using the scale of the frame still shown on screen (2000).
        server.sendStreamConfig(32, 24, 500);
        QTest::qWait(50);
        session.pointer(QPoint(20, 40), Qt::NoButton);
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("motion 10 20"), 5000);

        // Decode frame #2 on the worker thread while holding the GUI event loop
        // so `remoteSize()` has not switched to 32x24 yet: input produced against
        // the old GUI `remoteSize()` must still carry the old frame's scale (2000).
        server.sendVideoFrame(2, 32, 24);
        QElapsedTimer wait;
        wait.start();
        while (session.frame().size() != QSize(32, 24) && wait.elapsed() < 5000)
            QThread::msleep(1);
        QCOMPARE(session.frame().size(), QSize(32, 24));
        QCOMPARE(session.remoteSize(), QSize(64, 48));
        session.pointer(QPoint(40, 20), Qt::NoButton);
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("motion 20 10"), 5000);
        QVERIFY(!server.seen.contains("motion 80 40"));

        // Once the GUI thread processes the publish and updates `remoteSize()`,
        // pointer mapping switches to 500.
        QTRY_COMPARE_WITH_TIMEOUT(session.remoteSize(), QSize(32, 24), 5000);
        session.pointer(QPoint(10, 12), Qt::NoButton);
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("motion 20 24"), 5000);

        session.close();
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 5000);
    }

    void gliffSharesClipboardText() {
        FakeGliffServer server(false, 1000);
        GliffSession session;
        QSignalSpy remote(&session, &Session::remoteClipboardChanged);
        session.open(vncTarget(server.port));
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Connected, 5000);

        // Local text is offered as every text flavour, and served when pasted.
        const QString texts = "text/plain;charset=utf-8,text/plain,UTF8_STRING,STRING,TEXT";
        session.setClipboardText(QString::fromUtf8("caf\u00e9 \u2713"));
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("offer 1 " + texts + " seen 0"), 5000);
        server.requestClipboard(2, 1, "UTF8_STRING");
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains(QString::fromUtf8("pasted 2 caf\u00e9 \u2713")), 5000);

        // A remote text selection is fetched at once; other kinds are not.
        server.offerClipboard(4, {"image/png"});
        server.clipboardText = "line one\nline two \xe2\x9c\x93";
        server.offerClipboard(5, {"image/png", "text/plain"});
        QTRY_COMPARE_WITH_TIMEOUT(remote.count(), 1, 5000);
        QCOMPARE(remote.at(0).at(0).toString(), QString::fromUtf8("line one\nline two \u2713"));
        QVERIFY(server.seen.contains("request 1 5 text/plain;charset=utf-8"));
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains(QString("ack 1 %1").arg(server.clipboardText.size())), 5000);
        QCOMPARE(server.seen.filter("request ").size(), 1);

        // The next local copy says which remote selection it has seen, and a
        // paste from the replaced offer, or of a file, is refused.
        session.setClipboardText("again");
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("offer 2 " + texts + " seen 5"), 5000);
        server.requestClipboard(4, 1, "text/plain");
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("abort 4"), 5000);
        server.requestClipboard(6, 2, "image/png");
        QTRY_VERIFY_WITH_TIMEOUT(server.seen.contains("abort 6"), 5000);

        session.close();
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 5000);
    }

    void gliffReportsServerErrors() {
        FakeGliffServer server(false, 1000, "No Hyprland instance");
        GliffSession session;
        session.open(vncTarget(server.port));
        QTRY_COMPARE_WITH_TIMEOUT(session.state(), Session::Closed, 5000);
        QCOMPARE(session.error(), QString("No Hyprland instance"));
        QVERIFY(!session.authFailed());
    }

    void rdpDesktopFitsTheViewport() {
        QCOMPARE(RdpSession::desktopSizeFor(QSize(1601, 901)), QSize(1600, 901));
        QCOMPARE(RdpSession::desktopSizeFor(QSize(100, 100)), QSize(200, 200));
        QCOMPARE(RdpSession::desktopSizeFor(QSize(10000, 9000)), QSize(8192, 8192));
        // Before the window has a size, a common one.
        QCOMPARE(RdpSession::desktopSizeFor(QSize()), QSize(1280, 800));
        // Respects the server's max monitor area, keeping an even width.
        const QSize capped = RdpSession::desktopSizeFor(QSize(4096, 2304), quint64(3840) * 2160);
        QVERIFY(capped.width() % 2 == 0);
        QVERIFY(quint64(capped.width()) * quint64(capped.height()) <= quint64(3840) * 2160);
        QCOMPARE(capped, QSize(3840, 2160));
        // Extreme aspect ratios also stay within maxArea after clamping to 200.
        const QSize wideCapped = RdpSession::desktopSizeFor(QSize(3840, 575), quint64(640) * 360);
        QVERIFY(wideCapped.width() % 2 == 0);
        QVERIFY(quint64(wideCapped.width()) * quint64(wideCapped.height()) <= quint64(640) * 360);
        QCOMPARE(wideCapped, QSize(1152, 200));
        const QSize tallCapped = RdpSession::desktopSizeFor(QSize(575, 3840), quint64(640) * 360);
        QVERIFY(tallCapped.width() % 2 == 0);
        QVERIFY(quint64(tallCapped.width()) * quint64(tallCapped.height()) <= quint64(640) * 360);
        QCOMPARE(tallCapped, QSize(200, 1152));
    }

    void macDisplayFitsTheViewport() {
        // A HiDPI viewport is a display of half as many points, at 2x.
        AppleHpSession::Display display = AppleHpSession::displayFor(QSize(2560, 1440), 2, 3840);
        QCOMPARE(display.width, 1280);
        QCOMPARE(display.height, 720);
        QCOMPARE(display.density, 2);
        QCOMPARE(display.maxSide, 3840);
        // At 1x its sides are even.
        display = AppleHpSession::displayFor(QSize(1601, 901), 1, 1920);
        QCOMPARE(display.width, 1600);
        QCOMPARE(display.height, 900);
        QCOMPARE(display.density, 1);
        // macOS makes no display smaller than 800 by 525 points: a smaller
        // viewport gets one of its own shape that is.
        display = AppleHpSession::displayFor(QSize(400, 300), 1, 1920);
        QCOMPARE(display.width, 800);
        QCOMPARE(display.height, 600);
        QVERIFY(!AppleHpSession::displayFor(QSize(), 1, 1920).valid());
    }

    void macDisplayIsFourKAtMost() {
        // The Mac makes no display larger than 3840 by 2160 pixels, either
        // way up: a larger viewport gets the largest of its own shape.
        AppleHpSession::Display display = AppleHpSession::displayFor(QSize(5120, 2880), 2, 5120);
        QCOMPARE(display.width, 1920);
        QCOMPARE(display.height, 1080);
        QCOMPARE(display.density, 2);
        QCOMPARE(display.maxSide, 3840);
        display = AppleHpSession::displayFor(QSize(5120, 1440), 1, 5120);
        QCOMPARE(display.width, 3840);
        QCOMPARE(display.height, 1080);
        display = AppleHpSession::displayFor(QSize(3840, 2400), 1, 3840);
        QCOMPARE(display.width, 3456);
        QCOMPARE(display.height, 2160);
        display = AppleHpSession::displayFor(QSize(4320, 7680), 1, 7680);
        QCOMPARE(display.width, 2160);
        QCOMPARE(display.height, 3840);
        QCOMPARE(display.maxSide, 3840);
        // 4K itself is left as it is, at either density and either way up.
        display = AppleHpSession::displayFor(QSize(3840, 2160), 1, 3840);
        QCOMPARE(display.width, 3840);
        QCOMPARE(display.height, 2160);
        display = AppleHpSession::displayFor(QSize(3840, 2160), 2, 3840);
        QCOMPARE(display.width, 1920);
        QCOMPARE(display.height, 1080);
        display = AppleHpSession::displayFor(QSize(2160, 3840), 2, 3840);
        QCOMPARE(display.width, 1080);
        QCOMPARE(display.height, 1920);
        // Extreme aspect ratios never drop below the Mac's smallest short side.
        display = AppleHpSession::displayFor(QSize(3840, 960), 2, 3840);
        QCOMPARE(display.width, 1920);
        QCOMPARE(display.height, 525);
        display = AppleHpSession::displayFor(QSize(3840, 400), 1, 3840);
        QCOMPARE(display.width, 3840);
        QCOMPARE(display.height, 526);
    }

    void macPointerGoesByTheFrameItWasSeenOn() {
        const QSize framebuffer(1280, 720);
        const quint64 tag = AppleHpSession::frameTag(QSize(2560, 1440));
        QCOMPARE(tag, (quint64(2560) << 32) | 1440);
        // The frame the position was seen on decides, not the latest one.
        QCOMPARE(AppleHpSession::toMac(QPoint(1280, 720), tag, QSize(1280, 720), framebuffer), QPoint(640, 360));
        QCOMPARE(AppleHpSession::toMac(QPoint(2559, 1439), tag, QSize(1280, 720), framebuffer), QPoint(1279, 719));
        // Without a tag, the latest frame does.
        QCOMPARE(AppleHpSession::toMac(QPoint(1280, 720), 0, QSize(2560, 1440), framebuffer), QPoint(640, 360));
        QCOMPARE(AppleHpSession::toMac(QPoint(640, 360), 0, QSize(1280, 720), framebuffer), QPoint(640, 360));
        // Never outside the Mac's screen, and as it came before any frame.
        QCOMPARE(AppleHpSession::toMac(QPoint(9000, -5), tag, QSize(), framebuffer), QPoint(1279, 0));
        QCOMPARE(AppleHpSession::toMac(QPoint(40, 30), 0, QSize(), QSize()), QPoint(40, 30));
    }

    void clipboardImagesGoBothWaysWithoutEcho() {
        QTemporaryDir dir;
        MemorySecrets secrets;
        QList<FakeSession *> made;
        FakePlan plan;
        plan.mac = true;
        Backend backend(dir.path(), &secrets, [&](const QString &protocol) {
            return made.emplaceBack(new FakeSession(protocol == "applehp" ? plan : FakePlan()));
        });
        const QString macId = backend.saveConnection({{"protocol", "applehp"}, {"address", "mac.local"}});
        const QString vncId = backend.saveConnection({{"protocol", "vnc"}, {"address", "pi.local"}});
        auto png = [](const QColor &color, int side) {
            QImage image(side, side, QImage::Format_RGB32);
            image.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            image.save(&buffer, "PNG");
            return bytes;
        };
        auto copy = [](const QByteArray &bytes, const QString &text = {}) {
            auto *data = new QMimeData;
            data->setData("image/png", bytes);
            if (!text.isEmpty())
                data->setText(text);
            QGuiApplication::clipboard()->setMimeData(data);
        };
        QClipboard *clipboard = QGuiApplication::clipboard();
        const QByteArray red = png(Qt::red, 8), green = png(Qt::green, 12), blue = png(Qt::blue, 16);
        QVERIFY(red.size() != green.size() && green.size() != blue.size() && blue.size() != red.size());
        copy(red);

        SessionController *controller = backend.open(macId);
        QTRY_VERIFY(controller->session());
        QTRY_COMPARE(controller->session()->state(), Session::Connected);
        FakeSession *session = made.first();
        // The image copied before connecting goes once it has, as it is.
        const QString sentRed = QString("clipboard image %1").arg(red.size());
        QTRY_VERIFY(session->seen().contains(sentRed));

        // An image from the Mac is offered here as a PNG, and not sent back.
        session->copyImageOnRemote(green);
        QTRY_COMPARE(clipboard->mimeData()->data("image/png"), green);
        session->setClipboardText("marker");
        QTRY_VERIFY(session->seen().contains("clipboard marker"));
        QCOMPARE(session->seen().filter("clipboard image").size(), 1);

        // The image the Mac already holds is not sent again; another one is,
        // encoded when the clipboard has it only as pixels.
        copy(green);
        QImage pixels(16, 16, QImage::Format_RGB32);
        pixels.fill(Qt::blue);
        clipboard->setImage(pixels);
        QTRY_VERIFY(session->seen().contains(QString("clipboard image %1").arg(blue.size())));
        QCOMPARE(session->seen().filter("clipboard image").size(), 2);
        // Coming back from the Mac, that image is left as it lies here.
        session->copyImageOnRemote(blue);
        session->setClipboardText("marker 2");
        QTRY_VERIFY(session->seen().contains("clipboard marker 2"));
        QVERIFY(!clipboard->mimeData()->hasFormat("image/png"));
        QCOMPARE(session->seen().filter("clipboard image").size(), 2);

        // Text copied along with an image is what goes, and after text the
        // first image goes again.
        copy(red, "caption");
        QTRY_VERIFY(session->seen().contains("clipboard caption"));
        copy(red);
        QTRY_COMPARE(session->seen().filter(sentRed).size(), 2);
        // Once the local clipboard is cleared, the same remote image is taken again.
        clipboard->clear();
        QTRY_VERIFY(!clipboard->mimeData() || !clipboard->mimeData()->hasFormat("image/png"));
        session->copyImageOnRemote(red);
        QTRY_VERIFY(clipboard->mimeData() && clipboard->mimeData()->data("image/png") == red);
        controller->closeSession();

        // A session that shares only text gets none of an image.
        SessionController *textOnly = backend.open(vncId);
        QTRY_VERIFY(textOnly->session());
        QTRY_COMPARE(textOnly->session()->state(), Session::Connected);
        copy(green);
        made.last()->setClipboardText("marker");
        QTRY_VERIFY(made.last()->seen().contains("clipboard marker"));
        QCOMPARE(made.last()->seen().filter("clipboard").size(), 1);
        textOnly->closeSession();
    }

    void theRemotePointerShapeIsWorn() {
        QQuickWindow window;
        RemoteView view;
        view.setParentItem(window.contentItem());
        FakeSession session({});
        session.open({});
        QTRY_COMPARE(session.state(), Session::Connected);
        view.setSession(&session);
        // Until the session brings a shape, the local arrow.
        QCOMPARE(view.cursor().shape(), Qt::ArrowCursor);

        QImage beam(16, 24, QImage::Format_ARGB32_Premultiplied);
        beam.fill(Qt::white);
        session.pointOnRemote(beam, QPoint(8, 12));
        QTRY_COMPARE(view.cursor().shape(), Qt::BitmapCursor);
        QCOMPARE(view.cursor().hotSpot(), QPoint(8, 12));
        QCOMPARE(view.cursor().pixmap().size(), QSize(16, 24));

        // Hidden while the remote desktop hides it, as while typing.
        session.showPointerOnRemote(false);
        QTRY_COMPARE(view.cursor().shape(), Qt::BlankCursor);
        session.showPointerOnRemote(true);
        QTRY_COMPARE(view.cursor().shape(), Qt::BitmapCursor);

        // With the shortcuts handed back, the pointer is the local desktop's.
        view.toggleShortcutsReleased();
        QCOMPARE(view.cursor().shape(), Qt::ArrowCursor);
        view.toggleShortcutsReleased();
        QCOMPARE(view.cursor().shape(), Qt::BitmapCursor);

        // A shape without a picture is the plain arrow again.
        session.pointOnRemote(QImage(), QPoint());
        QTRY_COMPARE(view.cursor().shape(), Qt::ArrowCursor);
        session.showPointerOnRemote(false);
        QTRY_COMPARE(view.cursor().shape(), Qt::BlankCursor);
        view.setSession(nullptr);
        QCOMPARE(view.cursor().shape(), Qt::ArrowCursor);
    }

    void filesDraggedInGoToTheSession() {
        QQuickWindow window;
        window.resize(640, 480);
        RemoteView view;
        view.setParentItem(window.contentItem());
        view.setSize(QSizeF(640, 480));
        const qreal ratio = window.effectiveDevicePixelRatio();
        QVERIFY(view.flags() & QQuickItem::ItemAcceptsDrops);
        FakePlan plan;
        plan.mac = true;
        FakeSession mac(plan), other({});
        for (FakeSession *session : {&mac, &other}) {
            session->open({});
            QTRY_COMPARE(session->state(), Session::Connected);
            QTRY_COMPARE(session->remoteSize(), QSize(64, 48));
        }
        // The 64x48 desktop fills the view, so a point of the view is this one of it.
        auto remote = [&](const QPointF &at) {
            const QRectF area = RemoteView::fit(view.size(), QSize(64, 48), ratio);
            return QString("%1 %2").arg(int((at.x() - area.x()) / area.width() * 64)).arg(int((at.y() - area.y()) / area.height() * 48));
        };
        QMimeData files, link;
        files.setUrls({QUrl::fromLocalFile("/tmp/notes.txt"), QUrl("https://example.com/"), QUrl::fromLocalFile("/tmp/photos")});
        link.setUrls({QUrl("https://example.com/")});
        auto enter = [&](const QMimeData *data) {
            QDragEnterEvent event(QPointF(320, 240), Qt::CopyAction, data, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(&view, &event);
            return event.isAccepted();
        };

        // Only files of this machine, and only for a session that takes them.
        view.setSession(&other);
        QVERIFY(!enter(&files));
        view.setSession(&mac);
        QVERIFY(!enter(&link));
        QVERIFY(enter(&files));
        QTRY_VERIFY(mac.seen().contains(QString("drag %1 %2 /tmp/notes.txt,/tmp/photos").arg(Session::DragEnter).arg(remote({320, 240}))));

        // They are followed, and left where they are dropped.
        for (const QPointF &at : {QPointF(330, 250), QPointF(400, 300)}) {
            QDragMoveEvent move(at, Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(&view, &move);
            QVERIFY(move.isAccepted());
        }
        QDropEvent drop(QPointF(400, 300), Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&view, &drop);
        QVERIFY(drop.isAccepted());
        QTRY_VERIFY(mac.seen().contains(QString("drag %1 %2 /tmp/notes.txt,/tmp/photos").arg(Session::Drop).arg(remote({400, 300}))));
        // Moves that were not yet sent give way to the latest.
        QVERIFY(mac.seen().contains(QString("drag %1 %2 ").arg(Session::DragMove).arg(remote({400, 300}))));

        // Taken away again, the session hears that too.
        QVERIFY(enter(&files));
        QDragLeaveEvent leave;
        QCoreApplication::sendEvent(&view, &leave);
        QTRY_VERIFY(mac.seen().contains(QString("drag %1 0 0 ").arg(Session::DragLeave)));
        QVERIFY(other.seen().filter("drag").isEmpty());
    }

    void aHiddenWindowTellsItsSession() {
        QQuickWindow window;
        window.resize(320, 240);
        RemoteView view;
        view.setParentItem(window.contentItem());
        FakeSession session({});
        session.open({});
        QTRY_COMPARE(session.state(), Session::Connected);
        // A window not shown yet hides nothing, and neither does none at all.
        view.setSession(&session);
        QVERIFY(session.isShown());
        QCOMPARE(session.drawnWith(), VideoNode::renderer(&window));

        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_VERIFY(session.isShown());
        window.showMinimized();
        QTRY_VERIFY(!session.isShown());
        window.showNormal();
        QTRY_VERIFY(session.isShown());
        window.hide();
        QTRY_VERIFY(!session.isShown());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_VERIFY(session.isShown());
        view.setParentItem(nullptr);
        QVERIFY(session.isShown());
    }

    void aMacsVideoIsDrawnFromItsFrames_data() {
        QTest::addColumn<int>("chroma");
        QTest::newRow("4:2:0") << 420;
        QTest::newRow("4:4:4") << 444;
    }

    void aMacsVideoIsDrawnFromItsFrames() {
        QFETCH(int, chroma);
        const HevcPicture picture = encodeHevcPicture(320, 240, chroma == 420 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_YUV444P);
        if (picture.unit.isEmpty())
            QSKIP("this FFmpeg has no libx265 to make a picture with");

        // The view under a bar and a translucent patch, as the session's
        // window has them: what is drawn after the video must still be right.
        QQuickView window;
        QQmlComponent component(window.engine());
        component.setData("import QtQuick\nimport Jemmina\n"
                          "Item {\n"
                          "    RemoteView { objectName: \"view\"; anchors.fill: parent }\n"
                          "    Rectangle { width: 100; height: 40; color: \"#00ff00\" }\n"
                          "    Rectangle { x: 200; width: 100; height: 40; color: \"white\"; opacity: 0.5 }\n"
                          "}\n",
                          QUrl());
        QScopedPointer<QQuickItem> root(qobject_cast<QQuickItem *>(component.create()));
        QVERIFY2(root, qPrintable(component.errorString()));
        root->setParentItem(window.contentItem());
        root->setSize(QSizeF(640, 480));
        window.setColor(Qt::black);
        window.resize(640, 480);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto *view = qobject_cast<RemoteView *>(item(root.data(), "view"));
        QVERIFY(view);

        FakeSession session({});
        session.open({});
        QTRY_COMPARE(session.state(), Session::Connected);
        view->setSession(&session);
        const Session::Renderer renderer = VideoNode::renderer(&window);
        QCOMPARE(session.drawnWith(), renderer);

        // Decoded on the GPU the window draws with where that takes its
        // frames, then on the CPU: drawn from DMA-BUFs, then from planes.
        for (const bool vaapi : {true, false}) {
            if (vaapi && !renderer.dmaBuf)
                continue;
            AppleHPDecoder *decoder = applehp_decoder_create_with_device(
                APPLEHP_CODEC_HEVC, chroma == 420 ? 1 : 3, 0, reinterpret_cast<const uint8_t *>(picture.parameterSets.constData()),
                int(picture.parameterSets.size()), 0, vaapi, renderer.renderNode.isEmpty() ? nullptr : renderer.renderNode.constData());
            QVERIFY(decoder);
            AppleHPFrame decoded;
            QCOMPARE(applehp_decoder_decode(decoder, reinterpret_cast<const uint8_t *>(picture.unit.constData()),
                                            int(picture.unit.size()), &decoded),
                     APPLEHP_DECODE_OK);
            const auto feedback = std::make_shared<VideoFrame::Feedback>();
            const auto frame = std::make_shared<VideoFrame>(decoded, feedback);
            applehp_decoder_destroy(decoder);
            QCOMPARE(QSize(decoded.width, decoded.height), QSize(320, 240));
            QVERIFY(decoded.hw_frame);
            QVERIFY(!decoded.rgba);
            if (!decoded.is_hw) {
                // The planes as decoded: at the top, Y of red on the left and
                // of blue on the right, and V of red on the left.
                QCOMPARE(decoded.chroma_format, chroma);
                QVERIFY(decoded.strides[0] >= 320 && decoded.strides[1] >= (chroma == 420 ? 160 : 320));
                QVERIFY(qAbs(decoded.planes[0][60 * decoded.strides[0] + 80] - 63) <= 3);
                QVERIFY(qAbs(decoded.planes[0][60 * decoded.strides[0] + 240] - 32) <= 3);
                QVERIFY(qAbs(decoded.planes[2][30 * decoded.strides[2] + 40] - 240) <= 3);
            }

            session.show(frame);
            QTRY_COMPARE(session.remoteSize(), QSize(320, 240));
            QVERIFY(session.frame().isNull());
            if (!renderer.openGl)
                continue;
            const QSharedPointer<QQuickItemGrabResult> grab = root->grabToImage();
            QVERIFY(grab);
            QTRY_VERIFY(!grab->image().isNull());
            const QImage shot = grab->image();
            // Without OpenGL the frame is left alone; with it, it is on screen.
            if (decoded.is_hw && feedback->failure == VideoFrame::Feedback::Import) {
                qInfo("the GPU's frames could not be imported here; the session would decode on the CPU");
                continue;
            }
            QCOMPARE(feedback->failure.load(), int(VideoFrame::Feedback::Works));
            const qreal scale = shot.width() / root->width();
            auto near = [&](int x, int y, const QColor &wanted) {
                const QColor got = shot.pixelColor(int(x * scale), int(y * scale));
                const bool is = qAbs(got.red() - wanted.red()) <= 12 && qAbs(got.green() - wanted.green()) <= 12
                                && qAbs(got.blue() - wanted.blue()) <= 12;
                if (!is)
                    qWarning() << "at" << x << y << "is" << got << "and not" << wanted;
                return is;
            };
            qInfo("drawn from %s, on %s", decoded.is_hw ? "the GPU's own buffers" : "planes decoded on the CPU",
                  renderer.renderNode.constData());
            // The picture the right way up and round, twice its size.
            QVERIFY(near(160, 150, QColor(255, 0, 0)));
            QVERIFY(near(480, 150, QColor(0, 0, 255)));
            QVERIFY(near(160, 400, QColor(0, 0, 255)));
            QVERIFY(near(480, 400, QColor(255, 0, 0)));
            // And what lies over it: the bar, and the patch half through.
            QVERIFY(near(50, 20, QColor(0, 255, 0)));
            QVERIFY(near(250, 20, QColor(255, 128, 128)));
        }
        view->setSession(nullptr);
    }

    void soundWaitingToBePlayedIsKeptShort() {
        // At 48 kHz: 80 ms are 3840 frames, 30 ms are 1440.
        AudioPlayer::Ring ring(48000);
        std::vector<float> frames(480 * 2), played(480 * 2);
        float next = 1;
        auto write = [&](int packets) {
            for (int packet = 0; packet < packets; ++packet) {
                for (int i = 0; i < 480; ++i)
                    frames[size_t(i) * 2] = frames[size_t(i) * 2 + 1] = next++;
                ring.write(frames.data(), 480);
            }
        };
        // Nothing plays until 30 ms wait, so that packets arriving unevenly
        // leave no gaps; then what is there plays in order.
        write(2);
        ring.read(played.data(), 480);
        QCOMPARE(played[0], 0.0f);
        QCOMPARE(ring.waiting(), 960);
        write(1);
        ring.read(played.data(), 480);
        QCOMPARE(played[0], 1.0f);
        QCOMPARE(played[959], 480.0f);
        ring.read(played.data(), 480);
        ring.read(played.data(), 480);
        QCOMPARE(played[0], 961.0f);
        QCOMPARE(ring.waiting(), 0);
        // Run dry, it is silent until 30 ms wait again; cleared on sleep, stale
        // fragments never play ahead of the next sound.
        ring.read(played.data(), 480);
        QCOMPARE(played[0], 0.0f);
        write(2);
        QCOMPARE(ring.waiting(), 960);
        ring.clear();
        QCOMPARE(ring.waiting(), 0);
        write(1);
        ring.read(played.data(), 480);
        QCOMPARE(played[0], 0.0f);
        QCOMPARE(ring.waiting(), 480);

        // Up to 80 ms may wait; past that, as after a stall, only the newest
        // 30 ms are kept, so the sound never falls behind the picture.
        write(7);
        ring.read(played.data(), 480);
        QCOMPARE(played[0], 2401.0f);
        QCOMPARE(ring.waiting(), 3360);
        write(2);
        QCOMPARE(ring.waiting(), 4320);
        ring.read(played.data(), 480);
        QCOMPARE(played[0], next - 1440);
        QCOMPARE(ring.waiting(), 960);
        // More than fits (a quarter of a second) is dropped as it arrives.
        write(40);
        QCOMPARE(ring.waiting(), 12000);
    }

    void soundIsLeftOutWithoutPipeWire() {
        // No daemon listens under this name, as on a machine without sound.
        const QByteArray remote = qgetenv("PIPEWIRE_REMOTE");
        qputenv("PIPEWIRE_REMOTE", "jemmina-tests-none");
        // The cookie a Mac sends: AAC-ELD's configuration in its descriptors.
        const QByteArray cookie = QByteArray::fromHex("0318000100" "041340150018000000000000000000" "0504f8e65000");
        AudioPlayer player;
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("PipeWire could not be reached"));
        player.setFormat(0x61616365, 48000, reinterpret_cast<const uchar *>(cookie.constData()), int(cookie.size()));
        player.play(reinterpret_cast<const uchar *>("\x00\x01\x02\x03"), 4);
        // A format that is not AAC-ELD is not played either.
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("a format that is not played"));
        player.setFormat(0x6c70636d, 48000, reinterpret_cast<const uchar *>(cookie.constData()), int(cookie.size()));
        player.play(reinterpret_cast<const uchar *>("\x00\x01\x02\x03"), 4);
        if (remote.isNull())
            qunsetenv("PIPEWIRE_REMOTE");
        else
            qputenv("PIPEWIRE_REMOTE", remote);
    }

    void theFrameIsFittedToTheView() {
        // Pixel for pixel when it is the view's size in device pixels.
        QCOMPARE(RemoteView::fit(QSizeF(800, 600), QSize(1600, 1200), 2), QRectF(0, 0, 800, 600));
        // Otherwise as large as fits, centered, in its own shape.
        QCOMPARE(RemoteView::fit(QSizeF(800, 600), QSize(64, 64), 1), QRectF(100, 0, 600, 600));
        QCOMPARE(RemoteView::fit(QSizeF(800, 300), QSize(1600, 1200), 1), QRectF(200, 0, 400, 300));
        QVERIFY(RemoteView::fit(QSizeF(800, 600), QSize(), 1).isEmpty());
    }

    void keysWithoutAKeysymGetOne() {
        QCOMPARE(RemoteView::keysymFor(Qt::Key_A, "a"), quint32('a'));
        QCOMPARE(RemoteView::keysymFor(Qt::Key_A, "A"), quint32('A'));
        // With Ctrl held the text is a control character: the key decides.
        QCOMPARE(RemoteView::keysymFor(Qt::Key_C, QString(QChar(3))), quint32('c'));
        QCOMPARE(RemoteView::keysymFor(Qt::Key_Return, "\r"), quint32(0xff0d));
        QCOMPARE(RemoteView::keysymFor(Qt::Key_F5, {}), quint32(0xffc2));
        QCOMPARE(RemoteView::keysymFor(Qt::Key_Left, {}), quint32(0xff51));
        QCOMPARE(RemoteView::keysymFor(Qt::Key_Eacute, QString::fromUtf8("é")), quint32(0xe9));
        QCOMPARE(RemoteView::keysymFor(0, QString::fromUtf8("你")), quint32(0x01004f60));
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowAddsConnectsAndGoesBack() {
        // A temp language and theme, so the test never depends on the desktop's.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        MemorySecrets secrets;
        FakePlan plan;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &) { return made.emplaceBack(new FakeSession(plan)); });

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // An empty list says what to do, and the search bar stays hidden until / opens it.
        auto *list = item(window->contentItem(), "list");
        QVERIFY(list);
        auto *search = item(window->contentItem(), "search");
        QVERIFY(search && !search->isVisible());
        auto *empty = item(window->contentItem(), "empty");
        QVERIFY(empty && empty->isVisible());
        QCOMPARE(empty->property("text").toString(), QString("No connections yet"));

        // N adds a connection: an address that is none is refused, a good
        // one saved, with the password in the keyring.
        auto *editor = window->findChild<QObject *>("editor");
        QVERIFY(editor);
        QTest::keyClick(window, Qt::Key_N);
        QTRY_VERIFY(editor->property("opened").toBool());
        for (const QChar c : QString("my host"))
            QTest::keyClick(window, c.toLatin1());
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(editor->property("addressRefused").toBool());
        QCOMPARE(backend.connections()->total(), 0);
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        for (const QChar c : QString("studio.local"))
            QTest::keyClick(window, c.toLatin1());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!editor->property("visible").toBool());
        QCOMPARE(backend.connections()->total(), 1);
        const QString id = backend.connections()->idAt(0);
        QCOMPARE(backend.connections()->find(id)->protocol, QString("applehp"));
        QCOMPARE(backend.connections()->find(id)->address, QString("studio.local"));
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QCOMPARE(item(window->contentItem(), "count")->property("text").toString(), QString("1 connection"));
        QVERIFY(!search->isVisible());

        // / shows search; typing filters the list, Down keeps the filter while
        // moving back to the list, and Escape clears and hides it.
        QTest::keyClick(window, '/');
        QTRY_VERIFY(search->isVisible() && search->hasActiveFocus());
        for (const QChar c : QString("zzz"))
            QTest::keyClick(window, c.toLatin1());
        QCOMPARE(backend.connections()->count(), 0);
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_VERIFY(list->hasActiveFocus());
        QVERIFY(search->isVisible());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!search->isVisible());
        QCOMPARE(backend.connections()->count(), 1);
        QTest::keyClick(window, '/');
        QTRY_VERIFY(search->isVisible() && search->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!search->isVisible() && list->hasActiveFocus());

        auto openSessionWindow = [&](const QString &connectionId) -> QQuickWindow * {
            window->requestActivate();
            if (!QTest::qWaitForWindowActive(window))
                return nullptr;
            QTest::keyClick(window, Qt::Key_Return);
            SessionController *controller = backend.sessionFor(connectionId);
            if (!controller)
                return nullptr;
            QQuickWindow *sessionWin = windowFor(window, controller);
            if (!sessionWin)
                return nullptr;
            if (!QTest::qWaitForWindowExposed(sessionWin))
                return nullptr;
            sessionWin->requestActivate();
            if (!QTest::qWaitForWindowActive(sessionWin))
                return nullptr;
            return sessionWin;
        };

        // Enter opens an independent session window while the list window stays
        // on the connection list; the remote desktop takes its window's keyboard.
        QQuickWindow *sessionWin = openSessionWindow(id);
        QVERIFY(sessionWin);
        QCOMPARE(sessionWin->transientParent(), nullptr);
        QVERIFY(list->isVisible());
        SessionController *controller = backend.sessionFor(id);
        QVERIFY(controller);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        auto *view = item(sessionWin->contentItem(), "remoteView");
        QVERIFY(view);
        QTRY_VERIFY(view->hasActiveFocus());
        QTest::keyClick(sessionWin, Qt::Key_N);
        QTRY_VERIFY(made.first()->seen().contains(QString("key 0 %1 1").arg(int('n'))));
        QTRY_VERIFY(made.first()->seen().contains(QString("key 0 %1 0").arg(int('n'))));
        QVERIFY(!editor->property("opened").toBool());

        // The pointer is sent in the remote desktop's own pixels.
        QTest::mouseMove(sessionWin, QPoint(sessionWin->width() / 2, sessionWin->height() / 2));
        QTRY_VERIFY(made.first()->seen().filter("pointer").size() > 0);
        const QStringList moved = made.first()->seen().filter("pointer").last().split(' ');
        QVERIFY(qAbs(moved[1].toInt() - 32) <= 1);
        QVERIFY(qAbs(moved[2].toInt() - 24) <= 1);

        // Right Ctrl is the host key: held, it shows the window's own keys,
        // and D with it disconnects and closes the session window.
        auto *bar = item(sessionWin->contentItem(), "sessionBar");
        QVERIFY(bar && !bar->isVisible());
        const int sent = made.first()->seen().filter("key").size();
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Control, 105, 0xffe4);
        QVERIFY(bar->isVisible());
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_D, 40, 'd');
        QCOMPARE(made.first()->seen().filter("key").size(), sent);
        QTRY_VERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(sessionWindows(window).isEmpty());

        // Right Command is the host key of a Mac's keyboard, which has no
        // Right Ctrl. And the pointer on the top edge shows the same bar,
        // where a click does what the key would.
        sessionWin = openSessionWindow(id);
        QVERIFY(sessionWin);
        controller = backend.sessionFor(id);
        QVERIFY(controller);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        view = item(sessionWin->contentItem(), "remoteView");
        bar = item(sessionWin->contentItem(), "sessionBar");
        QVERIFY(view && bar);
        QTRY_VERIFY(view->hasActiveFocus());
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Super_R, 134, 0xffec);
        QVERIFY(bar->isVisible());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Super_R, 134, 0xffec);
        QVERIFY(!bar->isVisible());
        QCOMPARE(made.last()->seen().filter("key").size(), 0);
        // Shift+Esc releases local shortcuts, lets go of held remote keys, and
        // keeps the bar up until the user clicks the desktop or presses it again.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        QTRY_VERIFY(made.last()->seen().contains("key 50 65505 1"));
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        QVERIFY(view->property("shortcutsReleased").toBool());
        QVERIFY(bar->isVisible());
        QTRY_VERIFY(made.last()->seen().contains("key 50 65505 0"));
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        const int keysBeforeReleasedInput = made.last()->seen().filter("key").size();
        const int pointersBeforeReleasedInput = made.last()->seen().filter("pointer").size();
        // While released, input does not reach the remote (including a Super
        // press whose release the compositor consumes, as with Super+F).
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Super_L, 133, 0xffeb);
        QTest::keyClick(sessionWin, Qt::Key_A);
        QTest::mouseMove(sessionWin, QPoint(sessionWin->width() / 2, sessionWin->height() / 2));
        QCOMPARE(made.last()->seen().filter("key").size(), keysBeforeReleasedInput);
        QCOMPARE(made.last()->seen().filter("pointer").size(), pointersBeforeReleasedInput);
        // Clicking the desktop recaptures without forwarding a stray click.
        QTest::mouseClick(sessionWin, Qt::LeftButton, Qt::NoModifier, QPoint(sessionWin->width() / 2, sessionWin->height() / 2));
        QVERIFY(!view->property("shortcutsReleased").toBool());
        QVERIFY(!bar->isVisible());
        QCOMPARE(made.last()->seen().filter("pointer").size(), pointersBeforeReleasedInput);
        // A fresh Super press and release both reach the remote cleanly.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Super_L, 133, 0xffeb);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Super_L, 133, 0xffeb);
        QTRY_VERIFY(made.last()->seen().contains("key 133 65515 1"));
        QTRY_VERIFY(made.last()->seen().contains("key 133 65515 0"));
        // Shift+Esc also recaptures, without leaking Esc or Shift releases.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        QVERIFY(view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTRY_COMPARE(made.last()->seen().filter("key 50 65505 0").size(), 2);
        const int keysBeforeSecondToggle = made.last()->seen().filter("key").size();
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        QVERIFY(!view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTest::qWait(50);
        QCOMPARE(made.last()->seen().filter("key").size(), keysBeforeSecondToggle);

        // Releasing while dragging releases the mouse button at the drag point,
        // and moving/releasing locally afterwards sends no further pointer events.
        const QPoint center(sessionWin->width() / 2, sessionWin->height() / 2);
        const auto lastPointer = [&] {
            const auto pointers = made.last()->seen().filter("pointer");
            return pointers.isEmpty() ? QString() : pointers.last();
        };
        QTest::mousePress(sessionWin, Qt::LeftButton, Qt::NoModifier, center);
        QTRY_VERIFY(lastPointer().endsWith(" 1"));
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        QVERIFY(view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTRY_VERIFY(lastPointer().endsWith(" 0"));
        const int pointersAfterDragRelease = made.last()->seen().filter("pointer").size();
        QTest::mouseMove(sessionWin, QPoint(sessionWin->width() / 4, sessionWin->height() / 4));
        QTest::mouseRelease(sessionWin, Qt::LeftButton, Qt::NoModifier, QPoint(sessionWin->width() / 4, sessionWin->height() / 4));
        QTest::qWait(50);
        QCOMPARE(made.last()->seen().filter("pointer").size(), pointersAfterDragRelease);
        // Holding a key while released, recapturing, and auto-repeating it
        // (including Qt's paired auto-repeat release+press) does not leak.
        const int keysBeforeLocalHold = made.last()->seen().filter("key").size();
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Down, 116, 0xff54);
        QTest::mouseClick(sessionWin, Qt::LeftButton, Qt::NoModifier, center);
        QVERIFY(!view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Down, 116, 0xff54, Qt::NoModifier, true);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Down, 116, 0xff54, Qt::NoModifier, true);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Down, 116, 0xff54);
        QTest::qWait(50);
        QCOMPARE(made.last()->seen().filter("key").size(), keysBeforeLocalHold);
        // Holding Shift+Esc across an auto-repeat recapture does not leak Esc.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        QVERIFY(view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTest::qWait(50);
        const int keysBeforeRepeatToggle = made.last()->seen().filter("key").size();
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        QVERIFY(!view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier, true);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier, true);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTest::qWait(50);
        QCOMPARE(made.last()->seen().filter("key").size(), keysBeforeRepeatToggle);
        // Chording another mouse button while the recapture button is still held
        // only sends the newly pressed button, never the swallowed recapture button.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QVERIFY(view->property("shortcutsReleased").toBool());
        QTest::qWait(50);
        const int pointersBeforeChord = made.last()->seen().filter("pointer").size();
        QTest::mousePress(sessionWin, Qt::LeftButton, Qt::NoModifier, center);
        QVERIFY(!view->property("shortcutsReleased").toBool());
        QTest::mousePress(sessionWin, Qt::RightButton, Qt::NoModifier, center);
        QTest::mouseRelease(sessionWin, Qt::RightButton, Qt::NoModifier, center);
        QTest::mouseRelease(sessionWin, Qt::LeftButton, Qt::NoModifier, center);
        // Once A arrives, the session has processed the entire chord. Qt may
        // also send hover moves, so compare only changes in button state.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_A, 38, 'a');
        QTRY_COMPARE(made.last()->seen().filter("key 38 97 1").size(), 1);
        QList<int> buttonStates{Qt::NoButton};
        const QStringList chordEvents = made.last()->seen().filter("pointer").mid(pointersBeforeChord);
        for (const auto &event : chordEvents) {
            const int buttons = event.section(' ', -1).toInt();
            if (buttons != buttonStates.last())
                buttonStates.append(buttons);
        }
        QCOMPARE(buttonStates, QList<int>({Qt::NoButton, Qt::RightButton, Qt::NoButton}));
        // Holding A across Shift+Esc release and recapture does not send a
        // duplicate A release after releaseKeys() already released it.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTRY_COMPARE(made.last()->seen().filter("key 38 97 0").size(), 1);
        QTest::mouseClick(sessionWin, Qt::LeftButton, Qt::NoModifier, center);
        QVERIFY(!view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_A, 38, 'a');
        QTest::qWait(50);
        QCOMPARE(made.last()->seen().filter("key 38 97 0").size(), 1);
        // Pressing Esc before Shift forwards Esc release even while Shift is down.
        const int shiftUps = made.last()->seen().filter("key 50 65505 0").size();
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTRY_VERIFY(made.last()->seen().contains("key 9 65307 1"));
        QTRY_VERIFY(made.last()->seen().contains("key 9 65307 0"));

        // In released state, modified D (Super+D, Right Ctrl+Shift+D) and
        // AltGr+Del do not misfire, and releasing Right Ctrl before F across
        // recapture does not leak F release, while bare D disconnects directly.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QVERIFY(view->property("shortcutsReleased").toBool());
        // Wait for both Shift releases before counting input in released mode.
        QTRY_COMPARE(made.last()->seen().filter("key 50 65505 0").size(), shiftUps + 2);
        const int keysBeforeBareDisconnect = made.last()->seen().filter("key").size();
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_D, 40, 'd', Qt::MetaModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_D, 40, 'd', Qt::MetaModifier);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Control, 105, 0xffe4);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1, Qt::ControlModifier);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_D, 40, 'D', Qt::ControlModifier | Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_D, 40, 'D', Qt::ControlModifier | Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1, Qt::ControlModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Control, 105, 0xffe4);
        QVERIFY(backend.sessionFor(id) == controller);
        // AltGr+Del where Qt reports Delete with NoModifier must not fire.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_AltGr, 108, 0xfe03);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Delete, 119, 0xffff, Qt::NoModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Delete, 119, 0xffff, Qt::NoModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_AltGr, 108, 0xfe03);
        QTest::qWait(50);
        QCOMPARE(made.last()->seen().filter("key").size(), keysBeforeBareDisconnect);
        // Right Ctrl+F in released state followed by recapture before F up does not leak F up.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Control, 105, 0xffe4);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_F, 41, 'f', Qt::ControlModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Control, 105, 0xffe4);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        QVERIFY(!view->property("shortcutsReleased").toBool());
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_F, 41, 'f');
        QTest::qWait(50);
        QCOMPARE(made.last()->seen().filter("key").size(), keysBeforeBareDisconnect);
        // Release again and press bare D to disconnect directly.
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Shift, 50, 0xffe1);
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Escape, 9, 0xff1b, Qt::ShiftModifier);
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_Shift, 50, 0xffe1);
        QTRY_COMPARE(made.last()->seen().filter("key").size(), keysBeforeBareDisconnect + 2);
        const int keysBeforeFinalBareD = made.last()->seen().filter("key").size();
        sendNativeKey(sessionWin, QEvent::KeyPress, Qt::Key_D, 40, 'd');
        sendNativeKey(sessionWin, QEvent::KeyRelease, Qt::Key_D, 40, 'd');
        QCOMPARE(made.last()->seen().filter("key").size(), keysBeforeFinalBareD);
        QTRY_VERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(sessionWindows(window).isEmpty());

        // Reconnect once more to test top-edge hover bar clicking.
        sessionWin = openSessionWindow(id);
        QVERIFY(sessionWin);
        controller = backend.sessionFor(id);
        QVERIFY(controller);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        view = item(sessionWin->contentItem(), "remoteView");
        bar = item(sessionWin->contentItem(), "sessionBar");
        QVERIFY(view && bar);
        QTRY_VERIFY(view->hasActiveFocus());
        QTest::mouseMove(sessionWin, QPoint(sessionWin->width() / 2, 1));
        QTRY_VERIFY(bar->isVisible());
        auto *disconnect = item(sessionWin->contentItem(), "barDisconnect");
        QVERIFY(disconnect);
        QTest::mouseClick(sessionWin, Qt::LeftButton, Qt::NoModifier,
                          disconnect->mapToScene(QPointF(disconnect->width() / 2, disconnect->height() / 2)).toPoint());
        QTRY_VERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(sessionWindows(window).isEmpty());

        // A connection that fails says why, R tries again, Escape closes the window.
        plan.error = "No route to host";
        sessionWin = openSessionWindow(id);
        QVERIFY(sessionWin);
        auto *error = item(sessionWin->contentItem(), "sessionError");
        QVERIFY(error);
        QTRY_VERIFY(error->isVisible());
        QCOMPARE(error->property("text").toString(), QString("No route to host"));
        // The reason can come from the far side, so it is never read as markup.
        QCOMPARE(error->property("textFormat").toInt(), 0); // Text.PlainText
        QCOMPARE(item(sessionWin->contentItem(), "sessionStatus")->property("text").toString(),
                 QString("Could not connect to studio.local"));
        QTest::keyClick(sessionWin, Qt::Key_R);
        QTRY_COMPARE(made.size(), 5);
        QTRY_VERIFY(error->isVisible());
        QTest::keyClick(sessionWin, Qt::Key_Escape);
        QTRY_VERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(sessionWindows(window).isEmpty());

        // A server that asks who is signing in gets what the card is given.
        plan = FakePlan();
        plan.asks = true;
        sessionWin = openSessionWindow(id);
        QVERIFY(sessionWin);
        controller = backend.sessionFor(id);
        QVERIFY(controller);
        auto *question = sessionWin->findChild<QObject *>("question");
        QVERIFY(question);
        QTRY_VERIFY(question->property("opened").toBool());
        for (const QChar c : QString("ada"))
            QTest::keyClick(sessionWin, c.toLatin1());
        QTest::keyClick(sessionWin, Qt::Key_Return);
        for (const QChar c : QString("secret"))
            QTest::keyClick(sessionWin, c.toLatin1());
        QTest::keyClick(sessionWin, Qt::Key_Return);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        QCOMPARE(made.last()->answeredUsername(), QString("ada"));
        QCOMPARE(made.last()->answeredPassword(), QString("secret"));
        QCOMPARE(secrets.passwords.value(id), QString("secret"));
        QTRY_VERIFY(!question->property("visible").toBool());
        view = item(sessionWin->contentItem(), "remoteView");
        QVERIFY(view);
        QTRY_VERIFY(view->hasActiveFocus());
        controller->closeSession();
        QTRY_VERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(sessionWindows(window).isEmpty());

        // An unknown certificate is the user's to judge: Escape declines and
        // closes the window, Enter on Trust goes on.
        plan = FakePlan();
        plan.showsCertificate = true;
        sessionWin = openSessionWindow(id);
        QVERIFY(sessionWin);
        controller = backend.sessionFor(id);
        QVERIFY(controller);
        question = sessionWin->findChild<QObject *>("question");
        QVERIFY(question);
        QTRY_VERIFY(question->property("opened").toBool());
        QCOMPARE(controller->question().value("kind").toString(), QString("certificate"));
        QTest::keyClick(sessionWin, Qt::Key_Escape);
        QTRY_VERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(sessionWindows(window).isEmpty());
        sessionWin = openSessionWindow(id);
        QVERIFY(sessionWin);
        controller = backend.sessionFor(id);
        QVERIFY(controller);
        question = sessionWin->findChild<QObject *>("question");
        QVERIFY(question);
        QTRY_VERIFY(question->property("opened").toBool());
        QTest::keyClick(sessionWin, Qt::Key_Return);
        QTRY_VERIFY(controller->session() && controller->session()->state() == Session::Connected);
        QTRY_VERIFY(!question->property("visible").toBool());
        controller->closeSession();
        QTRY_VERIFY(backend.controllers().isEmpty());
        QTRY_VERIFY(sessionWindows(window).isEmpty());

        // D asks before deleting; Escape keeps the connection, Enter removes it.
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *removal = window->findChild<QObject *>("removal");
        QVERIFY(removal);
        QTest::keyClick(window, Qt::Key_D);
        QTRY_VERIFY(removal->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!removal->property("visible").toBool());
        QCOMPARE(backend.connections()->total(), 1);
        QTest::keyClick(window, Qt::Key_D);
        QTRY_VERIFY(removal->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!removal->property("visible").toBool());
        QCOMPARE(backend.connections()->total(), 0);
        QVERIFY(secrets.passwords.isEmpty());

        auto *help = window->findChild<QObject *>("help");
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        // A Material popup animates out: `opened` drops at once, `visible` after.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void listHidesConnectionAddresses() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        MemorySecrets secrets;
        Backend backend(dir.path(), &secrets);
        const QString named = backend.saveConnection(
            {{"name", "MacBook"}, {"protocol", "applehp"}, {"address", "192.0.2.10"}, {"username", "demo-user"}});
        const QString unnamed = backend.saveConnection(
            {{"protocol", "rdp"}, {"address", "192.0.2.20"}, {"username", "sample-user"}});

        // Named connections sort ahead of unnamed ones, never by the hidden address.
        QCOMPARE(backend.connections()->idAt(0), named);
        QCOMPARE(backend.connections()->idAt(1), unnamed);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *list = item(window->contentItem(), "list");
        QVERIFY(list);
        QTRY_COMPARE(list->width(), 880.0);
        QCOMPARE(list->mapToScene(QPointF()).x(), (window->width() - list->width()) / 2);
        auto rowAt = [&](int index) -> QQuickItem * {
            QQuickItem *delegate = nullptr;
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, delegate), Q_ARG(int, index));
            return delegate;
        };
        QTRY_VERIFY(rowAt(0) && rowAt(1));

        // The named row shows only its protocol and name, never its address or username.
        QQuickItem *namedRow = rowAt(0);
        QCOMPARE(namedRow->height(), 48.0);
        QCOMPARE(item(namedRow, "rowTitle")->property("text").toString(), QString("MacBook"));
        QStringList namedTexts;
        collectTexts(namedRow, &namedTexts);
        QCOMPARE(item(namedRow, "rowProtocol")->property("text").toString(), QString::fromUcs4(U"\U000F0035"));
        QVERIFY(namedTexts.contains("MacBook"));
        for (const QString &text : namedTexts) {
            QVERIFY2(!text.contains("192.0.2.10"), qPrintable(text));
            QVERIFY2(!text.contains("demo-user"), qPrintable(text));
        }

        // An unnamed connection falls back to a placeholder rather than exposing its address.
        QQuickItem *unnamedRow = rowAt(1);
        QCOMPARE(unnamedRow->height(), 48.0);
        QCOMPARE(item(unnamedRow, "rowTitle")->property("text").toString(), QString("Unnamed connection"));
        QStringList unnamedTexts;
        collectTexts(unnamedRow, &unnamedTexts);
        QCOMPARE(item(unnamedRow, "rowProtocol")->property("text").toString(), QString::fromUcs4(U"\U000F05B3"));
        QVERIFY(unnamedTexts.contains("Unnamed connection"));
        for (const QString &text : unnamedTexts) {
            QVERIFY2(!text.contains("192.0.2.20"), qPrintable(text));
            QVERIFY2(!text.contains("sample-user"), qPrintable(text));
        }

        // Pressing E still shows and allows editing the address for both rows.
        auto *editor = window->findChild<QObject *>("editor");
        QVERIFY(editor);
        auto *editorContent = editor->property("contentItem").value<QQuickItem *>();
        QVERIFY(editorContent);

        QTest::keyClick(window, Qt::Key_E);
        QTRY_VERIFY(editor->property("opened").toBool());
        QCOMPARE(item(editorContent, "addressField")->property("text").toString(), QString("192.0.2.10"));
        QCOMPARE(item(editorContent, "nameField")->property("text").toString(), QString("MacBook"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!editor->property("visible").toBool());

        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QTest::keyClick(window, Qt::Key_E);
        QTRY_VERIFY(editor->property("opened").toBool());
        QCOMPARE(item(editorContent, "addressField")->property("text").toString(), QString("192.0.2.20"));
        QCOMPARE(item(editorContent, "nameField")->property("text").toString(), QString());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!editor->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void theWindowPutsAMacsApplicationInTheLauncher() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        MemorySecrets secrets;
        FakeMac mac;
        QVERIFY(write(mac.dir.filePath("apps"), "com.apple.Safari\tSafari\n"
                                                "com.apple.Notes\tNotes\n"
                                                "com.apple.finder\tFinder\n"));
        Backend backend(dir.path(), &secrets, {}, dir.path() + "/applications");
        const QString studio = backend.saveConnection(
            {{"name", "Studio"}, {"protocol", "applehp"}, {"address", "studio.local"}, {"username", "ada"}});
        backend.saveConnection({{"name", "Windows"}, {"protocol", "rdp"}, {"address", "10.0.0.5"}});

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *picker = window->findChild<QObject *>("apps");
        QVERIFY(picker);
        auto *content = picker->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        auto *list = item(content, "appList");
        auto *status = item(content, "appStatus");
        QVERIFY(list && status);
        auto hints = [&] {
            QStringList texts;
            collectTexts(window->contentItem(), &texts);
            return texts;
        };

        // A is a Mac's key: on another row the hints leave it out, and it
        // does nothing.
        QVERIFY(hints().contains("Apps"));
        QTest::keyClick(window, Qt::Key_Down);
        QVERIFY(!hints().contains("Apps"));
        QTest::keyClick(window, Qt::Key_A);
        QVERIFY(!picker->property("opened").toBool());
        QVERIFY(mac.calls().isEmpty());
        QTest::keyClick(window, Qt::Key_Up);

        // On a Mac it asks that Mac for its applications, and lists them by name.
        QTest::keyClick(window, Qt::Key_A);
        QTRY_VERIFY(picker->property("opened").toBool());
        QCOMPARE(picker->property("title").toString(), QString("Applications on Studio"));
        QTRY_COMPARE(list->property("count").toInt(), 3);
        QCOMPARE(mac.calls(), QStringList{sshTo("/bin/sh -s")});
        auto nameAt = [&](int index) {
            QQuickItem *row = nullptr;
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, row), Q_ARG(int, index));
            return row ? item(row, "appName")->property("text").toString() : QString();
        };
        QTRY_COMPARE(nameAt(0), QString("Finder"));
        QCOMPARE(nameAt(2), QString("Safari"));
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QVERIFY(list->isVisible());
        QCOMPARE(status->property("text").toString(), QString("Enter puts the selected application in the app launcher."));

        // What is typed narrows the list, the arrows move through what is
        // left, and Enter writes the launcher of the row they are on.
        QTest::keyClick(window, 's');
        QTRY_COMPARE(list->property("count").toInt(), 2);
        QTRY_COMPARE(nameAt(0), QString("Notes"));
        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(status->property("text").toString(), QString("Safari is in the app launcher."));
        QVERIFY(picker->property("opened").toBool());
        QVERIFY(QFile::exists(dir.path() + "/applications/" + MacApps::desktopFileName(studio, "com.apple.Safari") + ".desktop"));
        QVERIFY(!QFile::exists(dir.path() + "/applications/" + MacApps::desktopFileName(studio, "com.apple.Notes") + ".desktop"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!picker->property("visible").toBool());

        // A Mac that ssh cannot get into is not waited for: the card says
        // why, in ssh's words, where the list would be.
        QVERIFY(write(mac.dir.filePath("refusal"), "Host key verification failed.\n"));
        QTest::keyClick(window, Qt::Key_A);
        QTRY_VERIFY(picker->property("opened").toBool());
        QTRY_VERIFY(status->property("text").toString().startsWith(
            "The Mac could not be asked over ssh: Host key verification failed."));
        QCOMPARE(list->property("count").toInt(), 0);
        QVERIFY(!list->isVisible());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!picker->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void multipleSessionWindowsWorkIndependently() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        MemorySecrets secrets;
        FakePlan macPlan;
        macPlan.asks = true;
        FakePlan winPlan;
        winPlan.asks = true;
        QList<FakeSession *> made;
        Backend backend(dir.path(), &secrets, [&](const QString &protocol) {
            return made.emplaceBack(new FakeSession(protocol == "applehp" ? macPlan : winPlan));
        });
        const QString macId = backend.saveConnection({{"name", "Mac"}, {"protocol", "applehp"}, {"address", "mac.local"}});
        const QString winId = backend.saveConnection({{"name", "Windows"}, {"protocol", "rdp"}, {"address", "win.local"}});

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *mainWin = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(mainWin);
        QVERIFY(QTest::qWaitForWindowExposed(mainWin));
        mainWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(mainWin));

        // Open Mac (row 0) and Windows (row 1) from the list without losing the list.
        QTest::keyClick(mainWin, Qt::Key_Return);
        SessionController *macCtrl = backend.sessionFor(macId);
        QVERIFY(macCtrl);
        QQuickWindow *macWin = windowFor(mainWin, macCtrl);
        QVERIFY(macWin);
        QVERIFY(QTest::qWaitForWindowExposed(macWin));
        QCOMPARE(macWin->transientParent(), nullptr);
        QCOMPARE(macWin->title(), QString("Mac – Jemmina"));

        // Re-opening Mac activates its existing window instead of creating another.
        mainWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(mainWin));
        QTest::keyClick(mainWin, Qt::Key_Return);
        QCOMPARE(backend.controllers().size(), 1);
        QCOMPARE(sessionWindows(mainWin).size(), 1);
        QCOMPARE(backend.sessionFor(macId), macCtrl);

        // Select Windows in the list and open a second independent session window.
        mainWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(mainWin));
        QTest::keyClick(mainWin, Qt::Key_Down);
        QTest::keyClick(mainWin, Qt::Key_Return);
        SessionController *winCtrl = backend.sessionFor(winId);
        QVERIFY(winCtrl);
        QQuickWindow *winWin = windowFor(mainWin, winCtrl);
        QVERIFY(winWin && winWin != macWin);
        QVERIFY(QTest::qWaitForWindowExposed(winWin));
        QCOMPARE(winWin->transientParent(), nullptr);
        QCOMPARE(winWin->title(), QString("Windows – Jemmina"));
        QCOMPARE(sessionWindows(mainWin).size(), 2);
        QCOMPARE(made.size(), 2);

        // Both windows show their own credential cards and answer independently.
        auto *macQuestion = macWin->findChild<QObject *>("question");
        auto *winQuestion = winWin->findChild<QObject *>("question");
        QVERIFY(macQuestion && winQuestion);
        QTRY_VERIFY(macQuestion->property("opened").toBool());
        QTRY_VERIFY(winQuestion->property("opened").toBool());

        macWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(macWin));
        for (const QChar c : QString("ada"))
            QTest::keyClick(macWin, c.toLatin1());
        QTest::keyClick(macWin, Qt::Key_Return);
        for (const QChar c : QString("macpw"))
            QTest::keyClick(macWin, c.toLatin1());
        QTest::keyClick(macWin, Qt::Key_Return);
        QTRY_VERIFY(macCtrl->session() && macCtrl->session()->state() == Session::Connected);
        QVERIFY(winQuestion->property("opened").toBool());

        winWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(winWin));
        for (const QChar c : QString("bob"))
            QTest::keyClick(winWin, c.toLatin1());
        QTest::keyClick(winWin, Qt::Key_Return);
        for (const QChar c : QString("winpw"))
            QTest::keyClick(winWin, c.toLatin1());
        QTest::keyClick(winWin, Qt::Key_Return);
        QTRY_VERIFY(winCtrl->session() && winCtrl->session()->state() == Session::Connected);
        QCOMPARE(made[0]->answeredUsername(), QString("ada"));
        QCOMPARE(made[0]->answeredPassword(), QString("macpw"));
        QCOMPARE(made[1]->answeredUsername(), QString("bob"));
        QCOMPARE(made[1]->answeredPassword(), QString("winpw"));

        // Each window routes keyboard input solely to its own remote session.
        auto *macView = item(macWin->contentItem(), "remoteView");
        auto *winView = item(winWin->contentItem(), "remoteView");
        QVERIFY(macView && winView);

        macWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(macWin));
        QTRY_VERIFY(macView->hasActiveFocus());
        QTest::keyClick(macWin, Qt::Key_A);
        QTRY_VERIFY(made[0]->seen().contains(QString("key 0 %1 1").arg(int('a'))));
        QVERIFY(!made[1]->seen().contains(QString("key 0 %1 1").arg(int('a'))));

        winWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(winWin));
        QTRY_VERIFY(winView->hasActiveFocus());
        QTest::keyClick(winWin, Qt::Key_B);
        QTRY_VERIFY(made[1]->seen().contains(QString("key 0 %1 1").arg(int('b'))));
        QVERIFY(!made[0]->seen().contains(QString("key 0 %1 1").arg(int('b'))));

        // Local shortcuts and the physical viewport belong to just this window.
        winWin->resize(960, 600);
        const qreal ratio = winWin->effectiveDevicePixelRatio();
        const QString viewport = QString("viewport %1x%2").arg(qRound(960 * ratio)).arg(qRound(600 * ratio));
        QTRY_VERIFY(made[1]->seen().contains(viewport));
        QVERIFY(!made[0]->seen().contains(viewport));
        QTest::keyClick(winWin, Qt::Key_Escape, Qt::ShiftModifier);
        QVERIFY(winView->property("shortcutsReleased").toBool());
        QVERIFY(!macView->property("shortcutsReleased").toBool());
        QTest::keyClick(winWin, Qt::Key_F);
        QTRY_COMPARE(winWin->visibility(), QWindow::FullScreen);
        QCOMPARE(macWin->visibility(), QWindow::Windowed);
        // The command takes the keyboard back: what is typed next, a d
        // included, reaches the desktop instead of disconnecting it.
        QVERIFY(!winView->property("shortcutsReleased").toBool());
        QTest::keyClick(winWin, Qt::Key_D);
        QTRY_VERIFY(made[1]->seen().contains(QString("key 0 %1 1").arg(int('d'))));
        QCOMPARE(backend.controllers().size(), 2);
        QTest::keyClick(winWin, Qt::Key_Escape, Qt::ShiftModifier);
        QTest::keyClick(winWin, Qt::Key_F);
        QTRY_COMPARE(winWin->visibility(), QWindow::Windowed);
        QVERIFY(!winView->property("shortcutsReleased").toBool());

        // Closing the main list window keeps open session windows alive; the app
        // only exits via lastWindowClosed once the last remaining window closes.
        auto visibleTopLevelCount = [] {
            int count = 0;
            for (QWindow *w : QGuiApplication::topLevelWindows())
                if (w->isVisible())
                    ++count;
            return count;
        };
        QSignalSpy lastClosed(qGuiApp, &QGuiApplication::lastWindowClosed);
        QVERIFY(QGuiApplication::quitOnLastWindowClosed());
        mainWin->close();
        QVERIFY(!mainWin->isVisible());
        QCOMPARE(visibleTopLevelCount(), 2);
        QCOMPARE(lastClosed.size(), 0);
        QVERIFY(macWin->isVisible() && winWin->isVisible());
        QCOMPARE(backend.controllers().size(), 2);

        // Closing Mac window via WM close destroys only Mac; Windows stays live.
        QPointer<QQuickWindow> macWinGuard(macWin);
        QPointer<SessionController> macCtrlGuard(macCtrl);
        QPointer<Session> macSessionGuard(macCtrl->session());
        macWin->close();
        QTRY_VERIFY(!macWinGuard && !macCtrlGuard && !macSessionGuard);
        QCOMPARE(visibleTopLevelCount(), 1);
        QCOMPARE(lastClosed.size(), 0);
        QVERIFY(winWin->isVisible());
        QCOMPARE(backend.controllers().size(), 1);
        QCOMPARE(winCtrl->session()->state(), Session::Connected);

        winWin->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(winWin));
        QTest::keyClick(winWin, Qt::Key_C);
        QTRY_VERIFY(made[1]->seen().contains(QString("key 0 %1 1").arg(int('c'))));

        // Disconnecting the final session window closes it and quits the app.
        QPointer<QQuickWindow> winWinGuard(winWin);
        QPointer<SessionController> winCtrlGuard(winCtrl);
        QPointer<Session> winSessionGuard(winCtrl->session());
        QTimer guard;
        guard.setSingleShot(true);
        connect(&guard, &QTimer::timeout, qGuiApp, [] { QCoreApplication::exit(1); });
        guard.start(5000);
        QTimer::singleShot(0, winWin, [winWin] {
            sendNativeKey(winWin, QEvent::KeyPress, Qt::Key_Control, 105, 0xffe4);
            sendNativeKey(winWin, QEvent::KeyPress, Qt::Key_D, 40, 'd');
        });
        QCOMPARE(QCoreApplication::exec(), 0);
        guard.stop();
        QCOMPARE(lastClosed.size(), 1);
        QCOMPARE(visibleTopLevelCount(), 0);
        QTRY_VERIFY(!winWinGuard && !winCtrlGuard && !winSessionGuard);
        QVERIFY(backend.controllers().isEmpty());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(JemminaTests)
#include "jemmina_tests.moc"
