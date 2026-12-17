#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[64];
    char name[128];
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int32_t refresh_hz;
    float scale;
    bool primary;
    bool headless;
    bool resizable;         /* not virtual, but its resolution can be changed on request (e.g. a VM) */
} tr_display_t;

/* Where the pointer image is, for frames whose source can tell (tr_frame_t.cursor_state). */
enum {
    TR_CURSOR_UNREPORTED = 0, /* source does not say: viewer keeps its default */
    TR_CURSOR_NOT_IN_FRAME = 1,
    TR_CURSOR_IN_FRAME = 2,   /* pointer is drawn into the picture: viewer hides its own */
};

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
    uint64_t drm_modifier;
    uint64_t dmabuf_id;
    int dmabuf_fd;          /* >= 0 if is_dmabuf == true, owned by caller during callback */
    const uint8_t *shm_data;/* non-NULL if is_dmabuf == false (XRGB8888 / ARGB8888) */
    size_t shm_size;
    int64_t pts_us;         /* monotonic microseconds */
    bool is_dmabuf;
    bool is_settle;         /* true for post-stop static refinement frames */
    bool y_invert;
    uint8_t cursor_state;   /* TR_CURSOR_* */
    /* Optional damage hint: when damage_valid, only rows [damage_y0, damage_y1) differ from the
     * previous frame this capture delivered (none when equal). Encoders that keep their input
     * picture between frames may convert just those rows; others ignore it. */
    bool damage_valid;
    uint32_t damage_y0;
    uint32_t damage_y1;
} tr_frame_t;

typedef void (*tr_frame_cb)(const tr_frame_t *frame, void *userdata);

typedef struct tr_capture tr_capture_t;

/* Enumerate Hyprland / Wayland outputs. Returns count written (<= max_out), or < 0 on error. */
int tr_capture_list_displays(tr_display_t *out, int max_out);

/* Create or resize a headless Hyprland output (e.g. "TAILREMOTE"). Returns 0 on success. */
int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap);

/* Remove a previously created headless Hyprland output. Returns 0 on success. */
int tr_capture_remove_headless(const char *name);

/* Ask a resizable display (tr_display_t.resizable) to switch to width x height pixels.
 * Returns 0 if the request was issued, -1 if unsupported. */
int tr_capture_set_display_size(const char *display_id, int width, int height);

/* Create a Wayland capture session targeting display_id (NULL/"" = primary or first output). */
tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, void *userdata);

int tr_capture_start(tr_capture_t *cap);
void tr_capture_stop(tr_capture_t *cap);
void tr_capture_set_show_cursor(tr_capture_t *cap, bool show);
void tr_capture_disable_dmabuf(tr_capture_t *cap);
void tr_capture_request_settle(tr_capture_t *cap);
void tr_capture_destroy(tr_capture_t *cap);

#ifdef __cplusplus
}
#endif
