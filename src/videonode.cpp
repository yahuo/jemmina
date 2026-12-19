#include "videonode.h"

#include <QDir>
#include <QGuiApplication>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QVarLengthArray>
#include <qpa/qplatformnativeinterface.h>
#include <rhi/qrhi.h>

#include "libapplehp_bridge.h"
#include "log.h"
#include "videoframe.h"

// Last, and without X11's headers: their macros take everyday names.
#define EGL_NO_X11
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>

namespace {

// The uniforms, in the order their locations are kept.
enum Uniform { MatrixAt, RectAt, OpacityAt, LayoutAt, YuvAt, OffsetAt };

// The corners of the picture's rectangle, by the number of the vertex, and
// where each lies in the picture.
const char vertexShader[] = R"(
uniform mat4 u_matrix;
uniform vec4 u_rect;
out vec2 v_at;
void main() {
    v_at = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    gl_Position = u_matrix * vec4(u_rect.xy + v_at * u_rect.zw, 0.0, 1.0);
}
)";

// Y, U and V from one packed texture (its bytes are V, U, Y), from a plane of
// Y and one of U and V together, or from a plane each; then to RGB.
const char fragmentShader[] = R"(
uniform int u_layout;
uniform sampler2D u_plane0;
uniform sampler2D u_plane1;
uniform sampler2D u_plane2;
uniform mat3 u_yuv;
uniform vec3 u_offset;
uniform float u_opacity;
in vec2 v_at;
out vec4 color;
void main() {
    vec3 yuv;
    if (u_layout == 1)
        yuv = texture(u_plane0, v_at).bgr;
    else if (u_layout == 2)
        yuv = vec3(texture(u_plane0, v_at).r, texture(u_plane1, v_at).rg);
    else
        yuv = vec3(texture(u_plane0, v_at).r, texture(u_plane1, v_at).r, texture(u_plane2, v_at).r);
    color = vec4(clamp(u_yuv * (yuv + u_offset), 0.0, 1.0) * u_opacity, u_opacity);
}
)";

// From YUV to RGB, as a column-major matrix and what is added to YUV first.
void conversion(AppleHPColorSpace space, bool fullRange, float matrix[9], float offset[3]) {
    const float kr = space == APPLEHP_CS_BT601 ? 0.299f : space == APPLEHP_CS_BT2020 ? 0.2627f : 0.2126f;
    const float kb = space == APPLEHP_CS_BT601 ? 0.114f : space == APPLEHP_CS_BT2020 ? 0.0593f : 0.0722f;
    const float kg = 1 - kr - kb;
    const float luma = fullRange ? 1 : 255.0f / 219, chroma = fullRange ? 1 : 255.0f / 224;
    offset[0] = fullRange ? 0 : -16.0f / 255;
    offset[1] = offset[2] = -128.0f / 255;
    const float columns[9] = {luma, luma, luma,
                              0, -2 * kb * (1 - kb) / kg * chroma, 2 * (1 - kb) * chroma,
                              2 * (1 - kr) * chroma, -2 * kr * (1 - kr) / kg * chroma, 0};
    std::copy(columns, columns + 9, matrix);
}

bool lists(const char *extensions, const char *name) {
    return extensions && QByteArray(extensions).split(' ').contains(name);
}

void set(QOpenGLExtraFunctions *gl, GLenum capability, bool on) {
    if (on)
        gl->glEnable(capability);
    else
        gl->glDisable(capability);
}

// The OpenGL state render() touches, put back as it was when this goes: the
// rest of the scene (the bar over the desktop) is drawn in the same context.
struct SavedState {
    QOpenGLExtraFunctions *gl;
    GLint program, vertexArray, arrayBuffer, activeTexture, textures[3], alignment, rowLength, scissorBox[4], blend[4], stencil[6];
    GLboolean colorMask[4];
    bool blending, depthTest, scissorTest, stencilTest, culling;

    explicit SavedState(QOpenGLExtraFunctions *gl) : gl(gl) {
        gl->glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vertexArray);
        gl->glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &arrayBuffer);
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        for (int i = 0; i < 3; ++i) {
            gl->glActiveTexture(GL_TEXTURE0 + i);
            gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
        }
        gl->glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        gl->glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
        gl->glGetIntegerv(GL_SCISSOR_BOX, scissorBox);
        static const GLenum blendNames[4] = {GL_BLEND_SRC_RGB, GL_BLEND_DST_RGB, GL_BLEND_SRC_ALPHA, GL_BLEND_DST_ALPHA};
        for (int i = 0; i < 4; ++i)
            gl->glGetIntegerv(blendNames[i], &blend[i]);
        static const GLenum stencilNames[6] = {GL_STENCIL_FUNC, GL_STENCIL_REF, GL_STENCIL_VALUE_MASK,
                                               GL_STENCIL_FAIL, GL_STENCIL_PASS_DEPTH_FAIL, GL_STENCIL_PASS_DEPTH_PASS};
        for (int i = 0; i < 6; ++i)
            gl->glGetIntegerv(stencilNames[i], &stencil[i]);
        gl->glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
        blending = gl->glIsEnabled(GL_BLEND);
        depthTest = gl->glIsEnabled(GL_DEPTH_TEST);
        scissorTest = gl->glIsEnabled(GL_SCISSOR_TEST);
        stencilTest = gl->glIsEnabled(GL_STENCIL_TEST);
        culling = gl->glIsEnabled(GL_CULL_FACE);
    }

    ~SavedState() {
        set(gl, GL_CULL_FACE, culling);
        set(gl, GL_STENCIL_TEST, stencilTest);
        set(gl, GL_SCISSOR_TEST, scissorTest);
        set(gl, GL_DEPTH_TEST, depthTest);
        set(gl, GL_BLEND, blending);
        gl->glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
        gl->glStencilFunc(GLenum(stencil[0]), stencil[1], GLuint(stencil[2]));
        gl->glStencilOp(GLenum(stencil[3]), GLenum(stencil[4]), GLenum(stencil[5]));
        gl->glBlendFuncSeparate(GLenum(blend[0]), GLenum(blend[1]), GLenum(blend[2]), GLenum(blend[3]));
        gl->glScissor(scissorBox[0], scissorBox[1], scissorBox[2], scissorBox[3]);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLength);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        for (int i = 0; i < 3; ++i) {
            gl->glActiveTexture(GL_TEXTURE0 + i);
            gl->glBindTexture(GL_TEXTURE_2D, GLuint(textures[i]));
        }
        gl->glActiveTexture(GLenum(activeTexture));
        gl->glBindBuffer(GL_ARRAY_BUFFER, GLuint(arrayBuffer));
        gl->glBindVertexArray(GLuint(vertexArray));
        gl->glUseProgram(GLuint(program));
    }
};

} // namespace

Session::Renderer VideoNode::renderer(const QQuickWindow *window) {
    Session::Renderer renderer;
    if (!window || window->rendererInterface()->graphicsApi() != QSGRendererInterface::OpenGL)
        return renderer;
    renderer.openGl = true;

    QPlatformNativeInterface *native = QGuiApplication::platformNativeInterface();
    const EGLDisplay display = native ? native->nativeResourceForIntegration("egldisplay") : nullptr;
    if (!display)
        return renderer;
    if (!lists(eglQueryString(display, EGL_EXTENSIONS), "EGL_EXT_image_dma_buf_import"))
        return renderer;
    // The GPU the display draws on. On a machine with two, a frame decoded on
    // the other could not be drawn without a copy.
    const auto displayAttribute = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(eglGetProcAddress("eglQueryDisplayAttribEXT"));
    const auto deviceString = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
    EGLAttrib device = 0;
    if (lists(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS), "EGL_EXT_device_query") && displayAttribute && deviceString
        && displayAttribute(display, EGL_DEVICE_EXT, &device) && device) {
        const auto egl = reinterpret_cast<EGLDeviceEXT>(device);
        if (lists(deviceString(egl, EGL_EXTENSIONS), "EGL_EXT_device_drm_render_node"))
            renderer.renderNode = deviceString(egl, EGL_DRM_RENDER_NODE_FILE_EXT);
    }
    if (renderer.renderNode.isEmpty()) {
        const QStringList nodes = QDir("/dev/dri").entryList({"renderD*"}, QDir::System);
        if (nodes.size() == 1)
            renderer.renderNode = ("/dev/dri/" + nodes.first()).toUtf8();
    }
    renderer.dmaBuf = !renderer.renderNode.isEmpty();
    return renderer;
}

VideoNode::VideoNode(QQuickWindow *window) : m_window(window) {}

VideoNode::~VideoNode() {
    releaseResources();
}

// Qt Quick's context is current here, and in the destructor.
void VideoNode::releaseResources() {
    QOpenGLContext *context = QOpenGLContext::currentContext();
    if (context && m_program) {
        QOpenGLExtraFunctions *gl = context->extraFunctions();
        gl->glDeleteProgram(m_program);
        gl->glDeleteVertexArrays(1, &m_vertexArray);
        gl->glDeleteTextures(3, m_textures);
    }
    m_program = 0;
    m_layout = Nothing;
    m_changed = true;
    for (QSize &size : m_sizes)
        size = QSize();
}

QSGRenderNode::StateFlags VideoNode::changedStates() const {
    return DepthState | StencilState | ScissorState | ColorState | BlendState | CullState;
}

bool VideoNode::setUp(QOpenGLContext *context, QOpenGLExtraFunctions *gl) {
    if (m_program || m_unusable)
        return !m_unusable;
    m_unusable = true;
    // The shaders count their vertices and sample single-channel textures.
    if (context->format().majorVersion() < 3)
        return false;
    const char *version = context->isOpenGLES() ? "#version 300 es\nprecision highp float;\n"
                          : context->format().profile() == QSurfaceFormat::CoreProfile ? "#version 150 core\n"
                                                                                       : "#version 130\n";
    const GLuint program = gl->glCreateProgram();
    for (const auto &[type, source] : {std::pair<GLenum, const char *>(GL_VERTEX_SHADER, vertexShader),
                                       std::pair<GLenum, const char *>(GL_FRAGMENT_SHADER, fragmentShader)}) {
        const GLuint shader = gl->glCreateShader(type);
        const char *sources[2] = {version, source};
        gl->glShaderSource(shader, 2, sources, nullptr);
        gl->glCompileShader(shader);
        gl->glAttachShader(program, shader);
        gl->glDeleteShader(shader);
    }
    gl->glLinkProgram(program);
    GLint linked = GL_FALSE;
    gl->glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {0};
        gl->glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        qCWarning(lcSession) << "the video shaders did not build:" << log;
        gl->glDeleteProgram(program);
        return false;
    }

    static const char *const names[] = {"u_matrix", "u_rect", "u_opacity", "u_layout", "u_yuv", "u_offset"};
    for (int i = 0; i < 6; ++i)
        m_locations[i] = gl->glGetUniformLocation(program, names[i]);
    gl->glUseProgram(program);
    gl->glUniform1i(gl->glGetUniformLocation(program, "u_plane0"), 0);
    gl->glUniform1i(gl->glGetUniformLocation(program, "u_plane1"), 1);
    gl->glUniform1i(gl->glGetUniformLocation(program, "u_plane2"), 2);

    gl->glGenVertexArrays(1, &m_vertexArray);
    gl->glGenTextures(3, m_textures);
    for (const GLuint texture : m_textures) {
        gl->glBindTexture(GL_TEXTURE_2D, texture);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    m_modifiers = lists(eglQueryString(eglGetCurrentDisplay(), EGL_EXTENSIONS), "EGL_EXT_image_dma_buf_import_modifiers");
    m_program = program;
    m_unusable = false;
    return true;
}

// A VAAPI surface's DMA-BUFs become the textures: nothing is copied.
bool VideoNode::import(QOpenGLContext *context, QOpenGLExtraFunctions *gl, const VideoFrame &video) {
    static const EGLint fds[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE2_FD_EXT,
                                 EGL_DMA_BUF_PLANE3_FD_EXT};
    static const EGLint offsets[] = {EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                                     EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
    static const EGLint pitches[] = {EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                     EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
    static const EGLint modifiersLow[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                                          EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
    static const EGLint modifiersHigh[] = {EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                                           EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};

    const AppleHPFrame &frame = video.frame;
    const uint32_t format = frame.layers[0].format;
    Layout layout;
    if (frame.num_layers == 1 && (format == DRM_FORMAT_XYUV8888 || format == DRM_FORMAT_AYUV))
        layout = Packed;
    else if (frame.num_layers == 2 && format == DRM_FORMAT_R8 && frame.layers[1].format == DRM_FORMAT_GR88)
        layout = TwoPlanes;
    else if (frame.num_layers == 3 && format == DRM_FORMAT_R8 && frame.layers[1].format == DRM_FORMAT_R8
             && frame.layers[2].format == DRM_FORMAT_R8)
        layout = ThreePlanes;
    else
        return false;

    using Target = void (*)(GLenum, void *);
    const auto target = reinterpret_cast<Target>(context->getProcAddress("glEGLImageTargetTexture2DOES"));
    const EGLDisplay display = eglGetCurrentDisplay();
    if (!target || display == EGL_NO_DISPLAY)
        return false;

    EGLImage images[3] = {EGL_NO_IMAGE, EGL_NO_IMAGE, EGL_NO_IMAGE};
    bool imported = true;
    for (int i = 0; i < frame.num_layers && imported; ++i) {
        const AppleHPDRMLayer &layer = frame.layers[i];
        // The packed format is taken as four plain channels, so the shader
        // gets its bytes as they lie: V, U, Y, and one unused.
        QVarLengthArray<EGLAttrib, 48> attributes{EGL_WIDTH, layer.width, EGL_HEIGHT, layer.height, EGL_LINUX_DRM_FOURCC_EXT,
                                                  EGLAttrib(layout == Packed ? DRM_FORMAT_ABGR8888 : layer.format)};
        for (int p = 0; p < layer.num_planes && p < APPLEHP_MAX_DRM_PLANES; ++p) {
            const AppleHPDRMPlane &plane = layer.planes[p];
            attributes << fds[p] << plane.fd << offsets[p] << EGLAttrib(plane.offset) << pitches[p] << EGLAttrib(plane.pitch);
            if (m_modifiers && plane.modifier != DRM_FORMAT_MOD_INVALID)
                attributes << modifiersLow[p] << EGLAttrib(plane.modifier & 0xffffffff) << modifiersHigh[p]
                           << EGLAttrib(plane.modifier >> 32);
        }
        attributes << EGL_NONE;
        images[i] = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.constData());
        imported = images[i] != EGL_NO_IMAGE;
    }
    if (!imported)
        qCWarning(lcSession) << "a video frame's DMA-BUF was not imported, EGL error" << Qt::hex << eglGetError();

    while (gl->glGetError() != GL_NO_ERROR) {}
    for (int i = 0; i < frame.num_layers; ++i) {
        if (imported) {
            gl->glBindTexture(GL_TEXTURE_2D, m_textures[i]);
            target(GL_TEXTURE_2D, images[i]);
            const GLenum glError = gl->glGetError();
            if (glError != GL_NO_ERROR) {
                qCWarning(lcSession) << "a video frame's DMA-BUF could not bind to a texture, GL error" << Qt::hex << glError;
                imported = false;
            }
            m_sizes[i] = QSize();
        }
        // The texture keeps the buffer; the image that named it is done with.
        if (images[i] != EGL_NO_IMAGE)
            eglDestroyImage(display, images[i]);
    }
    if (!imported)
        return false;
    m_layout = layout;
    m_halfChroma = layout == TwoPlanes;
    return true;
}

// A frame decoded on the CPU: its three planes go into textures that stay,
// written in place while the size does.
void VideoNode::upload(QOpenGLExtraFunctions *gl, const VideoFrame &video) {
    const AppleHPFrame &frame = video.frame;
    m_halfChroma = frame.chroma_format == 420;
    gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (int i = 0; i < 3; ++i) {
        const QSize size = i && m_halfChroma ? QSize((frame.width + 1) / 2, (frame.height + 1) / 2)
                                             : QSize(frame.width, frame.height);
        gl->glBindTexture(GL_TEXTURE_2D, m_textures[i]);
        // A plane's rows may be longer than the picture is wide.
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, frame.strides[i]);
        if (size != m_sizes[i])
            gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, size.width(), size.height(), 0, GL_RED, GL_UNSIGNED_BYTE,
                             frame.planes[i]);
        else
            gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, size.width(), size.height(), GL_RED, GL_UNSIGNED_BYTE,
                                frame.planes[i]);
        m_sizes[i] = size;
    }
    m_layout = ThreePlanes;
}

void VideoNode::draw(QOpenGLExtraFunctions *gl, const RenderState *state) {
    const QMatrix4x4 transform = *state->projectionMatrix() * *matrix();
    const float opacity = float(inheritedOpacity());
    float yuv[9], offset[3];
    conversion(m_frame->frame.colorspace, m_frame->frame.full_range, yuv, offset);

    gl->glUseProgram(m_program);
    gl->glUniformMatrix4fv(m_locations[MatrixAt], 1, GL_FALSE, transform.constData());
    gl->glUniform4f(m_locations[RectAt], float(m_rect.x()), float(m_rect.y()), float(m_rect.width()), float(m_rect.height()));
    gl->glUniform1f(m_locations[OpacityAt], opacity);
    gl->glUniform1i(m_locations[LayoutAt], m_layout);
    gl->glUniformMatrix3fv(m_locations[YuvAt], 1, GL_FALSE, yuv);
    gl->glUniform3fv(m_locations[OffsetAt], 1, offset);
    // The layout's number is how many textures it has. Pixel for pixel when
    // the picture fits as it is; chroma at half the size is always smoothed.
    for (int i = 0; i < m_layout; ++i) {
        const GLint filter = m_smooth || (i && m_halfChroma) ? GL_LINEAR : GL_NEAREST;
        gl->glActiveTexture(GL_TEXTURE0 + i);
        gl->glBindTexture(GL_TEXTURE_2D, m_textures[i]);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    }

    // The scene is drawn back to front around this node, so depth plays no
    // part; the clip, when there is one, is the scissor or the stencil.
    set(gl, GL_DEPTH_TEST, false);
    set(gl, GL_CULL_FACE, false);
    gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    set(gl, GL_BLEND, opacity < 1);
    gl->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    set(gl, GL_SCISSOR_TEST, state->scissorEnabled());
    if (state->scissorEnabled()) {
        const QRect scissor = state->scissorRect();
        gl->glScissor(scissor.x(), scissor.y(), scissor.width(), scissor.height());
    }
    set(gl, GL_STENCIL_TEST, state->stencilEnabled());
    if (state->stencilEnabled()) {
        gl->glStencilFunc(GL_EQUAL, state->stencilValue(), 0xff);
        gl->glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    }
    gl->glBindVertexArray(m_vertexArray);
    gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void VideoNode::render(const RenderState *state) {
    QOpenGLContext *context = QOpenGLContext::currentContext();
    if (!context)
        return;
    QOpenGLExtraFunctions *gl = context->extraFunctions();
    QRhiCommandBuffer *commands = commandBuffer();
    if (commands)
        commands->beginExternal();
    else
        m_window->beginExternalCommands();
    {
        const SavedState saved(gl);
        if (m_changed && m_frame) {
            m_changed = false;
            const VideoFrame &video = *m_frame;
            int failure = VideoFrame::Feedback::Works;
            if (!setUp(context, gl))
                failure = VideoFrame::Feedback::Draw;
            else if (!video.frame.is_hw)
                upload(gl, video);
            else if (!import(context, gl, video))
                failure = VideoFrame::Feedback::Import;
            if (failure != VideoFrame::Feedback::Works) {
                // Nothing to show until the session, told here, decodes
                // another way: from the keyframe asked for.
                m_layout = Nothing;
                video.feedback->failure = failure;
                applehp_request_keyframe(video.feedback->handle);
            }
        }
        if (m_layout != Nothing)
            draw(gl, state);
    }
    if (commands)
        commands->endExternal();
    else
        m_window->endExternalCommands();
}
