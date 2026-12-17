/*
 * QEMU D-Bus display client ("tier 1"): `-display dbus,p2p=yes`.
 *
 * Compared with reading QEMU's VNC server (tier 0):
 *   - frames are pushed by QEMU as the guest flushes them (virtio-gpu: no 30 ms VNC timer);
 *   - QEMU >= 9 shares the framebuffer as an mmap'ed fd (Listener.Unix.Map), so only damage
 *     rectangles cross the socket; QEMU 7/8 send pixel data inline (Scanout/Update);
 *   - input goes to QEMU's Keyboard/Mouse interfaces directly (qnum keycodes, absolute or
 *     relative pointer as the guest requests);
 *   - the guest's hardware cursor arrives as an image + position (CursorDefine/MouseSet);
 *   - the guest can be asked to change resolution (Console.SetUIInfo, honoured by virtio-gpu).
 *
 * The connection fd comes from QMP `add_client protocol=@dbus-display`. A second socket is
 * handed to QEMU with Console.RegisterListener; QEMU calls the Listener object exported here
 * on it (QEMU acts as the D-Bus server on that socket).
 * All D-Bus work runs on one private GLib thread per VM.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "damage.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tr_qdbus tr_qdbus_t;

/* Called on the D-Bus thread whenever the visible picture (or cursor) changed, and once when the
 * connection dies. Must not block. */
typedef void (*tr_qdbus_update_cb)(void *userdata);

/* Takes ownership of fd. Blocks up to timeout_ms for the handshake and listener registration. */
tr_qdbus_t *tr_qdbus_connect(int fd, int timeout_ms, tr_qdbus_update_cb on_update, void *userdata,
                             char *err, size_t err_cap);
void tr_qdbus_destroy(tr_qdbus_t *q);

bool tr_qdbus_alive(const tr_qdbus_t *q);
uint64_t tr_qdbus_seq(const tr_qdbus_t *q);
void tr_qdbus_size(const tr_qdbus_t *q, uint32_t *w, uint32_t *h);
const char *tr_qdbus_name(const tr_qdbus_t *q);
/* "map" (shared memory), "inline" (QEMU < 9) or "none" before the first scanout. */
const char *tr_qdbus_transport(const tr_qdbus_t *q);

/*
 * Copy the current picture as XRGB8888 (stride = w*4) into *dst, realloc'ing as needed.
 * When the guest uses a hardware cursor and it is visible, it is blended in and *cursor_drawn
 * is set (the viewer should then hide its local pointer). With a view, *dst must still hold
 * what the previous copy through that view left there: only changed rows are copied and the
 * view reports which (see damage.h). Returns the sequence number of the copied state, or 0
 * when no scanout has been received.
 */
uint64_t tr_qdbus_copy_frame(tr_qdbus_t *q, uint8_t **dst, size_t *dst_cap, uint32_t *w, uint32_t *h,
                             bool *cursor_drawn, tr_damage_view_t *view);

/* Pointer with RFB button-mask semantics (1 left, 2 middle, 4 right, 8/16 wheel up/down,
 * 32/64 wheel left/right, 128 back), coordinates in framebuffer pixels. */
int tr_qdbus_pointer(tr_qdbus_t *q, uint16_t x, uint16_t y, uint8_t mask);

/* Key by QEMU qnum (same numbering as the VNC extended key event). */
int tr_qdbus_key(tr_qdbus_t *q, uint32_t qnum, bool down);

/* Ask the guest to switch to width x height (Console.SetUIInfo). */
int tr_qdbus_request_size(tr_qdbus_t *q, uint32_t width, uint32_t height);

/* Guest audio (VMs with `-audiodev dbus` wired to the D-Bus display): interleaved stereo float at
 * 48 kHz, delivered on the D-Bus thread. One sink per source (the VM registry fans it out). */
typedef void (*tr_qdbus_audio_cb)(const float *pcm, size_t frames, void *userdata);
void tr_qdbus_set_audio_sink(tr_qdbus_t *q, tr_qdbus_audio_cb cb, void *userdata);
bool tr_qdbus_has_audio(tr_qdbus_t *q);

/* Text clipboard (needs the qemu-vdagent chardev and a vdagent in the guest). The callback fires on
 * the D-Bus thread after the guest copied text; read it with tr_qdbus_clipboard_get_text(). */
typedef void (*tr_qdbus_clipboard_cb)(void *userdata);
void tr_qdbus_set_clipboard_cb(tr_qdbus_t *q, tr_qdbus_clipboard_cb cb, void *userdata);
bool tr_qdbus_has_clipboard(tr_qdbus_t *q);
char *tr_qdbus_clipboard_get_text(tr_qdbus_t *q); /* malloc'd; NULL when empty */
int tr_qdbus_clipboard_set_text(tr_qdbus_t *q, const char *text, size_t len);

/* Convert one row of a pixman-format scanline to XRGB8888. Returns false for unsupported
 * formats. Exposed for tests. */
bool tr_qdbus_convert_row(uint32_t pixman_format, const uint8_t *src, uint8_t *dst, uint32_t width);

#ifdef __cplusplus
}
#endif
