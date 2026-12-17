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

static bool valid_dims(uint32_t w, uint32_t h) {
    return w > 0 && h > 0 && w <= QD_MAX_DIM && h <= QD_MAX_DIM;
}

/* ---------- Listener method handlers (D-Bus thread) ---------- */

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
    if (!bad) bump(q);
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
            free(q->cur);
            q->cur = c;
            q->cur_w = w;
            q->cur_h = h;
            q->cur_hx = hx;
            q->cur_hy = hy;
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
        bump(q); /* pixels already in the shared map */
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
        q->cur_x = x;
        q->cur_y = y;
        q->cur_visible = on != 0;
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
    return 0;
}

static void teardown(tr_qdbus_t *q) {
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
    pthread_mutex_unlock(&q->fb_mu);
    g_main_loop_unref(q->loop);
    g_main_context_unref(q->ctx);
    g_object_unref(q->cancel);
    pthread_mutex_destroy(&q->setup_mu);
    pthread_cond_destroy(&q->setup_cv);
    pthread_mutex_destroy(&q->fb_mu);
    pthread_mutex_destroy(&q->in_mu);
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

static void blend_cursor_locked(tr_qdbus_t *q, uint8_t *dst, uint32_t w, uint32_t h) {
    int ox = q->cur_x - q->cur_hx, oy = q->cur_y - q->cur_hy;
    for (int cy = 0; cy < q->cur_h; ++cy) {
        int y = oy + cy;
        if (y < 0 || (uint32_t)y >= h) continue;
        for (int cx = 0; cx < q->cur_w; ++cx) {
            int x = ox + cx;
            if (x < 0 || (uint32_t)x >= w) continue;
            const uint8_t *s = q->cur + ((size_t)cy * (size_t)q->cur_w + (size_t)cx) * 4u;
            uint32_t a = s[3];
            if (a == 0) continue;
            uint8_t *d = dst + ((size_t)y * w + (size_t)x) * 4u;
            for (int c = 0; c < 3; ++c) d[c] = (uint8_t)((s[c] * a + d[c] * (255u - a) + 127u) / 255u);
        }
    }
}

uint64_t tr_qdbus_copy_frame(tr_qdbus_t *q, uint8_t **dst, size_t *dst_cap, uint32_t *w, uint32_t *h,
                             bool *cursor_drawn) {
    if (cursor_drawn) *cursor_drawn = false;
    if (!q || !dst || !dst_cap) return 0;
    pthread_mutex_lock(&q->fb_mu);
    if (!q->have_scanout || q->disabled) {
        pthread_mutex_unlock(&q->fb_mu);
        return 0;
    }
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
    if (q->map_mode) {
        for (uint32_t y = 0; y < q->h; ++y) {
            tr_qdbus_convert_row(q->map_fmt, q->map_px + (size_t)y * q->map_stride, *dst + (size_t)y * q->w * 4u, q->w);
        }
    } else {
        memcpy(*dst, q->fb, need);
    }
    if (q->cur && q->cur_visible) {
        blend_cursor_locked(q, *dst, q->w, q->h);
        if (cursor_drawn) *cursor_drawn = true;
    }
    if (w) *w = q->w;
    if (h) *h = q->h;
    uint64_t seq = atomic_load(&q->seq);
    pthread_mutex_unlock(&q->fb_mu);
    return seq ? seq : 1;
}

/* ---------- input (any thread; fire-and-forget, ordered on the connection) ---------- */

static void call_noreply(tr_qdbus_t *q, const char *iface, const char *method, GVariant *args) {
    /* With a NULL callback GDBus sends NO_REPLY_EXPECTED and needs no main context here. */
    g_dbus_connection_call(q->conn, NULL, q->console_path, iface, method, args, NULL,
                           G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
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
