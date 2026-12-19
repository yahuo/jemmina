#pragma once

#include <QSGRenderNode>
#include <QSize>
#include <memory>

#include "session.h"

class QOpenGLContext;
class QOpenGLExtraFunctions;
class QQuickWindow;

// Draws a session's video frames with OpenGL as they come from the decoder,
// without a copy through an image: a VAAPI surface's DMA-BUFs become the
// textures themselves, and a frame decoded on the CPU is uploaded a plane at
// a time. The colors are converted to RGB on the way to the screen.
class VideoNode : public QSGRenderNode {
public:
    explicit VideoNode(QQuickWindow *window);
    ~VideoNode() override;

    // What a window draws with, for Session::setRenderer(). On the GUI thread.
    static Session::Renderer renderer(const QQuickWindow *window);

    // From updatePaintNode(), while the GUI thread waits for the render thread.
    // The frame before goes back to its decoder at once, which has only so
    // many: the textures that showed it are filled anew before they are drawn.
    void setFrame(const std::shared_ptr<VideoFrame> &frame) {
        m_changed = m_changed || frame != m_frame;
        m_frame = frame;
    }
    void setRect(const QRectF &rect, bool smooth) {
        m_rect = rect;
        m_smooth = smooth;
    }

    void render(const RenderState *state) override;
    void releaseResources() override;
    StateFlags changedStates() const override;
    RenderingFlags flags() const override { return BoundedRectRendering; }
    QRectF rect() const override { return m_rect; }

private:
    // How the textures hold the picture, as the fragment shader counts them.
    enum Layout { Nothing = 0, Packed = 1, TwoPlanes = 2, ThreePlanes = 3 };

    bool setUp(QOpenGLContext *context, QOpenGLExtraFunctions *gl);
    bool import(QOpenGLContext *context, QOpenGLExtraFunctions *gl, const VideoFrame &video);
    void upload(QOpenGLExtraFunctions *gl, const VideoFrame &video);
    void draw(QOpenGLExtraFunctions *gl, const RenderState *state);

    QQuickWindow *m_window;
    QRectF m_rect;
    bool m_smooth = false;
    // The frame to draw. Once the textures hold it, its buffers may be their
    // own, so it lives for as long as they show it.
    std::shared_ptr<VideoFrame> m_frame;
    bool m_changed = false;

    bool m_unusable = false;
    bool m_modifiers = false;
    unsigned m_program = 0;
    unsigned m_vertexArray = 0;
    unsigned m_textures[3] = {};
    // The sizes of the textures uploaded to, so the next frame is written in place.
    QSize m_sizes[3];
    Layout m_layout = Nothing;
    bool m_halfChroma = false;
    int m_locations[6] = {};
};
