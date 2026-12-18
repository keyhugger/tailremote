#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "qdbus.h"

#include <errno.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define QD_MAX_DIM 16384u
#define QD_MAX_CURSOR 512
#define QD_VM_PATH "/org/qemu/Display1/VM"
#define QD_LISTENER_PATH "/org/qemu/Display1/Listener"
#define QD_IFACE_VM "org.qemu.Display1.VM"
#define QD_IFACE_CONSOLE "org.qemu.Display1.Console"
#define QD_IFACE_KBD "org.qemu.Display1.Keyboard"
#define QD_IFACE_MOUSE "org.qemu.Display1.Mouse"
#define QD_IFACE_LISTENER "org.qemu.Display1.Listener"
#define QD_IFACE_MAP "org.qemu.Display1.Listener.Unix.Map"
#define QD_AUDIO_PATH "/org/qemu/Display1/Audio"
#define QD_AUDIO_LISTENER_PATH "/org/qemu/Display1/AudioOutListener"
#define QD_IFACE_AUDIO "org.qemu.Display1.Audio"
#define QD_IFACE_AUDIO_OUT "org.qemu.Display1.AudioOutListener"
#define QD_CLIPBOARD_PATH "/org/qemu/Display1/Clipboard"
#define QD_IFACE_CLIPBOARD "org.qemu.Display1.Clipboard"
#define QD_MIME_TEXT "text/plain;charset=utf-8"
#define QD_CLIPBOARD_MAX (1u << 20) /* 1 MiB of text either way */
#define QD_AUDIO_RATE 48000u
#define QD_MAX_VOICES 4

/* QEMU InputButton values used by org.qemu.Display1.Mouse. */
enum { QB_LEFT = 0, QB_MIDDLE = 1, QB_RIGHT = 2, QB_WHEEL_UP = 3, QB_WHEEL_DOWN = 4, QB_SIDE = 5,
       QB_WHEEL_LEFT = 7, QB_WHEEL_RIGHT = 8 };

static const char k_listener_xml[] =
    "<node>"
    " <interface name='" QD_IFACE_LISTENER "'>"
    "  <method name='Scanout'><arg type='u' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='u' direction='in'/><arg type='u' direction='in'/><arg type='ay' direction='in'/></method>"
    "  <method name='Update'><arg type='i' direction='in'/><arg type='i' direction='in'/>"
    "   <arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='u' direction='in'/><arg type='ay' direction='in'/></method>"
    "  <method name='ScanoutDMABUF'><arg type='h' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='u' direction='in'/><arg type='u' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='t' direction='in'/><arg type='b' direction='in'/></method>"
    "  <method name='UpdateDMABUF'><arg type='i' direction='in'/><arg type='i' direction='in'/>"
    "   <arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "  <method name='Disable'/>"
    "  <method name='MouseSet'><arg type='i' direction='in'/><arg type='i' direction='in'/>"
    "   <arg type='i' direction='in'/></method>"
    "  <method name='CursorDefine'><arg type='i' direction='in'/><arg type='i' direction='in'/>"
    "   <arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='ay' direction='in'/></method>"
    "  <property name='Interfaces' type='as' access='read'/>"
    " </interface>"
    " <interface name='" QD_IFACE_MAP "'>"
    "  <method name='ScanoutMap'><arg type='h' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='u' direction='in'/><arg type='u' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='u' direction='in'/></method>"
    "  <method name='UpdateMap'><arg type='i' direction='in'/><arg type='i' direction='in'/>"
    "   <arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    " </interface>"
    "</node>";

struct tr_qdbus {
    pthread_t thread;
    bool thread_running;
    GMainContext *ctx;
    GMainLoop *loop;
    GCancellable *cancel;
    GDBusConnection *conn;  /* us -> QEMU */
    GDBusConnection *lconn; /* QEMU -> our Listener */
    guint reg_ids[2];
    guint props_sub;
    int fd;
    int timeout_ms;
    char console_path[64];
    char name[128];

    /* setup handshake with tr_qdbus_connect() */
    pthread_mutex_t setup_mu;
    pthread_cond_t setup_cv;
    int setup_state; /* 0 pending, 1 ok, -1 failed */
    char setup_err[256];
    bool lconn_done;
    bool reg_done;
    bool reg_ok;

    /* picture state, guarded by fb_mu */
    pthread_mutex_t fb_mu;
    uint8_t *fb; /* inline mode: XRGB8888, stride w*4 */
    uint32_t w;
    uint32_t h;
    bool have_scanout;
    bool disabled;
    bool map_mode;
    void *map_base;
    size_t map_len;
    const uint8_t *map_px;
    uint32_t map_stride;
    uint32_t map_fmt;
    tr_damage_t dmg; /* rows written, for consumers' incremental copies */
    int logged_mode; /* 0, or 1 inline / 2 map: last scanout kind written to the log */
    /* hardware cursor */
    uint8_t *cur; /* B,G,R,A bytes */
    int cur_w, cur_h, cur_hx, cur_hy;
    int cur_x, cur_y;
    bool cur_visible;

    atomic_uint_fast64_t seq;
    atomic_bool alive;
    tr_qdbus_update_cb on_update;
    void *userdata;

    /* input state */
    pthread_mutex_t in_mu;
    uint8_t mask;
    uint16_t px, py;
    bool have_pos;
    atomic_bool absolute;

    /* audio + clipboard state, guarded by ext_mu */
    pthread_mutex_t ext_mu;
    GDBusConnection *aconn; /* QEMU -> our AudioOutListener */
    guint areg_id;
    bool aconn_done;
    bool areg_done;
    bool areg_ok;
    bool has_audio;
    tr_qdbus_audio_cb audio_cb;
    void *audio_ud;
    struct {
        bool used;
        uint64_t id;
        uint8_t bits;
        bool is_signed, is_float, be;
        uint32_t freq;
        uint8_t nch;
        uint32_t bpf;
        bool enabled;
        bool mute;
        float vol[2];
        double pos;     /* resampler position relative to the next input chunk */
        float prev[2];  /* last input frame of the previous chunk */
    } voices[QD_MAX_VOICES];
    bool have_active_voice;
    uint64_t active_voice;
    float *cv_buf;
    size_t cv_cap;
    float *rs_buf;
    size_t rs_cap;

    guint creg_id;
    bool creg_done;
    bool creg_ok;
    bool has_clipboard;
    uint32_t cb_serial;
    bool guest_owns;
    bool we_own;
    char *guest_text;
    char *our_text;
    size_t our_len;
    tr_qdbus_clipboard_cb clip_cb;
    void *clip_ud;
};

/* ---------- pixel formats ---------- */

#define PFMT(bpp, type, a, r, g, b) (((uint32_t)(bpp) << 24) | ((uint32_t)(type) << 16) | \
                                     ((uint32_t)(a) << 12) | ((uint32_t)(r) << 8) | ((uint32_t)(g) << 4) | (uint32_t)(b))
#define PT_ARGB 2u
#define PT_ABGR 3u
#define PT_BGRA 8u

static uint32_t fmt_bpp(uint32_t fmt) {
    return (fmt >> 24) / 8u;
}

bool tr_qdbus_convert_row(uint32_t fmt, const uint8_t *s, uint8_t *d, uint32_t w) {
    switch (fmt) {
    case PFMT(32, PT_ARGB, 0, 8, 8, 8): /* x8r8g8b8: LE bytes B,G,R,X */
    case PFMT(32, PT_ARGB, 8, 8, 8, 8): /* a8r8g8b8 */
        memcpy(d, s, (size_t)w * 4u);
        return true;
    case PFMT(32, PT_ABGR, 0, 8, 8, 8): /* x8b8g8r8: R,G,B,X */
    case PFMT(32, PT_ABGR, 8, 8, 8, 8):
        for (uint32_t x = 0; x < w; ++x, s += 4, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 0; }
        return true;
    case PFMT(32, PT_BGRA, 0, 8, 8, 8): /* b8g8r8x8: X,R,G,B */
    case PFMT(32, PT_BGRA, 8, 8, 8, 8):
        for (uint32_t x = 0; x < w; ++x, s += 4, d += 4) { d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = 0; }
        return true;
    case PFMT(24, PT_ARGB, 0, 8, 8, 8): /* r8g8b8 packed: B,G,R */
        for (uint32_t x = 0; x < w; ++x, s += 3, d += 4) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 0; }
        return true;
    case PFMT(24, PT_ABGR, 0, 8, 8, 8): /* b8g8r8 packed: R,G,B */
        for (uint32_t x = 0; x < w; ++x, s += 3, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 0; }
        return true;
    case PFMT(16, PT_ARGB, 0, 5, 6, 5): /* r5g6b5 */
        for (uint32_t x = 0; x < w; ++x, s += 2, d += 4) {
            uint32_t v = (uint32_t)s[0] | ((uint32_t)s[1] << 8);
            uint32_t r = (v >> 11) & 31u, g = (v >> 5) & 63u, b = v & 31u;
            d[0] = (uint8_t)((b << 3) | (b >> 2));
            d[1] = (uint8_t)((g << 2) | (g >> 4));
            d[2] = (uint8_t)((r << 3) | (r >> 2));
            d[3] = 0;
        }
        return true;
    case PFMT(16, PT_ARGB, 0, 5, 5, 5): /* x1r5g5b5 */
        for (uint32_t x = 0; x < w; ++x, s += 2, d += 4) {
            uint32_t v = (uint32_t)s[0] | ((uint32_t)s[1] << 8);
            uint32_t r = (v >> 10) & 31u, g = (v >> 5) & 31u, b = v & 31u;
            d[0] = (uint8_t)((b << 3) | (b >> 2));
            d[1] = (uint8_t)((g << 3) | (g >> 2));
            d[2] = (uint8_t)((r << 3) | (r >> 2));
            d[3] = 0;
        }
        return true;
    default:
        return false;
    }
}

/* ---------- helpers ---------- */

static void bump(tr_qdbus_t *q) {
    atomic_fetch_add(&q->seq, 1);
    if (q->on_update) q->on_update(q->userdata);
}

static void drop_map_locked(tr_qdbus_t *q) {
    if (q->map_base) munmap(q->map_base, q->map_len);
    q->map_base = NULL;
    q->map_len = 0;
    q->map_px = NULL;
    q->map_mode = false;
}

/* Rows the cursor is drawn into (nothing when hidden). */
static void mark_cursor_locked(tr_qdbus_t *q) {
    if (!q->cur || !q->cur_visible) return;
    int64_t oy = (int64_t)q->cur_y - q->cur_hy;
    tr_damage_mark(&q->dmg, oy, oy + q->cur_h);
}

/* One log line when the scanout kind changes (field reports: which QEMU path is in use). */
static void log_mode(tr_qdbus_t *q, int mode, uint32_t w, uint32_t h, uint32_t fmt) {
    if (q->logged_mode == mode) return;
    q->logged_mode = mode;
    fprintf(stderr, "[qdbus] %s: %ux%u %s scanout (pixel format 0x%08x)\n", q->name[0] ? q->name : "vm", w, h,
            mode == 2 ? "shared-memory (QEMU >= 9)" : "inline", fmt);
}

static bool valid_dims(uint32_t w, uint32_t h) {
    return w > 0 && h > 0 && w <= QD_MAX_DIM && h <= QD_MAX_DIM;
}

/* ---------- Listener method handlers (D-Bus thread) ---------- */

/*
 * Some guests (e.g. virtio-gpu under QEMU 8.x) are presented as a full Scanout per frame even
 * when little changed. For a same-size picture, compare row by row and rewrite (and mark as
 * damaged) only rows that differ, so consumers copy and convert just those. This also reuses
 * the buffer: a fresh 4+ MB allocation per frame costs page faults and zeroing. Returns false
 * when the picture can't be reused (first scanout, new size, shared-map mode).
 */
static bool scanout_in_place(tr_qdbus_t *q, const uint8_t *px, uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt,
                             const char **bad) {
    uint8_t *tmp = (uint8_t *)malloc((size_t)w * 4u);
    if (!tmp) return false;
    bool done = false;
    pthread_mutex_lock(&q->fb_mu);
    if (q->fb && !q->map_mode && q->have_scanout && q->w == w && q->h == h && q->dmg.gen && q->dmg.h == h) {
        done = true;
        int64_t run = -1; /* start of the current run of changed rows */
        for (uint32_t y = 0; y <= h; ++y) {
            bool changed = false;
            if (y < h) {
                if (!tr_qdbus_convert_row(fmt, px + (size_t)y * stride, tmp, w)) {
                    *bad = "unsupported pixel format";
                    break;
                }
                uint8_t *row = q->fb + (size_t)y * w * 4u;
                if (memcmp(row, tmp, (size_t)w * 4u) != 0) {
                    memcpy(row, tmp, (size_t)w * 4u);
                    changed = true;
                }
            }
            if (changed && run < 0) run = y;
            if (!changed && run >= 0) {
                tr_damage_mark(&q->dmg, run, y);
                run = -1;
            }
        }
        if (run >= 0) tr_damage_mark(&q->dmg, run, h);
        q->disabled = false;
    }
    pthread_mutex_unlock(&q->fb_mu);
    free(tmp);
    return done;
}

static const char *on_scanout(tr_qdbus_t *q, GVariant *p) {
    guint32 w, h, stride, fmt;
    GVariant *data = NULL;
    g_variant_get(p, "(uuuu@ay)", &w, &h, &stride, &fmt, &data);
    gsize len = 0;
    const uint8_t *px = g_variant_get_fixed_array(data, &len, 1);
    const char *bad = NULL;
    uint32_t bpp = fmt_bpp(fmt);
    if (!valid_dims(w, h) || bpp == 0 || stride < w * bpp || len < (gsize)stride * (h - 1u) + (gsize)w * bpp) {
        bad = "invalid scanout";
    } else if (scanout_in_place(q, px, w, h, stride, fmt, &bad)) {
        /* Same size as the current picture: only the rows that differ were rewritten. */
    } else {
        uint8_t *nfb = (uint8_t *)malloc((size_t)w * h * 4u);
        if (!nfb) {
            bad = "out of memory";
        } else {
            bool ok = true;
            for (uint32_t y = 0; y < h && ok; ++y) {
                ok = tr_qdbus_convert_row(fmt, px + (size_t)y * stride, nfb + (size_t)y * w * 4u, w);
            }
            if (!ok) {
                free(nfb);
                bad = "unsupported pixel format";
            } else {
                pthread_mutex_lock(&q->fb_mu);
                if (tr_damage_reset(&q->dmg, h) != 0) {
                    pthread_mutex_unlock(&q->fb_mu);
                    free(nfb);
                    g_variant_unref(data);
                    return "out of memory";
                }
                drop_map_locked(q);
                free(q->fb);
                q->fb = nfb;
                q->w = w;
                q->h = h;
                q->have_scanout = true;
                q->disabled = false;
                pthread_mutex_unlock(&q->fb_mu);
            }
        }
    }
    g_variant_unref(data);
    if (!bad) {
        log_mode(q, 1, w, h, fmt);
        bump(q);
    }
    return bad;
}

static const char *on_update(tr_qdbus_t *q, GVariant *p) {
    gint32 x, y, w, h;
    guint32 stride, fmt;
    GVariant *data = NULL;
    g_variant_get(p, "(iiiiuu@ay)", &x, &y, &w, &h, &stride, &fmt, &data);
    gsize len = 0;
    const uint8_t *px = g_variant_get_fixed_array(data, &len, 1);
    const char *bad = NULL;
    uint32_t bpp = fmt_bpp(fmt);
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || bpp == 0 || stride < (uint32_t)w * bpp ||
        len < (gsize)stride * (uint32_t)(h - 1) + (gsize)w * bpp) {
        bad = "invalid update";
    } else {
        pthread_mutex_lock(&q->fb_mu);
        if (q->fb && !q->map_mode && (uint32_t)x < q->w && (uint32_t)y < q->h) {
            uint32_t cw = (uint32_t)x + (uint32_t)w > q->w ? q->w - (uint32_t)x : (uint32_t)w;
            uint32_t ch = (uint32_t)y + (uint32_t)h > q->h ? q->h - (uint32_t)y : (uint32_t)h;
            for (uint32_t r = 0; r < ch; ++r) {
                if (!tr_qdbus_convert_row(fmt, px + (size_t)r * stride,
                                          q->fb + ((size_t)(y + (int)r) * q->w + (size_t)x) * 4u, cw)) {
                    bad = "unsupported pixel format";
                    break;
                }
            }
            tr_damage_mark(&q->dmg, y, (int64_t)y + ch);
        }
        pthread_mutex_unlock(&q->fb_mu);
    }
    g_variant_unref(data);
    if (!bad) bump(q);
    return bad;
}

static const char *on_scanout_map(tr_qdbus_t *q, GDBusMethodInvocation *inv, GVariant *p) {
    gint32 handle;
    guint32 offset, w, h, stride, fmt;
    g_variant_get(p, "(huuuuu)", &handle, &offset, &w, &h, &stride, &fmt);
    uint32_t bpp = fmt_bpp(fmt);
    if (!valid_dims(w, h) || bpp == 0 || stride < w * bpp) return "invalid scanout map";
    uint8_t probe[4 * 4];
    if (!tr_qdbus_convert_row(fmt, probe, probe, 1)) return "unsupported pixel format";
    GUnixFDList *fds = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(inv));
    if (!fds) return "missing fd";
    GError *e = NULL;
    int fd = g_unix_fd_list_get(fds, handle, &e);
    if (fd < 0) {
        g_clear_error(&e);
        return "bad fd";
    }
    size_t need = (size_t)offset + (size_t)stride * h;
    struct stat st;
    /* Map only what the fd really holds: a short file would SIGBUS on access. */
    if (fstat(fd, &st) != 0 || st.st_size < 0 || (size_t)st.st_size < need) {
        close(fd);
        return "map smaller than scanout";
    }
    void *base = mmap(NULL, need, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (base == MAP_FAILED) return "mmap failed";
    pthread_mutex_lock(&q->fb_mu);
    if (tr_damage_reset(&q->dmg, h) != 0) {
        pthread_mutex_unlock(&q->fb_mu);
        munmap(base, need);
        return "out of memory";
    }
    drop_map_locked(q);
    free(q->fb);
    q->fb = NULL;
    q->map_base = base;
    q->map_len = need;
    q->map_px = (const uint8_t *)base + offset;
    q->map_stride = stride;
    q->map_fmt = fmt;
    q->map_mode = true;
    q->w = w;
    q->h = h;
    q->have_scanout = true;
    q->disabled = false;
    pthread_mutex_unlock(&q->fb_mu);
    log_mode(q, 2, w, h, fmt);
    bump(q);
    return NULL;
}

static const char *on_cursor_define(tr_qdbus_t *q, GVariant *p) {
    gint32 w, h, hx, hy;
    GVariant *data = NULL;
    g_variant_get(p, "(iiii@ay)", &w, &h, &hx, &hy, &data);
    gsize len = 0;
    const uint8_t *px = g_variant_get_fixed_array(data, &len, 1);
    const char *bad = NULL;
    if (w <= 0 || h <= 0 || w > QD_MAX_CURSOR || h > QD_MAX_CURSOR || len < (gsize)w * (gsize)h * 4u) {
        bad = "invalid cursor";
    } else {
        uint8_t *c = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
        if (!c) {
            bad = "out of memory";
        } else {
            memcpy(c, px, (size_t)w * (size_t)h * 4u);
            pthread_mutex_lock(&q->fb_mu);
            mark_cursor_locked(q); /* where the old shape was drawn */
            free(q->cur);
            q->cur = c;
            q->cur_w = w;
            q->cur_h = h;
            q->cur_hx = hx;
            q->cur_hy = hy;
            mark_cursor_locked(q);
            pthread_mutex_unlock(&q->fb_mu);
        }
    }
    g_variant_unref(data);
    if (!bad) bump(q);
    return bad;
}

static void listener_method(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                            const gchar *method, GVariant *p, GDBusMethodInvocation *inv, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface;
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    const char *bad = NULL;
    if (strcmp(method, "Scanout") == 0) {
        bad = on_scanout(q, p);
    } else if (strcmp(method, "Update") == 0) {
        bad = on_update(q, p);
    } else if (strcmp(method, "ScanoutMap") == 0) {
        bad = on_scanout_map(q, inv, p);
    } else if (strcmp(method, "UpdateMap") == 0) {
        /* Pixels are already in the shared map; note which rows changed. */
        gint32 x, y, w, h;
        g_variant_get(p, "(iiii)", &x, &y, &w, &h);
        pthread_mutex_lock(&q->fb_mu);
        if (h > 0) tr_damage_mark(&q->dmg, y, (int64_t)y + h);
        pthread_mutex_unlock(&q->fb_mu);
        bump(q);
    } else if (strcmp(method, "Disable") == 0) {
        pthread_mutex_lock(&q->fb_mu);
        q->disabled = true;
        pthread_mutex_unlock(&q->fb_mu);
        bump(q);
    } else if (strcmp(method, "MouseSet") == 0) {
        gint32 x, y, on;
        g_variant_get(p, "(iii)", &x, &y, &on);
        pthread_mutex_lock(&q->fb_mu);
        bool changed = q->cur_x != x || q->cur_y != y || q->cur_visible != (on != 0);
        if (changed) mark_cursor_locked(q);
        q->cur_x = x;
        q->cur_y = y;
        q->cur_visible = on != 0;
        if (changed) mark_cursor_locked(q);
        bool drawn = q->cur != NULL;
        pthread_mutex_unlock(&q->fb_mu);
        if (changed && drawn) bump(q);
    } else if (strcmp(method, "CursorDefine") == 0) {
        bad = on_cursor_define(q, p);
    } else if (strcmp(method, "ScanoutDMABUF") == 0 || strcmp(method, "UpdateDMABUF") == 0) {
        /* Only with -display dbus,gl=on (tier 2). */
        g_dbus_method_invocation_return_dbus_error(inv, "org.qemu.Display1.Error.NotSupported",
                                                   "DMA-BUF scanouts are not supported by tailremote-pve yet");
        return;
    } else {
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
        return;
    }
    if (bad) {
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs", bad);
    } else {
        g_dbus_method_invocation_return_value(inv, NULL);
    }
}

static GVariant *listener_get_property(GDBusConnection *c, const gchar *sender, const gchar *path,
                                       const gchar *iface, const gchar *prop, GError **error, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface; (void)ud;
    if (strcmp(prop, "Interfaces") == 0) {
        const gchar *const ifaces[] = { QD_IFACE_MAP, NULL };
        return g_variant_new_strv(ifaces, -1);
    }
    g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property %s", prop);
    return NULL;
}

static const GDBusInterfaceVTable k_listener_vtable = {
    .method_call = listener_method,
    .get_property = listener_get_property,
};

/* ---------- audio: org.qemu.Display1.AudioOutListener (D-Bus thread) ---------- */

static const char k_audio_xml[] =
    "<node>"
    " <interface name='" QD_IFACE_AUDIO_OUT "'>"
    "  <method name='Init'><arg type='t' direction='in'/><arg type='y' direction='in'/>"
    "   <arg type='b' direction='in'/><arg type='b' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='y' direction='in'/><arg type='u' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='b' direction='in'/></method>"
    "  <method name='Fini'><arg type='t' direction='in'/></method>"
    "  <method name='SetEnabled'><arg type='t' direction='in'/><arg type='b' direction='in'/></method>"
    "  <method name='SetVolume'><arg type='t' direction='in'/><arg type='b' direction='in'/>"
    "   <arg type='ay' direction='in'/></method>"
    "  <method name='Write'><arg type='t' direction='in'/><arg type='ay' direction='in'/></method>"
    "  <property name='Interfaces' type='as' access='read'/>"
    " </interface>"
    "</node>";

static int voice_slot_locked(tr_qdbus_t *q, uint64_t id) {
    for (int i = 0; i < QD_MAX_VOICES; ++i) {
        if (q->voices[i].used && q->voices[i].id == id) return i;
    }
    return -1;
}

static float read_sample(const uint8_t *p, uint8_t bits, bool is_signed, bool is_float, bool be) {
    if (is_float) {
        uint32_t u;
        memcpy(&u, p, 4);
        if (be) u = __builtin_bswap32(u);
        float f;
        memcpy(&f, &u, 4);
        return f;
    }
    switch (bits) {
    case 8:
        return is_signed ? (float)(int8_t)p[0] / 128.0f : ((float)p[0] - 128.0f) / 128.0f;
    case 16: {
        uint16_t u = be ? (uint16_t)((p[0] << 8) | p[1]) : (uint16_t)(p[0] | (p[1] << 8));
        return is_signed ? (float)(int16_t)u / 32768.0f : ((float)u - 32768.0f) / 32768.0f;
    }
    case 32: {
        uint32_t u = be ? ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]
                        : (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        return is_signed ? (float)((double)(int32_t)u / 2147483648.0)
                         : (float)(((double)u - 2147483648.0) / 2147483648.0);
    }
    default:
        return 0.0f;
    }
}

static bool grow(float **buf, size_t *cap, size_t need) {
    if (*cap >= need) return true;
    float *n = (float *)realloc(*buf, need * sizeof(float));
    if (!n) return false;
    *buf = n;
    *cap = need;
    return true;
}

/* Guest PCM (any QEMU format) -> interleaved stereo float at 48 kHz, volume applied. */
static void on_audio_write(tr_qdbus_t *q, uint64_t id, const uint8_t *data, size_t len) {
    pthread_mutex_lock(&q->ext_mu);
    int i = voice_slot_locked(q, id);
    if (i < 0 || !q->audio_cb) {
        pthread_mutex_unlock(&q->ext_mu);
        return;
    }
    /* One playback stream at a time (a VM normally has one sound card output). */
    if (!q->have_active_voice || voice_slot_locked(q, q->active_voice) < 0) {
        q->active_voice = id;
        q->have_active_voice = true;
    }
    if (q->active_voice != id) {
        pthread_mutex_unlock(&q->ext_mu);
        return;
    }
    typeof(q->voices[0]) *v = &q->voices[i];
    size_t n = len / v->bpf;
    if (n == 0 || !grow(&q->cv_buf, &q->cv_cap, n * 2)) {
        pthread_mutex_unlock(&q->ext_mu);
        return;
    }
    const uint32_t bytes = v->bits / 8u;
    const float g0 = v->mute ? 0.0f : v->vol[0], g1 = v->mute ? 0.0f : v->vol[1];
    for (size_t f = 0; f < n; ++f) {
        const uint8_t *fr = data + f * v->bpf;
        float l = read_sample(fr, v->bits, v->is_signed, v->is_float, v->be);
        float rr = v->nch > 1 ? read_sample(fr + bytes, v->bits, v->is_signed, v->is_float, v->be) : l;
        q->cv_buf[f * 2] = l * g0;
        q->cv_buf[f * 2 + 1] = rr * g1;
    }
    const float *out = q->cv_buf;
    size_t out_frames = n;
    if (v->freq != QD_AUDIO_RATE) {
        /* Linear interpolation; position carries across chunks so there are no seams. */
        const double step = (double)v->freq / (double)QD_AUDIO_RATE;
        size_t max_out = (size_t)((double)n / step) + 2;
        if (!grow(&q->rs_buf, &q->rs_cap, max_out * 2)) {
            pthread_mutex_unlock(&q->ext_mu);
            return;
        }
        size_t o = 0;
        double pos = v->pos;
        while (pos < (double)(n - 1) && o < max_out) {
            long idx = (long)(pos < 0 ? -1 : pos);
            double frac = pos - (double)idx;
            for (int c = 0; c < 2; ++c) {
                float s0 = idx < 0 ? v->prev[c] : q->cv_buf[(size_t)idx * 2 + (size_t)c];
                float s1 = q->cv_buf[(size_t)(idx + 1) * 2 + (size_t)c];
                q->rs_buf[o * 2 + (size_t)c] = s0 + (float)((s1 - s0) * frac);
            }
            ++o;
            pos += step;
        }
        v->pos = pos - (double)n;
        v->prev[0] = q->cv_buf[(n - 1) * 2];
        v->prev[1] = q->cv_buf[(n - 1) * 2 + 1];
        out = q->rs_buf;
        out_frames = o;
    }
    tr_qdbus_audio_cb cb = q->audio_cb;
    void *ud = q->audio_ud;
    /* Sink runs under ext_mu: it is the VM registry's fan-out, which outlives this source. */
    if (out_frames) cb(out, out_frames, ud);
    pthread_mutex_unlock(&q->ext_mu);
}

static void audio_method(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                         const gchar *method, GVariant *p, GDBusMethodInvocation *inv, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface;
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    if (strcmp(method, "Init") == 0) {
        guint64 id;
        guchar bits, nch;
        gboolean is_signed, is_float, be;
        guint32 freq, bpf, bps;
        g_variant_get(p, "(tybbuyuub)", &id, &bits, &is_signed, &is_float, &freq, &nch, &bpf, &bps, &be);
        (void)bps;
        bool ok = (bits == 8 || bits == 16 || bits == 32) && (!is_float || bits == 32) && nch >= 1 && nch <= 8 &&
                  bpf == (guint32)nch * bits / 8u && freq >= 8000 && freq <= 192000;
        if (!ok) {
            g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs",
                                                       "unsupported audio format");
            return;
        }
        pthread_mutex_lock(&q->ext_mu);
        int i = voice_slot_locked(q, id);
        for (int k = 0; i < 0 && k < QD_MAX_VOICES; ++k) {
            if (!q->voices[k].used) i = k;
        }
        if (i >= 0) {
            memset(&q->voices[i], 0, sizeof(q->voices[i]));
            q->voices[i].used = true;
            q->voices[i].id = id;
            q->voices[i].bits = bits;
            q->voices[i].is_signed = is_signed;
            q->voices[i].is_float = is_float;
            q->voices[i].be = be;
            q->voices[i].freq = freq;
            q->voices[i].nch = nch;
            q->voices[i].bpf = bpf;
            q->voices[i].enabled = true;
            q->voices[i].vol[0] = q->voices[i].vol[1] = 1.0f;
        }
        pthread_mutex_unlock(&q->ext_mu);
    } else if (strcmp(method, "Fini") == 0) {
        guint64 id;
        g_variant_get(p, "(t)", &id);
        pthread_mutex_lock(&q->ext_mu);
        int i = voice_slot_locked(q, id);
        if (i >= 0) q->voices[i].used = false;
        pthread_mutex_unlock(&q->ext_mu);
    } else if (strcmp(method, "SetEnabled") == 0) {
        guint64 id;
        gboolean en;
        g_variant_get(p, "(tb)", &id, &en);
        pthread_mutex_lock(&q->ext_mu);
        int i = voice_slot_locked(q, id);
        if (i >= 0) q->voices[i].enabled = en;
        pthread_mutex_unlock(&q->ext_mu);
    } else if (strcmp(method, "SetVolume") == 0) {
        guint64 id;
        gboolean mute;
        GVariant *vol = NULL;
        g_variant_get(p, "(tb@ay)", &id, &mute, &vol);
        gsize nv = 0;
        const guchar *vv = g_variant_get_fixed_array(vol, &nv, 1);
        pthread_mutex_lock(&q->ext_mu);
        int i = voice_slot_locked(q, id);
        if (i >= 0) {
            q->voices[i].mute = mute;
            for (int c = 0; c < 2; ++c) q->voices[i].vol[c] = nv ? (float)vv[nv > (gsize)c ? c : 0] / 255.0f : 1.0f;
        }
        pthread_mutex_unlock(&q->ext_mu);
        g_variant_unref(vol);
    } else if (strcmp(method, "Write") == 0) {
        guint64 id;
        GVariant *data = NULL;
        g_variant_get(p, "(t@ay)", &id, &data);
        gsize len = 0;
        const guchar *bytes = g_variant_get_fixed_array(data, &len, 1);
        on_audio_write(q, id, bytes, len);
        g_variant_unref(data);
    } else {
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
        return;
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *empty_interfaces_property(GDBusConnection *c, const gchar *sender, const gchar *path,
                                           const gchar *iface, const gchar *prop, GError **error, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface; (void)ud;
    if (strcmp(prop, "Interfaces") == 0) return g_variant_new_strv(NULL, 0);
    g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property %s", prop);
    return NULL;
}

static const GDBusInterfaceVTable k_audio_vtable = {
    .method_call = audio_method,
    .get_property = empty_interfaces_property,
};

/* ---------- clipboard: org.qemu.Display1.Clipboard peer (D-Bus thread) ---------- */

static const char k_clipboard_xml[] =
    "<node>"
    " <interface name='" QD_IFACE_CLIPBOARD "'>"
    "  <method name='Register'/>"
    "  <method name='Unregister'/>"
    "  <method name='Grab'><arg type='u' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='as' direction='in'/></method>"
    "  <method name='Release'><arg type='u' direction='in'/></method>"
    "  <method name='Request'><arg type='u' direction='in'/><arg type='as' direction='in'/>"
    "   <arg type='s' direction='out'/><arg type='ay' direction='out'/></method>"
    "  <property name='Interfaces' type='as' access='read'/>"
    " </interface>"
    "</node>";

static bool is_text_mime(const char *m) {
    return strcmp(m, QD_MIME_TEXT) == 0 || strcmp(m, "text/plain") == 0;
}

static void on_guest_text(GObject *src, GAsyncResult *res, gpointer ud) {
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    GError *e = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
    if (!r) {
        g_clear_error(&e);
        return;
    }
    const gchar *mime = NULL;
    GVariant *data = NULL;
    g_variant_get(r, "(&s@ay)", &mime, &data);
    gsize len = 0;
    const guchar *bytes = g_variant_get_fixed_array(data, &len, 1);
    while (len > 0 && bytes[len - 1] == 0) --len; /* vdagent text may carry a trailing NUL */
    char *text = NULL;
    if (is_text_mime(mime) && len <= QD_CLIPBOARD_MAX) {
        text = (char *)malloc(len + 1);
        if (text) {
            memcpy(text, bytes, len);
            text[len] = '\0';
        }
    }
    g_variant_unref(data);
    g_variant_unref(r);
    if (!text) return;
    pthread_mutex_lock(&q->ext_mu);
    bool still_guest = q->guest_owns;
    if (still_guest) {
        free(q->guest_text);
        q->guest_text = text;
        text = NULL;
    }
    tr_qdbus_clipboard_cb cb = q->clip_cb;
    void *cud = q->clip_ud;
    pthread_mutex_unlock(&q->ext_mu);
    free(text);
    if (still_guest && cb) cb(cud);
}

static void clipboard_method(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                             const gchar *method, GVariant *p, GDBusMethodInvocation *inv, gpointer ud) {
    (void)sender; (void)path; (void)iface;
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    if (strcmp(method, "Grab") == 0) {
        guint32 sel, serial;
        const gchar **mimes = NULL;
        g_variant_get(p, "(uu^a&s)", &sel, &serial, &mimes);
        bool has_text = false;
        for (int i = 0; mimes && mimes[i]; ++i) has_text = has_text || is_text_mime(mimes[i]);
        g_free(mimes);
        bool fetch = false;
        pthread_mutex_lock(&q->ext_mu);
        /* Highest serial owns the clipboard; stale grabs are discarded (QEMU protocol). */
        if (sel == 0 && serial >= q->cb_serial) {
            q->cb_serial = serial;
            q->guest_owns = true;
            q->we_own = false;
            fetch = has_text;
        }
        pthread_mutex_unlock(&q->ext_mu);
        if (fetch) {
            const gchar *want[] = { QD_MIME_TEXT, "text/plain", NULL };
            g_dbus_connection_call(c, NULL, QD_CLIPBOARD_PATH, QD_IFACE_CLIPBOARD, "Request",
                                   g_variant_new("(u^as)", 0u, want), G_VARIANT_TYPE("(say)"),
                                   G_DBUS_CALL_FLAGS_NONE, 5000, NULL, on_guest_text, q);
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (strcmp(method, "Release") == 0) {
        guint32 sel;
        g_variant_get(p, "(u)", &sel);
        pthread_mutex_lock(&q->ext_mu);
        if (sel == 0) q->guest_owns = false;
        pthread_mutex_unlock(&q->ext_mu);
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (strcmp(method, "Request") == 0) {
        guint32 sel;
        const gchar **mimes = NULL;
        g_variant_get(p, "(u^a&s)", &sel, &mimes);
        bool wants_text = false;
        for (int i = 0; mimes && mimes[i]; ++i) wants_text = wants_text || is_text_mime(mimes[i]);
        g_free(mimes);
        pthread_mutex_lock(&q->ext_mu);
        if (sel == 0 && q->we_own && q->our_text && wants_text) {
            GVariant *data = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, q->our_text, q->our_len, 1);
            pthread_mutex_unlock(&q->ext_mu);
            g_dbus_method_invocation_return_value(inv, g_variant_new("(s@ay)", QD_MIME_TEXT, data));
        } else {
            pthread_mutex_unlock(&q->ext_mu);
            g_dbus_method_invocation_return_dbus_error(inv, "org.qemu.Display1.Error.Failed", "no clipboard data");
        }
    } else if (strcmp(method, "Register") == 0 || strcmp(method, "Unregister") == 0) {
        pthread_mutex_lock(&q->ext_mu);
        q->guest_owns = false;
        q->cb_serial = 0;
        pthread_mutex_unlock(&q->ext_mu);
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
    }
}

static const GDBusInterfaceVTable k_clipboard_vtable = {
    .method_call = clipboard_method,
    .get_property = empty_interfaces_property,
};

/* ---------- connection lifecycle (D-Bus thread) ---------- */

static void on_closed(GDBusConnection *c, gboolean remote, GError *e, gpointer ud) {
    (void)c; (void)remote; (void)e;
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    if (atomic_exchange(&q->alive, false) && q->on_update) q->on_update(q->userdata);
}

static void on_props_changed(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                             const gchar *signal, GVariant *p, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface; (void)signal;
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    const gchar *changed_iface = NULL;
    GVariant *changed = NULL;
    g_variant_get(p, "(&s@a{sv}as)", &changed_iface, &changed, NULL);
    if (changed_iface && strcmp(changed_iface, QD_IFACE_MOUSE) == 0) {
        gboolean abs_v;
        if (g_variant_lookup(changed, "IsAbsolute", "b", &abs_v)) atomic_store(&q->absolute, abs_v != 0);
    }
    g_variant_unref(changed);
}

static void on_lconn_ready(GObject *src, GAsyncResult *res, gpointer ud) {
    (void)src;
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    GError *e = NULL;
    q->lconn = g_dbus_connection_new_finish(res, &e);
    if (q->lconn) {
        static GDBusNodeInfo *node = NULL;
        static gsize once = 0;
        if (g_once_init_enter(&once)) {
            node = g_dbus_node_info_new_for_xml(k_listener_xml, NULL);
            g_once_init_leave(&once, 1);
        }
        for (int i = 0; i < 2 && node; ++i) {
            q->reg_ids[i] = g_dbus_connection_register_object(q->lconn, QD_LISTENER_PATH, node->interfaces[i],
                                                              &k_listener_vtable, q, NULL, &e);
            if (!q->reg_ids[i]) break;
        }
        g_signal_connect(q->lconn, "closed", G_CALLBACK(on_closed), q);
        /* Process QEMU's calls only now that the Listener object exists. */
        g_dbus_connection_start_message_processing(q->lconn);
    }
    if (e) {
        snprintf(q->setup_err, sizeof(q->setup_err), "listener connection: %s", e->message);
        g_error_free(e);
    }
    q->lconn_done = true;
}

static void on_register_done(GObject *src, GAsyncResult *res, gpointer ud) {
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    GError *e = NULL;
    GVariant *r = g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(src), NULL, res, &e);
    if (r) {
        q->reg_ok = true;
        g_variant_unref(r);
    } else {
        snprintf(q->setup_err, sizeof(q->setup_err), "RegisterListener: %s", e ? e->message : "failed");
        g_clear_error(&e);
    }
    q->reg_done = true;
}

static GVariant *get_prop(tr_qdbus_t *q, const char *path, const char *iface, const char *prop, GError **e) {
    GVariant *r = g_dbus_connection_call_sync(q->conn, NULL, path, "org.freedesktop.DBus.Properties", "Get",
                                              g_variant_new("(ss)", iface, prop), G_VARIANT_TYPE("(v)"),
                                              G_DBUS_CALL_FLAGS_NONE, q->timeout_ms, q->cancel, e);
    if (!r) return NULL;
    GVariant *v = NULL;
    g_variant_get(r, "(v)", &v);
    g_variant_unref(r);
    return v;
}

/* TR_QDBUS_DEBUG=1 explains why optional features (audio, clipboard) are off. */
static void dbg(const char *what, const GError *e) {
    static int on = -1;
    if (on < 0) on = getenv("TR_QDBUS_DEBUG") != NULL;
    if (on) fprintf(stderr, "[qdbus] %s: %s\n", what, e ? e->message : "failed");
}

static void on_clipboard_registered(GObject *src, GAsyncResult *res, gpointer ud) {
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    GError *e = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
    if (r) {
        g_variant_unref(r);
        pthread_mutex_lock(&q->ext_mu);
        q->has_clipboard = true;
        pthread_mutex_unlock(&q->ext_mu);
    } else {
        dbg("clipboard Register", e);
        g_clear_error(&e);
    }
    q->creg_ok = r != NULL;
    q->creg_done = true;
}

/* Optional: QEMU exports a Clipboard object; it only carries data with a guest agent
 * (qemu-vdagent chardev, e.g. Proxmox `vga: ...,clipboard=vnc`, plus spice-vdagent in the guest). */
static void setup_clipboard(tr_qdbus_t *q) {
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(k_clipboard_xml, NULL);
    if (!node) return;
    q->creg_id = g_dbus_connection_register_object(q->conn, QD_CLIPBOARD_PATH, node->interfaces[0],
                                                   &k_clipboard_vtable, q, NULL, NULL);
    g_dbus_node_info_unref(node);
    if (!q->creg_id) return;
    /* Asynchronous on purpose: QEMU calls back into our Clipboard object (to build its proxy)
     * before it answers Register, so a blocking call here would deadlock until the timeout. */
    q->creg_done = false;
    g_dbus_connection_call(q->conn, NULL, QD_CLIPBOARD_PATH, QD_IFACE_CLIPBOARD, "Register", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, q->timeout_ms, q->cancel, on_clipboard_registered, q);
    while (!q->creg_done) g_main_context_iteration(q->ctx, TRUE);
    if (!q->creg_ok) {
        g_dbus_connection_unregister_object(q->conn, q->creg_id);
        q->creg_id = 0;
    }
}

static void on_aconn_ready(GObject *src, GAsyncResult *res, gpointer ud) {
    (void)src;
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    GError *e = NULL;
    q->aconn = g_dbus_connection_new_finish(res, &e);
    if (!q->aconn) dbg("audio listener connection", e);
    g_clear_error(&e);
    if (q->aconn) {
        GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(k_audio_xml, NULL);
        if (node) {
            q->areg_id = g_dbus_connection_register_object(q->aconn, QD_AUDIO_LISTENER_PATH, node->interfaces[0],
                                                           &k_audio_vtable, q, NULL, NULL);
            g_dbus_node_info_unref(node);
        }
        g_dbus_connection_start_message_processing(q->aconn);
    }
    q->aconn_done = true;
}

static void on_audio_register_done(GObject *src, GAsyncResult *res, gpointer ud) {
    tr_qdbus_t *q = (tr_qdbus_t *)ud;
    GError *e = NULL;
    GVariant *r = g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(src), NULL, res, &e);
    if (!r) dbg("audio RegisterOutListener", e);
    g_clear_error(&e);
    q->areg_ok = r != NULL;
    if (r) g_variant_unref(r);
    q->areg_done = true;
}

/* Optional: present when the VM has `-audiodev dbus,...` wired to `-display dbus,...,audiodev=`.
 * Same peer-to-peer pattern as the display listener: QEMU is the D-Bus server on the socket. */
static void setup_audio(tr_qdbus_t *q) {
    GError *pe = NULL;
    GVariant *probe = g_dbus_connection_call_sync(q->conn, NULL, QD_AUDIO_PATH, "org.freedesktop.DBus.Properties",
                                                  "Get", g_variant_new("(ss)", QD_IFACE_AUDIO, "Interfaces"),
                                                  NULL, G_DBUS_CALL_FLAGS_NONE, q->timeout_ms, q->cancel, &pe);
    if (!probe) { /* no Audio object: the VM has no D-Bus audio backend */
        dbg("audio probe", pe);
        g_clear_error(&pe);
        return;
    }
    g_variant_unref(probe);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return;
    GSocket *s = g_socket_new_from_fd(sv[0], NULL);
    if (!s) {
        close(sv[0]);
        close(sv[1]);
        return;
    }
    GSocketConnection *sc = g_socket_connection_factory_create_connection(s);
    g_dbus_connection_new(G_IO_STREAM(sc), NULL,
                          G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_DELAY_MESSAGE_PROCESSING,
                          NULL, q->cancel, on_aconn_ready, q);
    g_object_unref(sc);
    g_object_unref(s);
    GUnixFDList *fdl = g_unix_fd_list_new();
    int idx = g_unix_fd_list_append(fdl, sv[1], NULL);
    close(sv[1]);
    g_dbus_connection_call_with_unix_fd_list(q->conn, NULL, QD_AUDIO_PATH, QD_IFACE_AUDIO, "RegisterOutListener",
                                             g_variant_new("(h)", idx), NULL, G_DBUS_CALL_FLAGS_NONE, q->timeout_ms,
                                             fdl, q->cancel, on_audio_register_done, q);
    g_object_unref(fdl);
    while (!(q->aconn_done && q->areg_done)) g_main_context_iteration(q->ctx, TRUE);
    if (q->aconn && q->areg_id && q->areg_ok) {
        pthread_mutex_lock(&q->ext_mu);
        q->has_audio = true;
        pthread_mutex_unlock(&q->ext_mu);
    } else if (q->aconn) {
        if (q->areg_id) g_dbus_connection_unregister_object(q->aconn, q->areg_id);
        q->areg_id = 0;
        g_dbus_connection_close_sync(q->aconn, NULL, NULL);
        g_clear_object(&q->aconn);
    }
}

static int setup(tr_qdbus_t *q) {
    GError *e = NULL;
    GSocket *sock = g_socket_new_from_fd(q->fd, &e);
    if (!sock) {
        snprintf(q->setup_err, sizeof(q->setup_err), "socket: %s", e->message);
        g_error_free(e);
        close(q->fd);
        return -1;
    }
    q->fd = -1; /* owned by sock */
    GSocketConnection *sc = g_socket_connection_factory_create_connection(sock);
    q->conn = g_dbus_connection_new_sync(G_IO_STREAM(sc), NULL, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
                                         NULL, q->cancel, &e);
    g_object_unref(sc);
    g_object_unref(sock);
    if (!q->conn) {
        snprintf(q->setup_err, sizeof(q->setup_err), "D-Bus handshake: %s", e->message);
        g_error_free(e);
        return -1;
    }
    g_signal_connect(q->conn, "closed", G_CALLBACK(on_closed), q);

    GVariant *v = get_prop(q, QD_VM_PATH, QD_IFACE_VM, "Name", &e);
    if (v) {
        snprintf(q->name, sizeof(q->name), "%s", g_variant_get_string(v, NULL));
        g_variant_unref(v);
    } else {
        snprintf(q->setup_err, sizeof(q->setup_err), "VM.Name: %s", e ? e->message : "?");
        g_clear_error(&e);
        return -1;
    }

    /* First graphic console. */
    snprintf(q->console_path, sizeof(q->console_path), "/org/qemu/Display1/Console_0");
    v = get_prop(q, QD_VM_PATH, QD_IFACE_VM, "ConsoleIDs", &e);
    g_clear_error(&e);
    if (v) {
        gsize n = 0;
        const guint32 *ids = g_variant_get_fixed_array(v, &n, sizeof(guint32));
        for (gsize i = 0; i < n; ++i) {
            char path[64];
            snprintf(path, sizeof(path), "/org/qemu/Display1/Console_%u", ids[i]);
            GVariant *t = get_prop(q, path, QD_IFACE_CONSOLE, "Type", &e);
            g_clear_error(&e);
            bool graphic = t && strcmp(g_variant_get_string(t, NULL), "Graphic") == 0;
            if (t) g_variant_unref(t);
            if (graphic) {
                snprintf(q->console_path, sizeof(q->console_path), "%s", path);
                break;
            }
        }
        g_variant_unref(v);
    }
    v = get_prop(q, q->console_path, QD_IFACE_MOUSE, "IsAbsolute", &e);
    g_clear_error(&e);
    atomic_store(&q->absolute, v ? g_variant_get_boolean(v) != 0 : true);
    if (v) g_variant_unref(v);
    q->props_sub = g_dbus_connection_signal_subscribe(q->conn, NULL, "org.freedesktop.DBus.Properties",
                                                      "PropertiesChanged", q->console_path, NULL,
                                                      G_DBUS_SIGNAL_FLAGS_NONE, on_props_changed, q, NULL);

    /* Listener: QEMU gets the other end of a socketpair and calls our Listener object on it. */
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        snprintf(q->setup_err, sizeof(q->setup_err), "socketpair: %s", strerror(errno));
        return -1;
    }
    GSocket *ls = g_socket_new_from_fd(sv[0], &e);
    if (!ls) {
        snprintf(q->setup_err, sizeof(q->setup_err), "listener socket: %s", e->message);
        g_error_free(e);
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    GSocketConnection *lsc = g_socket_connection_factory_create_connection(ls);
    /* QEMU is the D-Bus *server* on this socket (it answers RegisterListener, then runs the
     * server handshake synchronously), so this side authenticates as the client. Message
     * processing waits until the Listener object is registered. */
    g_dbus_connection_new(G_IO_STREAM(lsc), NULL,
                          G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                              G_DBUS_CONNECTION_FLAGS_DELAY_MESSAGE_PROCESSING,
                          NULL, q->cancel, on_lconn_ready, q);
    g_object_unref(lsc);
    g_object_unref(ls);

    GUnixFDList *fdl = g_unix_fd_list_new();
    int idx = g_unix_fd_list_append(fdl, sv[1], &e); /* dups the fd */
    close(sv[1]);
    if (idx < 0) {
        snprintf(q->setup_err, sizeof(q->setup_err), "fd list: %s", e->message);
        g_error_free(e);
        g_object_unref(fdl);
        return -1;
    }
    g_dbus_connection_call_with_unix_fd_list(q->conn, NULL, q->console_path, QD_IFACE_CONSOLE,
                                             "RegisterListener", g_variant_new("(h)", idx), NULL,
                                             G_DBUS_CALL_FLAGS_NONE, q->timeout_ms, fdl, q->cancel,
                                             on_register_done, q);
    g_object_unref(fdl);

    /* QEMU authenticates against our listener while handling RegisterListener, so both must
     * progress together on this thread's context. */
    while (!(q->lconn_done && q->reg_done)) g_main_context_iteration(q->ctx, TRUE);
    if (!q->lconn || !q->reg_ok || !q->reg_ids[0] || !q->reg_ids[1]) {
        if (!q->setup_err[0]) snprintf(q->setup_err, sizeof(q->setup_err), "listener registration failed");
        return -1;
    }
    setup_clipboard(q);
    setup_audio(q);
    return 0;
}

static void teardown(tr_qdbus_t *q) {
    if (q->aconn) {
        if (q->areg_id) g_dbus_connection_unregister_object(q->aconn, q->areg_id);
        g_dbus_connection_close_sync(q->aconn, NULL, NULL);
        g_clear_object(&q->aconn);
    }
    if (q->conn && q->creg_id) {
        g_dbus_connection_unregister_object(q->conn, q->creg_id);
        q->creg_id = 0;
    }
    if (q->lconn) {
        for (int i = 0; i < 2; ++i) {
            if (q->reg_ids[i]) g_dbus_connection_unregister_object(q->lconn, q->reg_ids[i]);
        }
        g_signal_handlers_disconnect_by_data(q->lconn, q);
        g_dbus_connection_close_sync(q->lconn, NULL, NULL);
        g_clear_object(&q->lconn);
    }
    if (q->conn) {
        if (q->props_sub) g_dbus_connection_signal_unsubscribe(q->conn, q->props_sub);
        g_signal_handlers_disconnect_by_data(q->conn, q);
        g_dbus_connection_close_sync(q->conn, NULL, NULL);
        g_clear_object(&q->conn);
    }
    /* Drain callbacks queued for this context before it goes away. */
    while (g_main_context_iteration(q->ctx, FALSE)) {
    }
}

static void *thread_main(void *arg) {
    tr_qdbus_t *q = (tr_qdbus_t *)arg;
    g_main_context_push_thread_default(q->ctx);
    int rc = setup(q);
    pthread_mutex_lock(&q->setup_mu);
    q->setup_state = rc == 0 ? 1 : -1;
    pthread_cond_broadcast(&q->setup_cv);
    pthread_mutex_unlock(&q->setup_mu);
    if (rc == 0) {
        atomic_store(&q->alive, true);
        g_main_loop_run(q->loop);
    }
    atomic_store(&q->alive, false);
    teardown(q);
    g_main_context_pop_thread_default(q->ctx);
    return NULL;
}

static gboolean quit_loop(gpointer ud) {
    g_main_loop_quit((GMainLoop *)ud);
    return G_SOURCE_REMOVE;
}

tr_qdbus_t *tr_qdbus_connect(int fd, int timeout_ms, tr_qdbus_update_cb on_update, void *userdata,
                             char *err, size_t err_cap) {
    char dummy[8];
    if (!err) {
        err = dummy;
        err_cap = sizeof(dummy);
    }
    err[0] = '\0';
    tr_qdbus_t *q = (tr_qdbus_t *)calloc(1, sizeof(*q));
    if (!q) {
        close(fd);
        snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    q->fd = fd;
    q->timeout_ms = timeout_ms > 0 ? timeout_ms : 3000;
    q->on_update = on_update;
    q->userdata = userdata;
    q->ctx = g_main_context_new();
    q->loop = g_main_loop_new(q->ctx, FALSE);
    q->cancel = g_cancellable_new();
    pthread_mutex_init(&q->setup_mu, NULL);
    pthread_cond_init(&q->setup_cv, NULL);
    pthread_mutex_init(&q->fb_mu, NULL);
    pthread_mutex_init(&q->in_mu, NULL);
    pthread_mutex_init(&q->ext_mu, NULL);
    atomic_init(&q->seq, 0);
    atomic_init(&q->alive, false);
    atomic_init(&q->absolute, true);
    q->thread_running = pthread_create(&q->thread, NULL, thread_main, q) == 0;
    if (!q->thread_running) {
        close(fd);
        snprintf(err, err_cap, "thread creation failed");
        g_main_loop_unref(q->loop);
        g_main_context_unref(q->ctx);
        g_object_unref(q->cancel);
        free(q);
        return NULL;
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += q->timeout_ms / 1000;
    ts.tv_nsec += (long)(q->timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&q->setup_mu);
    while (q->setup_state == 0) {
        if (pthread_cond_timedwait(&q->setup_cv, &q->setup_mu, &ts) == ETIMEDOUT) {
            g_cancellable_cancel(q->cancel); /* unblocks the setup thread */
            while (q->setup_state == 0) pthread_cond_wait(&q->setup_cv, &q->setup_mu);
            if (!q->setup_err[0]) snprintf(q->setup_err, sizeof(q->setup_err), "timed out");
        }
    }
    int state = q->setup_state;
    pthread_mutex_unlock(&q->setup_mu);
    if (state != 1) {
        snprintf(err, err_cap, "%s", q->setup_err);
        pthread_join(q->thread, NULL);
        q->thread_running = false;
        tr_qdbus_destroy(q);
        return NULL;
    }
    return q;
}

void tr_qdbus_destroy(tr_qdbus_t *q) {
    if (!q) return;
    if (q->thread_running) {
        g_main_context_invoke(q->ctx, quit_loop, q->loop);
        pthread_join(q->thread, NULL);
    }
    pthread_mutex_lock(&q->fb_mu);
    drop_map_locked(q);
    free(q->fb);
    free(q->cur);
    tr_damage_free(&q->dmg);
    pthread_mutex_unlock(&q->fb_mu);
    g_main_loop_unref(q->loop);
    g_main_context_unref(q->ctx);
    g_object_unref(q->cancel);
    pthread_mutex_destroy(&q->setup_mu);
    pthread_cond_destroy(&q->setup_cv);
    pthread_mutex_destroy(&q->fb_mu);
    pthread_mutex_destroy(&q->in_mu);
    pthread_mutex_destroy(&q->ext_mu);
    free(q->cv_buf);
    free(q->rs_buf);
    free(q->guest_text);
    free(q->our_text);
    free(q);
}

/* ---------- accessors ---------- */

bool tr_qdbus_alive(const tr_qdbus_t *q) {
    return q && atomic_load(&((tr_qdbus_t *)q)->alive);
}

uint64_t tr_qdbus_seq(const tr_qdbus_t *q) {
    return q ? atomic_load(&((tr_qdbus_t *)q)->seq) : 0;
}

void tr_qdbus_size(const tr_qdbus_t *cq, uint32_t *w, uint32_t *h) {
    tr_qdbus_t *q = (tr_qdbus_t *)cq;
    pthread_mutex_lock(&q->fb_mu);
    bool shown = q->have_scanout && !q->disabled;
    if (w) *w = shown ? q->w : 0;
    if (h) *h = shown ? q->h : 0;
    pthread_mutex_unlock(&q->fb_mu);
}

const char *tr_qdbus_name(const tr_qdbus_t *q) {
    return q ? q->name : "";
}

const char *tr_qdbus_transport(const tr_qdbus_t *cq) {
    tr_qdbus_t *q = (tr_qdbus_t *)cq;
    pthread_mutex_lock(&q->fb_mu);
    const char *t = !q->have_scanout ? "none" : (q->map_mode ? "map" : "inline");
    pthread_mutex_unlock(&q->fb_mu);
    return t;
}

/* Blend the cursor's part of picture row y into row (w pixels). */
static void blend_cursor_row_locked(tr_qdbus_t *q, uint8_t *row, uint32_t y, uint32_t w) {
    int ox = q->cur_x - q->cur_hx;
    int cy = (int)y - (q->cur_y - q->cur_hy);
    if (cy < 0 || cy >= q->cur_h) return;
    for (int cx = 0; cx < q->cur_w; ++cx) {
        int x = ox + cx;
        if (x < 0 || (uint32_t)x >= w) continue;
        const uint8_t *s = q->cur + ((size_t)cy * (size_t)q->cur_w + (size_t)cx) * 4u;
        uint32_t a = s[3];
        if (a == 0) continue;
        uint8_t *d = row + (size_t)x * 4u;
        for (int c = 0; c < 3; ++c) d[c] = (uint8_t)((s[c] * a + d[c] * (255u - a) + 127u) / 255u);
    }
}

static void copy_row_locked(tr_qdbus_t *q, uint8_t *dst, uint32_t y) {
    uint8_t *out = dst + (size_t)y * q->w * 4u;
    if (q->map_mode) {
        tr_qdbus_convert_row(q->map_fmt, q->map_px + (size_t)y * q->map_stride, out, q->w);
    } else {
        memcpy(out, q->fb + (size_t)y * q->w * 4u, (size_t)q->w * 4u);
    }
}

uint64_t tr_qdbus_copy_frame(tr_qdbus_t *q, uint8_t **dst, size_t *dst_cap, uint32_t *w, uint32_t *h,
                             bool *cursor_drawn, tr_damage_view_t *view) {
    if (cursor_drawn) *cursor_drawn = false;
    if (!q || !dst || !dst_cap) return 0;
    pthread_mutex_lock(&q->fb_mu);
    if (!q->have_scanout || q->disabled) {
        pthread_mutex_unlock(&q->fb_mu);
        return 0;
    }
    bool full = !view || !*dst || tr_damage_needs_full(&q->dmg, view, q->w, q->h);
    size_t need = (size_t)q->w * q->h * 4u;
    if (*dst_cap < need) {
        uint8_t *n = (uint8_t *)realloc(*dst, need);
        if (!n) {
            pthread_mutex_unlock(&q->fb_mu);
            return 0;
        }
        *dst = n;
        *dst_cap = need;
    }
    const bool cursor = q->cur && q->cur_visible;
    /* Rows the cursor is blended into: if any of them is recopied, all are (a row keeping its
     * old blend next to a fresh one would be fine, but blending twice would not). */
    int64_t cy0 = cursor ? (int64_t)q->cur_y - q->cur_hy : 0, cy1 = cursor ? cy0 + q->cur_h : 0;
    if (cy0 < 0) cy0 = 0;
    if (cy1 > (int64_t)q->h) cy1 = q->h;
    bool cursor_dirty = false;
    if (!full) {
        for (int64_t y = cy0; y < cy1 && !cursor_dirty; ++y) cursor_dirty = tr_damage_row_dirty(&q->dmg, view, (uint32_t)y);
    }
    uint32_t y0 = UINT32_MAX, y1 = 0;
    for (uint32_t y = 0; y < q->h; ++y) {
        bool in_cursor = (int64_t)y >= cy0 && (int64_t)y < cy1;
        if (!full && !tr_damage_row_dirty(&q->dmg, view, y) && !(in_cursor && cursor_dirty)) continue;
        copy_row_locked(q, *dst, y);
        if (in_cursor) blend_cursor_row_locked(q, *dst + (size_t)y * q->w * 4u, y, q->w);
        if (y0 == UINT32_MAX) y0 = y;
        y1 = y + 1u;
    }
    if (y0 == UINT32_MAX) y0 = y1 = 0;
    if (view) tr_damage_commit(&q->dmg, view, q->w, q->h, !full, y0, y1);
    if (!full && tr_damage_verify_enabled()) {
        /* Test aid: rebuild every row as a full copy would and compare (still under fb_mu). */
        uint8_t *tmp = (uint8_t *)malloc(need);
        if (tmp) {
            for (uint32_t y = 0; y < q->h; ++y) {
                copy_row_locked(q, tmp, y);
                if ((int64_t)y >= cy0 && (int64_t)y < cy1) blend_cursor_row_locked(q, tmp + (size_t)y * q->w * 4u, y, q->w);
                if (memcmp(tmp + (size_t)y * q->w * 4u, *dst + (size_t)y * q->w * 4u, (size_t)q->w * 4u) != 0) {
                    fprintf(stderr, "[qdbus] damage mismatch at row %u (reported rows %u..%u)\n", y, y0, y1);
                    break;
                }
            }
            free(tmp);
        }
    }
    if (cursor && cursor_drawn) *cursor_drawn = true;
    if (w) *w = q->w;
    if (h) *h = q->h;
    uint64_t seq = atomic_load(&q->seq);
    pthread_mutex_unlock(&q->fb_mu);
    return seq ? seq : 1;
}

/* ---------- input (any thread; fire-and-forget, ordered on the connection) ---------- */

static void call_noreply_at(tr_qdbus_t *q, const char *path, const char *iface, const char *method, GVariant *args) {
    /* With a NULL callback GDBus sends NO_REPLY_EXPECTED and needs no main context here. */
    g_dbus_connection_call(q->conn, NULL, path, iface, method, args, NULL,
                           G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void call_noreply(tr_qdbus_t *q, const char *iface, const char *method, GVariant *args) {
    call_noreply_at(q, q->console_path, iface, method, args);
}

int tr_qdbus_pointer(tr_qdbus_t *q, uint16_t x, uint16_t y, uint8_t mask) {
    if (!q || !atomic_load(&q->alive)) return -1;
    static const struct {
        uint8_t bit;
        uint32_t button;
    } k_map[] = {
        { 0x01, QB_LEFT }, { 0x02, QB_MIDDLE }, { 0x04, QB_RIGHT }, { 0x08, QB_WHEEL_UP },
        { 0x10, QB_WHEEL_DOWN }, { 0x20, QB_WHEEL_LEFT }, { 0x40, QB_WHEEL_RIGHT }, { 0x80, QB_SIDE },
    };
    pthread_mutex_lock(&q->in_mu);
    if (!q->have_pos || x != q->px || y != q->py) {
        if (atomic_load(&q->absolute)) {
            call_noreply(q, QD_IFACE_MOUSE, "SetAbsPosition", g_variant_new("(uu)", (guint32)x, (guint32)y));
        } else if (q->have_pos) {
            call_noreply(q, QD_IFACE_MOUSE, "RelMotion",
                         g_variant_new("(ii)", (gint32)x - (gint32)q->px, (gint32)y - (gint32)q->py));
        }
        q->px = x;
        q->py = y;
        q->have_pos = true;
    }
    uint8_t changed = (uint8_t)(mask ^ q->mask);
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); ++i) {
        if (changed & k_map[i].bit) {
            call_noreply(q, QD_IFACE_MOUSE, (mask & k_map[i].bit) ? "Press" : "Release",
                         g_variant_new("(u)", k_map[i].button));
        }
    }
    q->mask = mask;
    pthread_mutex_unlock(&q->in_mu);
    return 0;
}

int tr_qdbus_key(tr_qdbus_t *q, uint32_t qnum, bool down) {
    if (!q || !atomic_load(&q->alive) || qnum == 0) return -1;
    pthread_mutex_lock(&q->in_mu);
    call_noreply(q, QD_IFACE_KBD, down ? "Press" : "Release", g_variant_new("(u)", qnum));
    pthread_mutex_unlock(&q->in_mu);
    return 0;
}

int tr_qdbus_request_size(tr_qdbus_t *q, uint32_t width, uint32_t height) {
    if (!q || !atomic_load(&q->alive) || !valid_dims(width, height)) return -1;
    /* Physical size at 96 DPI keeps guest DPI heuristics at 100 %. */
    guint16 wmm = (guint16)((width * 254u + 480u) / 960u);
    guint16 hmm = (guint16)((height * 254u + 480u) / 960u);
    call_noreply(q, QD_IFACE_CONSOLE, "SetUIInfo", g_variant_new("(qqiiuu)", wmm, hmm, 0, 0, width, height));
    return 0;
}

/* ---------- audio / clipboard API (any thread) ---------- */

void tr_qdbus_set_audio_sink(tr_qdbus_t *q, tr_qdbus_audio_cb cb, void *userdata) {
    if (!q) return;
    pthread_mutex_lock(&q->ext_mu);
    q->audio_cb = cb;
    q->audio_ud = userdata;
    pthread_mutex_unlock(&q->ext_mu);
}

bool tr_qdbus_has_audio(tr_qdbus_t *q) {
    if (!q) return false;
    pthread_mutex_lock(&q->ext_mu);
    bool v = q->has_audio;
    pthread_mutex_unlock(&q->ext_mu);
    return v;
}

void tr_qdbus_set_clipboard_cb(tr_qdbus_t *q, tr_qdbus_clipboard_cb cb, void *userdata) {
    if (!q) return;
    pthread_mutex_lock(&q->ext_mu);
    q->clip_cb = cb;
    q->clip_ud = userdata;
    pthread_mutex_unlock(&q->ext_mu);
}

bool tr_qdbus_has_clipboard(tr_qdbus_t *q) {
    if (!q) return false;
    pthread_mutex_lock(&q->ext_mu);
    bool v = q->has_clipboard;
    pthread_mutex_unlock(&q->ext_mu);
    return v;
}

char *tr_qdbus_clipboard_get_text(tr_qdbus_t *q) {
    if (!q) return NULL;
    pthread_mutex_lock(&q->ext_mu);
    const char *t = q->guest_owns ? q->guest_text : (q->we_own ? q->our_text : NULL);
    char *copy = t ? strdup(t) : NULL;
    pthread_mutex_unlock(&q->ext_mu);
    return copy;
}

int tr_qdbus_clipboard_set_text(tr_qdbus_t *q, const char *text, size_t len) {
    if (!q || !text || len > QD_CLIPBOARD_MAX || !atomic_load(&q->alive)) return -1;
    char *copy = (char *)malloc(len + 1);
    if (!copy) return -1;
    memcpy(copy, text, len);
    copy[len] = '\0';
    pthread_mutex_lock(&q->ext_mu);
    if (!q->has_clipboard) {
        pthread_mutex_unlock(&q->ext_mu);
        free(copy);
        return -1;
    }
    free(q->our_text);
    q->our_text = copy;
    q->our_len = len;
    q->we_own = true;
    q->guest_owns = false;
    guint32 serial = ++q->cb_serial;
    pthread_mutex_unlock(&q->ext_mu);
    const gchar *mimes[] = { QD_MIME_TEXT, NULL };
    call_noreply_at(q, QD_CLIPBOARD_PATH, QD_IFACE_CLIPBOARD, "Grab", g_variant_new("(uu^as)", 0u, serial, mimes));
    return 0;
}
