#pragma once

#include <QtGlobal>
#include <atomic>
#include <memory>

extern "C" {
#include "decoder.h"
}

// A picture of the Mac's video as the decoder left it, for a VideoNode to
// draw: the DMA-BUFs of a VAAPI surface, or the Y, U and V planes of a frame
// decoded on the CPU. It keeps the decoder's buffer for as long as it lives.
struct VideoFrame {
    // What the node that draws these tells the session that makes them, from
    // the render thread: that it cannot take their DMA-BUFs, or cannot draw
    // at all. It asks the bridge for a keyframe then, so the session hears.
    struct Feedback {
        enum Failure { Works, Import, Draw };
        std::atomic<int> failure{Works};
        std::atomic<quint64> handle{0};
    };

    VideoFrame(const AppleHPFrame &frame, std::shared_ptr<Feedback> feedback)
        : frame(frame), feedback(std::move(feedback)) {}
    ~VideoFrame() { applehp_hwframe_unref(frame.hw_frame); }
    Q_DISABLE_COPY(VideoFrame)

    const AppleHPFrame frame;
    const std::shared_ptr<Feedback> feedback;
};
