/*
 * Software-encoder sizing benchmark for GPU-less nodes:
 *   bench_x264 [frames]
 * Encodes desktop-like XRGB content (static background, scrolling text band, moving window)
 * through the same x264 backend tailremote-pve uses, and reports per-frame cost at common
 * VM resolutions. "cores@30fps" = CPU time (all encoder threads) per second of 30 fps video.
 */
#include "tr_encoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern void tr_x264_destroy(void *ctx);

typedef struct {
    double ms_total;
    size_t bytes;
    int n;
} acc_t;

static void on_pkt(const tr_encoded_pkt_t *pkt, void *ud) {
    acc_t *a = (acc_t *)ud;
    a->ms_total += pkt->encode_ms;
    a->bytes += pkt->size;
    a->n++;
}

static void draw(uint8_t *buf, uint32_t w, uint32_t h, int f) {
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t *row = buf + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = row + x * 4;
            /* desktop background gradient */
            p[0] = (uint8_t)(60 + y * 60 / h);
            p[1] = (uint8_t)(40 + x * 40 / w);
            p[2] = 30;
            /* terminal band (left 60%, middle 50%): pseudo-glyphs scrolling up 6 px/frame */
            if (x < w * 6 / 10 && y > h / 4 && y < h * 3 / 4) {
                uint32_t ty = (y + (uint32_t)f * 6) % 16, tx = x % 9;
                uint32_t line = (y + (uint32_t)f * 6) / 16;
                bool ink = ty > 3 && ty < 13 && tx > 1 && tx < 8 && ((line * 7 + x / 9) % 5) != 0 &&
                           (((line * 31 + x / 9 * 17) >> (tx + ty % 3)) & 1);
                p[0] = p[1] = p[2] = ink ? 220 : 16;
            }
        }
    }
    /* a 320x200 "window" moving diagonally */
    uint32_t wx = (uint32_t)(f * 7) % (w - 320), wy = (uint32_t)(f * 3) % (h - 200);
    for (uint32_t y = wy; y < wy + 200; ++y)
        for (uint32_t x = wx; x < wx + 320; ++x) {
            uint8_t *p = buf + ((size_t)y * w + x) * 4;
            p[0] = 230; p[1] = 230; p[2] = (y == wy || y == wy + 199) ? 40 : 235;
        }
}

static double now_ms(clockid_t clk) {
    struct timespec ts;
    clock_gettime(clk, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    int frames = argc > 1 ? atoi(argv[1]) : 150;
    const struct { uint32_t w, h, kbps; } cases[] = {
        { 1024, 768, 6000 }, { 1280, 720, 6000 }, { 1920, 1080, 10000 }, { 2560, 1440, 16000 },
    };
    printf("%-11s %-10s %9s %9s %11s %10s\n", "resolution", "preset", "avg ms", "p95 ms", "cores@30fps", "Mbps@30");
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        uint32_t w = cases[c].w, h = cases[c].h;
        acc_t a = { 0 };
        tr_encoder_cfg_t cfg = { .codec = TR_CODEC_H264, .width = w, .height = h, .fps = 30,
                                 .bitrate_bps = cases[c].kbps * 1000u, .h264_profile_idc = 100 };
        void *enc = tr_x264_create(&cfg, on_pkt, &a);
        if (!enc) return 1;
        uint8_t *buf = malloc((size_t)w * h * 4);
        tr_frame_t fr = { .width = w, .height = h, .stride = w * 4, .drm_format = 0x34325258,
                          .shm_data = buf, .shm_size = (size_t)w * h * 4, .dmabuf_fd = -1 };
        double *ms = calloc((size_t)frames, sizeof(double));
        double cpu_ms = 0.0; /* process CPU time incl. x264 worker threads */
        for (int i = 0; i < frames; ++i) {
            draw(buf, w, h, i);
            fr.pts_us = (int64_t)i * 33333;
            double t0 = now_ms(CLOCK_MONOTONIC), c0 = now_ms(CLOCK_PROCESS_CPUTIME_ID);
            tr_x264_encode(enc, &fr, i == 0);
            ms[i] = now_ms(CLOCK_MONOTONIC) - t0;
            cpu_ms += now_ms(CLOCK_PROCESS_CPUTIME_ID) - c0;
        }
        /* p95 over steady state (skip the first IDR) */
        int n = frames - 1;
        for (int i = 1; i < frames; ++i)
            for (int j = i + 1; j < frames; ++j)
                if (ms[j] < ms[i]) { double t = ms[i]; ms[i] = ms[j]; ms[j] = t; }
        double avg = a.ms_total / (a.n ? a.n : 1);
        const char *preset = getenv("TR_X264_PRESET");
        if (!preset) preset = (uint64_t)w * h * 30 > (uint64_t)1920 * 1080 * 30 ? "ultrafast" : "superfast";
        char res[24];
        snprintf(res, sizeof(res), "%ux%u", w, h);
        printf("%-11s %-10s %9.2f %9.2f %11.2f %10.2f\n", res, preset, avg, ms[1 + n * 95 / 100 - 1],
               cpu_ms / frames * 30.0 / 1000.0, a.bytes * 8.0 / a.n * 30.0 / 1e6);
        tr_x264_destroy(enc);
        free(buf);
        free(ms);
    }
    return 0;
}
