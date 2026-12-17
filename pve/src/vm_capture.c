/*
 * tr_capture.h implementation backed by VM framebuffers (vm.h) instead of Wayland outputs.
 * Linked in place of the linux/src/capture sources so the TailRemote host code is reused unchanged.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture.h"
#include "vm.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/* Re-send the current frame at least this often on a static screen, so a keyframe request
 * from the viewer (PLI) is answered without waiting for the guest to repaint. */
#define KEEPALIVE_MS 250
#define DEFAULT_W 1024u
#define DEFAULT_H 768u

struct tr_capture {
    char display_id[64];
    int fps;
    tr_frame_cb on_frame;
    void *userdata;
    tr_vm_conn_t *conn;
    pthread_t thread;
    bool started;
    atomic_bool stop;
    atomic_bool settle;
    bool show_cursor;
    uint8_t *buf;
    size_t cap;
    tr_damage_view_t view; /* what buf holds, for incremental copies */
};

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return 0;
    tr_vm_info_t vms[64];
    int n = tr_vm_list(vms, 64);
    int count = 0;
    for (int i = 0; i < n && count < max_out; ++i) {
        if (vms[i].no_display) continue; /* nothing to stream: keep it out of the viewer */
        tr_display_t *d = &out[count++];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", vms[i].id);
        snprintf(d->name, sizeof(d->name), "%s", vms[i].name);
        d->width = (int32_t)(vms[i].size_known ? vms[i].width : DEFAULT_W);
        d->height = (int32_t)(vms[i].size_known ? vms[i].height : DEFAULT_H);
        /* VNC: QEMU's refresh timer runs at ~33 Hz. D-Bus pushes frames as the guest flushes
         * them (virtio-gpu); std-VGA dirty tracking still polls at ~33 Hz. */
        d->refresh_hz = vms[i].resizable ? 60 : 30;
        d->resizable = vms[i].resizable;
        d->scale = 1.0f;
        d->primary = count == 1;
        /* Not a host-managed virtual display: the guest owns its resolution (no viewer
         * "match screen" mode changes in tier 0). */
        d->headless = false;
    }
    return count;
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale, char *out_name, size_t out_cap) {
    (void)width; (void)height; (void)fps; (void)scale;
    if (out_name && out_cap) out_name[0] = '\0';
    return -1; /* VM displays are defined by the guest, not created here */
}

int tr_capture_remove_headless(const char *name) {
    (void)name;
    return -1;
}

int tr_capture_set_display_size(const char *display_id, int width, int height) {
    if (!display_id || width <= 0 || height <= 0) return -1;
    tr_vm_conn_t *conn = tr_vm_acquire(display_id);
    if (!conn) return -1;
    /* A freshly acquired connection may still be attaching; give it a moment. */
    int rc = -1;
    for (int i = 0; i < 40 && rc != 0; ++i) {
        rc = tr_vm_request_size(conn, (uint32_t)width, (uint32_t)height);
        if (rc != 0) usleep(50000);
    }
    tr_vm_release(conn);
    return rc;
}

static void deliver(tr_capture_t *cap) {
    uint32_t w = 0, h = 0;
    bool cursor_drawn = false;
    /* TR_PVE_NO_DAMAGE=1: always copy and convert whole frames (A/B measurements, debugging). */
    static int no_damage = -1;
    if (no_damage < 0) {
        const char *e = getenv("TR_PVE_NO_DAMAGE");
        no_damage = e && e[0] && strcmp(e, "0") != 0;
    }
    if (tr_vm_copy_frame(cap->conn, &cap->buf, &cap->cap, &w, &h, &cursor_drawn, no_damage ? NULL : &cap->view) == 0 ||
        w == 0 ||
        h == 0) {
        return;
    }
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = w;
    f.height = h;
    f.stride = w * 4u;
    f.drm_format = TR_FOURCC('X', 'R', '2', '4');
    f.dmabuf_fd = -1;
    f.shm_data = cap->buf;
    f.shm_size = (size_t)w * h * 4u;
    f.pts_us = now_us();
    f.cursor_state = cursor_drawn ? TR_CURSOR_IN_FRAME : TR_CURSOR_NOT_IN_FRAME;
    /* Rows that differ from the previous frame, so the encoder can skip converting the rest. */
    f.damage_valid = !no_damage && cap->view.valid;
    f.damage_y0 = cap->view.y0;
    f.damage_y1 = cap->view.y1;
    cap->on_frame(&f, cap->userdata);
}

static void *pacer_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;
    const int64_t interval_us = 1000000 / (cap->fps > 0 ? cap->fps : 30);
    uint64_t delivered_seq = 0;
    int64_t last_us = 0;
    while (!atomic_load(&cap->stop)) {
        int64_t t = now_us();
        int64_t until_keepalive = last_us + KEEPALIVE_MS * 1000 - t;
        int wait_ms = until_keepalive > 0 ? (int)(until_keepalive / 1000) + 1 : 0;
        if (wait_ms > KEEPALIVE_MS) wait_ms = KEEPALIVE_MS;
        uint64_t seq = tr_vm_wait_update(cap->conn, delivered_seq, wait_ms);
        if (atomic_load(&cap->stop)) break;
        t = now_us();
        bool changed = seq != delivered_seq;
        bool settle = atomic_exchange(&cap->settle, false);
        bool keepalive = t - last_us >= KEEPALIVE_MS * 1000;
        if (!changed && !settle && !keepalive) continue;
        if (changed && !settle) {
            /* Rate-limit to the session fps; coalesce updates that arrive faster. */
            int64_t early = last_us + interval_us - t;
            if (early > 0) {
                usleep((useconds_t)early);
                if (atomic_load(&cap->stop)) break;
                seq = tr_vm_wait_update(cap->conn, seq, 0); /* pick up the latest seq, no wait */
            }
        }
        /* Pace from the start of each delivery: stamping after it would add the copy + encode
         * time to every frame period (16.7 ms + ~7 ms capped 60 fps sessions at ~42 fps). */
        last_us = now_us();
        deliver(cap);
        delivered_seq = seq;
    }
    return NULL;
}

tr_capture_t *tr_capture_create(const char *display_id, int target_fps, tr_frame_cb on_frame, void *userdata) {
    if (!on_frame) return NULL;
    char id[64] = {0};
    if (display_id && display_id[0]) {
        snprintf(id, sizeof(id), "%s", display_id);
    } else {
        tr_display_t d[1];
        if (tr_capture_list_displays(d, 1) < 1) return NULL;
        snprintf(id, sizeof(id), "%s", d[0].id);
    }
    tr_vm_conn_t *conn = tr_vm_acquire(id);
    if (!conn) return NULL;
    tr_capture_t *cap = (tr_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) {
        tr_vm_release(conn);
        return NULL;
    }
    snprintf(cap->display_id, sizeof(cap->display_id), "%s", id);
    cap->fps = target_fps > 0 ? target_fps : 30;
    cap->on_frame = on_frame;
    cap->userdata = userdata;
    cap->conn = conn;
    atomic_init(&cap->stop, false);
    atomic_init(&cap->settle, true);
    return cap;
}

int tr_capture_start(tr_capture_t *cap) {
    if (!cap || cap->started) return -1;
    atomic_store(&cap->stop, false);
    if (pthread_create(&cap->thread, NULL, pacer_main, cap) != 0) return -1;
    cap->started = true;
    return 0;
}

void tr_capture_stop(tr_capture_t *cap) {
    if (!cap || !cap->started) return;
    atomic_store(&cap->stop, true);
    pthread_join(cap->thread, NULL);
    cap->started = false;
}

void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    if (cap) cap->show_cursor = show; /* guest cursor is part of the VNC framebuffer or absent */
}

void tr_capture_disable_dmabuf(tr_capture_t *cap) {
    (void)cap; /* VNC frames are always SHM */
}

void tr_capture_request_settle(tr_capture_t *cap) {
    if (cap) atomic_store(&cap->settle, true);
}

void tr_capture_destroy(tr_capture_t *cap) {
    if (!cap) return;
    tr_capture_stop(cap);
    tr_vm_release(cap->conn);
    free(cap->buf);
    free(cap);
}
