/* RFB client tests against a scripted in-process server over a socketpair. */
#include "rfb.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void rd(int fd, void *b, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, (uint8_t *)b + got, n - got);
        if (r <= 0) {
            fprintf(stderr, "server read failed\n");
            exit(1);
        }
        got += (size_t)r;
    }
}
static void wr(int fd, const void *b, size_t n) {
    if (write(fd, b, n) != (ssize_t)n) exit(1);
}
static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void w32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint16_t r16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t r32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static void rect_hdr(int fd, uint16_t x, uint16_t y, uint16_t w, uint16_t h, int32_t enc) {
    uint8_t b[12];
    w16(b, x); w16(b + 2, y); w16(b + 4, w); w16(b + 6, h); w32(b + 8, (uint32_t)enc);
    wr(fd, b, 12);
}

typedef struct {
    int fd;
    const char *password;
    uint8_t ext_key_msg[12];
    uint8_t ptr_msg[6];
    uint8_t resize_msg[24];
} srv_t;

static void handshake_server(srv_t *s) {
    int fd = s->fd;
    wr(fd, "RFB 003.008\n", 12);
    char ver[12];
    rd(fd, ver, 12);
    CHECK(memcmp(ver, "RFB 003.008\n", 12) == 0);
    if (s->password) {
        uint8_t types[2] = { 1, 2 }; /* only VNC auth */
        wr(fd, types, 2);
        uint8_t choice;
        rd(fd, &choice, 1);
        CHECK(choice == 2);
        uint8_t chal[16], resp[16], want[16];
        for (int i = 0; i < 16; ++i) chal[i] = (uint8_t)i;
        wr(fd, chal, 16);
        rd(fd, resp, 16);
        tr_rfb_vnc_auth_response(s->password, chal, want);
        uint8_t ok[4] = { 0, 0, 0, (uint8_t)(memcmp(resp, want, 16) == 0 ? 0 : 1) };
        wr(fd, ok, 4);
    } else {
        uint8_t types[3] = { 2, 2, 1 };
        wr(fd, types, 3);
        uint8_t choice;
        rd(fd, &choice, 1);
        CHECK(choice == 1);
        uint8_t ok[4] = { 0 };
        wr(fd, ok, 4);
    }
    uint8_t shared;
    rd(fd, &shared, 1);
    CHECK(shared == 1);
    uint8_t si[24] = { 0 };
    w16(si, 64);
    w16(si + 2, 32);
    w32(si + 20, 4);
    wr(fd, si, 24);
    wr(fd, "test", 4);

    uint8_t spf[20];
    rd(fd, spf, 20);
    CHECK(spf[0] == 0 && spf[4] == 32 && spf[7] == 1 && spf[14] == 16 && spf[15] == 8 && spf[16] == 0);
    uint8_t se[4];
    rd(fd, se, 4);
    CHECK(se[0] == 2);
    uint16_t n = r16(se + 2);
    bool saw_ext_key = false, saw_led = false;
    for (uint16_t i = 0; i < n; ++i) {
        uint8_t e[4];
        rd(fd, e, 4);
        int32_t enc = (int32_t)r32(e);
        if (enc == -258) saw_ext_key = true;
        if (enc == -261) saw_led = true;
    }
    CHECK(saw_ext_key);
    CHECK(saw_led);
}

static void *server_main(void *arg) {
    srv_t *s = (srv_t *)arg;
    int fd = s->fd;
    handshake_server(s);
    if (s->password) return NULL;

    uint8_t req[10];
    rd(fd, req, 10);
    CHECK(req[0] == 3 && req[1] == 0 && r16(req + 6) == 64 && r16(req + 8) == 32);

    /* QEMU answers SetEncodings with an update holding only pseudo-rects: not a frame. */
    uint8_t hdr0[4] = { 0, 0, 0, 2 };
    wr(fd, hdr0, 4);
    rect_hdr(fd, 0, 0, 0, 0, -258);
    rect_hdr(fd, 0, 0, 0, 0, -261);
    uint8_t led0 = 0;
    wr(fd, &led0, 1);
    rd(fd, req, 10);
    CHECK(req[0] == 3 && req[1] == 1);

    /* Update 1: raw 64x32 gradient, a CopyRect, ext-key ack, LED state, ext-desktop-size info, LastRect. */
    uint8_t hdr[4] = { 0, 0, 0, 7 };
    wr(fd, hdr, 4);
    rect_hdr(fd, 0, 0, 64, 32, 0);
    uint8_t *px = malloc(64 * 32 * 4);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x) {
            uint8_t *p = px + (y * 64 + x) * 4;
            p[0] = (uint8_t)x; p[1] = (uint8_t)y; p[2] = 0xAA; p[3] = 0;
        }
    wr(fd, px, 64 * 32 * 4);
    free(px);
    rect_hdr(fd, 8, 0, 4, 4, 1); /* copy (0,0,4x4) -> (8,0) */
    uint8_t cr[4];
    w16(cr, 0); w16(cr + 2, 0);
    wr(fd, cr, 4);
    rect_hdr(fd, 0, 0, 0, 0, -258);
    rect_hdr(fd, 0, 0, 0, 0, -261);
    uint8_t led = 0x02;
    wr(fd, &led, 1);
    rect_hdr(fd, 0, 0, 64, 32, -308);
    uint8_t eds[4 + 16] = { 1, 0, 0, 0 };
    w32(eds + 4, 7); w16(eds + 12, 64); w16(eds + 14, 32); w32(eds + 16, 0);
    wr(fd, eds, sizeof(eds));
    rect_hdr(fd, 0, 0, 0, 0, -224); /* LastRect: count above is an upper bound */

    rd(fd, req, 10);
    CHECK(req[0] == 3 && req[1] == 1);

    /* Server cut text and a bell must be skipped without desync. */
    uint8_t cut[8] = { 3, 0, 0, 0 };
    w32(cut + 4, 5);
    wr(fd, cut, 8);
    wr(fd, "hello", 5);
    uint8_t bell = 2;
    wr(fd, &bell, 1);

    /* Input from the client. */
    rd(fd, s->ptr_msg, 6);
    rd(fd, s->ext_key_msg, 12);
    rd(fd, s->resize_msg, 24);

    /* Update 2: DesktopSize to 100x50. */
    uint8_t hdr2[4] = { 0, 0, 0, 1 };
    wr(fd, hdr2, 4);
    rect_hdr(fd, 0, 0, 100, 50, -223);
    rd(fd, req, 10);
    CHECK(req[0] == 3 && r16(req + 6) == 100 && r16(req + 8) == 50);
    return NULL;
}

static void wait_seq(tr_rfb_t *r, uint64_t want) {
    for (int i = 0; i < 200 && tr_rfb_seq(r) < want; ++i) usleep(5000);
}

static void test_protocol(void) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    srv_t s;
    memset(&s, 0, sizeof(s));
    s.fd = sv[1];
    pthread_t t;
    pthread_create(&t, NULL, server_main, &s);

    char err[256];
    tr_rfb_t *r = tr_rfb_handshake(sv[0], NULL, 2000, err, sizeof(err));
    CHECK(r != NULL);
    if (!r) {
        fprintf(stderr, "handshake: %s\n", err);
        exit(1);
    }
    CHECK(strcmp(tr_rfb_name(r), "test") == 0);
    CHECK(tr_rfb_start(r, NULL, NULL) == 0);
    wait_seq(r, 1);
    usleep(20000);
    CHECK(tr_rfb_seq(r) == 1); /* the pseudo-rect-only update must not count as a frame */
    CHECK(tr_rfb_has_ext_key(r));

    uint8_t *buf = NULL;
    size_t cap = 0;
    uint32_t w = 0, h = 0;
    tr_damage_view_t view = { 0 };
    CHECK(tr_rfb_copy_frame(r, &buf, &cap, &w, &h, &view) >= 1);
    CHECK(w == 64 && h == 32);
    CHECK(!view.valid); /* first copy through a view: full */
    tr_rfb_copy_frame(r, &buf, &cap, &w, &h, &view);
    CHECK(view.valid && view.y0 == view.y1); /* nothing written since */
    /* pixel (20,5) raw: B=x G=y R=0xAA */
    CHECK(buf[(5 * 64 + 20) * 4 + 0] == 20 && buf[(5 * 64 + 20) * 4 + 1] == 5 && buf[(5 * 64 + 20) * 4 + 2] == 0xAA);
    /* CopyRect moved (1,2) -> (9,2): blue channel carries the source x */
    CHECK(buf[(2 * 64 + 9) * 4 + 0] == 1 && buf[(2 * 64 + 9) * 4 + 1] == 2);

    CHECK(tr_rfb_pointer(r, 10, 20, 0x05) == 0);
    CHECK(tr_rfb_key(r, 'a', 0x1e, true) == 0);
    CHECK(tr_rfb_request_resize(r, 1280, 720) == 0);
    wait_seq(r, 2);
    tr_rfb_copy_frame(r, &buf, &cap, &w, &h, &view);
    CHECK(w == 100 && h == 50);
    CHECK(!view.valid); /* resized: full */
    pthread_join(t, NULL);

    CHECK(s.ptr_msg[0] == 5 && s.ptr_msg[1] == 0x05 && r16(s.ptr_msg + 2) == 10 && r16(s.ptr_msg + 4) == 20);
    CHECK(s.ext_key_msg[0] == 255 && s.ext_key_msg[1] == 0 && r16(s.ext_key_msg + 2) == 1);
    CHECK(r32(s.ext_key_msg + 4) == 'a' && r32(s.ext_key_msg + 8) == 0x1e);
    CHECK(s.resize_msg[0] == 251 && r16(s.resize_msg + 2) == 1280 && r16(s.resize_msg + 4) == 720);
    CHECK(s.resize_msg[6] == 1 && r32(s.resize_msg + 8) == 7);

    close(sv[1]);
    for (int i = 0; i < 200 && tr_rfb_alive(r); ++i) usleep(5000);
    CHECK(!tr_rfb_alive(r));
    tr_rfb_destroy(r);
    free(buf);
}

static void test_vnc_auth(void) {
    /* Vector computed independently: bit-reversed key bytes + `openssl enc -des-ecb`. */
    static const uint8_t want[16] = { 0xdf, 0x7e, 0x53, 0xae, 0xf9, 0x19, 0x66, 0x08,
                                      0x78, 0xb0, 0xa5, 0xd6, 0x64, 0x20, 0xa6, 0x5b };
    uint8_t chal[16], out[16];
    for (int i = 0; i < 16; ++i) chal[i] = (uint8_t)i;
    tr_rfb_vnc_auth_response("pve-test", chal, out);
    CHECK(memcmp(out, want, 16) == 0);
    /* Passwords are truncated to 8 characters. */
    tr_rfb_vnc_auth_response("pve-testEXTRA", chal, out);
    CHECK(memcmp(out, want, 16) == 0);

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    srv_t s;
    memset(&s, 0, sizeof(s));
    s.fd = sv[1];
    s.password = "secret";
    pthread_t t;
    pthread_create(&t, NULL, server_main, &s);
    char err[256];
    tr_rfb_t *r = tr_rfb_handshake(sv[0], "secret", 2000, err, sizeof(err));
    CHECK(r != NULL);
    pthread_join(t, NULL);
    tr_rfb_destroy(r);
    close(sv[1]);

    /* No password offered for a server that requires one: clean failure, no hang. */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    wr(sv[1], "RFB 003.008\n", 12);
    uint8_t types[2] = { 1, 2 };
    wr(sv[1], types, 2);
    r = tr_rfb_handshake(sv[0], NULL, 500, err, sizeof(err));
    CHECK(r == NULL);
    CHECK(strstr(err, "password") != NULL);
    close(sv[1]);
}

static void *handshake_thread(void *arg) {
    handshake_server((srv_t *)arg);
    return NULL;
}

/* A raw rect larger than the framebuffer is a protocol error, not a 17 GB allocation. */
static void test_oversized_rect(void) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    srv_t s;
    memset(&s, 0, sizeof(s));
    s.fd = sv[1];
    pthread_t t;
    pthread_create(&t, NULL, handshake_thread, &s);
    char err[256];
    tr_rfb_t *r = tr_rfb_handshake(sv[0], NULL, 2000, err, sizeof(err));
    pthread_join(t, NULL);
    CHECK(r != NULL);
    if (!r) return;
    CHECK(tr_rfb_start(r, NULL, NULL) == 0);
    uint8_t req[10];
    rd(sv[1], req, 10);
    uint8_t hdr[4] = { 0, 0, 0, 1 };
    wr(sv[1], hdr, 4);
    rect_hdr(sv[1], 0, 0, 65535, 65535, 0);
    for (int i = 0; i < 200 && tr_rfb_alive(r); ++i) usleep(5000);
    CHECK(!tr_rfb_alive(r));
    CHECK(tr_rfb_seq(r) == 0);
    tr_rfb_destroy(r);
    close(sv[1]);
}

int main(void) {
    test_oversized_rect();
    test_vnc_auth();
    test_protocol();
    if (g_fail) return 1;
    printf("test_rfb: OK\n");
    return 0;
}
