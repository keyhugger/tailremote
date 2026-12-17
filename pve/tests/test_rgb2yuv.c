/*
 * RGB32 -> I420 converter and bilinear scaler: every implementation available on this CPU
 * (scalar, SSE2, AVX2) must reproduce the original scalar code (kept verbatim below as the
 * reference) bit for bit, on random and edge-case inputs, without touching bytes outside the
 * destination rectangle.
 */
#include "tr_rgb2yuv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
static long g_checked = 0;
#define CHECK(c, ...)                                                       \
    do {                                                                    \
        if (!(c)) {                                                         \
            if (g_fail++ < 20) {                                            \
                fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
                fprintf(stderr, __VA_ARGS__);                               \
                fputc('\n', stderr);                                        \
            }                                                               \
        }                                                                   \
    } while (0)

#include "rgb2yuv_ref.h"

/* ---------- inputs ---------- */

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

enum { PAT_RANDOM, PAT_ZERO, PAT_WHITE, PAT_EXTREMES, PAT_CHECKER, PAT_COUNT };
static const char *k_pat[] = { "random", "zero", "white", "extremes", "checker" };

/* Fills a stride-padded buffer; the X/alpha byte is random everywhere so ARGB/ABGR alpha cannot
 * leak into the result. Padding bytes are random too. */
static void fill(uint8_t *buf, size_t size, uint32_t w, uint32_t h, size_t stride, int pat) {
    for (size_t i = 0; i < size; ++i) buf[i] = (uint8_t)rnd();
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = buf + (size_t)y * stride + (size_t)x * 4u;
            switch (pat) {
            case PAT_ZERO: p[0] = p[1] = p[2] = 0; break;
            case PAT_WHITE: p[0] = p[1] = p[2] = 255; break;
            case PAT_EXTREMES: /* every channel independently 0 or 255: worst-case sums */
                p[0] = (rnd() & 1) ? 255 : 0;
                p[1] = (rnd() & 1) ? 255 : 0;
                p[2] = (rnd() & 1) ? 255 : 0;
                break;
            case PAT_CHECKER: {
                bool on = ((x ^ y) & 1) != 0;
                p[0] = on ? 255 : 0; /* pure blue vs pure red/green: max +/- chroma */
                p[1] = on ? 0 : 255;
                p[2] = on ? 0 : 255;
                break;
            }
            default: break;
            }
        }
}

typedef struct {
    uint8_t *mem;
    size_t ysz, csz;
    tr_i420_t img;
} planes_t;

#define GUARD 0xA5
#define PAD 37 /* odd plane padding, catches writes past the row and misaligned stores */

static void planes_init(planes_t *p, uint32_t w, uint32_t h) {
    int ys = (int)w + PAD, cs = (int)(w / 2u) + PAD;
    p->ysz = (size_t)ys * h;
    p->csz = (size_t)cs * (h / 2u);
    p->mem = (uint8_t *)malloc(p->ysz + 2u * p->csz + 3u);
    memset(p->mem, GUARD, p->ysz + 2u * p->csz + 3u);
    p->img.y = p->mem + 1; /* odd addresses: no alignment assumptions */
    p->img.u = p->img.y + p->ysz + 1;
    p->img.v = p->img.u + p->csz + 1;
    p->img.y_stride = ys;
    p->img.u_stride = cs;
    p->img.v_stride = cs;
}

static int planes_cmp(const planes_t *a, const planes_t *b, uint32_t w, uint32_t h) {
    /* Whole buffers, guard bytes included: also proves nothing outside the picture was written. */
    size_t n = a->ysz + 2u * a->csz + 3u;
    for (size_t i = 0; i < n; ++i)
        if (a->mem[i] != b->mem[i]) {
            const uint8_t *p = a->mem + i;
            if (p < a->img.u) {
                size_t o = (size_t)(p - a->img.y);
                fprintf(stderr, "  Y(%zu,%zu) %u vs ref %u (w=%u h=%u)\n", o % (size_t)a->img.y_stride,
                        o / (size_t)a->img.y_stride, a->mem[i], b->mem[i], w, h);
            } else {
                fprintf(stderr, "  chroma byte %zu: %u vs ref %u (w=%u h=%u)\n", i, a->mem[i], b->mem[i], w, h);
            }
            return -1;
        }
    return 0;
}

static tr_yuv_impl_t g_impls[3];
static int g_nimpl = 0;

/* ---------- tests ---------- */

static void test_convert(uint32_t w, uint32_t h, size_t extra_stride, int pat) {
    size_t stride = (size_t)w * 4u + extra_stride;
    size_t size = stride * h;
    uint8_t *src = (uint8_t *)malloc(size);
    fill(src, size, w, h, stride, pat);
    for (int bgr = 0; bgr < 2; ++bgr)
        for (int inv = 0; inv < 2; ++inv) {
            planes_t ref;
            planes_init(&ref, w, h);
            ref_rgb32_to_i420(src, (uint32_t)stride, w, h, bgr, inv, &ref.img);
            for (int i = 0; i < g_nimpl; ++i) {
                planes_t got;
                planes_init(&got, w, h);
                tr_rgb32_to_i420(g_impls[i], src, stride, w, h, bgr, inv, &got.img);
                CHECK(planes_cmp(&got, &ref, w, h) == 0, "convert %s %ux%u stride+%zu %s bgr=%d inv=%d",
                      tr_yuv_impl_name(g_impls[i]), w, h, extra_stride, k_pat[pat], bgr, inv);
                g_checked++;
                free(got.mem);
            }
            free(ref.mem);
        }
    free(src);
}

static void test_scale(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, int pat) {
    size_t sstride = (size_t)sw * 4u + (sw % 3u) * 4u; /* padded for some sizes */
    size_t size = sstride * sh;
    uint8_t *src = (uint8_t *)malloc(size);
    fill(src, size, sw, sh, sstride, pat);

    /* Scale only: identical RGB, X byte = 0, nothing written past dw per row. */
    size_t dstride = (size_t)dw * 4u + 12u;
    uint8_t *ref = (uint8_t *)malloc((size_t)dw * dh * 4u);
    ref_scale_rgb32(ref, src, sw, sh, (uint32_t)sstride, dw, dh);
    uint8_t *got = (uint8_t *)malloc(dstride * dh);
    for (int i = 0; i < g_nimpl; ++i) {
        tr_yuv_scaler_t *sc = tr_yuv_scaler_create();
        for (int rep = 0; rep < 2; ++rep) { /* second pass reuses the cached tables */
            memset(got, GUARD, dstride * dh);
            CHECK(tr_rgb32_scale(sc, g_impls[i], src, sw, sh, sstride, got, dw, dh, dstride) == 0, "scale rc");
            bool ok = true;
            for (uint32_t y = 0; y < dh && ok; ++y) {
                if (memcmp(got + y * dstride, ref + (size_t)y * dw * 4u, (size_t)dw * 4u) != 0) ok = false;
                for (size_t b = (size_t)dw * 4u; b < dstride; ++b)
                    if (got[y * dstride + b] != GUARD) ok = false;
            }
            CHECK(ok, "scale %s %ux%u -> %ux%u %s", tr_yuv_impl_name(g_impls[i]), sw, sh, dw, dh, k_pat[pat]);
            g_checked++;
        }
        tr_yuv_scaler_destroy(sc);
    }

    /* Fused scale + convert == original scale followed by original convert. */
    if (dw % 2u == 0 && dh % 2u == 0) {
        for (int bgr = 0; bgr < 2; ++bgr)
            for (int inv = 0; inv < 2; ++inv) {
                planes_t rp;
                planes_init(&rp, dw, dh);
                ref_rgb32_to_i420(ref, dw * 4u, dw, dh, bgr, inv, &rp.img);
                for (int i = 0; i < g_nimpl; ++i) {
                    planes_t gp;
                    planes_init(&gp, dw, dh);
                    tr_yuv_scaler_t *sc = tr_yuv_scaler_create();
                    CHECK(tr_rgb32_scale_to_i420(sc, g_impls[i], src, sw, sh, sstride, dw, dh, bgr, inv,
                                                 &gp.img) == 0, "scale_to_i420 rc");
                    CHECK(planes_cmp(&gp, &rp, dw, dh) == 0, "scale+convert %s %ux%u -> %ux%u %s bgr=%d inv=%d",
                          tr_yuv_impl_name(g_impls[i]), sw, sh, dw, dh, k_pat[pat], bgr, inv);
                    g_checked++;
                    tr_yuv_scaler_destroy(sc);
                    free(gp.mem);
                }
                free(rp.mem);
            }
    }
    free(got);
    free(ref);
    free(src);
}

/* Odd frame sizes: one extra column/row is cropped (bottom row of the picture), not resampled. */
static void test_crop(uint32_t fw, uint32_t fh) {
    uint32_t dw = fw & ~1u, dh = fh & ~1u;
    size_t stride = (size_t)fw * 4u;
    uint8_t *src = (uint8_t *)malloc(stride * fh);
    fill(src, stride * fh, fw, fh, stride, PAT_RANDOM);
    for (int inv = 0; inv < 2; ++inv) {
        /* Reference: the y-flipped picture's top-left dw x dh, converted without inversion. */
        uint8_t *pic = (uint8_t *)malloc((size_t)dw * dh * 4u);
        for (uint32_t y = 0; y < dh; ++y)
            memcpy(pic + (size_t)y * dw * 4u, src + (size_t)(inv ? fh - 1u - y : y) * stride, (size_t)dw * 4u);
        planes_t rp;
        planes_init(&rp, dw, dh);
        ref_rgb32_to_i420(pic, dw * 4u, dw, dh, false, false, &rp.img);
        for (int i = 0; i < g_nimpl; ++i) {
            planes_t gp;
            planes_init(&gp, dw, dh);
            tr_yuv_scaler_t *sc = NULL;
            CHECK(tr_rgb32_frame_to_i420(&sc, g_impls[i], src, fw, fh, stride, dw, dh, false, inv, &gp.img) == 0,
                  "crop rc");
            CHECK(sc == NULL, "crop must not scale");
            CHECK(planes_cmp(&gp, &rp, dw, dh) == 0, "crop %s %ux%u inv=%d", tr_yuv_impl_name(g_impls[i]), fw, fh,
                  inv);
            g_checked++;
            tr_yuv_scaler_destroy(sc);
            free(gp.mem);
        }
        free(rp.mem);
        free(pic);
    }
    free(src);
}

/*
 * Damage-limited conversion: a picture kept from the previous frame and updated for changed
 * source rows [y0, y1) only must equal a full conversion of the new frame (crop and scale
 * paths, both orientations), and nothing outside the picture may be written.
 */
static void test_damage(uint32_t fw, uint32_t fh, uint32_t dw, uint32_t dh) {
    size_t stride = (size_t)fw * 4u + 8u;
    uint8_t *src = (uint8_t *)malloc(stride * fh);
    for (int inv = 0; inv < 2; ++inv) {
        for (int i = 0; i < g_nimpl; ++i) {
            fill(src, stride * fh, fw, fh, stride, PAT_RANDOM);
            planes_t kept, full;
            planes_init(&kept, dw, dh);
            planes_init(&full, dw, dh);
            tr_yuv_scaler_t *sc = NULL;
            CHECK(tr_rgb32_frame_to_i420(&sc, g_impls[i], src, fw, fh, stride, dw, dh, false, inv, &kept.img) == 0,
                  "damage rc");
            for (int round = 0; round < 40; ++round) {
                uint32_t y0 = rnd() % fh, y1;
                switch (round % 5) {
                case 0: y1 = y0 + 1u; break;                     /* one row (a cursor line) */
                case 1: y0 = 0; y1 = 1u + rnd() % 3u; break;     /* top edge */
                case 2: y1 = fh; y0 = fh - 1u - rnd() % (fh < 3u ? fh : 3u); break; /* bottom edge */
                case 3: y1 = y0; break;                          /* nothing changed */
                default: y1 = y0 + 1u + rnd() % fh; break;
                }
                if (y1 > fh) y1 = fh;
                for (uint32_t y = y0; y < y1; ++y)
                    for (uint32_t x = 0; x < fw * 4u; ++x) src[(size_t)y * stride + x] = (uint8_t)rnd();
                CHECK(tr_rgb32_frame_to_i420_rows(&sc, g_impls[i], src, fw, fh, stride, dw, dh, false, inv, &kept.img,
                                                  y0, y1) == 0,
                      "damage rows rc");
                memset(full.mem, GUARD, full.ysz + 2u * full.csz + 3u);
                tr_yuv_scaler_t *sc2 = NULL;
                CHECK(tr_rgb32_frame_to_i420(&sc2, g_impls[i], src, fw, fh, stride, dw, dh, false, inv, &full.img) == 0,
                      "damage full rc");
                tr_yuv_scaler_destroy(sc2);
                CHECK(planes_cmp(&kept, &full, dw, dh) == 0, "damage %s %ux%u -> %ux%u inv=%d rows %u..%u",
                      tr_yuv_impl_name(g_impls[i]), fw, fh, dw, dh, inv, y0, y1);
                g_checked++;
            }
            tr_yuv_scaler_destroy(sc);
            free(kept.mem);
            free(full.mem);
        }
    }
    free(src);
}

int main(void) {
    const tr_yuv_impl_t all[] = { TR_YUV_IMPL_SCALAR, TR_YUV_IMPL_SSE2, TR_YUV_IMPL_AVX2 };
    for (size_t i = 0; i < 3; ++i) {
        if (tr_yuv_impl_available(all[i])) g_impls[g_nimpl++] = all[i];
        else printf("test_rgb2yuv: %s not available on this CPU, skipped\n", tr_yuv_impl_name(all[i]));
    }
    printf("test_rgb2yuv: auto = %s\n", tr_yuv_impl_name(tr_yuv_impl_resolve(TR_YUV_IMPL_AUTO)));

    /* Widths around the 16-pixel SIMD blocks (and the SSE2 tail inside the AVX2 kernel). */
    const uint32_t widths[] = { 2, 4, 6, 8, 10, 14, 16, 18, 22, 30, 32, 34, 46, 48, 62, 64, 66, 94, 98, 802 };
    const uint32_t heights[] = { 2, 4, 6 };
    for (size_t wi = 0; wi < sizeof(widths) / sizeof(widths[0]); ++wi)
        for (size_t hi = 0; hi < sizeof(heights) / sizeof(heights[0]); ++hi)
            for (int pat = 0; pat < PAT_COUNT; ++pat)
                test_convert(widths[wi], heights[hi], (wi % 3u) * 4u + (pat == PAT_RANDOM ? 0u : 3u), pat);
    test_convert(1280, 800, 0, PAT_RANDOM);
    test_convert(1920, 1080, 64, PAT_EXTREMES);

    /* Scaler: the production downscales, upscales, tiny and degenerate sources, odd sizes, and
     * destination widths that are not a multiple of the 4-pixel SIMD block. */
    const struct { uint32_t sw, sh, dw, dh; } sc[] = {
        { 1920, 1080, 1280, 720 }, { 2560, 1600, 1920, 1200 }, { 1280, 800, 1024, 640 },
        { 801, 601, 640, 480 }, { 640, 480, 1280, 960 }, { 97, 33, 50, 18 }, { 33, 97, 18, 50 },
        { 2, 2, 2, 2 }, { 2, 2, 6, 6 }, { 3, 3, 2, 2 }, { 1, 1, 4, 4 }, { 1, 7, 2, 4 }, { 7, 1, 4, 2 },
        { 5, 5, 3, 3 }, { 100, 100, 7, 9 }, { 64, 64, 66, 62 }, { 1023, 767, 1022, 766 },
    };
    for (size_t i = 0; i < sizeof(sc) / sizeof(sc[0]); ++i)
        for (int pat = 0; pat < PAT_COUNT; ++pat) test_scale(sc[i].sw, sc[i].sh, sc[i].dw, sc[i].dh, pat);

    const uint32_t crops[][2] = { { 801, 601 }, { 801, 600 }, { 800, 601 }, { 3, 3 }, { 35, 17 } };
    for (size_t i = 0; i < sizeof(crops) / sizeof(crops[0]); ++i) test_crop(crops[i][0], crops[i][1]);

    const struct { uint32_t fw, fh, dw, dh; } dmg[] = {
        { 64, 48, 64, 48 },   { 65, 49, 64, 48 },   { 96, 54, 64, 36 },  { 64, 36, 96, 54 },
        { 97, 33, 50, 18 },   { 33, 97, 18, 50 },   { 7, 1, 4, 2 },      { 1, 7, 2, 4 },
        { 3, 3, 2, 2 },       { 1920, 1080, 1280, 720 },
    };
    for (size_t i = 0; i < sizeof(dmg) / sizeof(dmg[0]); ++i) test_damage(dmg[i].fw, dmg[i].fh, dmg[i].dw, dmg[i].dh);

    if (g_fail) {
        fprintf(stderr, "test_rgb2yuv: %d of %ld comparisons FAILED\n", g_fail, g_checked);
        return 1;
    }
    printf("test_rgb2yuv: OK (%ld bit-exact comparisons over %d implementations)\n", g_checked, g_nimpl);
    return 0;
}
