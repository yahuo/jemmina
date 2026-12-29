#ifndef GLIFF_BRIDGE_H
#define GLIFF_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    GLIFF_STATE_CONNECTING   = 1,
    GLIFF_STATE_CONNECTED    = 2,
    GLIFF_STATE_DISCONNECTED = 3,
};

enum {
    GLIFF_CODEC_H264 = 1,
};

enum {
    GLIFF_CHROMA_DUAL420   = 1,
    GLIFF_CHROMA_SINGLE420 = 2,
};

enum {
    GLIFF_AXIS_VERTICAL   = 0,
    GLIFF_AXIS_HORIZONTAL = 1,
};

enum {
    GLIFF_ERROR_ENDED_BY_HOST = 257,
};

typedef void (*gliff_state_cb)(
    void *userdata,
    int32_t state,
    int32_t error_code,
    const char *message
);

typedef void (*gliff_stream_config_cb)(
    void *userdata,
    int32_t codec,
    int32_t chroma,
    uint32_t width,
    uint32_t height,
    uint32_t scale_milli,
    uint32_t view_width,
    uint32_t view_height,
    const uint8_t *extradata,
    int32_t extradata_len,
    const uint8_t *aux_extradata,
    int32_t aux_extradata_len
);

typedef void (*gliff_video_frame_cb)(
    void *userdata,
    uint64_t frame_id,
    int32_t keyframe,
    const uint8_t *main_data,
    int32_t main_len,
    const uint8_t *aux_data,
    int32_t aux_len
);

/* `len` bytes of UTF-8 text the remote clipboard now holds (not NUL-terminated). */
typedef void (*gliff_clipboard_text_cb)(
    void *userdata,
    const char *text,
    int32_t len
);

typedef struct GliffCallbacks {
    void *userdata;
    gliff_state_cb on_state;
    gliff_stream_config_cb on_stream_config;
    gliff_video_frame_cb on_video_frame;
    gliff_clipboard_text_cb on_clipboard_text;
} GliffCallbacks;

/*
 * Verify the remote SSH server's host key before authentication.
 * `key_type` is the SSH key algorithm (e.g. "ssh-ed25519") and
 * `fingerprint_sha256` is the OpenSSH SHA-256 fingerprint ("SHA256:...").
 * Return non-zero to accept, or 0 to reject and abort the connection.
 */
typedef int32_t (*gliff_host_key_cb)(
    void *userdata,
    const char *host,
    uint16_t port,
    const char *key_type,
    const char *fingerprint_sha256
);

typedef struct GliffEmbeddedSshConfig {
    const char *host;
    uint16_t port; /* 0 defaults to 22 */
    const char *username;
    const char *private_key_pem; /* optional OpenSSH / PKCS#8 private key PEM */
    const char *passphrase;      /* optional passphrase for encrypted private_key_pem */
    const char *password;        /* optional SSH password */
    const char *server_bin;      /* optional, defaults to "gliff-server" */
    const char *keymap;          /* optional XKB keymap */
    int32_t single_420_only;     /* non-zero advertises Single420 chroma only */
    gliff_host_key_cb on_host_key;
} GliffEmbeddedSshConfig;

/*
 * Start a gliff client session over an embedded SSH client (requires the
 * `embedded-ssh` Cargo feature; intended for sandboxed platforms like iOS).
 * `on_host_key` must be non-NULL. At least one of `private_key_pem` or
 * `password` must be non-empty.
 * Returns a non-zero session handle on success, or 0 with `err_buf` populated.
 */
uint64_t gliff_session_create_embedded_ssh(
    const GliffEmbeddedSshConfig *config,
    GliffCallbacks callbacks,
    char *err_buf,
    int32_t err_buf_len
);

/*
 * Generate a new Ed25519 SSH key pair in OpenSSH format (requires `embedded-ssh`).
 * Writes NUL-terminated PEM private key into `private_key_buf` and NUL-terminated
 * OpenSSH public key line into `public_key_buf`.
 * Returns 0 on success, or non-zero with `err_buf` populated.
 */
int32_t gliff_generate_ed25519_key(
    const char *comment,
    char *private_key_buf,
    int32_t private_key_buf_len,
    char *public_key_buf,
    int32_t public_key_buf_len,
    char *err_buf,
    int32_t err_buf_len
);

/*
 * Validate an OpenSSH or PKCS#8 private key PEM (and optional passphrase)
 * using the embedded SSH key parser (requires `embedded-ssh`).
 * Returns 0 if valid, or non-zero with `err_buf` populated.
 */
int32_t gliff_validate_private_key(
    const char *private_key_pem,
    const char *passphrase,
    char *err_buf,
    int32_t err_buf_len
);

/*
 * Start a gliff client session over SSH, running `<server_bin> --stdio --output auto`
 * on `destination` (`host` or `user@host`). `server_bin` defaults to `"gliff-server"`
 * when NULL or empty; `keymap` may be NULL or empty to use the server's default.
 * Returns a non-zero session handle on success, or 0 with `err_buf` populated.
 */
uint64_t gliff_session_create_ssh(
    const char *destination,
    const char *server_bin,
    const char *keymap,
    GliffCallbacks callbacks,
    char *err_buf,
    int32_t err_buf_len
);

/*
 * Start a gliff client session directly over TCP (used for testing).
 * Returns a non-zero session handle on success, or 0 with `err_buf` populated.
 */
uint64_t gliff_session_create_tcp(
    const char *host,
    uint16_t port,
    const char *keymap,
    GliffCallbacks callbacks,
    char *err_buf,
    int32_t err_buf_len
);

/*
 * Stop the session and wait for its worker thread to exit. Once this returns,
 * no further callbacks will be invoked for this handle.
 */
void gliff_session_destroy(uint64_t handle);

void gliff_send_key(uint64_t handle, uint32_t evdev_keycode, int32_t pressed);
void gliff_send_pointer_motion(uint64_t handle, double x, double y);
void gliff_send_pointer_button(uint64_t handle, uint32_t evdev_button, int32_t pressed);
void gliff_send_pointer_axis(
    uint64_t handle,
    int32_t axis,
    double value,
    int32_t has_discrete,
    int32_t discrete,
    int32_t stop
);
void gliff_send_resize(uint64_t handle, uint32_t width, uint32_t height, float scale);
void gliff_request_keyframe(uint64_t handle);
/* Offer `len` bytes of UTF-8 `text` as the local clipboard; empty text withdraws the offer. */
void gliff_send_clipboard_text(uint64_t handle, const char *text, int32_t len);

#ifdef __cplusplus
}
#endif

#endif /* GLIFF_BRIDGE_H */
