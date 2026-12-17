/*
 * tr_input.h implementation that injects viewer input into a VM over RFB:
 * absolute pointer events and QEMU extended key events (XT scancodes).
 * Linked in place of the Wayland input sources.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_input.h"
#include "keymap.h"
#include "vm.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Pixel delta per wheel click for continuous (trackpad) scrolling. */
#define WHEEL_STEP 100.0
#define WHEEL_MAX_CLICKS 10

enum {
    RFB_BTN_LEFT = 0x01,
    RFB_BTN_MIDDLE = 0x02,
    RFB_BTN_RIGHT = 0x04,
    RFB_WHEEL_UP = 0x08,
    RFB_WHEEL_DOWN = 0x10,
    RFB_WHEEL_LEFT = 0x20,
    RFB_WHEEL_RIGHT = 0x40,
    RFB_BTN_BACK = 0x80,
};

struct tr_input {
    pthread_mutex_t mu;
    tr_vm_conn_t *conn;
    char display_id[64];
    uint16_t x;
    uint16_t y;
    uint8_t buttons;
    double wheel_acc_x;
    double wheel_acc_y;
    uint64_t held[4]; /* bitset of pressed XT codes (0..255) */
    uint32_t held_sym[256];
    uint8_t synth_mods; /* TR_MOD_* bits pressed by us to honour the viewer's modifier mask */
};

/* Left/right scancodes and fallback keysyms per TR_MOD_* bit (shift, ctrl, alt, meta). */
static const struct {
    uint8_t bit;
    uint8_t left;
    uint8_t right;
    uint32_t sym;
} k_mods[] = {
    { TR_MOD_SHIFT, 0x2a, 0x36, 0xffe1 },
    { TR_MOD_CTRL, 0x1d, 0x9d, 0xffe3 },
    { TR_MOD_ALT, 0x38, 0xb8, 0xffe9 },
    { TR_MOD_META, 0xdb, 0xdc, 0xffeb },
};

static bool held_get(const tr_input_t *in, uint32_t code) {
    return (in->held[code / 64u] >> (code % 64u)) & 1u;
}

static void held_set(tr_input_t *in, uint32_t code, uint32_t sym, bool down) {
    uint64_t bit = 1ull << (code % 64u);
    if (down) {
        in->held[code / 64u] |= bit;
        in->held_sym[code] = sym;
    } else {
        in->held[code / 64u] &= ~bit;
    }
}

static bool is_modifier_code(uint32_t xt) {
    for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); ++i) {
        if (xt == k_mods[i].left || xt == k_mods[i].right) return true;
    }
    return false;
}

/* The viewer sends the modifier state with every key (touch keyboards send no separate
 * Shift/Ctrl events). Press the left variant of any required modifier that is not already
 * held, so scancode injection produces the same character the user saw. */
static void sync_mods_for_key_locked(tr_input_t *in, uint8_t mods) {
    for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); ++i) {
        bool want = (mods & k_mods[i].bit) != 0;
        bool physical = held_get(in, k_mods[i].left) || held_get(in, k_mods[i].right);
        if (want && !physical) {
            tr_vm_key(in->conn, k_mods[i].sym, k_mods[i].left, true);
            held_set(in, k_mods[i].left, k_mods[i].sym, true);
            in->synth_mods |= k_mods[i].bit;
        }
    }
}

static void release_synth_mods_locked(tr_input_t *in) {
    for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); ++i) {
        if (in->synth_mods & k_mods[i].bit) {
            tr_vm_key(in->conn, k_mods[i].sym, k_mods[i].left, false);
            held_set(in, k_mods[i].left, 0, false);
        }
    }
    in->synth_mods = 0;
}

static tr_input_t *input_new(void) {
    tr_input_t *in = (tr_input_t *)calloc(1, sizeof(*in));
    if (!in) return NULL;
    pthread_mutex_init(&in->mu, NULL);
    return in;
}

tr_input_t *tr_input_create(void) {
    return input_new();
}

tr_input_t *tr_input_create_for_display(const char *display_id) {
    tr_input_t *in = input_new();
    if (in) tr_input_set_output(in, display_id);
    return in;
}

static void release_all_locked(tr_input_t *in) {
    if (!in->conn) return;
    for (uint32_t code = 0; code < 256; ++code) {
        if (in->held[code / 64] & (1ull << (code % 64))) {
            tr_vm_key(in->conn, in->held_sym[code], code, false);
        }
    }
    memset(in->held, 0, sizeof(in->held));
    in->synth_mods = 0;
    if (in->buttons) {
        in->buttons = 0;
        tr_vm_pointer(in->conn, in->x, in->y, 0);
    }
    in->wheel_acc_x = in->wheel_acc_y = 0.0;
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) return;
    pthread_mutex_lock(&in->mu);
    const char *id = display_id ? display_id : "";
    if (in->conn && strcmp(in->display_id, id) == 0) {
        pthread_mutex_unlock(&in->mu);
        return;
    }
    release_all_locked(in);
    tr_vm_conn_t *old = in->conn;
    in->conn = id[0] ? tr_vm_acquire(id) : NULL;
    snprintf(in->display_id, sizeof(in->display_id), "%s", id);
    pthread_mutex_unlock(&in->mu);
    if (old) tr_vm_release(old);
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->mu);
    release_all_locked(in);
    tr_vm_conn_t *c = in->conn;
    in->conn = NULL;
    pthread_mutex_unlock(&in->mu);
    if (c) tr_vm_release(c);
    pthread_mutex_destroy(&in->mu);
    free(in);
}

static uint16_t to_px(double norm, uint32_t size) {
    if (!isfinite(norm)) norm = 0.5;
    if (norm < 0.0) norm = 0.0;
    if (norm > 1.0) norm = 1.0;
    if (size < 2u) return 0;
    double v = norm * (double)(size - 1u) + 0.5;
    return (uint16_t)(v > 65535.0 ? 65535.0 : v);
}

void tr_input_mouse_move(tr_input_t *in, double nx, double ny) {
    if (!in) return;
    pthread_mutex_lock(&in->mu);
    if (in->conn) {
        uint32_t w = 0, h = 0;
        tr_vm_size(in->conn, &w, &h);
        if (w && h) {
            in->x = to_px(nx, w);
            in->y = to_px(ny, h);
            tr_vm_pointer(in->conn, in->x, in->y, in->buttons);
        }
    }
    pthread_mutex_unlock(&in->mu);
}

void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    if (!in) return;
    /* DOM MouseEvent.button: 0 left, 1 middle, 2 right, 3 back, 4 forward (unmapped in RFB). */
    static const uint8_t k_map[5] = { RFB_BTN_LEFT, RFB_BTN_MIDDLE, RFB_BTN_RIGHT, RFB_BTN_BACK, 0 };
    if (button_index > 4u || k_map[button_index] == 0) return;
    pthread_mutex_lock(&in->mu);
    uint8_t bit = k_map[button_index];
    if (down) in->buttons |= bit;
    else in->buttons &= (uint8_t)~bit;
    if (in->conn) tr_vm_pointer(in->conn, in->x, in->y, in->buttons);
    pthread_mutex_unlock(&in->mu);
}

static int wheel_clicks(double *acc, double delta) {
    if (!isfinite(delta) || delta == 0.0) return 0;
    int clicks;
    if (fabs(delta) >= 40.0) {
        /* Discrete mouse-wheel notch (~100 px in Chromium): one click per notch. */
        clicks = (int)lround(delta / WHEEL_STEP);
        if (clicks == 0) clicks = delta > 0 ? 1 : -1;
        *acc = 0.0;
    } else {
        *acc += delta;
        clicks = (int)(*acc / WHEEL_STEP);
        *acc -= clicks * WHEEL_STEP;
    }
    if (clicks > WHEEL_MAX_CLICKS) clicks = WHEEL_MAX_CLICKS;
    if (clicks < -WHEEL_MAX_CLICKS) clicks = -WHEEL_MAX_CLICKS;
    return clicks;
}

static void send_clicks_locked(tr_input_t *in, int clicks, uint8_t neg_bit, uint8_t pos_bit) {
    uint8_t bit = clicks > 0 ? pos_bit : neg_bit;
    int n = clicks > 0 ? clicks : -clicks;
    for (int i = 0; i < n; ++i) {
        tr_vm_pointer(in->conn, in->x, in->y, (uint8_t)(in->buttons | bit));
        tr_vm_pointer(in->conn, in->x, in->y, in->buttons);
    }
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in) return;
    pthread_mutex_lock(&in->mu);
    if (in->conn) {
        /* DOM deltaY > 0 scrolls down (RFB button 5), deltaX > 0 scrolls right (button 7). */
        send_clicks_locked(in, wheel_clicks(&in->wheel_acc_y, dy), RFB_WHEEL_UP, RFB_WHEEL_DOWN);
        send_clicks_locked(in, wheel_clicks(&in->wheel_acc_x, dx), RFB_WHEEL_LEFT, RFB_WHEEL_RIGHT);
    }
    pthread_mutex_unlock(&in->mu);
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in) return;
    uint32_t xt = 0, sym = 0;
    if (!tr_pve_keymap_lookup(dom_code, &xt, &sym) || xt > 255u) return;
    pthread_mutex_lock(&in->mu);
    if (in->conn) {
        const bool modifier = is_modifier_code(xt);
        if (down && !modifier) sync_mods_for_key_locked(in, mods);
        held_set(in, xt, sym, down);
        tr_vm_key(in->conn, sym, xt, down);
        if (!down && !modifier) release_synth_mods_locked(in);
        if (modifier && !down) {
            /* A real release of a modifier we had synthesized: it is no longer ours to release. */
            for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); ++i) {
                if (k_mods[i].left == xt) in->synth_mods &= (uint8_t)~k_mods[i].bit;
            }
        }
    }
    pthread_mutex_unlock(&in->mu);
}

void tr_input_release_all(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->mu);
    release_all_locked(in);
    pthread_mutex_unlock(&in->mu);
}

void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    (void)in;
    (void)active;
}

/* Clipboard needs a guest agent (qemu-vdagent); not available over plain VNC in phase 1. */
int tr_clipboard_read(char *mime_out, size_t mime_cap, uint8_t **data_out, size_t *len_out) {
    if (mime_out && mime_cap) mime_out[0] = '\0';
    if (data_out) *data_out = NULL;
    if (len_out) *len_out = 0;
    return -1;
}

int tr_clipboard_write(const char *mime, const uint8_t *data, size_t len) {
    (void)mime; (void)data; (void)len;
    return -1;
}

int tr_drop_target_probe(double norm_x, double norm_y, const char *display_id, tr_drop_target_t *out) {
    (void)norm_x; (void)norm_y; (void)display_id;
    if (out) memset(out, 0, sizeof(*out));
    return -1;
}

int tr_drop_target_resolve_tracked_window(const char *window_id, int rel_x, int rel_y, int orig_w, int orig_h,
                                          double *out_nx, double *out_ny, char *out_display,
                                          size_t out_display_cap) {
    (void)window_id; (void)rel_x; (void)rel_y; (void)orig_w; (void)orig_h;
    (void)out_nx; (void)out_ny;
    if (out_display && out_display_cap) out_display[0] = '\0';
    return -1;
}
