#include "rdpsession.h"

#include <cmath>
#include <cstring>

#include <freerdp/channels/cliprdr.h>
#include <freerdp/channels/disp.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client/disp.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/input.h>
#include <winpr/input.h>
#include <winpr/synch.h>
#include <winpr/user.h>
#include <winpr/wlog.h>

#include "log.h"

namespace {

// FreeRDP's client context with the session that owns it behind it.
struct Context {
    rdpClientContext common;
    RdpSession *session;
};

RdpSession *sessionOf(rdpContext *context) {
    return reinterpret_cast<Context *>(context)->session;
}

RdpSession *sessionOf(freerdp *instance) {
    return sessionOf(instance->context);
}

char *copy(const QString &text) {
    return _strdup(text.toUtf8().constData());
}

// The scale Windows is told to draw at, in percent.
quint32 desktopScale(qreal scale) {
    return quint32(qBound(100, qRound(scale * 100), 500));
}

// The scale of its touch-friendly apps, which comes in three steps only.
quint32 deviceScale(qreal scale) {
    return scale >= 1.7 ? 180 : scale >= 1.3 ? 140 : 100;
}

// Physical size in millimeters for MS-RDPEDISP (10..10000 mm when
// DesktopScaleFactor is set), derived from logical pixels at 96 DPI.
quint32 physicalMm(int pixels, qreal scale) {
    const qreal logical = pixels / qMax<qreal>(scale, 1.0);
    return quint32(qBound(10, qRound(logical * 25.4 / 96.0), 10000));
}

// Whether the server's general capability set, as it came off the wire, names
// a Unix as its system: osMajorType, its first field, in little endian.
// FreeRDP keeps the set but takes the system from it only on a server.
bool saysUnix(rdpSettings *settings) {
    constexpr int generalSet = 1; // CAPSTYPE_GENERAL of MS-RDPBCGR
    const auto *sizes = static_cast<const UINT32 *>(freerdp_settings_get_pointer(settings, FreeRDP_ReceivedCapabilityDataSizes));
    const auto *general = static_cast<const BYTE *>(
        freerdp_settings_get_pointer_array(settings, FreeRDP_ReceivedCapabilityData, generalSet));
    return sizes && general && sizes[generalSet] >= 2 && (general[0] | general[1] << 8) == OSMAJORTYPE_UNIX;
}

} // namespace

RdpSession::RdpSession(QObject *parent) : Session(parent) {
    m_wake = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    // FreeRDP narrates every connection on stderr unless told otherwise.
    WLog_SetLogLevel(WLog_GetRoot(), WLOG_WARN);
}

RdpSession::~RdpSession() {
    shutdown();
    CloseHandle(m_wake);
}

void RdpSession::wake() {
    if (stopping()) {
        QMutexLocker lock(&m_contextMutex);
        if (m_context)
            freerdp_abort_connect_context(m_context);
    }
    SetEvent(m_wake);
}

quint32 RdpSession::scancodeFor(quint32 keycode) {
    if (keycode == 0 || keycode > 0xff)
        return 0;
    const DWORD virtualKey = GetVirtualKeyCodeFromKeycode(keycode, WINPR_KEYCODE_TYPE_XKB);
    return GetVirtualScanCodeFromVirtualKeyCode(virtualKey, WINPR_KBD_TYPE_IBM_ENHANCED);
}

QSize RdpSession::desktopSizeFor(const QSize &viewport, quint64 maxArea) {
    if (viewport.width() < 2 || viewport.height() < 2)
        return QSize(1280, 800);
    int width = qBound(200, viewport.width(), 8192) & ~1;
    int height = qBound(200, viewport.height(), 8192);
    if (maxArea > 0 && quint64(width) * quint64(height) > maxArea) {
        const double factor = std::sqrt(double(maxArea) / double(quint64(width) * quint64(height)));
        width = qBound(200, int(std::floor(width * factor)) & ~1, 8192);
        height = qBound(200, int(std::floor(height * factor)), 8192);
        if (quint64(width) * quint64(height) > maxArea)
            width = qBound(200, int(maxArea / quint64(height)) & ~1, 8192);
        if (quint64(width) * quint64(height) > maxArea)
            height = qBound(200, int(maxArea / quint64(width)), 8192);
    }
    return QSize(width, height);
}

QByteArray RdpSession::clipboardToRdp(const QString &text) {
    QString crlf = text;
    crlf.replace("\r\n", "\n").replace('\n', "\r\n");
    QByteArray data;
    data.reserve((crlf.size() + 1) * 2);
    for (const QChar c : std::as_const(crlf)) {
        data.append(char(c.unicode() & 0xff));
        data.append(char(c.unicode() >> 8));
    }
    data.append(2, '\0');
    return data;
}

QString RdpSession::clipboardFromRdp(const QByteArray &data) {
    QString text;
    text.reserve(data.size() / 2);
    for (qsizetype i = 0; i + 1 < data.size(); i += 2) {
        const char16_t unit = char16_t(uchar(data[i]) | uchar(data[i + 1]) << 8);
        if (unit == 0)
            break;
        text.append(QChar(unit));
    }
    return text.replace("\r\n", "\n");
}

bool RdpSession::authenticate(char **username, char **password, char **domain) {
    QString name = QString::fromUtf8(*username), secret;
    // Whatever was saved has been tried by the time FreeRDP asks.
    if (!askCredentials(true, &name, &secret)) {
        m_declined = true;
        return false;
    }
    m_asked = true;
    // "DOMAIN\user" names its domain itself.
    if (name.contains('\\')) {
        free(*domain);
        *domain = copy(name.section('\\', 0, 0));
        name = name.section('\\', 1);
    }
    free(*username);
    free(*password);
    *username = copy(name);
    *password = copy(secret);
    return true;
}

quint32 RdpSession::verifyCertificate(const char *host, const char *fingerprint, bool changed) {
    // 1 accepts the certificate and has FreeRDP remember it; 0 refuses.
    if (askCertificate(QString::fromUtf8(host), QString::fromUtf8(fingerprint), changed))
        return 1;
    m_declined = true;
    return 0;
}

bool RdpSession::postConnect(freerdp *instance) {
    // The byte order of QImage::Format_RGB32, so a frame needs no converting.
    if (!gdi_init(instance, PIXEL_FORMAT_BGRX32))
        return false;
    rdpUpdate *update = instance->context->update;
    update->BeginPaint = [](rdpContext *context) -> BOOL {
        HGDI_WND window = context->gdi->primary->hdc->hwnd;
        window->invalid->null = TRUE;
        window->ninvalid = 0;
        return TRUE;
    };
    update->EndPaint = [](rdpContext *context) -> BOOL { return sessionOf(context)->paint(context); };
    update->DesktopResize = [](rdpContext *context) -> BOOL { return sessionOf(context)->resizeDesktop(context); };
    return true;
}

bool RdpSession::paint(rdpContext *context) {
    rdpGdi *gdi = context->gdi;
    if (gdi->primary->hdc->hwnd->invalid->null)
        return true;
    publish(opaqueCopy(gdi->primary_buffer, gdi->width, gdi->height, gdi->stride));
    return true;
}

bool RdpSession::resizeDesktop(rdpContext *context) {
    rdpSettings *settings = context->settings;
    const UINT32 width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    const UINT32 height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
    qCInfo(lcSession).noquote() << target().logTag << "rdp desktop resized to" << width << "x" << height;
    return gdi_resize(context->gdi, width, height);
}

bool RdpSession::channelConnected(const char *name, void *channel) {
    if (strcmp(name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
        m_clipboard = static_cast<CliprdrClientContext *>(channel);
        m_clipboard->custom = this;
        m_clipboard->MonitorReady = [](CliprdrClientContext *clipboard, const CLIPRDR_MONITOR_READY *) -> UINT {
            return static_cast<RdpSession *>(clipboard->custom)->clipboardReady(clipboard);
        };
        // The server copied something: take its text, if it has any.
        m_clipboard->ServerFormatList = [](CliprdrClientContext *clipboard, const CLIPRDR_FORMAT_LIST *list) -> UINT {
            CLIPRDR_FORMAT_LIST_RESPONSE response = {};
            response.common.msgType = CB_FORMAT_LIST_RESPONSE;
            response.common.msgFlags = CB_RESPONSE_OK;
            if (const UINT error = clipboard->ClientFormatListResponse(clipboard, &response))
                return error;
            for (UINT32 i = 0; i < list->numFormats; ++i) {
                if (list->formats[i].formatId != CF_UNICODETEXT)
                    continue;
                CLIPRDR_FORMAT_DATA_REQUEST request = {};
                request.common.msgType = CB_FORMAT_DATA_REQUEST;
                request.requestedFormatId = CF_UNICODETEXT;
                return clipboard->ClientFormatDataRequest(clipboard, &request);
            }
            return CHANNEL_RC_OK;
        };
        m_clipboard->ServerFormatDataResponse = [](CliprdrClientContext *clipboard,
                                                   const CLIPRDR_FORMAT_DATA_RESPONSE *response) -> UINT {
            if (response->common.msgFlags & CB_RESPONSE_FAIL || !response->requestedFormatData)
                return CHANNEL_RC_OK;
            const QString text = clipboardFromRdp(QByteArray(reinterpret_cast<const char *>(response->requestedFormatData),
                                                             qsizetype(response->common.dataLen)));
            if (!text.isEmpty())
                static_cast<RdpSession *>(clipboard->custom)->remoteClipboard(text);
            return CHANNEL_RC_OK;
        };
        m_clipboard->ServerFormatDataRequest = [](CliprdrClientContext *clipboard,
                                                  const CLIPRDR_FORMAT_DATA_REQUEST *request) -> UINT {
            return static_cast<RdpSession *>(clipboard->custom)->clipboardRequested(clipboard, request->requestedFormatId);
        };
        return true;
    }
    if (strcmp(name, DISP_DVC_CHANNEL_NAME) != 0)
        return false;
    m_display = static_cast<DispClientContext *>(channel);
    m_display->custom = this;
    // The server says when it is ready to be asked for another size.
    m_display->DisplayControlCaps = [](DispClientContext *display, UINT32, UINT32 maxAreaFactorA, UINT32 maxAreaFactorB) -> UINT {
        static_cast<RdpSession *>(display->custom)->displayControlReady(maxAreaFactorA, maxAreaFactorB);
        return CHANNEL_RC_OK;
    };
    return true;
}

bool RdpSession::channelDisconnected(const char *name) {
    if (strcmp(name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
        QMutexLocker lock(&m_clipboardMutex);
        m_clipboard = nullptr;
        m_clipboardReady = false;
        return true;
    }
    if (strcmp(name, DISP_DVC_CHANNEL_NAME) != 0)
        return false;
    qCInfo(lcSession).noquote() << target().logTag << "rdp display control channel closed";
    m_display = nullptr;
    m_displayReady = false;
    m_maxArea = 0;
    m_sent = {};
    m_sentScale = 0;
    return true;
}

void RdpSession::displayControlReady(quint32 maxAreaFactorA, quint32 maxAreaFactorB) {
    m_maxArea = quint64(maxAreaFactorA) * quint64(maxAreaFactorB);
    qCInfo(lcSession).noquote() << target().logTag << "rdp display control ready, max area" << m_maxArea;
    m_displayReady = true;
    wake();
}

quint32 RdpSession::clipboardReady(CliprdrClientContext *clipboard) {
    CLIPRDR_GENERAL_CAPABILITY_SET general = {};
    general.capabilitySetType = CB_CAPSTYPE_GENERAL;
    general.capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN;
    general.version = CB_CAPS_VERSION_2;
    general.generalFlags = CB_USE_LONG_FORMAT_NAMES;
    CLIPRDR_CAPABILITIES capabilities = {};
    capabilities.common.msgType = CB_CLIP_CAPS;
    capabilities.cCapabilitiesSets = 1;
    capabilities.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET *>(&general);
    if (const UINT error = clipboard->ClientCapabilities(clipboard, &capabilities))
        return error;
    // The server waits to hear what this side has before it says what it has.
    QMutexLocker lock(&m_clipboardMutex);
    m_clipboardReady = true;
    return offerClipboard(clipboard);
}

quint32 RdpSession::offerClipboard(CliprdrClientContext *clipboard) {
    CLIPRDR_FORMAT text = {CF_UNICODETEXT, nullptr};
    CLIPRDR_FORMAT_LIST list = {};
    list.common.msgType = CB_FORMAT_LIST;
    list.numFormats = m_clipboardText.isEmpty() ? 0 : 1;
    list.formats = &text;
    return clipboard->ClientFormatList(clipboard, &list);
}

quint32 RdpSession::clipboardRequested(CliprdrClientContext *clipboard, quint32 format) {
    QByteArray data;
    if (format == CF_UNICODETEXT) {
        QMutexLocker lock(&m_clipboardMutex);
        if (!m_clipboardText.isEmpty())
            data = clipboardToRdp(m_clipboardText);
    }
    CLIPRDR_FORMAT_DATA_RESPONSE response = {};
    response.common.msgType = CB_FORMAT_DATA_RESPONSE;
    response.common.msgFlags = data.isEmpty() ? CB_RESPONSE_FAIL : CB_RESPONSE_OK;
    response.common.dataLen = UINT32(data.size());
    response.requestedFormatData = reinterpret_cast<const BYTE *>(data.constData());
    return clipboard->ClientFormatDataResponse(clipboard, &response);
}

void RdpSession::applyViewport(rdpContext *context) {
    if (!m_display || !m_displayReady || m_wanted.isEmpty())
        return;
    const QSize size = desktopSizeFor(m_wanted, m_maxArea);
    const quint32 scale = desktopScale(m_wantedScale);
    const QSize current(int(freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopWidth)),
                        int(freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopHeight)));
    const quint32 currentScale = freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopScaleFactor);
    if ((size == m_sent && scale == m_sentScale) || (m_sent.isEmpty() && size == current && scale == currentScale))
        return;
    DISPLAY_CONTROL_MONITOR_LAYOUT layout = {};
    layout.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
    layout.Width = UINT32(size.width());
    layout.Height = UINT32(size.height());
    layout.PhysicalWidth = physicalMm(size.width(), m_wantedScale);
    layout.PhysicalHeight = physicalMm(size.height(), m_wantedScale);
    layout.Orientation = ORIENTATION_LANDSCAPE;
    layout.DesktopScaleFactor = scale;
    layout.DeviceScaleFactor = deviceScale(m_wantedScale);
    const UINT result = m_display->SendMonitorLayout(m_display, 1, &layout);
    qCInfo(lcSession).noquote() << target().logTag << "rdp monitor layout" << size << "scale" << scale << "result" << result;
    if (result == CHANNEL_RC_OK) {
        m_sent = size;
        m_sentScale = scale;
    }
}

void RdpSession::send(rdpContext *context, const Input &input) {
    rdpInput *to = context->input;
    const QSize desktop(int(freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopWidth)),
                        int(freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopHeight)));
    const UINT16 x = UINT16(qBound(0, input.position.x(), desktop.width() - 1));
    const UINT16 y = UINT16(qBound(0, input.position.y(), desktop.height() - 1));

    switch (input.type) {
    case Input::Pointer: {
        static const struct {
            Qt::MouseButton button;
            UINT16 flag;
        } buttons[] = {{Qt::LeftButton, PTR_FLAGS_BUTTON1}, {Qt::RightButton, PTR_FLAGS_BUTTON2}, {Qt::MiddleButton, PTR_FLAGS_BUTTON3}};
        const Qt::MouseButtons changed = input.buttons ^ m_buttons;
        bool sent = false;
        for (const auto &entry : buttons) {
            if (!(changed & entry.button))
                continue;
            freerdp_input_send_mouse_event(to, entry.flag | (input.buttons & entry.button ? PTR_FLAGS_DOWN : 0), x, y);
            sent = true;
        }
        if (!sent)
            freerdp_input_send_mouse_event(to, PTR_FLAGS_MOVE, x, y);
        m_buttons = input.buttons;
        break;
    }
    case Input::Wheel: {
        // RDP takes a rotation of up to 255 at a time, in a nine-bit two's
        // complement number. Its horizontal wheel turns the other way to Qt's.
        auto rotate = [&](int amount, UINT16 wheel) {
            while (amount != 0) {
                const int step = qBound(-255, amount, 255);
                amount -= step;
                const UINT16 rotation = step < 0 ? UINT16(PTR_FLAGS_WHEEL_NEGATIVE | ((0x100 + step) & 0xff)) : UINT16(step);
                freerdp_input_send_mouse_event(to, wheel | rotation, x, y);
            }
        };
        rotate(input.delta.y(), PTR_FLAGS_WHEEL);
        rotate(-input.delta.x(), PTR_FLAGS_HWHEEL);
        break;
    }
    case Input::Key:
        if (const quint32 scancode = scancodeFor(input.keycode))
            freerdp_input_send_keyboard_event_ex(to, input.down, FALSE, scancode);
        break;
    case Input::Viewport:
        m_wanted = input.viewport;
        m_wantedScale = input.scale;
        break;
    case Input::Clipboard: {
        QMutexLocker lock(&m_clipboardMutex);
        m_clipboardText = input.text;
        // Before the channel is ready, the offer goes with its greeting.
        if (m_clipboard && m_clipboardReady)
            offerClipboard(m_clipboard);
        break;
    }
    case Input::Drag:
        break;
    }
}

void RdpSession::run() {
    RDP_CLIENT_ENTRY_POINTS entry = {};
    entry.Size = sizeof(entry);
    entry.Version = RDP_CLIENT_INTERFACE_VERSION;
    entry.ContextSize = sizeof(Context);
    rdpContext *context = freerdp_client_context_new(&entry);
    if (!context) {
        fail(tr("FreeRDP could not be started."));
        return;
    }
    reinterpret_cast<Context *>(context)->session = this;
    freerdp *instance = context->instance;
    rdpSettings *settings = context->settings;

    const QSize desktop = desktopSizeFor(target().viewport);
    freerdp_settings_set_string(settings, FreeRDP_ServerHostname, target().host.toUtf8().constData());
    freerdp_settings_set_uint32(settings, FreeRDP_ServerPort, UINT32(target().port));
    // "DOMAIN\user" names its domain itself.
    QString username = target().username, domain = target().domain;
    if (username.contains('\\')) {
        domain = username.section('\\', 0, 0);
        username = username.section('\\', 1);
    }
    if (!username.isEmpty())
        freerdp_settings_set_string(settings, FreeRDP_Username, username.toUtf8().constData());
    if (!domain.isEmpty())
        freerdp_settings_set_string(settings, FreeRDP_Domain, domain.toUtf8().constData());
    if (!target().password.isEmpty())
        freerdp_settings_set_string(settings, FreeRDP_Password, target().password.toUtf8().constData());
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, UINT32(desktop.width()));
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, UINT32(desktop.height()));
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopPhysicalWidth, physicalMm(desktop.width(), target().scale));
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopPhysicalHeight, physicalMm(desktop.height(), target().scale));
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopScaleFactor, desktopScale(target().scale));
    freerdp_settings_set_uint32(settings, FreeRDP_DeviceScaleFactor, deviceScale(target().scale));
    freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);
    // The graphics pipeline with H.264 where the server has it, the desktop
    // resized to the window, and sound.
    freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_SupportDisplayControl, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_DynamicResolutionUpdate, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_AudioPlayback, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_RedirectClipboard, TRUE);
    freerdp_set_connection_type(settings, CONNECTION_TYPE_AUTODETECT);
    m_wanted = target().viewport;
    m_wantedScale = target().scale;

    instance->LoadChannels = freerdp_client_load_channels;
    instance->PreConnect = [](freerdp *instance) -> BOOL {
        // The typed PubSub_SubscribeChannel* wrappers are inlined from the headers:
        // built with FreeRDP 3.35 they need a symbol that 3.33 does not export, and
        // the package would not start there. Both export PubSub_Subscribe.
        const pEventHandler connected = [](void *context, const wEventArgs *args) {
            const auto *event = reinterpret_cast<const ChannelConnectedEventArgs *>(args);
            if (!sessionOf(static_cast<rdpContext *>(context))->channelConnected(event->name, event->pInterface))
                freerdp_client_OnChannelConnectedEventHandler(context, event);
        };
        const pEventHandler disconnected = [](void *context, const wEventArgs *args) {
            const auto *event = reinterpret_cast<const ChannelDisconnectedEventArgs *>(args);
            if (!sessionOf(static_cast<rdpContext *>(context))->channelDisconnected(event->name))
                freerdp_client_OnChannelDisconnectedEventHandler(context, event);
        };
        if (PubSub_Subscribe(instance->context->pubSub, "ChannelConnected", connected) < 0
            || PubSub_Subscribe(instance->context->pubSub, "ChannelDisconnected", disconnected) < 0)
            return FALSE;
        return TRUE;
    };
    instance->PostConnect = [](freerdp *instance) -> BOOL { return sessionOf(instance)->postConnect(instance); };
    instance->PostDisconnect = [](freerdp *instance) { gdi_free(instance); };
    instance->AuthenticateEx = [](freerdp *instance, char **username, char **password, char **domain, rdp_auth_reason) -> BOOL {
        return sessionOf(instance)->authenticate(username, password, domain);
    };
    instance->VerifyCertificateEx = [](freerdp *instance, const char *host, UINT16, const char *, const char *, const char *,
                                       const char *fingerprint, DWORD) -> DWORD {
        return sessionOf(instance)->verifyCertificate(host, fingerprint, false);
    };
    instance->VerifyChangedCertificateEx = [](freerdp *instance, const char *host, UINT16, const char *, const char *,
                                              const char *, const char *fingerprint, const char *, const char *, const char *,
                                              DWORD) -> DWORD { return sessionOf(instance)->verifyCertificate(host, fingerprint, true); };

    {
        QMutexLocker lock(&m_contextMutex);
        m_context = context;
    }
    if (!stopping() && freerdp_connect(instance)) {
        m_remoteRunsLinux = saysUnix(settings);
        connected();
        HANDLE handles[MAXIMUM_WAIT_OBJECTS];
        handles[0] = m_wake;
        while (!stopping() && !freerdp_shall_disconnect_context(context)) {
            const DWORD count = freerdp_get_event_handles(context, &handles[1], MAXIMUM_WAIT_OBJECTS - 1);
            if (count == 0) {
                fail(tr("The connection was lost."));
                break;
            }
            WaitForMultipleObjects(count + 1, handles, FALSE, INFINITE);
            ResetEvent(m_wake);
            const QList<Input> inputs = takeInputs();
            for (const Input &input : inputs)
                send(context, input);
            applyViewport(context);
            if (!freerdp_check_event_handles(context)) {
                const UINT32 code = freerdp_get_last_error(context);
                if (code != FREERDP_ERROR_SUCCESS)
                    fail(QString::fromUtf8(freerdp_get_last_error_string(code)));
                else if (!freerdp_shall_disconnect_context(context))
                    fail(tr("The connection was lost."));
                break;
            }
        }
        if (!stopping()) {
            const UINT32 code = freerdp_get_last_error(context);
            const UINT32 info = freerdp_error_info(instance);
            qCInfo(lcSession).noquote() << target().logTag << "rdp disconnected, last error"
                                        << freerdp_get_last_error_string(code) << "server error info"
                                        << freerdp_get_error_info_string(info);
        }
        freerdp_disconnect(instance);
    } else if (!stopping() && !m_declined) {
        const UINT32 code = freerdp_get_last_error(context);
        const bool refused = code == FREERDP_ERROR_AUTHENTICATION_FAILED || code == FREERDP_ERROR_CONNECT_LOGON_FAILURE
                             || code == FREERDP_ERROR_CONNECT_WRONG_PASSWORD;
        if (refused)
            fail(tr("The server turned the name or password down."), true);
        else if (code != FREERDP_ERROR_SUCCESS)
            fail(QString::fromUtf8(freerdp_get_last_error_string(code)));
        else
            fail(tr("Nothing answers at %1, port %2.").arg(target().host).arg(target().port));
    }

    {
        QMutexLocker lock(&m_contextMutex);
        m_context = nullptr;
    }
    m_display = nullptr;
    m_clipboard = nullptr;
    freerdp_client_context_free(context);
}
