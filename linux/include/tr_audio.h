#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*tr_audio_pkt_cb)(const uint8_t *opus_data, size_t opus_len,
                                int64_t pts_us, void *userdata);

typedef struct tr_audio tr_audio_t;

/* PipeWire sink-loopback capture (48kHz F32 stereo) -> shared TailOpus 128kbps encoder. */
tr_audio_t *tr_audio_create(tr_audio_pkt_cb on_opus_pkt, void *userdata);
int tr_audio_start(tr_audio_t *audio);
void tr_audio_stop(tr_audio_t *audio);
void tr_audio_destroy(tr_audio_t *audio);

/* Audio of one display's source. Backends whose audio is machine-wide (PipeWire) ignore the
 * display; per-display backends (VMs) capture that display's audio and follow
 * tr_audio_set_display() when a session switches displays. */
tr_audio_t *tr_audio_create_for_display(const char *display_id, tr_audio_pkt_cb on_opus_pkt, void *userdata);
void tr_audio_set_display(tr_audio_t *audio, const char *display_id);

#ifdef __cplusplus
}
#endif
