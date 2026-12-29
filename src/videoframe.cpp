#include "videoframe.h"

#include <drm_fourcc.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

namespace {

struct FrameDeleter {
    void operator()(AVFrame *frame) const { av_frame_free(&frame); }
};
using FramePointer = std::unique_ptr<AVFrame, FrameDeleter>;

struct BufferDeleter {
    void operator()(AVBufferRef *buffer) const { av_buffer_unref(&buffer); }
};
using BufferPointer = std::unique_ptr<AVBufferRef, BufferDeleter>;

// The DMA-BUFs are tiled as the GPU likes them, so they go back to it as a
// surface, and VAAPI copies that out.
FramePointer download(const AppleHPFrame &frame, const QByteArray &renderNode) {
    AVBufferRef *opened = nullptr;
    if (av_hwdevice_ctx_create(&opened, AV_HWDEVICE_TYPE_VAAPI, renderNode.isEmpty() ? nullptr : renderNode.constData(),
                               nullptr, 0) < 0)
        return {};
    const BufferPointer device(opened);
    const BufferPointer frames(av_hwframe_ctx_alloc(device.get()));
    if (!frames)
        return {};
    auto *context = reinterpret_cast<AVHWFramesContext *>(frames->data);
    context->format = AV_PIX_FMT_VAAPI;
    context->sw_format = frame.num_layers == 2 ? AV_PIX_FMT_NV12
                         : frame.num_layers == 3 ? AV_PIX_FMT_YUV444P
                         : frame.layers[0].format == DRM_FORMAT_AYUV ? AV_PIX_FMT_VUYA : AV_PIX_FMT_VUYX;
    context->width = frame.width;
    context->height = frame.height;
    if (av_hwframe_ctx_init(frames.get()) < 0)
        return {};

    const FramePointer surface(av_frame_alloc());
    FramePointer copy(av_frame_alloc());
    if (!surface || !copy)
        return {};
    surface->format = AV_PIX_FMT_VAAPI;
    surface->hw_frames_ctx = av_buffer_ref(frames.get());
    if (av_hwframe_map(surface.get(), static_cast<const AVFrame *>(frame.hw_frame), AV_HWFRAME_MAP_READ) < 0
        || av_hwframe_transfer_data(copy.get(), surface.get(), 0) < 0)
        return {};
    return copy;
}

} // namespace

QImage VideoFrame::toImage(int longestSide, const QByteArray &renderNode) const {
    FramePointer copy;
    const AVFrame *source = static_cast<const AVFrame *>(frame.hw_frame);
    AVPixelFormat format = frame.chroma_format == 444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_YUV420P;
    if (frame.is_hw) {
        copy = download(frame, renderNode);
        if (!copy)
            return {};
        source = copy.get();
        format = AVPixelFormat(copy->format);
    }

    QSize size(frame.width, frame.height);
    if (qMax(size.width(), size.height()) > longestSide)
        size = size.scaled(longestSide, longestSide, Qt::KeepAspectRatio).expandedTo(QSize(1, 1));
    QImage image(size, QImage::Format_RGB32);
    SwsContext *scaler = sws_getContext(frame.width, frame.height, format, size.width(), size.height(), AV_PIX_FMT_BGRA,
                                        SWS_AREA, nullptr, nullptr, nullptr);
    if (image.isNull() || !scaler) {
        sws_freeContext(scaler);
        return {};
    }
    const int *coefficients = sws_getCoefficients(frame.colorspace == APPLEHP_CS_BT601    ? SWS_CS_ITU601
                                                  : frame.colorspace == APPLEHP_CS_BT2020 ? SWS_CS_BT2020
                                                                                          : SWS_CS_ITU709);
    sws_setColorspaceDetails(scaler, coefficients, frame.full_range, coefficients, 1, 0, 1 << 16, 1 << 16);
    uint8_t *const planes[4] = {image.bits(), nullptr, nullptr, nullptr};
    const int strides[4] = {int(image.bytesPerLine()), 0, 0, 0};
    const int rows = sws_scale(scaler, source->data, source->linesize, 0, frame.height, planes, strides);
    sws_freeContext(scaler);
    return rows == size.height() ? image : QImage();
}
