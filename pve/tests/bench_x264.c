/*
 * Software-encoder sizing benchmark for GPU-less nodes:
 *   bench_pve_x264 [frames]
 * Encodes desktop-like XRGB content (static background, scrolling text band, moving window)
 * through the same x264 backend tailremote-pve uses.
 *
 * Part 1 breaks the per-frame cost into stages (single thread, ms per frame):
 *   copy     the framebuffer memcpy deliver() does before encoding
 *   orig     the original scalar scale_rgb32() + rgb32_to_i420() (pre-SIMD baseline)
 *   scalar/sse2/avx2  tr_rgb32_frame_to_i420() with that implementation (fused scale+convert)
 * Part 2 times tr_x264_encode() end to end at 30 and 60 fps session rates:
 *   ms       wall time per frame (conversion + x264, x264 slices run on worker threads)
 *   cores    process CPU time (all threads) per second of video at that fps
 *   conv     share of the conversion (best implementation) in that CPU time
 * TR_YUV_IMPL, TR_X264_PRESET, TR_X264_THREADS and TR_X264_OPTS are honoured.
 */
#include "tr_encoder.h"
#include "rgb2yuv_ref.h"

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

typedef struct {
    uint32_t sw, sh, dw, dh, kbps;
} bcase_t;

static const bcase_t k_cases[] = {
    { 1280, 800, 1280, 800, 6000 },   /* typical VM console, native */
    { 1920, 1080, 1920, 1080, 10000 }, /* 1080p native */
    { 1920, 1080, 1280, 720, 6000 },  /* browser H.264 level forces a downscale */
    { 2560, 1440, 2560, 1440, 16000 },
};
#define NCASES (sizeof(k_cases) / sizeof(k_cases[0]))

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* Median ms of fn over the frames (content changes every frame, like the encode loop). */
#define STAGE(out, frames, bufs, body)                                 \
    do {                                                               \
        double *t_ = calloc((size_t)(frames), sizeof(double));       \
        for (int f_ = 0; f_ < (frames); ++f_) {                        \
            const uint8_t *src = (bufs)[f_ & 1];                       \
            (void)src;                                                 \
            double t0_ = now_ms(CLOCK_MONOTONIC);                      \
            body;                                                      \
            t_[f_] = now_ms(CLOCK_MONOTONIC) - t0_;                    \
        }                                                              \
        qsort(t_, (size_t)(frames), sizeof(double), cmp_d);            \
        (out) = t_[(frames) / 2];                                      \
        free(t_);                                                      \
    } while (0)

static double g_conv_ms[NCASES]; /* best-implementation conversion cost, for part 2 */

static void stages(int frames) {
    tr_yuv_impl_t best = tr_yuv_impl_resolve(TR_YUV_IMPL_AUTO);
    printf("Stage cost, ms per frame (median, 1 thread). Conversion implementation in use: %s\n",
           tr_yuv_impl_name(best));
    printf("%-21s %7s %7s %7s %7s %7s\n", "case", "copy", "orig", "scalar", "sse2", "avx2");
    for (size_t c = 0; c < NCASES; ++c) {
        const bcase_t *k = &k_cases[c];
        size_t fsz = (size_t)k->sw * k->sh * 4u;
        uint8_t *bufs[2] = { malloc(fsz), malloc(fsz) };
        draw(bufs[0], k->sw, k->sh, 0);
        draw(bufs[1], k->sw, k->sh, 1);
        uint8_t *copy = malloc(fsz);
        uint8_t *scaled = malloc((size_t)k->dw * k->dh * 4u);
        uint8_t *yuv = malloc((size_t)k->dw * k->dh * 3u / 2u);
        tr_i420_t img = { yuv, yuv + (size_t)k->dw * k->dh, yuv + (size_t)k->dw * k->dh * 5u / 4u,
                          (int)k->dw, (int)(k->dw / 2u), (int)(k->dw / 2u) };
        bool scale = k->sw != k->dw || k->sh != k->dh;
        double t_copy, t_orig, t_impl[3] = { -1, -1, -1 };
        STAGE(t_copy, frames, bufs, memcpy(copy, src, fsz));
        STAGE(t_orig, frames, bufs, {
            const uint8_t *s = src;
            uint32_t st = k->sw * 4u;
            if (scale) {
                ref_scale_rgb32(scaled, src, k->sw, k->sh, k->sw * 4u, k->dw, k->dh);
                s = scaled;
                st = k->dw * 4u;
            }
            ref_rgb32_to_i420(s, st, k->dw, k->dh, false, false, &img);
        });
        const tr_yuv_impl_t impls[3] = { TR_YUV_IMPL_SCALAR, TR_YUV_IMPL_SSE2, TR_YUV_IMPL_AVX2 };
        for (int i = 0; i < 3; ++i) {
            if (!tr_yuv_impl_available(impls[i])) continue;
            tr_yuv_scaler_t *sc = NULL;
            STAGE(t_impl[i], frames, bufs,
                  tr_rgb32_frame_to_i420(&sc, impls[i], src, k->sw, k->sh, (size_t)k->sw * 4u, k->dw, k->dh, false,
                                         false, &img));
            tr_yuv_scaler_destroy(sc);
            if (impls[i] == best) g_conv_ms[c] = t_impl[i];
        }
        char name[32];
        if (scale) snprintf(name, sizeof(name), "%ux%u->%ux%u", k->sw, k->sh, k->dw, k->dh);
        else snprintf(name, sizeof(name), "%ux%u", k->sw, k->sh);
        printf("%-21s %7.3f %7.3f", name, t_copy, t_orig);
        for (int i = 0; i < 3; ++i) {
            if (t_impl[i] < 0) printf(" %7s", "-");
            else printf(" %7.3f", t_impl[i]);
        }
        printf("\n");
        free(bufs[0]);
        free(bufs[1]);
        free(copy);
        free(scaled);
        free(yuv);
    }
}

static void encode(int frames) {
    printf("\nEnd to end tr_x264_encode() (synthetic desktop content, %d frames)\n", frames);
    printf("%-21s %4s %-10s %8s %8s %8s %8s %8s\n", "case", "fps", "preset", "avg ms", "p95 ms", "cores",
           "conv %", "Mbps");
    const uint32_t fps_list[] = { 30, 60 };
    for (size_t c = 0; c < NCASES; ++c) {
        const bcase_t *k = &k_cases[c];
        for (size_t fi = 0; fi < 2; ++fi) {
            uint32_t fps = fps_list[fi];
            acc_t a = { 0 };
            tr_encoder_cfg_t cfg = { .codec = TR_CODEC_H264, .width = k->dw, .height = k->dh, .fps = fps,
                                     .bitrate_bps = k->kbps * 1000u, .h264_profile_idc = 100 };
            void *enc = tr_x264_create(&cfg, on_pkt, &a);
            if (!enc) {
                printf("x264 create failed\n");
                return;
            }
            uint8_t *buf = malloc((size_t)k->sw * k->sh * 4);
            tr_frame_t fr = { .width = k->sw, .height = k->sh, .stride = k->sw * 4, .drm_format = 0x34325258,
                              .shm_data = buf, .shm_size = (size_t)k->sw * k->sh * 4, .dmabuf_fd = -1 };
            double *ms = calloc((size_t)frames, sizeof(double));
            double cpu_ms = 0.0; /* process CPU time incl. x264 worker threads */
            for (int i = 0; i < frames; ++i) {
                draw(buf, k->sw, k->sh, i);
                fr.pts_us = (int64_t)i * 1000000 / fps;
                double t0 = now_ms(CLOCK_MONOTONIC), c0 = now_ms(CLOCK_PROCESS_CPUTIME_ID);
                tr_x264_encode(enc, &fr, i == 0);
                ms[i] = now_ms(CLOCK_MONOTONIC) - t0;
                cpu_ms += now_ms(CLOCK_PROCESS_CPUTIME_ID) - c0;
            }
            /* p95 over steady state (skip the first IDR) */
            qsort(ms + 1, (size_t)frames - 1, sizeof(double), cmp_d);
            double avg = a.ms_total / (a.n ? a.n : 1);
            const char *preset = getenv("TR_X264_PRESET");
            if (!preset)
                preset = (uint64_t)k->dw * k->dh * fps > (uint64_t)1920 * 1080 * 30 ? "ultrafast" : "superfast";
            char name[32];
            if (k->sw != k->dw || k->sh != k->dh) snprintf(name, sizeof(name), "%ux%u->%ux%u", k->sw, k->sh, k->dw, k->dh);
            else snprintf(name, sizeof(name), "%ux%u", k->sw, k->sh);
            double cpf = cpu_ms / frames;
            printf("%-21s %4u %-10s %8.2f %8.2f %8.3f %7.0f%% %8.2f\n", name, fps, preset, avg,
                   ms[1 + (frames - 1) * 95 / 100 - 1], cpf * fps / 1000.0,
                   g_conv_ms[c] > 0 ? 100.0 * g_conv_ms[c] / cpf : 0.0, a.bytes * 8.0 / a.n * fps / 1e6);
            tr_x264_destroy(enc);
            free(buf);
            free(ms);
        }
    }
}

/* A 160x120 box moving over a static desktop (a dragged window, an animation): the capture
 * reports which rows changed, so only those are converted. Same frames with and without the
 * hint. */
static void damage(int frames) {
    printf("\nDamage-limited conversion: 160x120 box moving over a static picture (%d frames, 60 fps)\n", frames);
    printf("%-21s %-12s %8s %8s\n", "case", "rows", "avg ms", "cores");
    const uint32_t sizes[][2] = { { 1280, 800 }, { 1920, 1080 } };
    for (size_t c = 0; c < 2; ++c) {
        uint32_t W = sizes[c][0], H = sizes[c][1];
        for (int hint = 0; hint < 2; ++hint) {
            acc_t a = { 0 };
            tr_encoder_cfg_t cfg = { .codec = TR_CODEC_H264, .width = W, .height = H, .fps = 60,
                                     .bitrate_bps = 8000000u, .h264_profile_idc = 100 };
            void *enc = tr_x264_create(&cfg, on_pkt, &a);
            if (!enc) return;
            uint8_t *buf = malloc((size_t)W * H * 4);
            draw(buf, W, H, 0);
            tr_frame_t fr = { .width = W, .height = H, .stride = W * 4, .drm_format = 0x34325258, .shm_data = buf,
                              .shm_size = (size_t)W * H * 4, .dmabuf_fd = -1 };
            double cpu_ms = 0.0;
            int bx = 0, by = 0, dx = 9, dy = 5;
            for (int i = 0; i < frames; ++i) {
                int ox = bx, oy = by;
                bx += dx; by += dy;
                if (bx < 0 || bx + 160 > (int)W) { dx = -dx; bx += 2 * dx; }
                if (by < 0 || by + 120 > (int)H) { dy = -dy; by += 2 * dy; }
                for (int y = oy; y < oy + 120; ++y) memset(buf + ((size_t)y * W + (size_t)ox) * 4, 0x30, 160 * 4);
                for (int y = by; y < by + 120; ++y) memset(buf + ((size_t)y * W + (size_t)bx) * 4, 0xc0 + (i & 31), 160 * 4);
                fr.damage_valid = hint && i > 0;
                fr.damage_y0 = (uint32_t)(oy < by ? oy : by);
                fr.damage_y1 = (uint32_t)(oy > by ? oy : by) + 120u;
                fr.pts_us = (int64_t)i * 1000000 / 60;
                double c0 = now_ms(CLOCK_PROCESS_CPUTIME_ID);
                tr_x264_encode(enc, &fr, i == 0);
                cpu_ms += now_ms(CLOCK_PROCESS_CPUTIME_ID) - c0;
            }
            char name[32];
            snprintf(name, sizeof(name), "%ux%u", W, H);
            printf("%-21s %-12s %8.2f %8.3f\n", name, hint ? "changed only" : "all", a.ms_total / (a.n ? a.n : 1),
                   cpu_ms / frames * 60.0 / 1000.0);
            tr_x264_destroy(enc);
            free(buf);
        }
    }
}

int main(int argc, char **argv) {
    int frames = argc > 1 ? atoi(argv[1]) : 150;
    if (frames < 4) frames = 4;
    const char *only = getenv("BENCH_ONLY"); /* "stages", "encode" or "damage" */
    if (!only || strcmp(only, "encode") != 0) stages(frames);
    if (!only || strcmp(only, "stages") != 0) encode(frames);
    if (!only || strcmp(only, "damage") == 0) damage(frames * 2);
    return 0;
}
