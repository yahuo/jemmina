#ifndef JEMMINA_RDP_BRIDGE_H
#define JEMMINA_RDP_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RDP_STATE_CONNECTING = 0,
    RDP_STATE_CONNECTED = 1,
    RDP_STATE_DISCONNECTED = 2,
};

enum {
    RDP_BUTTON_LEFT = 1 << 0,
    RDP_BUTTON_MIDDLE = 1 << 1,
    RDP_BUTTON_RIGHT = 1 << 2,
};

typedef void (*rdp_state_cb)(void *userdata, int32_t state, int32_t error_code, const char *message);
/* Sent once, right before RDP_STATE_CONNECTED. */
typedef void (*rdp_remote_system_cb)(void *userdata, int32_t runs_linux);
typedef void (*rdp_resize_cb)(void *userdata, int32_t width, int32_t height);
typedef void (*rdp_frame_cb)(
    void *userdata,
    const uint8_t *bgra_pixels,
    int32_t width,
    int32_t height,
    int32_t stride
);
typedef void (*rdp_clipboard_text_cb)(void *userdata, const char *utf8_text, int32_t len);
typedef void (*rdp_audio_format_cb)(
    void *userdata,
    int32_t sample_rate,
    int32_t channels,
    int32_t bits_per_sample
);
typedef void (*rdp_audio_pcm_cb)(void *userdata, const uint8_t *pcm_data, int32_t len);
typedef int32_t (*rdp_verify_cert_cb)(
    void *userdata,
    const char *host,
    uint16_t port,
    const char *fingerprint,
    const char *subject,
    const char *issuer
);

typedef struct {
    const char *host;
    uint16_t port;
    const char *username;
    const char *domain;
    const char *password;
    int32_t desktop_width;
    int32_t desktop_height;
    float scale;
    int32_t enable_audio;
} RdpConfig;

typedef struct {
    void *userdata;
    rdp_state_cb on_state;
    rdp_remote_system_cb on_remote_system;
    rdp_resize_cb on_resize;
    rdp_frame_cb on_frame;
    rdp_clipboard_text_cb on_clipboard_text;
    rdp_audio_format_cb on_audio_format;
    rdp_audio_pcm_cb on_audio_pcm;
    rdp_verify_cert_cb on_verify_cert;
} RdpCallbacks;

uint64_t rdp_session_create(
    const RdpConfig *cfg,
    RdpCallbacks callbacks,
    char *err_buf,
    int32_t err_buf_len
);
void rdp_session_destroy(uint64_t handle);

void rdp_send_pointer(uint64_t handle, int32_t x, int32_t y, int32_t buttons_mask);
void rdp_send_wheel(uint64_t handle, int32_t x, int32_t y, int32_t delta_x, int32_t delta_y);
void rdp_send_key(uint64_t handle, uint32_t rdp_scancode, int32_t down);
void rdp_send_clipboard_text(uint64_t handle, const char *utf8_text, int32_t len);
void rdp_update_viewport(uint64_t handle, int32_t width, int32_t height, float scale);

#ifdef __cplusplus
}
#endif

#endif /* JEMMINA_RDP_BRIDGE_H */
