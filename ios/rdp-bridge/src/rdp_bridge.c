#include "rdp_bridge.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <freerdp/addin.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/rdpei.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/rdpei.h>
#include <freerdp/client/rdpsnd.h>
#include <freerdp/error.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/input.h>
#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/wlog.h>

typedef enum {
    INPUT_POINTER = 0,
    INPUT_WHEEL = 1,
    INPUT_KEY = 2,
    INPUT_VIEWPORT = 3,
    INPUT_CLIPBOARD = 4,
    INPUT_TOUCH = 5,
} InputKind;

/* The RDPEI channel sends at most one touch frame per this many milliseconds. */
#define TOUCH_FRAME_MS 20

typedef struct InputItem {
    InputKind kind;
    int32_t x;
    int32_t y;
    int32_t buttons;
    int32_t delta_x;
    int32_t delta_y;
    uint32_t scancode;
    int32_t down;
    int32_t touch_id;
    int32_t touch_phase;
    int32_t width;
    int32_t height;
    float scale;
    char *text;
    size_t text_len;
    struct InputItem *next;
} InputItem;

typedef struct RdpBridgeSession {
    uint64_t handle;
    struct RdpBridgeSession *next_active;

    RdpCallbacks callbacks;

    char *host;
    uint16_t port;
    char *username;
    char *domain;
    char *password;
    int32_t init_width;
    int32_t init_height;
    float init_scale;
    bool enable_audio;

    pthread_t thread;
    bool thread_started;

    HANDLE wake_event;
    atomic_bool stopping;

    pthread_mutex_t state_mutex;
    rdpContext *context;
    InputItem *queue_head;
    InputItem *queue_tail;

    /* Shared between worker thread and drdynvc/disp channel thread */
    pthread_mutex_t display_mutex;
    DispClientContext *display;
    bool display_ready;
    uint64_t max_area;
    int32_t sent_width;
    int32_t sent_height;
    uint32_t sent_scale;

    /* Worker-thread only state */
    int32_t current_buttons;
    int32_t wanted_width;
    int32_t wanted_height;
    float wanted_scale;
    bool cert_rejected;
    bool auth_failed;
    RdpeiClientContext *rdpei;
    struct {
        bool active;
        int32_t x;
        int32_t y;
    } touches[RDP_TOUCH_MAX_CONTACTS];
    int32_t touch_count;
    UINT64 touch_tick;

    /* Written by the worker thread, read by rdp_touch_supported */
    atomic_bool touch_supported;

    /* Shared between worker thread and cliprdr channel thread */
    pthread_mutex_t clipboard_mutex;
    CliprdrClientContext *clipboard;
    bool clipboard_ready;
    char *clipboard_text;
    size_t clipboard_text_len;
} RdpBridgeSession;

typedef struct {
    rdpClientContext common;
    RdpBridgeSession *session;
} BridgeRdpContext;

typedef struct {
    rdpsndDevicePlugin device;
    RdpBridgeSession *session;
} JemminaRdpsndDevice;

static pthread_mutex_t g_table_mutex = PTHREAD_MUTEX_INITIALIZER;
static RdpBridgeSession *g_active_sessions = NULL;
static uint64_t g_next_handle = 1;

static RdpBridgeSession *session_of(rdpContext *ctx) {
    if (!ctx) return NULL;
    return ((BridgeRdpContext *)ctx)->session;
}

static RdpBridgeSession *session_of_instance(freerdp *instance) {
    if (!instance || !instance->context) return NULL;
    return session_of(instance->context);
}

static void free_secret(char *s) {
    if (!s) return;
    volatile unsigned char *p = (volatile unsigned char *)s;
    size_t n = strlen(s);
    while (n--) {
        *p++ = 0;
    }
    free(s);
}

static void write_err(char *buf, int32_t len, const char *msg) {
    if (!buf || len <= 0) return;
    snprintf(buf, (size_t)len, "%s", msg ? msg : "");
}

static char *dup_cstr(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, s, n + 1);
    return out;
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint32_t desktop_scale_for(float scale) {
    int32_t pct = (int32_t)lroundf(scale * 100.0f);
    return (uint32_t)clamp_i32(pct, 100, 500);
}

static uint32_t device_scale_for(float scale) {
    if (scale >= 1.7f) return 180;
    if (scale >= 1.3f) return 140;
    return 100;
}

static uint32_t physical_mm_for(int32_t pixels, float scale) {
    float eff_scale = scale >= 1.0f ? scale : 1.0f;
    double logical = (double)pixels / (double)eff_scale;
    int32_t mm = (int32_t)llround(logical * 25.4 / 96.0);
    return (uint32_t)clamp_i32(mm, 10, 10000);
}

static void desktop_size_for(
    int32_t in_w,
    int32_t in_h,
    uint64_t max_area,
    int32_t *out_w,
    int32_t *out_h
) {
    if (in_w < 2 || in_h < 2) {
        *out_w = 1280;
        *out_h = 800;
        return;
    }
    int32_t w = clamp_i32(in_w, 200, 8192) & ~1;
    int32_t h = clamp_i32(in_h, 200, 8192);
    if (max_area > 0 && (uint64_t)w * (uint64_t)h > max_area) {
        double factor = sqrt((double)max_area / (double)((uint64_t)w * (uint64_t)h));
        w = clamp_i32(((int32_t)floor((double)w * factor)) & ~1, 200, 8192);
        h = clamp_i32((int32_t)floor((double)h * factor), 200, 8192);
        if ((uint64_t)w * (uint64_t)h > max_area) {
            w = clamp_i32(((int32_t)(max_area / (uint64_t)h)) & ~1, 200, 8192);
        }
        if ((uint64_t)w * (uint64_t)h > max_area) {
            h = clamp_i32((int32_t)(max_area / (uint64_t)w), 200, 8192);
        }
    }
    *out_w = w;
    *out_h = h;
}

/* UTF-8 -> UTF-16LE with CRLF line endings and NUL terminator. Caller frees returned buffer. */
static uint8_t *utf8_to_rdp_utf16le(const char *utf8, size_t len, size_t *out_bytes) {
    *out_bytes = 0;
    if (!utf8 || len == 0) return NULL;

    /* Worst case: every byte becomes "\r\n" (2 UTF-16 code units = 4 bytes) + 2 bytes NUL. */
    size_t cap = (len * 2 + 1) * 2;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return NULL;

    size_t pos = 0;
    size_t i = 0;
    while (i < len) {
        uint32_t cp = 0;
        unsigned char c = (unsigned char)utf8[i];
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len &&
                   ((unsigned char)utf8[i + 1] & 0xC0) == 0x80) {
            cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(utf8[i + 1] & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len &&
                   ((unsigned char)utf8[i + 1] & 0xC0) == 0x80 &&
                   ((unsigned char)utf8[i + 2] & 0xC0) == 0x80) {
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(utf8[i + 1] & 0x3F) << 6) |
                 (uint32_t)(utf8[i + 2] & 0x3F);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len &&
                   ((unsigned char)utf8[i + 1] & 0xC0) == 0x80 &&
                   ((unsigned char)utf8[i + 2] & 0xC0) == 0x80 &&
                   ((unsigned char)utf8[i + 3] & 0xC0) == 0x80) {
            cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(utf8[i + 1] & 0x3F) << 12) |
                 ((uint32_t)(utf8[i + 2] & 0x3F) << 6) | (uint32_t)(utf8[i + 3] & 0x3F);
            i += 4;
        } else {
            cp = 0xFFFD;
            i += 1;
        }
        if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }

        if (cp == '\r') {
            if (i < len && utf8[i] == '\n') {
                i += 1;
            }
            buf[pos++] = '\r';
            buf[pos++] = 0;
            buf[pos++] = '\n';
            buf[pos++] = 0;
            continue;
        }
        if (cp == '\n') {
            buf[pos++] = '\r';
            buf[pos++] = 0;
            buf[pos++] = '\n';
            buf[pos++] = 0;
            continue;
        }

        if (cp <= 0xFFFF) {
            buf[pos++] = (uint8_t)(cp & 0xFF);
            buf[pos++] = (uint8_t)((cp >> 8) & 0xFF);
        } else if (cp <= 0x10FFFF) {
            uint32_t v = cp - 0x10000;
            uint16_t hi = (uint16_t)(0xD800 + (v >> 10));
            uint16_t lo = (uint16_t)(0xDC00 + (v & 0x3FF));
            buf[pos++] = (uint8_t)(hi & 0xFF);
            buf[pos++] = (uint8_t)((hi >> 8) & 0xFF);
            buf[pos++] = (uint8_t)(lo & 0xFF);
            buf[pos++] = (uint8_t)((lo >> 8) & 0xFF);
        }
    }

    buf[pos++] = 0;
    buf[pos++] = 0;
    *out_bytes = pos;
    return buf;
}

/* UTF-16LE (NUL-terminated or length-bounded) -> UTF-8 with CRLF normalized to LF. */
static char *rdp_utf16le_to_utf8(const uint8_t *data, size_t byte_len, size_t *out_len) {
    *out_len = 0;
    if (!data || byte_len < 2) return NULL;

    size_t units = byte_len / 2;
    /* Worst case: 3 UTF-8 bytes per UTF-16 code unit + NUL */
    size_t cap = units * 3 + 1;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;

    size_t pos = 0;
    size_t i = 0;
    while (i < units) {
        uint16_t u1 = (uint16_t)data[i * 2] | ((uint16_t)data[i * 2 + 1] << 8);
        i += 1;
        if (u1 == 0) break;

        uint32_t cp = u1;
        if (u1 >= 0xD800 && u1 <= 0xDBFF && i < units) {
            uint16_t u2 = (uint16_t)data[i * 2] | ((uint16_t)data[i * 2 + 1] << 8);
            if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                cp = 0x10000 + (((uint32_t)(u1 - 0xD800) << 10) | (uint32_t)(u2 - 0xDC00));
                i += 1;
            }
        }

        if (cp == '\r') {
            if (i < units) {
                uint16_t next = (uint16_t)data[i * 2] | ((uint16_t)data[i * 2 + 1] << 8);
                if (next == '\n') {
                    continue;
                }
            }
        }

        if (cp < 0x80) {
            out[pos++] = (char)cp;
        } else if (cp < 0x800) {
            out[pos++] = (char)(0xC0 | (cp >> 6));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[pos++] = (char)(0xE0 | (cp >> 12));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[pos++] = (char)(0xF0 | (cp >> 18));
            out[pos++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    }

    out[pos] = '\0';
    *out_len = pos;
    return out;
}

/* Custom rdpsnd static device plugin routing PCM directly into RdpCallbacks */

static BOOL jemmina_rdpsnd_format_supported(rdpsndDevicePlugin *device, const AUDIO_FORMAT *format) {
    (void)device;
    if (!format) return FALSE;
    return format->wFormatTag == WAVE_FORMAT_PCM &&
           format->wBitsPerSample == 16 &&
           (format->nChannels == 1 || format->nChannels == 2) &&
           format->nSamplesPerSec >= 8000 &&
           format->nSamplesPerSec <= 96000;
}

static BOOL jemmina_rdpsnd_open(rdpsndDevicePlugin *device, const AUDIO_FORMAT *format, UINT32 latency) {
    (void)latency;
    JemminaRdpsndDevice *dev = (JemminaRdpsndDevice *)device;
    if (!dev || !dev->session || !format) return FALSE;
    RdpBridgeSession *s = dev->session;
    if (!atomic_load(&s->stopping) && s->callbacks.on_audio_format) {
        s->callbacks.on_audio_format(
            s->callbacks.userdata,
            (int32_t)format->nSamplesPerSec,
            (int32_t)format->nChannels,
            (int32_t)format->wBitsPerSample
        );
    }
    return TRUE;
}

static UINT jemmina_rdpsnd_play(rdpsndDevicePlugin *device, const BYTE *data, size_t size) {
    JemminaRdpsndDevice *dev = (JemminaRdpsndDevice *)device;
    if (!dev || !dev->session || !data || size == 0 || size > (size_t)INT32_MAX) return 0;
    RdpBridgeSession *s = dev->session;
    if (!atomic_load(&s->stopping) && s->callbacks.on_audio_pcm) {
        s->callbacks.on_audio_pcm(s->callbacks.userdata, (const uint8_t *)data, (int32_t)size);
    }
    return 10;
}

static UINT32 jemmina_rdpsnd_get_volume(rdpsndDevicePlugin *device) {
    (void)device;
    return 0xFFFFFFFFu;
}

static BOOL jemmina_rdpsnd_set_volume(rdpsndDevicePlugin *device, UINT32 value) {
    (void)device;
    (void)value;
    return TRUE;
}

static void jemmina_rdpsnd_close(rdpsndDevicePlugin *device) {
    (void)device;
}

static void jemmina_rdpsnd_free(rdpsndDevicePlugin *device) {
    free(device);
}

static UINT VCAPITYPE jemmina_rdpsnd_subsystem_entry(PFREERDP_RDPSND_DEVICE_ENTRY_POINTS pEntryPoints) {
    if (!pEntryPoints || !pEntryPoints->rdpsnd || !pEntryPoints->pRegisterRdpsndDevice) {
        return ERROR_INVALID_PARAMETER;
    }
    rdpContext *ctx = freerdp_rdpsnd_get_context(pEntryPoints->rdpsnd);
    RdpBridgeSession *s = session_of(ctx);
    if (!s) {
        return ERROR_INTERNAL_ERROR;
    }
    JemminaRdpsndDevice *dev = (JemminaRdpsndDevice *)calloc(1, sizeof(JemminaRdpsndDevice));
    if (!dev) {
        return CHANNEL_RC_NO_MEMORY;
    }
    dev->session = s;
    dev->device.FormatSupported = jemmina_rdpsnd_format_supported;
    dev->device.Open = jemmina_rdpsnd_open;
    dev->device.Play = jemmina_rdpsnd_play;
    dev->device.GetVolume = jemmina_rdpsnd_get_volume;
    dev->device.SetVolume = jemmina_rdpsnd_set_volume;
    dev->device.Close = jemmina_rdpsnd_close;
    dev->device.Free = jemmina_rdpsnd_free;
    pEntryPoints->pRegisterRdpsndDevice(pEntryPoints->rdpsnd, &dev->device);
    return CHANNEL_RC_OK;
}

static PVIRTUALCHANNELENTRY jemmina_load_static_addin_entry(
    LPCSTR pszName,
    LPCSTR pszSubsystem,
    LPCSTR pszType,
    DWORD dwFlags
) {
    if (pszName && strcmp(pszName, RDPSND_CHANNEL_NAME) == 0 &&
        pszSubsystem && strcmp(pszSubsystem, "fake") == 0) {
        return (PVIRTUALCHANNELENTRY)(void *)jemmina_rdpsnd_subsystem_entry;
    }
    return freerdp_channels_load_static_addin_entry(pszName, pszSubsystem, pszType, dwFlags);
}

/* Clipboard channel callbacks (cliprdr thread) */

static UINT offer_clipboard_locked(RdpBridgeSession *s, CliprdrClientContext *clipboard) {
    CLIPRDR_FORMAT fmt = { CF_UNICODETEXT, NULL };
    CLIPRDR_FORMAT_LIST list;
    memset(&list, 0, sizeof(list));
    list.common.msgType = CB_FORMAT_LIST;
    list.numFormats = (s->clipboard_text && s->clipboard_text_len > 0) ? 1 : 0;
    list.formats = &fmt;
    return clipboard->ClientFormatList(clipboard, &list);
}

static UINT cb_cliprdr_monitor_ready(CliprdrClientContext *clipboard, const CLIPRDR_MONITOR_READY *ready) {
    (void)ready;
    RdpBridgeSession *s = (RdpBridgeSession *)clipboard->custom;
    if (!s) return CHANNEL_RC_OK;

    CLIPRDR_GENERAL_CAPABILITY_SET general;
    memset(&general, 0, sizeof(general));
    general.capabilitySetType = CB_CAPSTYPE_GENERAL;
    general.capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN;
    general.version = CB_CAPS_VERSION_2;
    general.generalFlags = CB_USE_LONG_FORMAT_NAMES;

    CLIPRDR_CAPABILITIES caps;
    memset(&caps, 0, sizeof(caps));
    caps.common.msgType = CB_CLIP_CAPS;
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = (CLIPRDR_CAPABILITY_SET *)&general;
    UINT err = clipboard->ClientCapabilities(clipboard, &caps);
    if (err != CHANNEL_RC_OK) return err;

    pthread_mutex_lock(&s->clipboard_mutex);
    s->clipboard_ready = true;
    UINT res = offer_clipboard_locked(s, clipboard);
    pthread_mutex_unlock(&s->clipboard_mutex);
    return res;
}

static UINT cb_cliprdr_server_format_list(CliprdrClientContext *clipboard, const CLIPRDR_FORMAT_LIST *list) {
    CLIPRDR_FORMAT_LIST_RESPONSE resp;
    memset(&resp, 0, sizeof(resp));
    resp.common.msgType = CB_FORMAT_LIST_RESPONSE;
    resp.common.msgFlags = CB_RESPONSE_OK;
    UINT err = clipboard->ClientFormatListResponse(clipboard, &resp);
    if (err != CHANNEL_RC_OK) return err;

    for (UINT32 i = 0; i < list->numFormats; ++i) {
        if (list->formats[i].formatId != CF_UNICODETEXT) continue;
        CLIPRDR_FORMAT_DATA_REQUEST req;
        memset(&req, 0, sizeof(req));
        req.common.msgType = CB_FORMAT_DATA_REQUEST;
        req.requestedFormatId = CF_UNICODETEXT;
        return clipboard->ClientFormatDataRequest(clipboard, &req);
    }
    return CHANNEL_RC_OK;
}

static UINT cb_cliprdr_server_format_data_response(
    CliprdrClientContext *clipboard,
    const CLIPRDR_FORMAT_DATA_RESPONSE *response
) {
    RdpBridgeSession *s = (RdpBridgeSession *)clipboard->custom;
    if (!s || atomic_load(&s->stopping)) return CHANNEL_RC_OK;
    if ((response->common.msgFlags & CB_RESPONSE_FAIL) || !response->requestedFormatData) {
        return CHANNEL_RC_OK;
    }
    size_t utf8_len = 0;
    char *utf8 = rdp_utf16le_to_utf8(response->requestedFormatData, response->common.dataLen, &utf8_len);
    if (utf8 && utf8_len > 0 && s->callbacks.on_clipboard_text && !atomic_load(&s->stopping)) {
        s->callbacks.on_clipboard_text(s->callbacks.userdata, utf8, (int32_t)utf8_len);
    }
    free(utf8);
    return CHANNEL_RC_OK;
}

static UINT cb_cliprdr_server_format_data_request(
    CliprdrClientContext *clipboard,
    const CLIPRDR_FORMAT_DATA_REQUEST *request
) {
    RdpBridgeSession *s = (RdpBridgeSession *)clipboard->custom;
    uint8_t *utf16 = NULL;
    size_t utf16_bytes = 0;

    if (s && request->requestedFormatId == CF_UNICODETEXT) {
        pthread_mutex_lock(&s->clipboard_mutex);
        if (s->clipboard_text && s->clipboard_text_len > 0) {
            utf16 = utf8_to_rdp_utf16le(s->clipboard_text, s->clipboard_text_len, &utf16_bytes);
        }
        pthread_mutex_unlock(&s->clipboard_mutex);
    }

    CLIPRDR_FORMAT_DATA_RESPONSE resp;
    memset(&resp, 0, sizeof(resp));
    resp.common.msgType = CB_FORMAT_DATA_RESPONSE;
    resp.common.msgFlags = (utf16 && utf16_bytes > 0) ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    resp.common.dataLen = (UINT32)utf16_bytes;
    resp.requestedFormatData = utf16;
    UINT res = clipboard->ClientFormatDataResponse(clipboard, &resp);
    free(utf16);
    return res;
}

/* Display control channel callback */

static UINT cb_disp_caps(DispClientContext *disp, UINT32 max_monitors, UINT32 factor_a, UINT32 factor_b) {
    (void)max_monitors;
    RdpBridgeSession *s = (RdpBridgeSession *)disp->custom;
    if (!s) return CHANNEL_RC_OK;
    pthread_mutex_lock(&s->display_mutex);
    if (s->display == disp) {
        s->max_area = (uint64_t)factor_a * (uint64_t)factor_b;
        s->display_ready = true;
    }
    pthread_mutex_unlock(&s->display_mutex);
    SetEvent(s->wake_event);
    return CHANNEL_RC_OK;
}

/* Channel pub/sub handlers */

static void reset_touch(RdpBridgeSession *s) {
    atomic_store(&s->touch_supported, false);
    s->rdpei = NULL;
    memset(s->touches, 0, sizeof(s->touches));
    s->touch_count = 0;
}

static void cb_channel_connected(void *context, const ChannelConnectedEventArgs *event) {
    rdpContext *ctx = (rdpContext *)context;
    RdpBridgeSession *s = session_of(ctx);
    if (s && event && event->name) {
        if (strcmp(event->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
            CliprdrClientContext *clip = (CliprdrClientContext *)event->pInterface;
            pthread_mutex_lock(&s->clipboard_mutex);
            s->clipboard = clip;
            s->clipboard_ready = false;
            pthread_mutex_unlock(&s->clipboard_mutex);
            clip->custom = s;
            clip->MonitorReady = cb_cliprdr_monitor_ready;
            clip->ServerFormatList = cb_cliprdr_server_format_list;
            clip->ServerFormatDataResponse = cb_cliprdr_server_format_data_response;
            clip->ServerFormatDataRequest = cb_cliprdr_server_format_data_request;
            return;
        }
        if (strcmp(event->name, DISP_DVC_CHANNEL_NAME) == 0) {
            DispClientContext *disp = (DispClientContext *)event->pInterface;
            pthread_mutex_lock(&s->display_mutex);
            s->display = disp;
            s->display_ready = false;
            s->max_area = 0;
            s->sent_width = 0;
            s->sent_height = 0;
            s->sent_scale = 0;
            disp->custom = s;
            disp->DisplayControlCaps = cb_disp_caps;
            pthread_mutex_unlock(&s->display_mutex);
            return;
        }
        if (strcmp(event->name, RDPEI_DVC_CHANNEL_NAME) == 0) {
            s->rdpei = (RdpeiClientContext *)event->pInterface;
            atomic_store(&s->touch_supported, s->rdpei != NULL);
            return;
        }
    }
    freerdp_client_OnChannelConnectedEventHandler(context, event);
}

static void cb_channel_disconnected(void *context, const ChannelDisconnectedEventArgs *event) {
    rdpContext *ctx = (rdpContext *)context;
    RdpBridgeSession *s = session_of(ctx);
    if (s && event && event->name) {
        if (strcmp(event->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
            pthread_mutex_lock(&s->clipboard_mutex);
            s->clipboard = NULL;
            s->clipboard_ready = false;
            pthread_mutex_unlock(&s->clipboard_mutex);
            return;
        }
        if (strcmp(event->name, DISP_DVC_CHANNEL_NAME) == 0) {
            pthread_mutex_lock(&s->display_mutex);
            s->display = NULL;
            s->display_ready = false;
            s->max_area = 0;
            s->sent_width = 0;
            s->sent_height = 0;
            s->sent_scale = 0;
            pthread_mutex_unlock(&s->display_mutex);
            return;
        }
        if (strcmp(event->name, RDPEI_DVC_CHANNEL_NAME) == 0) {
            reset_touch(s);
            return;
        }
    }
    freerdp_client_OnChannelDisconnectedEventHandler(context, event);
}

/* FreeRDP lifecycle callbacks */

static BOOL cb_pre_connect(freerdp *instance) {
    freerdp_register_addin_provider(jemmina_load_static_addin_entry, 0);
    PubSub_SubscribeChannelConnected(instance->context->pubSub, cb_channel_connected);
    PubSub_SubscribeChannelDisconnected(instance->context->pubSub, cb_channel_disconnected);
    return TRUE;
}

static BOOL cb_begin_paint(rdpContext *context) {
    if (!context || !context->gdi || !context->gdi->primary || !context->gdi->primary->hdc ||
        !context->gdi->primary->hdc->hwnd) {
        return TRUE;
    }
    HGDI_WND hwnd = context->gdi->primary->hdc->hwnd;
    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    return TRUE;
}

static BOOL cb_end_paint(rdpContext *context) {
    RdpBridgeSession *s = session_of(context);
    if (!s || atomic_load(&s->stopping)) return TRUE;
    rdpGdi *gdi = context->gdi;
    if (!gdi || !gdi->primary || !gdi->primary->hdc || !gdi->primary->hdc->hwnd) return TRUE;
    if (gdi->primary->hdc->hwnd->invalid->null) return TRUE;
    if (gdi->primary_buffer && gdi->width > 0 && gdi->height > 0 && s->callbacks.on_frame) {
        s->callbacks.on_frame(
            s->callbacks.userdata,
            gdi->primary_buffer,
            (int32_t)gdi->width,
            (int32_t)gdi->height,
            (int32_t)gdi->stride
        );
    }
    return TRUE;
}

static BOOL cb_desktop_resize(rdpContext *context) {
    RdpBridgeSession *s = session_of(context);
    rdpSettings *settings = context->settings;
    UINT32 w = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    UINT32 h = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
    if (!gdi_resize(context->gdi, w, h)) {
        return FALSE;
    }
    if (s && !atomic_load(&s->stopping) && s->callbacks.on_resize) {
        s->callbacks.on_resize(s->callbacks.userdata, (int32_t)w, (int32_t)h);
    }
    return TRUE;
}

/* Whether the server's general capability set, as it came off the wire, names
 * a Unix as its system: osMajorType, its first field, in little endian.
 * FreeRDP keeps the set but takes the system from it only on a server. */
static bool says_unix(rdpSettings *settings) {
    const size_t general_set = 1; /* CAPSTYPE_GENERAL of MS-RDPBCGR */
    const UINT32 *sizes = freerdp_settings_get_pointer(settings, FreeRDP_ReceivedCapabilityDataSizes);
    const BYTE *general =
        freerdp_settings_get_pointer_array(settings, FreeRDP_ReceivedCapabilityData, general_set);
    return sizes && general && sizes[general_set] >= 2 && (general[0] | general[1] << 8) == OSMAJORTYPE_UNIX;
}

static BOOL cb_post_connect(freerdp *instance) {
    RdpBridgeSession *s = session_of_instance(instance);
    if (!gdi_init(instance, PIXEL_FORMAT_BGRA32)) {
        return FALSE;
    }
    rdpUpdate *update = instance->context->update;
    update->BeginPaint = cb_begin_paint;
    update->EndPaint = cb_end_paint;
    update->DesktopResize = cb_desktop_resize;

    if (s && !atomic_load(&s->stopping) && s->callbacks.on_resize && instance->context->gdi) {
        s->callbacks.on_resize(
            s->callbacks.userdata,
            (int32_t)instance->context->gdi->width,
            (int32_t)instance->context->gdi->height
        );
    }
    return TRUE;
}

static void cb_post_disconnect(freerdp *instance) {
    gdi_free(instance);
}

static BOOL cb_authenticate_ex(
    freerdp *instance,
    char **username,
    char **password,
    char **domain,
    rdp_auth_reason reason
) {
    (void)username;
    (void)password;
    (void)domain;
    (void)reason;
    RdpBridgeSession *s = session_of_instance(instance);
    if (s) {
        s->auth_failed = true;
    }
    return FALSE;
}

static DWORD verify_cert_common(
    freerdp *instance,
    const char *host,
    UINT16 port,
    const char *subject,
    const char *issuer,
    const char *fingerprint
) {
    RdpBridgeSession *s = session_of_instance(instance);
    if (!s || atomic_load(&s->stopping)) return 0;
    if (!s->callbacks.on_verify_cert) {
        s->cert_rejected = true;
        return 0;
    }
    int32_t accepted = s->callbacks.on_verify_cert(
        s->callbacks.userdata,
        host ? host : "",
        (uint16_t)port,
        fingerprint ? fingerprint : "",
        subject ? subject : "",
        issuer ? issuer : ""
    );
    if (accepted != 0) {
        /* 2 = accept for this session only so ConnectionStore remains the sole trust store. */
        return 2;
    }
    s->cert_rejected = true;
    return 0;
}

static DWORD cb_verify_cert_ex(
    freerdp *instance,
    const char *host,
    UINT16 port,
    const char *common_name,
    const char *subject,
    const char *issuer,
    const char *fingerprint,
    DWORD flags
) {
    (void)common_name;
    (void)flags;
    return verify_cert_common(instance, host, port, subject, issuer, fingerprint);
}

static DWORD cb_verify_changed_cert_ex(
    freerdp *instance,
    const char *host,
    UINT16 port,
    const char *common_name,
    const char *subject,
    const char *issuer,
    const char *new_fingerprint,
    const char *old_subject,
    const char *old_issuer,
    const char *old_fingerprint,
    DWORD flags
) {
    (void)common_name;
    (void)old_subject;
    (void)old_issuer;
    (void)old_fingerprint;
    (void)flags;
    return verify_cert_common(instance, host, port, subject, issuer, new_fingerprint);
}

/* Input queue drain & viewport apply on worker thread */

static void apply_viewport(RdpBridgeSession *s, rdpContext *context) {
    if (s->wanted_width <= 0 || s->wanted_height <= 0) {
        return;
    }
    int32_t cur_w = (int32_t)freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopWidth);
    int32_t cur_h = (int32_t)freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopHeight);
    uint32_t cur_scale = freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopScaleFactor);

    pthread_mutex_lock(&s->display_mutex);
    if (!s->display || !s->display_ready || !s->display->SendMonitorLayout) {
        pthread_mutex_unlock(&s->display_mutex);
        return;
    }
    int32_t w = 0, h = 0;
    desktop_size_for(s->wanted_width, s->wanted_height, s->max_area, &w, &h);
    uint32_t scale = desktop_scale_for(s->wanted_scale);

    if ((w == s->sent_width && h == s->sent_height && scale == s->sent_scale) ||
        (s->sent_width == 0 && w == cur_w && h == cur_h && scale == cur_scale)) {
        pthread_mutex_unlock(&s->display_mutex);
        return;
    }

    DISPLAY_CONTROL_MONITOR_LAYOUT layout;
    memset(&layout, 0, sizeof(layout));
    layout.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
    layout.Width = (UINT32)w;
    layout.Height = (UINT32)h;
    layout.PhysicalWidth = physical_mm_for(w, s->wanted_scale);
    layout.PhysicalHeight = physical_mm_for(h, s->wanted_scale);
    layout.Orientation = ORIENTATION_LANDSCAPE;
    layout.DesktopScaleFactor = scale;
    layout.DeviceScaleFactor = device_scale_for(s->wanted_scale);

    if (s->display->SendMonitorLayout(s->display, 1, &layout) == CHANNEL_RC_OK) {
        s->sent_width = w;
        s->sent_height = h;
        s->sent_scale = scale;
    }
    pthread_mutex_unlock(&s->display_mutex);
}

static void send_wheel_axis(rdpInput *to, int32_t amount, UINT16 wheel_flag, UINT16 x, UINT16 y) {
    while (amount != 0) {
        int32_t step = clamp_i32(amount, -255, 255);
        amount -= step;
        UINT16 rotation = step < 0
            ? (UINT16)(PTR_FLAGS_WHEEL_NEGATIVE | ((0x100 + step) & 0xFF))
            : (UINT16)step;
        freerdp_input_send_mouse_event(to, (UINT16)(wheel_flag | rotation), x, y);
    }
}

static void dispatch_touch(RdpBridgeSession *s, const InputItem *item, int32_t x, int32_t y) {
    RdpeiClientContext *rdpei = s->rdpei;
    int32_t id = item->touch_id;
    if (!rdpei || id < 1 || id > RDP_TOUCH_MAX_CONTACTS) return;
    bool active = s->touches[id - 1].active;
    INT32 contact = 0;

    switch (item->touch_phase) {
    case RDP_TOUCH_DOWN:
        if (active) return;
        (void)rdpei->TouchBegin(rdpei, id, x, y, &contact);
        s->touches[id - 1].active = true;
        s->touch_count += 1;
        s->touch_tick = GetTickCount64();
        break;
    case RDP_TOUCH_MOVE:
        /* The new position goes out with the next refresh_touches frame. */
        if (!active) return;
        break;
    case RDP_TOUCH_UP:
    case RDP_TOUCH_CANCEL:
        if (!active) return;
        if (item->touch_phase == RDP_TOUCH_UP) {
            (void)rdpei->TouchEnd(rdpei, id, x, y, &contact);
        } else {
            (void)rdpei->TouchCancel(rdpei, id, x, y, &contact);
        }
        s->touches[id - 1].active = false;
        s->touch_count -= 1;
        break;
    default:
        return;
    }
    s->touches[id - 1].x = x;
    s->touches[id - 1].y = y;
}

/* With synchronous channels rdpei only sends a frame when a contact changes. Report every contact that is
   down once per frame interval, as its own thread does in async mode, so a resting finger stays down on the
   server (press and hold). Finger moves ride the same frame. */
static void refresh_touches(RdpBridgeSession *s) {
    if (s->touch_count == 0 || !s->rdpei) return;
    UINT64 now = GetTickCount64();
    if (now - s->touch_tick < TOUCH_FRAME_MS) return;
    s->touch_tick = now;
    for (int32_t i = 0; i < RDP_TOUCH_MAX_CONTACTS; ++i) {
        if (!s->touches[i].active) continue;
        INT32 contact = 0;
        (void)s->rdpei->TouchUpdate(s->rdpei, i + 1, s->touches[i].x, s->touches[i].y, &contact);
    }
}

static DWORD touch_wait_timeout(const RdpBridgeSession *s) {
    if (s->touch_count == 0) return INFINITE;
    UINT64 elapsed = GetTickCount64() - s->touch_tick;
    return elapsed >= TOUCH_FRAME_MS ? 0 : (DWORD)(TOUCH_FRAME_MS - elapsed);
}

static void dispatch_input(RdpBridgeSession *s, rdpContext *context, InputItem *item) {
    rdpInput *to = context->input;
    int32_t dw = (int32_t)freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopWidth);
    int32_t dh = (int32_t)freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopHeight);
    UINT16 x = (UINT16)clamp_i32(item->x, 0, dw > 0 ? dw - 1 : 0);
    UINT16 y = (UINT16)clamp_i32(item->y, 0, dh > 0 ? dh - 1 : 0);

    switch (item->kind) {
    case INPUT_POINTER: {
        static const struct {
            int32_t mask;
            UINT16 flag;
        } map[3] = {
            { RDP_BUTTON_LEFT, PTR_FLAGS_BUTTON1 },
            { RDP_BUTTON_RIGHT, PTR_FLAGS_BUTTON2 },
            { RDP_BUTTON_MIDDLE, PTR_FLAGS_BUTTON3 },
        };
        int32_t changed = item->buttons ^ s->current_buttons;
        bool sent = false;
        for (int i = 0; i < 3; ++i) {
            if (!(changed & map[i].mask)) continue;
            UINT16 flags = map[i].flag | ((item->buttons & map[i].mask) ? PTR_FLAGS_DOWN : 0);
            freerdp_input_send_mouse_event(to, flags, x, y);
            sent = true;
        }
        if (!sent) {
            freerdp_input_send_mouse_event(to, PTR_FLAGS_MOVE, x, y);
        }
        s->current_buttons = item->buttons;
        break;
    }
    case INPUT_WHEEL:
        send_wheel_axis(to, item->delta_y, PTR_FLAGS_WHEEL, x, y);
        send_wheel_axis(to, -item->delta_x, PTR_FLAGS_HWHEEL, x, y);
        break;
    case INPUT_KEY:
        if (item->scancode != 0) {
            freerdp_input_send_keyboard_event_ex(to, item->down != 0, FALSE, item->scancode);
        }
        break;
    case INPUT_VIEWPORT:
        s->wanted_width = item->width;
        s->wanted_height = item->height;
        s->wanted_scale = item->scale;
        break;
    case INPUT_CLIPBOARD:
        pthread_mutex_lock(&s->clipboard_mutex);
        free(s->clipboard_text);
        s->clipboard_text = item->text;
        s->clipboard_text_len = item->text_len;
        item->text = NULL;
        item->text_len = 0;
        if (s->clipboard && s->clipboard_ready) {
            offer_clipboard_locked(s, s->clipboard);
        }
        pthread_mutex_unlock(&s->clipboard_mutex);
        break;
    case INPUT_TOUCH:
        dispatch_touch(s, item, x, y);
        break;
    }
}

static InputItem *take_input_queue(RdpBridgeSession *s) {
    pthread_mutex_lock(&s->state_mutex);
    InputItem *head = s->queue_head;
    s->queue_head = NULL;
    s->queue_tail = NULL;
    pthread_mutex_unlock(&s->state_mutex);
    return head;
}

static void free_input_list(InputItem *head) {
    while (head) {
        InputItem *next = head->next;
        free(head->text);
        free(head);
        head = next;
    }
}

static void notify_state(RdpBridgeSession *s, int32_t state, int32_t error_code, const char *message) {
    if (!atomic_load(&s->stopping) && s->callbacks.on_state) {
        s->callbacks.on_state(s->callbacks.userdata, state, error_code, message ? message : "");
    }
}

static void *worker_thread_main(void *arg) {
    RdpBridgeSession *s = (RdpBridgeSession *)arg;

    WLog_SetLogLevel(WLog_GetRoot(), WLOG_WARN);

    RDP_CLIENT_ENTRY_POINTS entry;
    memset(&entry, 0, sizeof(entry));
    entry.Size = sizeof(entry);
    entry.Version = RDP_CLIENT_INTERFACE_VERSION;
    entry.ContextSize = sizeof(BridgeRdpContext);

    rdpContext *context = freerdp_client_context_new(&entry);
    if (!context) {
        notify_state(s, RDP_STATE_DISCONNECTED, -1, "FreeRDP could not be started.");
        return NULL;
    }
    freerdp_register_addin_provider(jemmina_load_static_addin_entry, 0);

    ((BridgeRdpContext *)context)->session = s;
    freerdp *instance = context->instance;
    rdpSettings *settings = context->settings;

    int32_t desktop_w = 0, desktop_h = 0;
    desktop_size_for(s->init_width, s->init_height, 0, &desktop_w, &desktop_h);
    float init_scale = s->init_scale >= 1.0f ? s->init_scale : 1.0f;

    freerdp_settings_set_string(settings, FreeRDP_ServerHostname, s->host);
    freerdp_settings_set_uint32(settings, FreeRDP_ServerPort, (UINT32)s->port);

    /* "DOMAIN\user" always overrides and splits into domain + username, matching desktop src/rdpsession.cpp. */
    const char *raw_user = s->username ? s->username : "";
    const char *raw_domain = s->domain ? s->domain : "";
    const char *slash = strchr(raw_user, '\\');
    if (slash) {
        size_t dom_len = (size_t)(slash - raw_user);
        if (dom_len > 0) {
            char *dom_buf = (char *)malloc(dom_len + 1);
            if (dom_buf) {
                memcpy(dom_buf, raw_user, dom_len);
                dom_buf[dom_len] = '\0';
                freerdp_settings_set_string(settings, FreeRDP_Domain, dom_buf);
                free(dom_buf);
            }
        } else if (raw_domain[0] != '\0') {
            freerdp_settings_set_string(settings, FreeRDP_Domain, raw_domain);
        }
        if (slash[1] != '\0') {
            freerdp_settings_set_string(settings, FreeRDP_Username, slash + 1);
        }
    } else {
        if (raw_user[0] != '\0') {
            freerdp_settings_set_string(settings, FreeRDP_Username, raw_user);
        }
        if (raw_domain[0] != '\0') {
            freerdp_settings_set_string(settings, FreeRDP_Domain, raw_domain);
        }
    }
    if (s->password && s->password[0] != '\0') {
        freerdp_settings_set_string(settings, FreeRDP_Password, s->password);
    }

    freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, (UINT32)desktop_w);
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, (UINT32)desktop_h);
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopPhysicalWidth, physical_mm_for(desktop_w, init_scale));
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopPhysicalHeight, physical_mm_for(desktop_h, init_scale));
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopScaleFactor, desktop_scale_for(init_scale));
    freerdp_settings_set_uint32(settings, FreeRDP_DeviceScaleFactor, device_scale_for(init_scale));
    freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);

    /* Require TLS or NLA so certificate verification cannot be bypassed via legacy RDP Security Layer. */
    freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, FALSE);
    freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_IgnoreCertificate, FALSE);
    freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_SupportDisplayControl, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_DynamicResolutionUpdate, TRUE);
    /* Run drdynvc synchronously on the worker thread so DISP close/callbacks serialize with SendMonitorLayout. */
    freerdp_settings_set_bool(settings, FreeRDP_SynchronousDynamicChannels, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_AudioPlayback, s->enable_audio ? TRUE : FALSE);
    freerdp_settings_set_bool(settings, FreeRDP_RedirectClipboard, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_MultiTouchInput, TRUE);
    freerdp_set_connection_type(settings, CONNECTION_TYPE_AUTODETECT);

    s->wanted_width = s->init_width;
    s->wanted_height = s->init_height;
    s->wanted_scale = init_scale;

    instance->LoadChannels = freerdp_client_load_channels;
    instance->PreConnect = cb_pre_connect;
    instance->PostConnect = cb_post_connect;
    instance->PostDisconnect = cb_post_disconnect;
    instance->AuthenticateEx = cb_authenticate_ex;
    instance->VerifyCertificateEx = cb_verify_cert_ex;
    instance->VerifyChangedCertificateEx = cb_verify_changed_cert_ex;

    pthread_mutex_lock(&s->state_mutex);
    s->context = context;
    bool already_stopping = atomic_load(&s->stopping);
    pthread_mutex_unlock(&s->state_mutex);

    if (!already_stopping && freerdp_connect(instance)) {
        if (s->callbacks.on_remote_system) {
            s->callbacks.on_remote_system(s->callbacks.userdata, says_unix(settings) ? 1 : 0);
        }
        notify_state(s, RDP_STATE_CONNECTED, 0, "");

        HANDLE handles[MAXIMUM_WAIT_OBJECTS];
        handles[0] = s->wake_event;
        int32_t disconnect_err_code = 0;
        char disconnect_err[256] = { 0 };

        while (!atomic_load(&s->stopping) && !freerdp_shall_disconnect_context(context)) {
            DWORD count = freerdp_get_event_handles(context, &handles[1], MAXIMUM_WAIT_OBJECTS - 1);
            if (count == 0) {
                disconnect_err_code = -1;
                snprintf(disconnect_err, sizeof(disconnect_err), "The connection was lost.");
                break;
            }
            WaitForMultipleObjects(count + 1, handles, FALSE, touch_wait_timeout(s));
            ResetEvent(s->wake_event);

            if (atomic_load(&s->stopping)) break;

            InputItem *inputs = take_input_queue(s);
            for (InputItem *it = inputs; it; it = it->next) {
                dispatch_input(s, context, it);
            }
            free_input_list(inputs);
            refresh_touches(s);

            apply_viewport(s, context);

            if (!freerdp_check_event_handles(context)) {
                UINT32 code = freerdp_get_last_error(context);
                if (code != FREERDP_ERROR_SUCCESS) {
                    disconnect_err_code = (int32_t)code;
                    const char *desc = freerdp_get_last_error_string(code);
                    snprintf(disconnect_err, sizeof(disconnect_err), "%s", desc ? desc : "Disconnected.");
                } else if (!freerdp_shall_disconnect_context(context)) {
                    disconnect_err_code = -1;
                    snprintf(disconnect_err, sizeof(disconnect_err), "The connection was lost.");
                }
                break;
            }
        }

        freerdp_disconnect(instance);

        if (!atomic_load(&s->stopping)) {
            notify_state(s, RDP_STATE_DISCONNECTED, disconnect_err_code, disconnect_err);
        }
    } else if (!atomic_load(&s->stopping)) {
        if (s->cert_rejected) {
            notify_state(s, RDP_STATE_DISCONNECTED, 0, "");
        } else {
            UINT32 code = freerdp_get_last_error(context);
            bool refused = s->auth_failed ||
                           code == FREERDP_ERROR_AUTHENTICATION_FAILED ||
                           code == FREERDP_ERROR_CONNECT_LOGON_FAILURE ||
                           code == FREERDP_ERROR_CONNECT_WRONG_PASSWORD;
            char err_msg[256];
            if (refused) {
                snprintf(err_msg, sizeof(err_msg), "Authentication failed. Check username and password.");
            } else if (code != FREERDP_ERROR_SUCCESS) {
                const char *desc = freerdp_get_last_error_string(code);
                snprintf(err_msg, sizeof(err_msg), "%s", desc ? desc : "Connection failed.");
            } else {
                snprintf(err_msg, sizeof(err_msg), "Nothing answers at %s, port %u.", s->host, (unsigned)s->port);
            }
            notify_state(s, RDP_STATE_DISCONNECTED, code ? (int32_t)code : -1, err_msg);
        }
    }

    pthread_mutex_lock(&s->state_mutex);
    s->context = NULL;
    pthread_mutex_unlock(&s->state_mutex);

    pthread_mutex_lock(&s->clipboard_mutex);
    s->clipboard = NULL;
    s->clipboard_ready = false;
    pthread_mutex_unlock(&s->clipboard_mutex);

    pthread_mutex_lock(&s->display_mutex);
    s->display = NULL;
    s->display_ready = false;
    pthread_mutex_unlock(&s->display_mutex);

    reset_touch(s);

    freerdp_client_context_free(context);
    return NULL;
}

static bool enqueue_item(uint64_t handle, InputItem *item) {
    if (!item) return false;
    bool ok = false;
    pthread_mutex_lock(&g_table_mutex);
    for (RdpBridgeSession *s = g_active_sessions; s; s = s->next_active) {
        if (s->handle == handle) {
            pthread_mutex_lock(&s->state_mutex);
            if (!atomic_load(&s->stopping)) {
                if (s->queue_tail) {
                    s->queue_tail->next = item;
                } else {
                    s->queue_head = item;
                }
                s->queue_tail = item;
                ok = true;
            }
            pthread_mutex_unlock(&s->state_mutex);
            if (ok) {
                SetEvent(s->wake_event);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_table_mutex);
    if (!ok) {
        free(item->text);
        free(item);
    }
    return ok;
}

uint64_t rdp_session_create(
    const RdpConfig *cfg,
    RdpCallbacks callbacks,
    char *err_buf,
    int32_t err_buf_len
) {
    if (!cfg || !cfg->host || cfg->host[0] == '\0') {
        write_err(err_buf, err_buf_len, "Host is required.");
        return 0;
    }

    RdpBridgeSession *s = (RdpBridgeSession *)calloc(1, sizeof(RdpBridgeSession));
    if (!s) {
        write_err(err_buf, err_buf_len, "Out of memory.");
        return 0;
    }

    s->callbacks = callbacks;
    s->host = dup_cstr(cfg->host);
    s->port = cfg->port ? cfg->port : 3389;
    s->username = dup_cstr(cfg->username ? cfg->username : "");
    s->domain = dup_cstr(cfg->domain ? cfg->domain : "");
    s->password = dup_cstr(cfg->password ? cfg->password : "");
    s->init_width = cfg->desktop_width > 0 ? cfg->desktop_width : 1280;
    s->init_height = cfg->desktop_height > 0 ? cfg->desktop_height : 800;
    s->init_scale = cfg->scale >= 1.0f ? cfg->scale : 1.0f;
    s->enable_audio = cfg->enable_audio != 0;
    atomic_init(&s->stopping, false);
    atomic_init(&s->touch_supported, false);

    s->wake_event = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!s->host || !s->username || !s->domain || !s->password || !s->wake_event) {
        if (s->wake_event) CloseHandle(s->wake_event);
        free(s->host);
        free(s->username);
        free(s->domain);
        free_secret(s->password);
        free(s);
        write_err(err_buf, err_buf_len, "Failed to allocate RDP session.");
        return 0;
    }

    pthread_mutex_init(&s->state_mutex, NULL);
    pthread_mutex_init(&s->display_mutex, NULL);
    pthread_mutex_init(&s->clipboard_mutex, NULL);

    pthread_mutex_lock(&g_table_mutex);
    uint64_t handle = g_next_handle++;
    if (handle == 0) handle = g_next_handle++;
    s->handle = handle;
    s->next_active = g_active_sessions;
    g_active_sessions = s;
    pthread_mutex_unlock(&g_table_mutex);

    if (pthread_create(&s->thread, NULL, worker_thread_main, s) != 0) {
        pthread_mutex_lock(&g_table_mutex);
        RdpBridgeSession **pp = &g_active_sessions;
        while (*pp) {
            if (*pp == s) {
                *pp = s->next_active;
                break;
            }
            pp = &(*pp)->next_active;
        }
        pthread_mutex_unlock(&g_table_mutex);

        pthread_mutex_destroy(&s->clipboard_mutex);
        pthread_mutex_destroy(&s->display_mutex);
        pthread_mutex_destroy(&s->state_mutex);
        CloseHandle(s->wake_event);
        free(s->host);
        free(s->username);
        free(s->domain);
        free_secret(s->password);
        free(s);
        write_err(err_buf, err_buf_len, "Failed to start RDP worker thread.");
        return 0;
    }
    s->thread_started = true;
    return handle;
}

void rdp_session_destroy(uint64_t handle) {
    if (handle == 0) return;

    RdpBridgeSession *s = NULL;
    pthread_mutex_lock(&g_table_mutex);
    RdpBridgeSession **pp = &g_active_sessions;
    while (*pp) {
        if ((*pp)->handle == handle) {
            s = *pp;
            *pp = s->next_active;
            s->next_active = NULL;
            break;
        }
        pp = &(*pp)->next_active;
    }
    pthread_mutex_unlock(&g_table_mutex);

    if (!s) return;

    pthread_mutex_lock(&s->state_mutex);
    atomic_store(&s->stopping, true);
    if (s->context) {
        freerdp_abort_connect_context(s->context);
    }
    pthread_mutex_unlock(&s->state_mutex);
    SetEvent(s->wake_event);

    if (s->thread_started) {
        pthread_join(s->thread, NULL);
    }

    free_input_list(s->queue_head);
    free(s->clipboard_text);
    pthread_mutex_destroy(&s->clipboard_mutex);
    pthread_mutex_destroy(&s->display_mutex);
    pthread_mutex_destroy(&s->state_mutex);
    CloseHandle(s->wake_event);
    free(s->host);
    free(s->username);
    free(s->domain);
    free_secret(s->password);
    free(s);
}

void rdp_send_pointer(uint64_t handle, int32_t x, int32_t y, int32_t buttons_mask) {
    InputItem *item = (InputItem *)calloc(1, sizeof(InputItem));
    if (!item) return;
    item->kind = INPUT_POINTER;
    item->x = x;
    item->y = y;
    item->buttons = buttons_mask;
    enqueue_item(handle, item);
}

void rdp_send_wheel(uint64_t handle, int32_t x, int32_t y, int32_t delta_x, int32_t delta_y) {
    if (delta_x == 0 && delta_y == 0) return;
    InputItem *item = (InputItem *)calloc(1, sizeof(InputItem));
    if (!item) return;
    item->kind = INPUT_WHEEL;
    item->x = x;
    item->y = y;
    item->delta_x = delta_x;
    item->delta_y = delta_y;
    enqueue_item(handle, item);
}

void rdp_send_key(uint64_t handle, uint32_t rdp_scancode, int32_t down) {
    if (rdp_scancode == 0) return;
    InputItem *item = (InputItem *)calloc(1, sizeof(InputItem));
    if (!item) return;
    item->kind = INPUT_KEY;
    item->scancode = rdp_scancode;
    item->down = down ? 1 : 0;
    enqueue_item(handle, item);
}

int32_t rdp_touch_supported(uint64_t handle) {
    int32_t supported = 0;
    pthread_mutex_lock(&g_table_mutex);
    for (RdpBridgeSession *s = g_active_sessions; s; s = s->next_active) {
        if (s->handle == handle) {
            supported = atomic_load(&s->touch_supported) ? 1 : 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_table_mutex);
    return supported;
}

void rdp_send_touch(uint64_t handle, int32_t contact_id, int32_t phase, int32_t x, int32_t y) {
    InputItem *item = (InputItem *)calloc(1, sizeof(InputItem));
    if (!item) return;
    item->kind = INPUT_TOUCH;
    item->touch_id = contact_id;
    item->touch_phase = phase;
    item->x = x;
    item->y = y;
    enqueue_item(handle, item);
}

void rdp_send_clipboard_text(uint64_t handle, const char *utf8_text, int32_t len) {
    InputItem *item = (InputItem *)calloc(1, sizeof(InputItem));
    if (!item) return;
    item->kind = INPUT_CLIPBOARD;
    if (utf8_text && len > 0) {
        item->text = (char *)malloc((size_t)len + 1);
        if (!item->text) {
            free(item);
            return;
        }
        memcpy(item->text, utf8_text, (size_t)len);
        item->text[len] = '\0';
        item->text_len = (size_t)len;
    }
    enqueue_item(handle, item);
}

void rdp_update_viewport(uint64_t handle, int32_t width, int32_t height, float scale) {
    if (width <= 0 || height <= 0) return;
    InputItem *item = (InputItem *)calloc(1, sizeof(InputItem));
    if (!item) return;
    item->kind = INPUT_VIEWPORT;
    item->width = width;
    item->height = height;
    item->scale = scale >= 1.0f ? scale : 1.0f;
    enqueue_item(handle, item);
}
