/*
 * D-Bus display client tests against a scripted fake QEMU.
 *
 * The fake plays QEMU's roles exactly as QEMU's ui/dbus-console.c does: D-Bus server on the
 * add_client socket (VM, Console, Keyboard, Mouse objects), and on RegisterListener it replies,
 * then becomes the D-Bus *server* on the listener socket and calls our Listener object.
 * This is the only coverage of the QEMU >= 9 shared-memory path (Listener.Unix.Map) available
 * without a QEMU 9 binary; the inline path is also covered end to end against real QEMU 8.2.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "qdbus.h"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_fail = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            g_fail = 1;                                                       \
        }                                                                     \
    } while (0)

/* ---------------- fake QEMU ---------------- */

static const char k_fake_xml[] =
    "<node>"
    " <interface name='org.qemu.Display1.VM'>"
    "  <property name='Name' type='s' access='read'/>"
    "  <property name='ConsoleIDs' type='au' access='read'/>"
    " </interface>"
    " <interface name='org.qemu.Display1.Console'>"
    "  <method name='RegisterListener'><arg type='h' direction='in'/></method>"
    "  <method name='SetUIInfo'><arg type='q' direction='in'/><arg type='q' direction='in'/>"
    "   <arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='u' direction='in'/>"
    "   <arg type='u' direction='in'/></method>"
    "  <property name='Type' type='s' access='read'/>"
    " </interface>"
    " <interface name='org.qemu.Display1.Keyboard'>"
    "  <method name='Press'><arg type='u' direction='in'/></method>"
    "  <method name='Release'><arg type='u' direction='in'/></method>"
    " </interface>"
    " <interface name='org.qemu.Display1.Mouse'>"
    "  <method name='Press'><arg type='u' direction='in'/></method>"
    "  <method name='Release'><arg type='u' direction='in'/></method>"
    "  <method name='SetAbsPosition'><arg type='u' direction='in'/><arg type='u' direction='in'/></method>"
    "  <method name='RelMotion'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "  <property name='IsAbsolute' type='b' access='read'/>"
    " </interface>"
    "</node>";

typedef struct {
    int fd;
    GMainContext *ctx;
    GMainLoop *loop;
    GDBusConnection *conn;
    GDBusConnection *lconn; /* fake QEMU -> our Listener */
    int listener_fd;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    char calls[64][64];
    int ncalls;
    bool ready;
} fake_t;

static void record(fake_t *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&f->mu);
    if (f->ncalls < 64) vsnprintf(f->calls[f->ncalls++], 64, fmt, ap);
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mu);
    va_end(ap);
}

static gboolean start_listener(gpointer ud) {
    fake_t *f = (fake_t *)ud;
    GError *e = NULL;
    GSocket *s = g_socket_new_from_fd(f->listener_fd, &e);
    GSocketConnection *sc = g_socket_connection_factory_create_connection(s);
    gchar *guid = g_dbus_generate_guid();
    /* QEMU: g_dbus_connection_new_sync(..., guid, AUTHENTICATION_SERVER, ...) */
    GDBusConnection *l = g_dbus_connection_new_sync(G_IO_STREAM(sc), guid, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER,
                                                    NULL, NULL, &e);
    g_free(guid);
    g_object_unref(sc);
    g_object_unref(s);
    pthread_mutex_lock(&f->mu);
    f->lconn = l;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mu);
    if (!l) fprintf(stderr, "fake listener: %s\n", e ? e->message : "?");
    return G_SOURCE_REMOVE;
}

static void fake_method(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                        const gchar *method, GVariant *p, GDBusMethodInvocation *inv, gpointer ud) {
    (void)c; (void)sender; (void)path;
    fake_t *f = (fake_t *)ud;
    const char *short_iface = strrchr(iface, '.') + 1;
    if (strcmp(method, "RegisterListener") == 0) {
        gint32 h;
        g_variant_get(p, "(h)", &h);
        GUnixFDList *fds = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(inv));
        f->listener_fd = g_unix_fd_list_get(fds, h, NULL);
        /* Like QEMU: reply, then run the listener server handshake synchronously in the handler. */
        g_dbus_method_invocation_return_value(inv, NULL);
        start_listener(f);
        return;
    }
    if (strcmp(method, "SetUIInfo") == 0) {
        guint16 wmm, hmm;
        gint32 xo, yo;
        guint32 w, h;
        g_variant_get(p, "(qqiiuu)", &wmm, &hmm, &xo, &yo, &w, &h);
        record(f, "SetUIInfo %u %u", w, h);
    } else if (strcmp(method, "SetAbsPosition") == 0) {
        guint32 x, y;
        g_variant_get(p, "(uu)", &x, &y);
        record(f, "Mouse.SetAbsPosition %u %u", x, y);
    } else if (strcmp(method, "RelMotion") == 0) {
        gint32 x, y;
        g_variant_get(p, "(ii)", &x, &y);
        record(f, "Mouse.RelMotion %d %d", x, y);
    } else {
        guint32 v;
        g_variant_get(p, "(u)", &v);
        record(f, "%s.%s %u", short_iface, method, v);
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *fake_prop(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                           const gchar *prop, GError **e, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface; (void)e; (void)ud;
    if (strcmp(prop, "Name") == 0) return g_variant_new_string("fake-vm");
    if (strcmp(prop, "ConsoleIDs") == 0) {
        guint32 ids[] = { 0 };
        return g_variant_new_fixed_array(G_VARIANT_TYPE_UINT32, ids, 1, sizeof(guint32));
    }
    if (strcmp(prop, "Type") == 0) return g_variant_new_string("Graphic");
    if (strcmp(prop, "IsAbsolute") == 0) return g_variant_new_boolean(TRUE);
    return NULL;
}

static const GDBusInterfaceVTable k_fake_vtable = { .method_call = fake_method, .get_property = fake_prop };

static gboolean quit_fake(gpointer ud) {
    g_main_loop_quit((GMainLoop *)ud);
    return G_SOURCE_REMOVE;
}

static void *fake_main(void *arg) {
    fake_t *f = (fake_t *)arg;
    g_main_context_push_thread_default(f->ctx);
    GError *e = NULL;
    GSocket *s = g_socket_new_from_fd(f->fd, &e);
    GSocketConnection *sc = g_socket_connection_factory_create_connection(s);
    gchar *guid = g_dbus_generate_guid();
    f->conn = g_dbus_connection_new_sync(G_IO_STREAM(sc), guid,
                                         G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER |
                                             G_DBUS_CONNECTION_FLAGS_DELAY_MESSAGE_PROCESSING,
                                         NULL, NULL, &e);
    g_free(guid);
    g_object_unref(sc);
    g_object_unref(s);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(k_fake_xml, NULL);
    g_dbus_connection_register_object(f->conn, "/org/qemu/Display1/VM", node->interfaces[0], &k_fake_vtable, f, NULL, NULL);
    for (int i = 1; i < 4; ++i) {
        g_dbus_connection_register_object(f->conn, "/org/qemu/Display1/Console_0", node->interfaces[i],
                                          &k_fake_vtable, f, NULL, NULL);
    }
    g_dbus_connection_start_message_processing(f->conn);
    pthread_mutex_lock(&f->mu);
    f->ready = true;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->mu);
    g_main_loop_run(f->loop);
    if (f->lconn) {
        g_dbus_connection_close_sync(f->lconn, NULL, NULL);
        g_object_unref(f->lconn);
    }
    if (f->conn) g_object_unref(f->conn);
    g_dbus_node_info_unref(node);
    g_main_context_pop_thread_default(f->ctx);
    return NULL;
}

/* Wait until the fake recorded `want` (prefix match on the newest calls). */
static bool wait_call(fake_t *f, const char *want) {
    bool found = false;
    pthread_mutex_lock(&f->mu);
    for (int tries = 0; tries < 100 && !found; ++tries) {
        for (int i = 0; i < f->ncalls; ++i) {
            if (strcmp(f->calls[i], want) == 0) {
                found = true;
                f->calls[i][0] = '\0'; /* consume */
                break;
            }
        }
        if (!found) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 20000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&f->cv, &f->mu, &ts);
        }
    }
    pthread_mutex_unlock(&f->mu);
    if (!found) fprintf(stderr, "  missing call: %s\n", want);
    return found;
}

static GVariant *lcall(fake_t *f, const char *iface, const char *method, GVariant *args, GUnixFDList *fds,
                       GError **e) {
    return g_dbus_connection_call_with_unix_fd_list_sync(f->lconn, NULL, "/org/qemu/Display1/Listener", iface,
                                                         method, args, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, fds,
                                                         NULL, NULL, e);
}

static int memfd_with(size_t size, uint8_t fill) {
    int fd = memfd_create("fake-scanout", MFD_CLOEXEC);
    if (ftruncate(fd, (off_t)size) != 0) return -1;
    uint8_t *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    memset(p, fill, size);
    munmap(p, size);
    return fd;
}

static uint64_t wait_seq_above(tr_qdbus_t *q, uint64_t prev) {
    for (int i = 0; i < 200 && tr_qdbus_seq(q) <= prev; ++i) usleep(5000);
    return tr_qdbus_seq(q);
}

#define FMT_X8R8G8B8 0x20020888u
#define FMT_R5G6B5 0x10020565u

int main(void) {
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv);
    fake_t f;
    memset(&f, 0, sizeof(f));
    f.fd = sv[1];
    f.ctx = g_main_context_new();
    f.loop = g_main_loop_new(f.ctx, FALSE);
    pthread_mutex_init(&f.mu, NULL);
    pthread_cond_init(&f.cv, NULL);
    pthread_t ft;
    pthread_create(&ft, NULL, fake_main, &f);

    char err[256];
    tr_qdbus_t *q = tr_qdbus_connect(sv[0], 3000, NULL, NULL, err, sizeof(err));
    if (!q) {
        fprintf(stderr, "connect failed: %s\n", err);
        return 1;
    }
    CHECK(strcmp(tr_qdbus_name(q), "fake-vm") == 0);
    CHECK(tr_qdbus_alive(q));
    CHECK(strcmp(tr_qdbus_transport(q), "none") == 0);
    pthread_mutex_lock(&f.mu);
    while (!f.lconn) pthread_cond_wait(&f.cv, &f.mu);
    pthread_mutex_unlock(&f.mu);

    /* QEMU 9+ asks which optional interfaces the listener implements. */
    GError *e = NULL;
    GVariant *r = g_dbus_connection_call_sync(f.lconn, NULL, "/org/qemu/Display1/Listener",
                                              "org.freedesktop.DBus.Properties", "Get",
                                              g_variant_new("(ss)", "org.qemu.Display1.Listener", "Interfaces"),
                                              G_VARIANT_TYPE("(v)"), 0, 3000, NULL, &e);
    CHECK(r != NULL);
    if (r) {
        GVariant *v = NULL;
        g_variant_get(r, "(v)", &v);
        const gchar **ifs = g_variant_get_strv(v, NULL);
        CHECK(ifs && ifs[0] && strcmp(ifs[0], "org.qemu.Display1.Listener.Unix.Map") == 0);
        g_free(ifs);
        g_variant_unref(v);
        g_variant_unref(r);
    }

    /* ---- shared-memory scanout (QEMU >= 9) ---- */
    const uint32_t W = 64, H = 32, STRIDE = 64 * 4 + 32, OFF = 4096;
    size_t mapsz = OFF + (size_t)STRIDE * H;
    int mfd = memfd_with(mapsz, 0x11);
    GUnixFDList *fds = g_unix_fd_list_new();
    g_unix_fd_list_append(fds, mfd, NULL);
    uint64_t s0 = tr_qdbus_seq(q);
    r = lcall(&f, "org.qemu.Display1.Listener.Unix.Map", "ScanoutMap",
              g_variant_new("(huuuuu)", 0, OFF, W, H, STRIDE, FMT_X8R8G8B8), fds, &e);
    g_object_unref(fds);
    CHECK(r != NULL);
    if (r) g_variant_unref(r);
    s0 = wait_seq_above(q, s0);
    CHECK(strcmp(tr_qdbus_transport(q), "map") == 0);
    uint8_t *buf = NULL;
    size_t cap = 0;
    uint32_t w = 0, h = 0;
    bool cur = false;
    CHECK(tr_qdbus_copy_frame(q, &buf, &cap, &w, &h, &cur) > 0);
    CHECK(w == W && h == H && buf[0] == 0x11 && buf[(W * H - 1) * 4] == 0x11);

    /* Guest draws into the shared map; UpdateMap only announces the damage. */
    uint8_t *m = mmap(NULL, mapsz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    uint8_t *px = m + OFF + (size_t)5 * STRIDE + 7 * 4;
    px[0] = 0x30; px[1] = 0x20; px[2] = 0x10;
    r = lcall(&f, "org.qemu.Display1.Listener.Unix.Map", "UpdateMap", g_variant_new("(iiii)", 7, 5, 1, 1), NULL, &e);
    if (r) g_variant_unref(r);
    CHECK(wait_seq_above(q, s0) > s0);
    tr_qdbus_copy_frame(q, &buf, &cap, &w, &h, &cur);
    const uint8_t *got = buf + ((size_t)5 * W + 7) * 4;
    CHECK(got[0] == 0x30 && got[1] == 0x20 && got[2] == 0x10);
    munmap(m, mapsz);
    close(mfd);

    /* A map smaller than the announced scanout is refused (would SIGBUS on access). */
    int small = memfd_with(1024, 0x77);
    fds = g_unix_fd_list_new();
    g_unix_fd_list_append(fds, small, NULL);
    r = lcall(&f, "org.qemu.Display1.Listener.Unix.Map", "ScanoutMap",
              g_variant_new("(huuuuu)", 0, 0, 640, 480, 640 * 4, FMT_X8R8G8B8), fds, &e);
    g_object_unref(fds);
    close(small);
    CHECK(r == NULL && e != NULL);
    g_clear_error(&e);
    tr_qdbus_size(q, &w, &h);
    CHECK(w == W && h == H);

    /* ---- inline scanout in a 16-bit format (QEMU < 9, or 16bpp guests) ---- */
    uint16_t pix565[16 * 8];
    for (int i = 0; i < 16 * 8; ++i) pix565[i] = 0xF800; /* pure red */
    s0 = tr_qdbus_seq(q);
    r = lcall(&f, "org.qemu.Display1.Listener", "Scanout",
              g_variant_new("(uuuu@ay)", 16u, 8u, 32u, FMT_R5G6B5,
                            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, pix565, sizeof(pix565), 1)),
              NULL, &e);
    CHECK(r != NULL);
    if (r) g_variant_unref(r);
    wait_seq_above(q, s0);
    CHECK(strcmp(tr_qdbus_transport(q), "inline") == 0);
    tr_qdbus_copy_frame(q, &buf, &cap, &w, &h, &cur);
    CHECK(w == 16 && h == 8 && buf[2] == 0xff && buf[1] == 0 && buf[0] == 0);

    /* Inline damage update in another format, clipped to the framebuffer. */
    uint8_t rect[4 * 4 * 4];
    for (int i = 0; i < 16; ++i) { rect[i * 4] = 0xff; rect[i * 4 + 1] = 0; rect[i * 4 + 2] = 0; rect[i * 4 + 3] = 0; }
    s0 = tr_qdbus_seq(q);
    r = lcall(&f, "org.qemu.Display1.Listener", "Update",
              g_variant_new("(iiiiuu@ay)", 14, 6, 4, 4, 16u, FMT_X8R8G8B8,
                            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, rect, sizeof(rect), 1)),
              NULL, &e);
    if (r) g_variant_unref(r);
    wait_seq_above(q, s0);
    tr_qdbus_copy_frame(q, &buf, &cap, &w, &h, &cur);
    got = buf + ((size_t)7 * 16 + 15) * 4;
    CHECK(got[0] == 0xff && got[2] == 0); /* blue */

    /* ---- hardware cursor ---- */
    uint8_t cimg[4 * 4 * 4];
    for (int i = 0; i < 16; ++i) { cimg[i * 4] = 0; cimg[i * 4 + 1] = 0xff; cimg[i * 4 + 2] = 0; cimg[i * 4 + 3] = 0xff; }
    r = lcall(&f, "org.qemu.Display1.Listener", "CursorDefine",
              g_variant_new("(iiii@ay)", 4, 4, 1, 1,
                            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, cimg, sizeof(cimg), 1)),
              NULL, &e);
    if (r) g_variant_unref(r);
    s0 = tr_qdbus_seq(q);
    r = lcall(&f, "org.qemu.Display1.Listener", "MouseSet", g_variant_new("(iii)", 3, 3, 1), NULL, &e);
    if (r) g_variant_unref(r);
    wait_seq_above(q, s0);
    tr_qdbus_copy_frame(q, &buf, &cap, &w, &h, &cur);
    CHECK(cur);
    got = buf + ((size_t)3 * 16 + 3) * 4; /* hotspot (1,1) at (3,3) -> cursor covers 2..5 */
    CHECK(got[1] == 0xff && got[2] == 0);
    r = lcall(&f, "org.qemu.Display1.Listener", "MouseSet", g_variant_new("(iii)", 3, 3, 0), NULL, &e);
    if (r) g_variant_unref(r);
    usleep(50000);
    tr_qdbus_copy_frame(q, &buf, &cap, &w, &h, &cur);
    CHECK(!cur);
    got = buf + ((size_t)3 * 16 + 3) * 4;
    CHECK(got[2] == 0xff && got[1] == 0); /* red background again */

    /* ---- input and resize go to QEMU's interfaces ---- */
    CHECK(tr_qdbus_key(q, 0x1e, true) == 0);
    CHECK(wait_call(&f, "Keyboard.Press 30"));
    tr_qdbus_key(q, 0x1e, false);
    CHECK(wait_call(&f, "Keyboard.Release 30"));
    tr_qdbus_pointer(q, 10, 5, 0x01);
    CHECK(wait_call(&f, "Mouse.SetAbsPosition 10 5"));
    CHECK(wait_call(&f, "Mouse.Press 0"));
    tr_qdbus_pointer(q, 10, 5, 0x00);
    CHECK(wait_call(&f, "Mouse.Release 0"));
    tr_qdbus_pointer(q, 10, 5, 0x10); /* wheel down click */
    tr_qdbus_pointer(q, 10, 5, 0x00);
    CHECK(wait_call(&f, "Mouse.Press 4"));
    CHECK(wait_call(&f, "Mouse.Release 4"));
    tr_qdbus_pointer(q, 10, 5, 0x04);
    CHECK(wait_call(&f, "Mouse.Press 2"));
    tr_qdbus_pointer(q, 10, 5, 0x00);
    CHECK(tr_qdbus_request_size(q, 1280, 800) == 0);
    CHECK(wait_call(&f, "SetUIInfo 1280 800"));

    /* Guest switches to a relative mouse (no tablet): moves become deltas. */
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "IsAbsolute", g_variant_new_boolean(FALSE));
    g_dbus_connection_emit_signal(f.conn, NULL, "/org/qemu/Display1/Console_0", "org.freedesktop.DBus.Properties",
                                  "PropertiesChanged",
                                  g_variant_new("(sa{sv}as)", "org.qemu.Display1.Mouse", &b, NULL), NULL);
    usleep(100000);
    tr_qdbus_pointer(q, 13, 1, 0x00);
    CHECK(wait_call(&f, "Mouse.RelMotion 3 -4"));

    /* ---- Disable: no picture until the next scanout ---- */
    r = lcall(&f, "org.qemu.Display1.Listener", "Disable", NULL, NULL, &e);
    if (r) g_variant_unref(r);
    usleep(50000);
    CHECK(tr_qdbus_copy_frame(q, &buf, &cap, &w, &h, &cur) == 0);
    tr_qdbus_size(q, &w, &h);
    CHECK(w == 0 && h == 0);

    /* ---- QEMU goes away ---- */
    g_dbus_connection_close_sync(f.conn, NULL, NULL);
    for (int i = 0; i < 200 && tr_qdbus_alive(q); ++i) usleep(5000);
    CHECK(!tr_qdbus_alive(q));
    tr_qdbus_destroy(q);
    free(buf);

    g_main_context_invoke(f.ctx, quit_fake, f.loop);
    pthread_join(ft, NULL);
    g_main_loop_unref(f.loop);
    g_main_context_unref(f.ctx);

    /* ---- pixel format table ---- */
    uint8_t s24[3] = { 1, 2, 3 }, d[4];
    CHECK(tr_qdbus_convert_row(0x18020888u, s24, d, 1) && d[0] == 1 && d[1] == 2 && d[2] == 3);
    uint8_t sbgrx[4] = { 9, 3, 2, 1 }; /* b8g8r8x8 LE: X,R,G,B */
    CHECK(tr_qdbus_convert_row(0x20080888u, sbgrx, d, 1) && d[0] == 1 && d[1] == 2 && d[2] == 3);
    uint8_t s555[2] = { 0x00, 0x7c }; /* x1r5g5b5 red */
    CHECK(tr_qdbus_convert_row(0x10020555u, s555, d, 1) && d[2] == 0xff && d[1] == 0 && d[0] == 0);
    CHECK(!tr_qdbus_convert_row(0x08000000u, s24, d, 1));

    if (g_fail) return 1;
    printf("test_qdbus: OK\n");
    return 0;
}
