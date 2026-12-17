#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rfb.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define OPENSSL_SUPPRESS_DEPRECATED 1
#include <openssl/des.h>

enum {
    ENC_RAW = 0,
    ENC_COPYRECT = 1,
    ENC_CURSOR = -239,
    ENC_DESKTOP_SIZE = -223,
    ENC_LAST_RECT = -224,
    ENC_QEMU_POINTER_MOTION = -257,
    ENC_QEMU_EXT_KEY = -258,
    ENC_LED_STATE = -261,
    ENC_EXT_DESKTOP_SIZE = -308,
};

#define RFB_MAX_DIM 16384u

struct tr_rfb {
    int fd;
    int minor;
    char name[128];

    pthread_mutex_t fb_mu;
    uint8_t *fb;
    uint32_t w;
    uint32_t h;
    tr_damage_t dmg; /* rows written, for consumers' incremental copies (fb_mu) */
    atomic_uint_fast64_t seq;

    pthread_mutex_t wr_mu;
    pthread_t thread;
    bool thread_started;
    atomic_bool alive;
    atomic_bool stopping;
    atomic_bool has_ext_key;
    atomic_bool has_ext_desktop;
    uint32_t screen_id;
    uint32_t screen_flags;

    tr_rfb_update_cb on_update;
    void *userdata;

    uint8_t *rect_buf;
    size_t rect_cap;
};

/* ---------- I/O helpers ---------- */

static int read_exact(int fd, void *buf, size_t n, int timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        if (timeout_ms >= 0) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr == 0) return -2; /* timeout */
            if (pr < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
        }
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int skip_bytes(int fd, size_t n, int timeout_ms) {
    uint8_t tmp[4096];
    while (n > 0) {
        size_t chunk = n < sizeof(tmp) ? n : sizeof(tmp);
        if (read_exact(fd, tmp, chunk, timeout_ms) != 0) return -1;
        n -= chunk;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static int send_locked(tr_rfb_t *rfb, const void *buf, size_t n) {
    if (!atomic_load(&rfb->alive)) return -1;
    pthread_mutex_lock(&rfb->wr_mu);
    int rc = write_all(rfb->fd, buf, n);
    pthread_mutex_unlock(&rfb->wr_mu);
    if (rc != 0) atomic_store(&rfb->alive, false);
    return rc;
}

/* ---------- VNC auth ---------- */

static uint8_t reverse_bits(uint8_t b) {
    b = (uint8_t)(((b & 0xF0) >> 4) | ((b & 0x0F) << 4));
    b = (uint8_t)(((b & 0xCC) >> 2) | ((b & 0x33) << 2));
    b = (uint8_t)(((b & 0xAA) >> 1) | ((b & 0x55) << 1));
    return b;
}

void tr_rfb_vnc_auth_response(const char *password, const uint8_t challenge[16], uint8_t out[16]) {
    DES_cblock key;
    memset(key, 0, sizeof(key));
    size_t plen = password ? strlen(password) : 0;
    for (size_t i = 0; i < 8 && i < plen; ++i) key[i] = reverse_bits((uint8_t)password[i]);
    DES_key_schedule ks;
    DES_set_key_unchecked(&key, &ks);
    DES_ecb_encrypt((const_DES_cblock *)challenge, (DES_cblock *)out, &ks, DES_ENCRYPT);
    DES_ecb_encrypt((const_DES_cblock *)(challenge + 8), (DES_cblock *)(out + 8), &ks, DES_ENCRYPT);
    memset(&ks, 0, sizeof(ks));
    memset(key, 0, sizeof(key));
}

/* ---------- Handshake ---------- */

static int read_reason(int fd, char *err, size_t cap, int timeout_ms) {
    uint8_t lb[4];
    if (read_exact(fd, lb, 4, timeout_ms) != 0) return -1;
    uint32_t len = be32(lb);
    char reason[256] = {0};
    size_t take = len < sizeof(reason) - 1 ? len : sizeof(reason) - 1;
    if (read_exact(fd, reason, take, timeout_ms) != 0) return -1;
    if (len > take) skip_bytes(fd, len - take, timeout_ms);
    snprintf(err, cap, "server refused: %s", reason);
    return 0;
}

static int send_set_encodings(tr_rfb_t *rfb) {
    static const int32_t encs[] = {
        ENC_RAW, ENC_COPYRECT, ENC_DESKTOP_SIZE, ENC_EXT_DESKTOP_SIZE,
        ENC_QEMU_EXT_KEY, ENC_LED_STATE, ENC_LAST_RECT,
    };
    const size_t n = sizeof(encs) / sizeof(encs[0]);
    uint8_t msg[4 + 4 * sizeof(encs) / sizeof(encs[0])];
    msg[0] = 2;
    msg[1] = 0;
    wr16(msg + 2, (uint16_t)n);
    for (size_t i = 0; i < n; ++i) wr32(msg + 4 + i * 4, (uint32_t)encs[i]);
    return write_all(rfb->fd, msg, sizeof(msg));
}

static int send_set_pixel_format(tr_rfb_t *rfb) {
    uint8_t msg[20] = {0};
    msg[0] = 0;               /* SetPixelFormat */
    msg[4] = 32;              /* bits-per-pixel */
    msg[5] = 24;              /* depth */
    msg[6] = 0;               /* big-endian-flag: little endian => B,G,R,X in memory */
    msg[7] = 1;               /* true-colour */
    wr16(msg + 8, 255);       /* red-max */
    wr16(msg + 10, 255);      /* green-max */
    wr16(msg + 12, 255);      /* blue-max */
    msg[14] = 16;             /* red-shift */
    msg[15] = 8;              /* green-shift */
    msg[16] = 0;              /* blue-shift */
    return write_all(rfb->fd, msg, sizeof(msg));
}

static int send_update_request(tr_rfb_t *rfb, bool incremental) {
    uint8_t msg[10];
    uint32_t w, h;
    pthread_mutex_lock(&rfb->fb_mu);
    w = rfb->w;
    h = rfb->h;
    pthread_mutex_unlock(&rfb->fb_mu);
    msg[0] = 3;
    msg[1] = incremental ? 1 : 0;
    wr16(msg + 2, 0);
    wr16(msg + 4, 0);
    wr16(msg + 6, (uint16_t)w);
    wr16(msg + 8, (uint16_t)h);
    return send_locked(rfb, msg, sizeof(msg));
}

tr_rfb_t *tr_rfb_handshake(int fd, const char *password, int timeout_ms, char *err, size_t err_cap) {
    char dummy[8];
    if (!err) {
        err = dummy;
        err_cap = sizeof(dummy);
    }
    err[0] = '\0';
    if (fd < 0) {
        snprintf(err, err_cap, "invalid socket");
        return NULL;
    }
    tr_rfb_t *rfb = (tr_rfb_t *)calloc(1, sizeof(*rfb));
    if (!rfb) {
        close(fd);
        snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    rfb->fd = fd;
    pthread_mutex_init(&rfb->fb_mu, NULL);
    pthread_mutex_init(&rfb->wr_mu, NULL);
    atomic_init(&rfb->seq, 0);
    atomic_init(&rfb->alive, true);
    atomic_init(&rfb->stopping, false);
    atomic_init(&rfb->has_ext_key, false);
    atomic_init(&rfb->has_ext_desktop, false);

    uint8_t ver[12];
    if (read_exact(fd, ver, 12, timeout_ms) != 0 || memcmp(ver, "RFB ", 4) != 0) {
        snprintf(err, err_cap, "no RFB greeting");
        goto fail;
    }
    int major = atoi((const char *)ver + 4);
    int minor = atoi((const char *)ver + 8);
    if (major != 3) {
        snprintf(err, err_cap, "unsupported RFB version %d.%d", major, minor);
        goto fail;
    }
    rfb->minor = minor >= 8 ? 8 : (minor >= 7 ? 7 : 3);
    char reply[13];
    snprintf(reply, sizeof(reply), "RFB 003.%03d\n", rfb->minor);
    if (write_all(fd, reply, 12) != 0) {
        snprintf(err, err_cap, "write failed");
        goto fail;
    }

    const bool want_pw = password && password[0];
    uint32_t sec = 0;
    if (rfb->minor == 3) {
        uint8_t b[4];
        if (read_exact(fd, b, 4, timeout_ms) != 0) goto io_fail;
        sec = be32(b);
        if (sec == 0) {
            read_reason(fd, err, err_cap, timeout_ms);
            goto fail;
        }
    } else {
        uint8_t n;
        if (read_exact(fd, &n, 1, timeout_ms) != 0) goto io_fail;
        if (n == 0) {
            read_reason(fd, err, err_cap, timeout_ms);
            goto fail;
        }
        uint8_t types[255];
        if (read_exact(fd, types, n, timeout_ms) != 0) goto io_fail;
        bool has_none = false, has_vnc = false;
        for (uint8_t i = 0; i < n; ++i) {
            if (types[i] == 1) has_none = true;
            if (types[i] == 2) has_vnc = true;
        }
        if (has_none) sec = 1;
        else if (has_vnc && want_pw) sec = 2;
        else {
            snprintf(err, err_cap, has_vnc ? "VNC password required" : "no supported security type");
            goto fail;
        }
        uint8_t choice = (uint8_t)sec;
        if (write_all(fd, &choice, 1) != 0) goto io_fail;
    }

    if (sec == 2) {
        if (!want_pw) {
            snprintf(err, err_cap, "VNC password required");
            goto fail;
        }
        uint8_t chal[16], resp[16];
        if (read_exact(fd, chal, 16, timeout_ms) != 0) goto io_fail;
        tr_rfb_vnc_auth_response(password, chal, resp);
        if (write_all(fd, resp, 16) != 0) goto io_fail;
    } else if (sec != 1) {
        snprintf(err, err_cap, "unsupported security type %u", sec);
        goto fail;
    }

    if (sec == 2 || rfb->minor == 8) {
        uint8_t r[4];
        if (read_exact(fd, r, 4, timeout_ms) != 0) goto io_fail;
        if (be32(r) != 0) {
            if (rfb->minor == 8) read_reason(fd, err, err_cap, timeout_ms);
            else snprintf(err, err_cap, "authentication failed");
            goto fail;
        }
    }

    uint8_t shared = 1;
    if (write_all(fd, &shared, 1) != 0) goto io_fail;
    uint8_t si[24];
    if (read_exact(fd, si, 24, timeout_ms) != 0) goto io_fail;
    rfb->w = be16(si);
    rfb->h = be16(si + 2);
    uint32_t nlen = be32(si + 20);
    size_t take = nlen < sizeof(rfb->name) - 1 ? nlen : sizeof(rfb->name) - 1;
    if (read_exact(fd, rfb->name, take, timeout_ms) != 0) goto io_fail;
    rfb->name[take] = '\0';
    if (nlen > take && skip_bytes(fd, nlen - take, timeout_ms) != 0) goto io_fail;
    if (rfb->w == 0 || rfb->h == 0 || rfb->w > RFB_MAX_DIM || rfb->h > RFB_MAX_DIM) {
        snprintf(err, err_cap, "bad framebuffer size %ux%u", rfb->w, rfb->h);
        goto fail;
    }
    rfb->fb = (uint8_t *)calloc((size_t)rfb->w * rfb->h, 4);
    if (!rfb->fb || tr_damage_reset(&rfb->dmg, rfb->h) != 0) {
        snprintf(err, err_cap, "out of memory");
        goto fail;
    }
    if (send_set_pixel_format(rfb) != 0 || send_set_encodings(rfb) != 0) goto io_fail;
    return rfb;

io_fail:
    if (!err[0]) snprintf(err, err_cap, "connection closed during handshake");
fail:
    close(fd);
    pthread_mutex_destroy(&rfb->fb_mu);
    pthread_mutex_destroy(&rfb->wr_mu);
    free(rfb->fb);
    tr_damage_free(&rfb->dmg);
    free(rfb);
    return NULL;
}

/* ---------- Reader thread ---------- */

static int ensure_rect_buf(tr_rfb_t *rfb, size_t need) {
    if (rfb->rect_cap >= need) return 0;
    uint8_t *n = (uint8_t *)realloc(rfb->rect_buf, need);
    if (!n) return -1;
    rfb->rect_buf = n;
    rfb->rect_cap = need;
    return 0;
}

static int resize_fb(tr_rfb_t *rfb, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > RFB_MAX_DIM || h > RFB_MAX_DIM) return -1;
    uint8_t *nfb = (uint8_t *)calloc((size_t)w * h, 4);
    if (!nfb) return -1;
    pthread_mutex_lock(&rfb->fb_mu);
    if (tr_damage_reset(&rfb->dmg, h) != 0) {
        pthread_mutex_unlock(&rfb->fb_mu);
        free(nfb);
        return -1;
    }
    free(rfb->fb);
    rfb->fb = nfb;
    rfb->w = w;
    rfb->h = h;
    pthread_mutex_unlock(&rfb->fb_mu);
    return 0;
}

static int handle_raw(tr_rfb_t *rfb, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    size_t row = (size_t)w * 4u;
    size_t total = row * h;
    if (total == 0) return 0;
    if (ensure_rect_buf(rfb, total) != 0) return -1;
    if (read_exact(rfb->fd, rfb->rect_buf, total, -1) != 0) return -1;
    pthread_mutex_lock(&rfb->fb_mu);
    if (x < rfb->w && y < rfb->h) {
        uint32_t cw = (uint32_t)x + w > rfb->w ? rfb->w - x : w;
        uint32_t ch = (uint32_t)y + h > rfb->h ? rfb->h - y : h;
        size_t stride = (size_t)rfb->w * 4u;
        for (uint32_t r = 0; r < ch; ++r) {
            memcpy(rfb->fb + (size_t)(y + r) * stride + (size_t)x * 4u,
                   rfb->rect_buf + (size_t)r * row, (size_t)cw * 4u);
        }
        tr_damage_mark(&rfb->dmg, y, (int64_t)y + ch);
    }
    pthread_mutex_unlock(&rfb->fb_mu);
    return 0;
}

static int handle_copyrect(tr_rfb_t *rfb, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    uint8_t b[4];
    if (read_exact(rfb->fd, b, 4, -1) != 0) return -1;
    uint32_t sx = be16(b), sy = be16(b + 2);
    pthread_mutex_lock(&rfb->fb_mu);
    if ((uint32_t)x + w <= rfb->w && (uint32_t)y + h <= rfb->h &&
        sx + w <= rfb->w && sy + h <= rfb->h) {
        size_t stride = (size_t)rfb->w * 4u;
        size_t len = (size_t)w * 4u;
        if (sy < y) {
            for (int r = (int)h - 1; r >= 0; --r)
                memmove(rfb->fb + (size_t)(y + r) * stride + (size_t)x * 4u,
                        rfb->fb + (size_t)(sy + r) * stride + (size_t)sx * 4u, len);
        } else {
            for (uint32_t r = 0; r < h; ++r)
                memmove(rfb->fb + (size_t)(y + r) * stride + (size_t)x * 4u,
                        rfb->fb + (size_t)(sy + r) * stride + (size_t)sx * 4u, len);
        }
        tr_damage_mark(&rfb->dmg, y, (int64_t)y + h);
    }
    pthread_mutex_unlock(&rfb->fb_mu);
    return 0;
}

static int handle_ext_desktop_size(tr_rfb_t *rfb, uint16_t status, uint16_t w, uint16_t h) {
    uint8_t hdr[4];
    if (read_exact(rfb->fd, hdr, 4, -1) != 0) return -1;
    uint8_t n = hdr[0];
    for (uint8_t i = 0; i < n; ++i) {
        uint8_t s[16];
        if (read_exact(rfb->fd, s, 16, -1) != 0) return -1;
        if (i == 0) {
            rfb->screen_id = be32(s);
            rfb->screen_flags = be32(s + 12);
        }
    }
    atomic_store(&rfb->has_ext_desktop, true);
    if (status != 0) return 0; /* error reply to a SetDesktopSize request: size unchanged */
    if (w != rfb->w || h != rfb->h) return resize_fb(rfb, w, h);
    return 0;
}

/* Returns -1 on error, 1 if the update changed pixels or geometry, 0 for pseudo-rects only
 * (e.g. QEMU's extension acks and LED state, which arrive as their own updates). */
static int handle_fb_update(tr_rfb_t *rfb) {
    int changed = 0;
    uint8_t hdr[3];
    if (read_exact(rfb->fd, hdr, 3, -1) != 0) return -1;
    uint16_t nrects = be16(hdr + 1);
    for (uint32_t i = 0; i < nrects; ++i) {
        uint8_t rh[12];
        if (read_exact(rfb->fd, rh, 12, -1) != 0) return -1;
        uint16_t x = be16(rh), y = be16(rh + 2), w = be16(rh + 4), h = be16(rh + 6);
        int32_t enc = (int32_t)be32(rh + 8);
        int rc = 0;
        if ((enc == ENC_RAW || enc == ENC_COPYRECT) &&
            ((uint32_t)x + w > rfb->w || (uint32_t)y + h > rfb->h)) {
            /* Pixel rects must lie inside the framebuffer (bounds the raw read buffer too). */
            fprintf(stderr, "[rfb] rect %ux%u+%u+%u outside %ux%u framebuffer\n", w, h, x, y, rfb->w, rfb->h);
            return -1;
        }
        switch (enc) {
        case ENC_RAW: rc = handle_raw(rfb, x, y, w, h); changed = 1; break;
        case ENC_COPYRECT: rc = handle_copyrect(rfb, x, y, w, h); changed = 1; break;
        case ENC_DESKTOP_SIZE: rc = resize_fb(rfb, w, h); changed = 1; break;
        case ENC_EXT_DESKTOP_SIZE: {
            uint32_t ow = rfb->w, oh = rfb->h;
            rc = handle_ext_desktop_size(rfb, y, w, h);
            if (rfb->w != ow || rfb->h != oh) changed = 1;
            break;
        }
        case ENC_QEMU_EXT_KEY: atomic_store(&rfb->has_ext_key, true); break;
        case ENC_QEMU_POINTER_MOTION: break;
        case ENC_LED_STATE: rc = skip_bytes(rfb->fd, 1, -1); break;
        case ENC_CURSOR: {
            if (w > 512u || h > 512u) return -1;
            size_t px = (size_t)w * h * 4u;
            size_t mask = (size_t)((w + 7u) / 8u) * h;
            rc = skip_bytes(rfb->fd, px + mask, -1);
            break;
        }
        case ENC_LAST_RECT: i = nrects; break;
        default:
            fprintf(stderr, "[rfb] unsupported encoding %d\n", enc);
            return -1;
        }
        if (rc != 0) return -1;
    }
    return changed;
}

static void *reader_main(void *arg) {
    tr_rfb_t *rfb = (tr_rfb_t *)arg;
    if (send_update_request(rfb, false) != 0) goto done;
    while (!atomic_load(&rfb->stopping)) {
        uint8_t type;
        if (read_exact(rfb->fd, &type, 1, -1) != 0) break;
        if (type == 0) {
            int changed = handle_fb_update(rfb);
            if (changed < 0) break;
            /* Ask for the next update before publishing this one: keeps the pipeline full. */
            if (send_update_request(rfb, true) != 0) break;
            if (changed) {
                atomic_fetch_add(&rfb->seq, 1);
                if (rfb->on_update) rfb->on_update(rfb->userdata);
            }
        } else if (type == 1) {
            uint8_t b[5];
            if (read_exact(rfb->fd, b, 5, -1) != 0) break;
            if (skip_bytes(rfb->fd, (size_t)be16(b + 3) * 6u, -1) != 0) break;
        } else if (type == 2) {
            /* Bell */
        } else if (type == 3) {
            uint8_t b[7];
            if (read_exact(rfb->fd, b, 7, -1) != 0) break;
            int32_t len = (int32_t)be32(b + 3);
            size_t n = len < 0 ? (size_t)(-(int64_t)len) : (size_t)len;
            if (n > (64u << 20) || skip_bytes(rfb->fd, n, -1) != 0) break;
        } else {
            fprintf(stderr, "[rfb] unsupported server message %u\n", type);
            break;
        }
    }
done:
    atomic_store(&rfb->alive, false);
    if (rfb->on_update) rfb->on_update(rfb->userdata); /* wake consumers so they notice */
    return NULL;
}

int tr_rfb_start(tr_rfb_t *rfb, tr_rfb_update_cb on_update, void *userdata) {
    if (!rfb || rfb->thread_started) return -1;
    rfb->on_update = on_update;
    rfb->userdata = userdata;
    if (pthread_create(&rfb->thread, NULL, reader_main, rfb) != 0) return -1;
    rfb->thread_started = true;
    return 0;
}

void tr_rfb_destroy(tr_rfb_t *rfb) {
    if (!rfb) return;
    atomic_store(&rfb->stopping, true);
    shutdown(rfb->fd, SHUT_RDWR);
    if (rfb->thread_started) pthread_join(rfb->thread, NULL);
    close(rfb->fd);
    pthread_mutex_destroy(&rfb->fb_mu);
    pthread_mutex_destroy(&rfb->wr_mu);
    free(rfb->fb);
    free(rfb->rect_buf);
    tr_damage_free(&rfb->dmg);
    free(rfb);
}

/* ---------- Accessors ---------- */

bool tr_rfb_alive(const tr_rfb_t *rfb) {
    return rfb && atomic_load(&((tr_rfb_t *)rfb)->alive);
}

void tr_rfb_size(const tr_rfb_t *rfb, uint32_t *w, uint32_t *h) {
    tr_rfb_t *r = (tr_rfb_t *)rfb;
    pthread_mutex_lock(&r->fb_mu);
    if (w) *w = r->w;
    if (h) *h = r->h;
    pthread_mutex_unlock(&r->fb_mu);
}

const char *tr_rfb_name(const tr_rfb_t *rfb) {
    return rfb ? rfb->name : "";
}

uint64_t tr_rfb_seq(const tr_rfb_t *rfb) {
    return rfb ? atomic_load(&((tr_rfb_t *)rfb)->seq) : 0;
}

uint64_t tr_rfb_copy_frame(tr_rfb_t *rfb, uint8_t **dst, size_t *dst_cap, uint32_t *w, uint32_t *h,
                           tr_damage_view_t *view) {
    if (!rfb || !dst || !dst_cap) return 0;
    pthread_mutex_lock(&rfb->fb_mu);
    size_t need = (size_t)rfb->w * rfb->h * 4u;
    bool full = !view || tr_damage_needs_full(&rfb->dmg, view, rfb->w, rfb->h) || !*dst;
    if (*dst_cap < need) {
        uint8_t *n = (uint8_t *)realloc(*dst, need);
        if (!n) {
            pthread_mutex_unlock(&rfb->fb_mu);
            return 0;
        }
        *dst = n;
        *dst_cap = need;
    }
    if (full) {
        memcpy(*dst, rfb->fb, need);
    } else {
        /* Only rows written since this consumer's last copy. */
        const size_t stride = (size_t)rfb->w * 4u;
        uint32_t y0 = UINT32_MAX, y1 = 0;
        for (uint32_t y = 0; y < rfb->h; ++y) {
            if (!tr_damage_row_dirty(&rfb->dmg, view, y)) continue;
            memcpy(*dst + y * stride, rfb->fb + y * stride, stride);
            if (y0 == UINT32_MAX) y0 = y;
            y1 = y + 1u;
        }
        if (y0 == UINT32_MAX) y0 = y1 = 0;
        tr_damage_commit(&rfb->dmg, view, rfb->w, rfb->h, true, y0, y1);
        if (tr_damage_verify_enabled() && memcmp(*dst, rfb->fb, need) != 0) {
            fprintf(stderr, "[rfb] damage mismatch: incremental copy differs from the framebuffer\n");
        }
    }
    if (full && view) tr_damage_commit(&rfb->dmg, view, rfb->w, rfb->h, false, 0, rfb->h);
    if (w) *w = rfb->w;
    if (h) *h = rfb->h;
    uint64_t seq = atomic_load(&rfb->seq);
    pthread_mutex_unlock(&rfb->fb_mu);
    return seq;
}

bool tr_rfb_has_ext_key(const tr_rfb_t *rfb) {
    return rfb && atomic_load(&((tr_rfb_t *)rfb)->has_ext_key);
}

/* ---------- Input ---------- */

int tr_rfb_pointer(tr_rfb_t *rfb, uint16_t x, uint16_t y, uint8_t mask) {
    if (!rfb) return -1;
    uint8_t msg[6];
    msg[0] = 5;
    msg[1] = mask;
    wr16(msg + 2, x);
    wr16(msg + 4, y);
    return send_locked(rfb, msg, sizeof(msg));
}

int tr_rfb_key(tr_rfb_t *rfb, uint32_t keysym, uint32_t xt_code, bool down) {
    if (!rfb) return -1;
    if (xt_code != 0 && atomic_load(&rfb->has_ext_key)) {
        uint8_t msg[12];
        msg[0] = 255; /* QEMU client message */
        msg[1] = 0;   /* Extended key event */
        wr16(msg + 2, down ? 1 : 0);
        wr32(msg + 4, keysym);
        wr32(msg + 8, xt_code);
        return send_locked(rfb, msg, sizeof(msg));
    }
    if (keysym == 0) return -1;
    uint8_t msg[8] = {0};
    msg[0] = 4;
    msg[1] = down ? 1 : 0;
    wr32(msg + 4, keysym);
    return send_locked(rfb, msg, sizeof(msg));
}

int tr_rfb_request_resize(tr_rfb_t *rfb, uint16_t w, uint16_t h) {
    if (!rfb || !atomic_load(&rfb->has_ext_desktop) || w == 0 || h == 0) return -1;
    uint8_t msg[24] = {0};
    msg[0] = 251; /* SetDesktopSize */
    wr16(msg + 2, w);
    wr16(msg + 4, h);
    msg[6] = 1;   /* number-of-screens */
    wr32(msg + 8, rfb->screen_id);
    wr16(msg + 12, 0);
    wr16(msg + 14, 0);
    wr16(msg + 16, w);
    wr16(msg + 18, h);
    wr32(msg + 20, rfb->screen_flags);
    return send_locked(rfb, msg, sizeof(msg));
}
