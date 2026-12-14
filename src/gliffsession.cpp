#include "gliffsession.h"

#include <QByteArray>
#include <QGuiApplication>
#include <algorithm>
#include <cstring>
#include <qpa/qplatformnativeinterface.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/cpu.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include "gliff_bridge.h"
#include "log.h"

namespace {

constexpr quint32 kMinResizeWidth = 320;
constexpr quint32 kMinResizeHeight = 240;
constexpr quint32 kMaxResizeWidth = 3840;
constexpr quint32 kMaxResizeHeight = 2160;
constexpr int kMinViewportSide = 64;

GliffSession *sessionOf(void *userdata) {
    return static_cast<GliffSession *>(userdata);
}

// Reads the compositor's current XKB keymap on a private Wayland queue so
// non-US keyboard layouts map identically on the remote Hyprland session.
QByteArray readWaylandKeymap() {
    if (!QGuiApplication::platformName().startsWith("wayland"))
        return {};
    QPlatformNativeInterface *native = QGuiApplication::platformNativeInterface();
    if (!native)
        return {};
    auto *display = static_cast<wl_display *>(native->nativeResourceForIntegration("wl_display"));
    auto *seat = static_cast<wl_seat *>(native->nativeResourceForIntegration("wl_seat"));
    if (!display || !seat)
        return {};

    wl_event_queue *queue = wl_display_create_queue(display);
    if (!queue)
        return {};
    auto *wrappedSeat = static_cast<wl_seat *>(wl_proxy_create_wrapper(seat));
    if (!wrappedSeat) {
        wl_event_queue_destroy(queue);
        return {};
    }
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrappedSeat), queue);
    wl_keyboard *keyboard = wl_seat_get_keyboard(wrappedSeat);
    wl_proxy_wrapper_destroy(wrappedSeat);
    if (!keyboard) {
        wl_event_queue_destroy(queue);
        return {};
    }

    QByteArray keymap;
    static const wl_keyboard_listener listener = {
        [](void *data, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size) {
            if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0) {
                void *mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
                if (mapped != MAP_FAILED) {
                    const auto *text = static_cast<const char *>(mapped);
                    *static_cast<QByteArray *>(data) = QByteArray(text, qsizetype(strnlen(text, size)));
                    munmap(mapped, size);
                }
            }
            close(fd);
        },
        [](void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {},
        [](void *, wl_keyboard *, uint32_t, wl_surface *) {},
        [](void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t) {},
        [](void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {},
        [](void *, wl_keyboard *, int32_t, int32_t) {},
    };
    wl_keyboard_add_listener(keyboard, &listener, &keymap);
    wl_display_roundtrip_queue(display, queue);
    if (wl_seat_get_version(seat) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(keyboard);
    else
        wl_keyboard_destroy(keyboard);
    wl_event_queue_destroy(queue);
    return keymap;
}

enum class DecodeResult { Ok, NeedMore, Error };

struct H264PlaneDecoder {
    AVCodecContext *ctx = nullptr;
    AVFrame *frame = nullptr;
    AVPacket *pkt = nullptr;
    uint8_t *buf = nullptr;
    int bufCap = 0;

    ~H264PlaneDecoder() {
        av_free(buf);
        av_packet_free(&pkt);
        av_frame_free(&frame);
        avcodec_free_context(&ctx);
    }

    bool open(const uchar *extradata, int extradataLen) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!codec)
            return false;
        ctx = avcodec_alloc_context3(codec);
        frame = av_frame_alloc();
        pkt = av_packet_alloc();
        if (!ctx || !frame || !pkt)
            return false;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->thread_type = FF_THREAD_SLICE;
        const int cpus = av_cpu_count();
        ctx->thread_count = cpus > 8 ? 8 : (cpus > 0 ? cpus : 1);
        if (extradata && extradataLen > 0) {
            ctx->extradata = static_cast<uint8_t *>(av_mallocz(size_t(extradataLen) + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!ctx->extradata)
                return false;
            std::memcpy(ctx->extradata, extradata, size_t(extradataLen));
            ctx->extradata_size = extradataLen;
        }
        return avcodec_open2(ctx, codec, nullptr) >= 0;
    }

    DecodeResult decode(const uchar *data, int len) {
        if (!data || len <= 0 || len > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
            return DecodeResult::Error;
        const int needed = len + AV_INPUT_BUFFER_PADDING_SIZE;
        if (!buf || bufCap < needed) {
            int cap = needed;
            if (bufCap > 0 && bufCap <= INT_MAX / 2 && bufCap * 2 > cap)
                cap = bufCap * 2;
            auto *grown = static_cast<uint8_t *>(av_malloc(size_t(cap)));
            if (!grown)
                return DecodeResult::Error;
            av_free(buf);
            buf = grown;
            bufCap = cap;
        }
        std::memcpy(buf, data, size_t(len));
        std::memset(buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);

        av_packet_unref(pkt);
        pkt->data = buf;
        pkt->size = len;
        av_frame_unref(frame);

        bool drained = false;
        int ret = avcodec_send_packet(ctx, pkt);
        if (ret == AVERROR(EAGAIN)) {
            ret = avcodec_receive_frame(ctx, frame);
            if (ret >= 0) {
                drained = true;
                ret = avcodec_send_packet(ctx, pkt);
            }
        }
        pkt->data = nullptr;
        pkt->size = 0;
        if (ret < 0)
            return DecodeResult::Error;
        if (!drained) {
            ret = avcodec_receive_frame(ctx, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                return DecodeResult::NeedMore;
            if (ret < 0)
                return DecodeResult::Error;
        }
        return DecodeResult::Ok;
    }
};

AVPixelFormat normalizeFormat(int format, int *fullRange) {
    switch (format) {
    case AV_PIX_FMT_YUVJ420P:
        *fullRange = 1;
        return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_YUVJ444P:
        *fullRange = 1;
        return AV_PIX_FMT_YUV444P;
    default:
        return AVPixelFormat(format);
    }
}

} // namespace

// Decodes gliff's H.264 stream(s) to opaque BGRA/RGB32 frames on the CPU.
// Dual420 recombines the main and auxiliary 4:2:0 planes into planar 4:4:4
// (inverse of gliff-proto's AVC444 split) before BT.709 color conversion.
class GliffDecoder {
public:
    GliffDecoder(int chroma, quint32 width, quint32 height, QByteArray extra, QByteArray auxExtra)
        : m_chroma(chroma), m_width(width), m_height(height), m_extra(std::move(extra)),
          m_auxExtra(std::move(auxExtra)) {}

    ~GliffDecoder() {
        sws_freeContext(m_sws);
    }

    bool matches(int chroma, quint32 width, quint32 height, const uchar *extra, int extraLen, const uchar *auxExtra,
                 int auxExtraLen) const {
        if (chroma != m_chroma || width != m_width || height != m_height)
            return false;
        const auto sameBytes = [](const QByteArray &stored, const uchar *ptr, int len) {
            if (len <= 0)
                return stored.isEmpty();
            return stored.size() == len && ptr && std::memcmp(stored.constData(), ptr, size_t(len)) == 0;
        };
        return sameBytes(m_extra, extra, extraLen) && sameBytes(m_auxExtra, auxExtra, auxExtraLen);
    }

    bool open() {
        av_log_set_level(AV_LOG_ERROR);
        if (!m_main.open(reinterpret_cast<const uchar *>(m_extra.constData()), m_extra.size()))
            return false;
        if (m_chroma == GLIFF_CHROMA_DUAL420) {
            m_aux = std::make_unique<H264PlaneDecoder>();
            if (!m_aux->open(reinterpret_cast<const uchar *>(m_auxExtra.constData()), m_auxExtra.size()))
                return false;
        }
        return true;
    }

    DecodeResult decode(const uchar *mainData, int mainLen, const uchar *auxData, int auxLen, QImage *outImage) {
        const DecodeResult mainRes = m_main.decode(mainData, mainLen);
        if (m_chroma == GLIFF_CHROMA_DUAL420) {
            if (!m_aux || !auxData || auxLen <= 0)
                return DecodeResult::Error;
            const DecodeResult auxRes = m_aux->decode(auxData, auxLen);
            if (mainRes == DecodeResult::Error || auxRes == DecodeResult::Error)
                return DecodeResult::Error;
            if (mainRes == DecodeResult::NeedMore && auxRes == DecodeResult::NeedMore)
                return DecodeResult::NeedMore;
            if (mainRes != DecodeResult::Ok || auxRes != DecodeResult::Ok)
                return DecodeResult::Error;
            return recombineAndConvert(m_main.frame, m_aux->frame, outImage);
        }
        if (mainRes != DecodeResult::Ok)
            return mainRes;
        return convertSingle(m_main.frame, outImage);
    }

private:
    bool ensureSws(int width, int height, AVPixelFormat srcFmt, int fullRange) {
        if (m_sws && m_swsW == width && m_swsH == height && m_swsFmt == srcFmt && m_swsFullRange == fullRange)
            return true;
        sws_freeContext(m_sws);
        // SWS_FULL_CHR_H_INT | SWS_FULL_CHR_H_INP keeps libswscale from
        // horizontally subsampling YUV444P back down to 4:2:2.
        const int flags = SWS_FAST_BILINEAR | SWS_FULL_CHR_H_INT | SWS_FULL_CHR_H_INP;
        m_sws = sws_getContext(width, height, srcFmt, width, height, AV_PIX_FMT_BGRA, flags, nullptr, nullptr, nullptr);
        if (!m_sws)
            return false;
        const int *coeffs = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(m_sws, coeffs, fullRange, coeffs, 1, 0, 1 << 16, 1 << 16);
        m_swsW = width;
        m_swsH = height;
        m_swsFmt = srcFmt;
        m_swsFullRange = fullRange;
        return true;
    }

    DecodeResult convertSingle(const AVFrame *frame, QImage *outImage) {
        const int w = frame->width & ~1;
        const int h = frame->height & ~1;
        if (w <= 0 || h <= 0 || quint32(w) != m_width || quint32(h) != m_height)
            return DecodeResult::Error;
        int fullRange = frame->color_range == AVCOL_RANGE_JPEG ? 1 : 0;
        const AVPixelFormat srcFmt = normalizeFormat(frame->format, &fullRange);
        if (!ensureSws(w, h, srcFmt, fullRange))
            return DecodeResult::Error;

        QImage image(w, h, QImage::Format_RGB32);
        if (image.isNull())
            return DecodeResult::Error;
        uint8_t *dstPlanes[4] = {image.bits(), nullptr, nullptr, nullptr};
        int dstLinesize[4] = {int(image.bytesPerLine()), 0, 0, 0};
        const int outH = sws_scale(m_sws, frame->data, frame->linesize, 0, h, dstPlanes, dstLinesize);
        if (outH != h)
            return DecodeResult::Error;
        *outImage = std::move(image);
        return DecodeResult::Ok;
    }

    DecodeResult recombineAndConvert(const AVFrame *mainFrame, const AVFrame *auxFrame, QImage *outImage) {
        const int w = mainFrame->width & ~1;
        const int h = mainFrame->height & ~1;
        if (w <= 0 || h <= 0 || quint32(w) != m_width || quint32(h) != m_height
            || (auxFrame->width & ~1) != w || (auxFrame->height & ~1) != h)
            return DecodeResult::Error;
        int fullRange = mainFrame->color_range == AVCOL_RANGE_JPEG ? 1 : 0;
        const AVPixelFormat mainFmt = normalizeFormat(mainFrame->format, &fullRange);
        int auxFullRange = auxFrame->color_range == AVCOL_RANGE_JPEG ? 1 : 0;
        const AVPixelFormat auxFmt = normalizeFormat(auxFrame->format, &auxFullRange);
        if (mainFmt != AV_PIX_FMT_YUV420P || auxFmt != AV_PIX_FMT_YUV420P)
            return DecodeResult::Error;

        const size_t planeSize = size_t(w) * size_t(h);
        if (m_y444.size() != planeSize) {
            m_y444.resize(planeSize);
            m_u444.resize(planeSize);
            m_v444.resize(planeSize);
        }

        // Luma from main.Y.
        for (int y = 0; y < h; ++y)
            std::memcpy(m_y444.data() + size_t(y) * size_t(w), mainFrame->data[0] + y * mainFrame->linesize[0], size_t(w));

        const int halfH = h / 2;
        const int halfW = w / 2;
        for (int by = 0; by < halfH; ++by) {
            // Even rows: even cols from main U/V, odd cols from aux U/V.
            const uint8_t *mU = mainFrame->data[1] + by * mainFrame->linesize[1];
            const uint8_t *mV = mainFrame->data[2] + by * mainFrame->linesize[2];
            const uint8_t *aU = auxFrame->data[1] + by * auxFrame->linesize[1];
            const uint8_t *aV = auxFrame->data[2] + by * auxFrame->linesize[2];
            uint8_t *dstU = m_u444.data() + size_t(2 * by) * size_t(w);
            uint8_t *dstV = m_v444.data() + size_t(2 * by) * size_t(w);
            for (int bx = 0; bx < halfW; ++bx) {
                dstU[2 * bx] = mU[bx];
                dstU[2 * bx + 1] = aU[bx];
                dstV[2 * bx] = mV[bx];
                dstV[2 * bx + 1] = aV[bx];
            }
            // Odd rows: U from aux.Y top half, V from aux.Y bottom half.
            uint8_t *oddU = m_u444.data() + size_t(2 * by + 1) * size_t(w);
            uint8_t *oddV = m_v444.data() + size_t(2 * by + 1) * size_t(w);
            std::memcpy(oddU, auxFrame->data[0] + by * auxFrame->linesize[0], size_t(w));
            std::memcpy(oddV, auxFrame->data[0] + (halfH + by) * auxFrame->linesize[0], size_t(w));
        }

        if (!ensureSws(w, h, AV_PIX_FMT_YUV444P, fullRange))
            return DecodeResult::Error;

        QImage image(w, h, QImage::Format_RGB32);
        if (image.isNull())
            return DecodeResult::Error;
        const uint8_t *srcPlanes[4] = {m_y444.data(), m_u444.data(), m_v444.data(), nullptr};
        int srcLinesize[4] = {w, w, w, 0};
        uint8_t *dstPlanes[4] = {image.bits(), nullptr, nullptr, nullptr};
        int dstLinesize[4] = {int(image.bytesPerLine()), 0, 0, 0};
        const int outH = sws_scale(m_sws, srcPlanes, srcLinesize, 0, h, dstPlanes, dstLinesize);
        if (outH != h)
            return DecodeResult::Error;
        *outImage = std::move(image);
        return DecodeResult::Ok;
    }

    int m_chroma;
    quint32 m_width;
    quint32 m_height;
    QByteArray m_extra;
    QByteArray m_auxExtra;
    H264PlaneDecoder m_main;
    std::unique_ptr<H264PlaneDecoder> m_aux;
    SwsContext *m_sws = nullptr;
    int m_swsW = 0;
    int m_swsH = 0;
    AVPixelFormat m_swsFmt = AV_PIX_FMT_NONE;
    int m_swsFullRange = 0;
    std::vector<uint8_t> m_y444;
    std::vector<uint8_t> m_u444;
    std::vector<uint8_t> m_v444;
};

QString GliffSession::destinationFor(const QString &host, const QString &username) {
    return username.isEmpty() ? host : username + "@" + host;
}

GliffSession::Resize GliffSession::resizeFor(const QSize &pixels, qreal scale) {
    Resize out;
    if (pixels.width() < kMinViewportSide || pixels.height() < kMinViewportSide)
        return out;
    out.width = qBound(kMinResizeWidth, quint32(pixels.width()), kMaxResizeWidth) & ~1u;
    out.height = qBound(kMinResizeHeight, quint32(pixels.height()), kMaxResizeHeight) & ~1u;
    const qreal clamped = std::isfinite(scale) ? qBound(0.5, scale, 4.0) : 1.0;
    out.scale = float(clamped);
    return out;
}

quint32 GliffSession::evdevKeycodeFor(quint32 xkbKeycode) {
    return xkbKeycode > 8 ? xkbKeycode - 8 : 0;
}

QPointF GliffSession::toLogical(const QPoint &pixelPos, quint32 scaleMilli) {
    const double scale = qMax(double(scaleMilli) / 1000.0, 0.01);
    return QPointF(double(pixelPos.x()) / scale, double(pixelPos.y()) / scale);
}

GliffSession::GliffSession(QObject *parent) : Session(parent), m_keymap(readWaylandKeymap()) {}

GliffSession::~GliffSession() {
    shutdown();
}

void GliffSession::wake() {
    QMutexLocker lock(&m_mutex);
    m_wake = true;
    m_woken.wakeAll();
}

void GliffSession::stateChanged(int state, int errorCode, const char *message) {
    qCInfo(lcSession).noquote() << target().logTag << "gliff state" << state << "error" << errorCode << "message"
                                << QString::fromUtf8(message);
    QMutexLocker lock(&m_mutex);
    if (state == GLIFF_STATE_CONNECTED) {
        m_wasConnected = true;
        m_wake = true;
        m_woken.wakeAll();
        connected();
    } else if (state == GLIFF_STATE_DISCONNECTED) {
        if (errorCode != 0 && !(errorCode == GLIFF_ERROR_ENDED_BY_HOST && m_wasConnected)) {
            const QString reason = QString::fromUtf8(message);
            fail(reason.isEmpty() ? tr("The connection was closed (error %1).").arg(errorCode) : reason);
        }
        m_ended = true;
        m_woken.wakeAll();
    }
}

void GliffSession::streamConfig(int codec, int chroma, quint32 width, quint32 height, quint32 scaleMilli,
                                quint32 viewWidth, quint32 viewHeight, const uchar *extradata, int extradataLen,
                                const uchar *auxExtradata, int auxExtradataLen) {
    qCInfo(lcSession).noquote() << target().logTag << "gliff stream, codec" << codec << "chroma" << chroma << "size"
                                << width << "x" << height << "scale" << scaleMilli << "/1000 view" << viewWidth << "x"
                                << viewHeight;
    if (codec != GLIFF_CODEC_H264)
        return;
    const quint32 effectiveScale = scaleMilli > 0 ? scaleMilli : 1000;
    m_pendingScaleMilli = effectiveScale;
    {
        QMutexLocker lock(&m_mutex);
        m_streamSize = QSize(int(width), int(height));
        m_viewSize = QSize(int(viewWidth), int(viewHeight));
        m_configScaleMilli = effectiveScale;
    }
    if (m_decoder && m_decoder->matches(chroma, width, height, extradata, extradataLen, auxExtradata, auxExtradataLen))
        return;

    QByteArray extra = extradata && extradataLen > 0
        ? QByteArray(reinterpret_cast<const char *>(extradata), extradataLen)
        : QByteArray();
    QByteArray auxExtra = auxExtradata && auxExtradataLen > 0
        ? QByteArray(reinterpret_cast<const char *>(auxExtradata), auxExtradataLen)
        : QByteArray();
    auto decoder = std::make_unique<GliffDecoder>(chroma, width, height, std::move(extra), std::move(auxExtra));
    if (!decoder->open()) {
        m_decoder.reset();
        QMutexLocker lock(&m_mutex);
        fail(tr("The video decoder could not be started."));
        m_ended = true;
        m_woken.wakeAll();
        return;
    }
    m_decoder = std::move(decoder);
    m_waitingForKey = false;
    m_errorsInARow = 0;
}

void GliffSession::videoFrame(quint64, bool keyframe, const uchar *mainData, int mainLen, const uchar *auxData,
                              int auxLen) {
    if (!m_decoder)
        return;
    if (m_waitingForKey) {
        if (!keyframe)
            return;
        m_waitingForKey = false;
    }

    QImage image;
    const DecodeResult res = m_decoder->decode(mainData, mainLen, auxData, auxLen, &image);
    if (res == DecodeResult::Ok && !image.isNull()) {
        m_errorsInARow = 0;
        publish(image, m_pendingScaleMilli);
    } else if (res == DecodeResult::Error) {
        m_waitingForKey = true;
        if (++m_errorsInARow > 5) {
            if (m_errorsInARow == 6)
                qCWarning(lcSession).noquote() << target().logTag << "gliff decode errors go on, no more keyframes asked for";
        } else {
            qCWarning(lcSession).noquote() << target().logTag << "gliff decode error" << m_errorsInARow
                                           << "in a row, asking for a keyframe";
            QMutexLocker lock(&m_mutex);
            if (m_handle)
                gliff_request_keyframe(m_handle);
        }
    }
}

void GliffSession::syncPointer(quint64 handle, const QPoint &pixelPos, quint64 frameTag) {
    const quint32 scaleMilli = frameTag > 0 ? quint32(frameTag) : 1000;
    const QPointF logical = toLogical(pixelPos, scaleMilli);
    if (!m_hasPointer || logical != m_lastPointer) {
        m_lastPointer = logical;
        m_hasPointer = true;
        gliff_send_pointer_motion(handle, logical.x(), logical.y());
    }
}

void GliffSession::maybeSendResize(quint64 handle, const QSize &pixels, qreal scale) {
    const Resize want = resizeFor(pixels, scale);
    if (!want.valid())
        return;
    QSize viewSize;
    quint32 scaleMilli = 1000;
    {
        QMutexLocker lock(&m_mutex);
        viewSize = m_viewSize;
        scaleMilli = m_configScaleMilli;
    }
    if (m_sentResize.valid() && want == m_sentResize)
        return;
    if (!m_sentResize.valid() && int(want.width) == viewSize.width() && int(want.height) == viewSize.height()
        && std::abs(want.scale - float(scaleMilli) / 1000.0f) < 0.01f)
        return;
    m_sentResize = want;
    qCInfo(lcSession).noquote() << target().logTag << "gliff resize" << want.width << "x" << want.height << "scale"
                                << want.scale;
    gliff_send_resize(handle, want.width, want.height, want.scale);
}

void GliffSession::send(quint64 handle, const Input &input) {
    switch (input.type) {
    case Input::Pointer: {
        syncPointer(handle, input.position, input.frameTag);
        static const struct {
            Qt::MouseButton button;
            quint32 code;
        } buttons[] = {
            {Qt::LeftButton, 0x110},
            {Qt::RightButton, 0x111},
            {Qt::MiddleButton, 0x112},
            {Qt::BackButton, 0x113},
            {Qt::ForwardButton, 0x114},
        };
        const Qt::MouseButtons changed = input.buttons ^ m_buttons;
        for (const auto &entry : buttons) {
            if (changed & entry.button)
                gliff_send_pointer_button(handle, entry.code, (input.buttons & entry.button) ? 1 : 0);
        }
        m_buttons = input.buttons;
        break;
    }
    case Input::Wheel: {
        syncPointer(handle, input.position, input.frameTag);
        auto sendAxis = [&](int axis, int delta) {
            if (delta == 0)
                return;
            // Qt positive angleDelta is up / left; Wayland positive axis is down / right.
            const double detents = -double(delta) / 120.0;
            const bool discrete = qAbs(delta) >= 120 && (delta % 120 == 0);
            const int steps = discrete ? -delta / 120 : 0;
            gliff_send_pointer_axis(handle, axis, detents * 15.0, discrete ? 1 : 0, steps, 0);
        };
        sendAxis(GLIFF_AXIS_VERTICAL, input.delta.y());
        sendAxis(GLIFF_AXIS_HORIZONTAL, input.delta.x());
        break;
    }
    case Input::Key: {
        const quint32 evdev = evdevKeycodeFor(input.keycode);
        if (evdev == 0)
            break;
        if (input.down) {
            if (m_pressedKeys.contains(evdev))
                break;
            m_pressedKeys.insert(evdev);
            gliff_send_key(handle, evdev, 1);
        } else {
            if (!m_pressedKeys.remove(evdev))
                break;
            gliff_send_key(handle, evdev, 0);
        }
        break;
    }
    case Input::Viewport:
        maybeSendResize(handle, input.viewport, input.scale);
        break;
    case Input::Clipboard: {
        const QByteArray text = input.text.toUtf8();
        gliff_send_clipboard_text(handle, text.constData(), text.size());
        break;
    }
    }
}

void GliffSession::run() {
    if (target().username.startsWith('-')) {
        fail(tr("The session could not be started: %1").arg(QStringLiteral("invalid user name")));
        return;
    }

    GliffCallbacks callbacks = {};
    callbacks.userdata = this;
    callbacks.on_state = [](void *userdata, int32_t state, int32_t errorCode, const char *message) {
        sessionOf(userdata)->stateChanged(state, errorCode, message);
    };
    callbacks.on_stream_config = [](void *userdata, int32_t codec, int32_t chroma, uint32_t width, uint32_t height,
                                    uint32_t scaleMilli, uint32_t viewWidth, uint32_t viewHeight,
                                    const uint8_t *extradata, int32_t extradataLen, const uint8_t *auxExtradata,
                                    int32_t auxExtradataLen) {
        sessionOf(userdata)->streamConfig(codec, chroma, width, height, scaleMilli, viewWidth, viewHeight, extradata,
                                          extradataLen, auxExtradata, auxExtradataLen);
    };
    callbacks.on_video_frame = [](void *userdata, uint64_t frameId, int32_t keyframe, const uint8_t *mainData,
                                  int32_t mainLen, const uint8_t *auxData, int32_t auxLen) {
        sessionOf(userdata)->videoFrame(frameId, keyframe != 0, mainData, mainLen, auxData, auxLen);
    };
    callbacks.on_clipboard_text = [](void *userdata, const char *text, int32_t len) {
        GliffSession *session = sessionOf(userdata);
        session->remoteClipboard(QString::fromUtf8(text, len), session->localCopies());
    };

    char problem[256] = {0};
    quint64 handle = 0;
    const char *keymap = m_keymap.isEmpty() ? "" : m_keymap.constData();
    if (target().port > 0) {
        const QByteArray host = target().host.toUtf8();
        handle = gliff_session_create_tcp(host.constData(), quint16(target().port), keymap, callbacks, problem,
                                          sizeof(problem));
    } else {
        const QByteArray dest = destinationFor(target().host, target().username).toUtf8();
        handle = gliff_session_create_ssh(dest.constData(), nullptr, keymap, callbacks, problem, sizeof(problem));
    }
    if (!handle) {
        fail(tr("The session could not be started: %1").arg(QString::fromUtf8(problem)));
        return;
    }

    {
        QMutexLocker lock(&m_mutex);
        m_handle = handle;
        while (!stopping() && !m_ended) {
            if (!m_wake) {
                m_woken.wait(&m_mutex);
                continue;
            }
            m_wake = false;
            const bool sendInitial = m_wasConnected && !m_sentInitialResize;
            if (sendInitial)
                m_sentInitialResize = true;
            lock.unlock();
            if (sendInitial)
                maybeSendResize(handle, target().viewport, target().scale);
            const QList<Input> inputs = takeInputs();
            for (const Input &input : inputs)
                send(handle, input);
            lock.relock();
        }
        m_handle = 0;
    }
    // Once this returns the bridge worker thread has joined, so the decoder is free.
    gliff_session_destroy(handle);
    m_decoder.reset();
}
