/*
 * Minimal RFB 3.8 client tuned for reading a QEMU VNC display over a local socket.
 *
 * - Security: None, or classic VNC auth (DES challenge) when a password is given.
 * - Pixel format: forced to 32bpp little-endian XRGB8888 so the framebuffer can be handed to
 *   encoders as-is (DRM_FORMAT_XRGB8888).
 * - Encodings: Raw + CopyRect (cheap over a unix socket), DesktopSize, ExtendedDesktopSize,
 *   QEMU Extended Key Event (scancode input, layout independent) and LED State (disables
 *   QEMU's lock-key resync heuristics, which would otherwise toggle Caps/Num Lock).
 */
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "damage.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tr_rfb tr_rfb_t;

/* Called on the reader thread after every complete FramebufferUpdate (fb lock NOT held). */
typedef void (*tr_rfb_update_cb)(void *userdata);

/*
 * Perform the RFB handshake on an already-connected stream socket. Takes ownership of fd
 * (closed on failure). password may be NULL/"" for security type None.
 * Returns NULL on failure and writes a reason to err.
 */
tr_rfb_t *tr_rfb_handshake(int fd, const char *password, int timeout_ms, char *err, size_t err_cap);

/* Start the reader thread: requests continuous incremental updates and fills the framebuffer. */
int tr_rfb_start(tr_rfb_t *rfb, tr_rfb_update_cb on_update, void *userdata);

/* Stop the reader thread, close the socket and free everything. */
void tr_rfb_destroy(tr_rfb_t *rfb);

/* True while the connection is healthy (false after EOF / protocol error). */
bool tr_rfb_alive(const tr_rfb_t *rfb);

/* Current framebuffer geometry (valid immediately after handshake). */
void tr_rfb_size(const tr_rfb_t *rfb, uint32_t *w, uint32_t *h);

/* Desktop name from ServerInit. */
const char *tr_rfb_name(const tr_rfb_t *rfb);

/*
 * Copy the framebuffer under lock into *dst (grown with realloc as needed, stride = w*4).
 * With a view, *dst must still hold what the previous copy through that view left there: only
 * rows changed since then are copied, and the view reports which (see damage.h).
 * Returns the update sequence number the copy corresponds to (0 = no frame received yet).
 */
uint64_t tr_rfb_copy_frame(tr_rfb_t *rfb, uint8_t **dst, size_t *dst_cap, uint32_t *w, uint32_t *h,
                           tr_damage_view_t *view);

/* Sequence number of the latest complete update (cheap, lock-free). */
uint64_t tr_rfb_seq(const tr_rfb_t *rfb);

/* Input. x/y are framebuffer pixels; mask uses RFB bits (1=left 2=middle 4=right 8/16=wheel up/down
 * 32/64=wheel left/right 128=back). */
int tr_rfb_pointer(tr_rfb_t *rfb, uint16_t x, uint16_t y, uint8_t mask);

/* Key event. Uses the QEMU extended key event (XT scancode) when the server acknowledged it and
 * xt_code != 0, otherwise falls back to a plain keysym KeyEvent. */
int tr_rfb_key(tr_rfb_t *rfb, uint32_t keysym, uint32_t xt_code, bool down);

/* True once the server acknowledged the QEMU Extended Key Event pseudo-encoding. */
bool tr_rfb_has_ext_key(const tr_rfb_t *rfb);

/* Ask the server to resize the guest display (ExtendedDesktopSize / SetDesktopSize).
 * Returns -1 if the server did not advertise support. */
int tr_rfb_request_resize(tr_rfb_t *rfb, uint16_t w, uint16_t h);

/* VNC authentication response: DES-encrypt the 16-byte challenge with the password
 * (bit-reversed key bytes, truncated/zero-padded to 8 chars). Exposed for tests. */
void tr_rfb_vnc_auth_response(const char *password, const uint8_t challenge[16], uint8_t out[16]);

#ifdef __cplusplus
}
#endif
