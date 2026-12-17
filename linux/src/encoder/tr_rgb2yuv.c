/*
 * RGB32 -> I420 conversion and bilinear scaling: scalar kernels, runtime dispatch and the
 * frame-level drivers. See tr_rgb2yuv.h. The SIMD kernels live in tr_rgb2yuv_sse2.c and
 * tr_rgb2yuv_avx2.c and must stay bit-exact with the scalar ones here.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_rgb2yuv.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------- scalar kernels (the reference) ---------- */

static void row2_c(const uint8_t *s0, const uint8_t *s1, uint8_t *y0, uint8_t *y1, uint8_t *u, uint8_t *v,
                   uint32_t w, bool bgr_order) {
    /* Byte offsets of R, G, B within a pixel. XRGB8888 LE = B,G,R,X in memory. */
    const int ri = bgr_order ? 0 : 2;
    const int gi = 1;
    const int bi = bgr_order ? 2 : 0;
    for (uint32_t x = 0; x < w; x += 2) {
        const uint8_t *p00 = s0 + x * 4u, *p01 = p00 + 4, *p10 = s1 + x * 4u, *p11 = p10 + 4;
        int r00 = p00[ri], g00 = p00[gi], b00 = p00[bi];
        int r01 = p01[ri], g01 = p01[gi], b01 = p01[bi];
        int r10 = p10[ri], g10 = p10[gi], b10 = p10[bi];
        int r11 = p11[ri], g11 = p11[gi], b11 = p11[bi];
        /* Y = 16 + 0.1826R + 0.6142G + 0.0620B (x256: 47, 157, 16) */
        y0[x]     = (uint8_t)(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
        y0[x + 1] = (uint8_t)(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
        y1[x]     = (uint8_t)(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
        y1[x + 1] = (uint8_t)(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);
        int r = r00 + r01 + r10 + r11;
        int g = g00 + g01 + g10 + g11;
        int b = b00 + b01 + b10 + b11;
        /* Cb = 128 - 0.1006R - 0.3386G + 0.4392B ; Cr = 128 + 0.4392R - 0.3989G - 0.0403B (x256, /4 avg) */
        u[x / 2u] = (uint8_t)(((-26 * r - 87 * g + 112 * b + 512) >> 10) + 128);
        v[x / 2u] = (uint8_t)(((112 * r - 102 * g - 10 * b + 512) >> 10) + 128);
    }
}

static void vblend_c(const uint8_t *r0, const uint8_t *r1, uint32_t wy, uint16_t *out, uint32_t n) {
    const uint32_t iw = 256u - wy;
    for (uint32_t i = 0; i < n; ++i) out[i] = (uint16_t)(r0[i] * iw + r1[i] * wy);
}

static void hblend_c(const uint16_t *v, const uint32_t *xoff, const uint32_t *wpack, uint8_t *dst, uint32_t dw) {
    for (uint32_t x = 0; x < dw; ++x, dst += 4) {
        const uint16_t *a = v + xoff[x];
        const uint32_t iw = wpack[x] & 0xffffu, wx = wpack[x] >> 16;
        for (int c = 0; c < 3; ++c) dst[c] = (uint8_t)((a[c] * iw + a[c + 4] * wx + 32768u) >> 16);
        dst[3] = 0;
    }
}

const tr_yuv_kernels_t tr_yuv_kernels_scalar = { row2_c, vblend_c, hblend_c };

/* ---------- dispatch ---------- */

bool tr_yuv_impl_available(tr_yuv_impl_t impl) {
    switch (impl) {
    case TR_YUV_IMPL_AUTO:
    case TR_YUV_IMPL_SCALAR:
        return true;
#if defined(__x86_64__)
    case TR_YUV_IMPL_SSE2:
        return true; /* x86-64 baseline */
    case TR_YUV_IMPL_AVX2:
        /* libgcc only reports AVX2 when the OS also saves the YMM state (XCR0). */
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2");
#endif
    default:
        return false;
    }
}

static tr_yuv_impl_t g_best = TR_YUV_IMPL_SCALAR;
static pthread_once_t g_best_once = PTHREAD_ONCE_INIT;

static void pick_best(void) {
    tr_yuv_impl_t best = TR_YUV_IMPL_SCALAR;
    if (tr_yuv_impl_available(TR_YUV_IMPL_AVX2)) best = TR_YUV_IMPL_AVX2;
    else if (tr_yuv_impl_available(TR_YUV_IMPL_SSE2)) best = TR_YUV_IMPL_SSE2;
    const char *env = getenv("TR_YUV_IMPL");
    if (env && env[0]) {
        tr_yuv_impl_t want = TR_YUV_IMPL_AUTO;
        if (!strcasecmp(env, "scalar") || !strcasecmp(env, "c")) want = TR_YUV_IMPL_SCALAR;
        else if (!strcasecmp(env, "sse2")) want = TR_YUV_IMPL_SSE2;
        else if (!strcasecmp(env, "avx2")) want = TR_YUV_IMPL_AVX2;
        if (want != TR_YUV_IMPL_AUTO && tr_yuv_impl_available(want)) best = want;
    }
    g_best = best;
}

tr_yuv_impl_t tr_yuv_impl_resolve(tr_yuv_impl_t impl) {
    if (impl != TR_YUV_IMPL_AUTO && tr_yuv_impl_available(impl)) return impl;
    pthread_once(&g_best_once, pick_best);
    return g_best;
}

const char *tr_yuv_impl_name(tr_yuv_impl_t impl) {
    switch (impl) {
    case TR_YUV_IMPL_SCALAR: return "scalar";
    case TR_YUV_IMPL_SSE2: return "sse2";
    case TR_YUV_IMPL_AVX2: return "avx2";
    default: return "auto";
    }
}

static const tr_yuv_kernels_t *kernels_for(tr_yuv_impl_t impl) {
    switch (tr_yuv_impl_resolve(impl)) {
#if defined(__x86_64__)
    case TR_YUV_IMPL_SSE2: return &tr_yuv_kernels_sse2;
    case TR_YUV_IMPL_AVX2: return &tr_yuv_kernels_avx2;
#endif
    default: return &tr_yuv_kernels_scalar;
    }
}

/* ---------- conversion driver ---------- */

/* Output rows [ybeg, yend) (both even) of a w x h conversion. */
static void convert_rows(const tr_yuv_kernels_t *k, const uint8_t *src, size_t stride, uint32_t w, uint32_t h,
                         bool bgr_order, bool y_invert, const tr_i420_t *dst, uint32_t ybeg, uint32_t yend) {
    for (uint32_t y = ybeg; y < yend; y += 2) {
        uint32_t sy0 = y_invert ? h - 1u - y : y;
        uint32_t sy1 = y_invert ? h - 2u - y : y + 1u;
        k->row2(src + (size_t)sy0 * stride, src + (size_t)sy1 * stride, dst->y + (size_t)y * dst->y_stride,
                dst->y + (size_t)(y + 1u) * dst->y_stride, dst->u + (size_t)(y / 2u) * dst->u_stride,
                dst->v + (size_t)(y / 2u) * dst->v_stride, w, bgr_order);
    }
}

void tr_rgb32_to_i420(tr_yuv_impl_t impl, const uint8_t *src, size_t stride, uint32_t w, uint32_t h,
                      bool bgr_order, bool y_invert, const tr_i420_t *dst) {
    w &= ~1u;
    h &= ~1u;
    convert_rows(kernels_for(impl), src, stride, w, h, bgr_order, y_invert, dst, 0, h);
}

/* ---------- bilinear scaler ---------- */

struct tr_yuv_scaler {
    uint32_t sw, dw;   /* geometry the x tables were built for */
    uint32_t *xoff;    /* per dst column: first tap, as an index into vbuf (x0 * 4) */
    uint32_t *wpack;   /* per dst column: (256 - wx) | wx << 16 */
    uint16_t *vbuf;    /* vertically blended source row, 16 bits per channel (+1 pixel pad) */
    size_t vbuf_cap;   /* entries */
    uint8_t *rows;     /* two scaled dst rows (fused path) */
    size_t rows_cap;   /* bytes */
};

tr_yuv_scaler_t *tr_yuv_scaler_create(void) {
    return (tr_yuv_scaler_t *)calloc(1, sizeof(tr_yuv_scaler_t));
}

void tr_yuv_scaler_destroy(tr_yuv_scaler_t *sc) {
    if (!sc) return;
    free(sc->xoff);
    free(sc->wpack);
    free(sc->vbuf);
    free(sc->rows);
    free(sc);
}

/*
 * Sample positions follow the original scale_rgb32(): pixel centres, 16.16 fixed point, 8-bit
 * weights, and the last interval clamped to taps (n-2, n-1) with weight 255.
 */
static int scaler_prepare(tr_yuv_scaler_t *sc, uint32_t sw, uint32_t dw) {
    size_t vneed = ((size_t)sw + 1u) * 4u;
    if (sc->vbuf_cap < vneed) {
        uint16_t *n = (uint16_t *)realloc(sc->vbuf, vneed * sizeof(uint16_t));
        if (!n) return -1;
        sc->vbuf = n;
        sc->vbuf_cap = vneed;
    }
    if (sc->xoff && sc->sw == sw && sc->dw == dw) return 0;
    uint32_t *xo = (uint32_t *)realloc(sc->xoff, (size_t)dw * sizeof(uint32_t));
    if (!xo) return -1;
    sc->xoff = xo;
    uint32_t *wp = (uint32_t *)realloc(sc->wpack, (size_t)dw * sizeof(uint32_t));
    if (!wp) return -1;
    sc->wpack = wp;
    const uint32_t fx_step = (uint32_t)(((uint64_t)sw << 16) / dw);
    for (uint32_t x = 0; x < dw; ++x) {
        uint32_t fx = x * fx_step + (fx_step >> 1);
        fx = fx > (1u << 15) ? fx - (1u << 15) : 0u;
        uint32_t x0 = fx >> 16;
        if (x0 >= sw - 1u) x0 = sw > 1u ? sw - 2u : 0u;
        uint32_t wx = (fx >> 8) & 0xffu;
        if ((fx >> 16) >= sw - 1u) wx = 255u;
        xo[x] = x0 * 4u;
        wp[x] = (256u - wx) | (wx << 16);
    }
    sc->sw = sw;
    sc->dw = dw;
    return 0;
}

/* First source row (tap) and its weight for scaled row j (of dh); the second tap is y0 + 1. */
static uint32_t scale_tap(uint32_t sh, uint32_t dh, uint32_t j, uint32_t *wy_out) {
    const uint32_t fy_step = (uint32_t)(((uint64_t)sh << 16) / dh);
    uint32_t fy = j * fy_step + (fy_step >> 1);
    fy = fy > (1u << 15) ? fy - (1u << 15) : 0u;
    uint32_t y0 = fy >> 16;
    if (y0 >= sh - 1u) y0 = sh > 1u ? sh - 2u : 0u;
    uint32_t wy = (fy >> 8) & 0xffu;
    if ((fy >> 16) >= sh - 1u) wy = 255u;
    if (wy_out) *wy_out = wy;
    return y0;
}

/* Scaled row j (of dh) into out (dw pixels). */
static void scale_row(tr_yuv_scaler_t *sc, const tr_yuv_kernels_t *k, const uint8_t *src, uint32_t sw,
                      uint32_t sh, size_t sstride, uint32_t dh, uint32_t j, uint8_t *out) {
    uint32_t wy = 0;
    uint32_t y0 = scale_tap(sh, dh, j, &wy);
    const uint8_t *r0 = src + (size_t)y0 * sstride;
    const uint8_t *r1 = sh > 1u ? r0 + sstride : r0;
    k->vblend(r0, r1, wy, sc->vbuf, sw * 4u);
    /* A 1-pixel-wide source has no second tap: the original used the same pixel twice. */
    if (sw == 1u) memcpy(sc->vbuf + 4, sc->vbuf, 4u * sizeof(uint16_t));
    k->hblend(sc->vbuf, sc->xoff, sc->wpack, out, sc->dw);
}

int tr_rgb32_scale(tr_yuv_scaler_t *sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t sw, uint32_t sh,
                   size_t sstride, uint8_t *dst, uint32_t dw, uint32_t dh, size_t dstride) {
    if (!sc || !src || !dst || !sw || !sh || !dw || !dh) return -1;
    if (scaler_prepare(sc, sw, dw) != 0) return -1;
    const tr_yuv_kernels_t *k = kernels_for(impl);
    for (uint32_t j = 0; j < dh; ++j) scale_row(sc, k, src, sw, sh, sstride, dh, j, dst + (size_t)j * dstride);
    return 0;
}

static int scale_to_i420_rows(tr_yuv_scaler_t *sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t sw,
                              uint32_t sh, size_t sstride, uint32_t dw, uint32_t dh, bool bgr_order,
                              bool y_invert, const tr_i420_t *dst, uint32_t ybeg, uint32_t yend) {
    if (!sc || !src || !dst || !sw || !sh) return -1;
    dw &= ~1u;
    dh &= ~1u;
    if (!dw || !dh) return -1;
    if (scaler_prepare(sc, sw, dw) != 0) return -1;
    size_t row_bytes = (size_t)dw * 4u;
    if (sc->rows_cap < 2u * row_bytes) {
        uint8_t *n = (uint8_t *)realloc(sc->rows, 2u * row_bytes);
        if (!n) return -1;
        sc->rows = n;
        sc->rows_cap = 2u * row_bytes;
    }
    const tr_yuv_kernels_t *k = kernels_for(impl);
    uint8_t *ra = sc->rows, *rb = sc->rows + row_bytes;
    if (yend > dh) yend = dh;
    for (uint32_t y = ybeg; y < yend; y += 2) {
        /* Same picture as scaling the whole frame first and then converting it with y_invert. */
        uint32_t j0 = y_invert ? dh - 1u - y : y;
        uint32_t j1 = y_invert ? dh - 2u - y : y + 1u;
        scale_row(sc, k, src, sw, sh, sstride, dh, j0, ra);
        scale_row(sc, k, src, sw, sh, sstride, dh, j1, rb);
        k->row2(ra, rb, dst->y + (size_t)y * dst->y_stride, dst->y + (size_t)(y + 1u) * dst->y_stride,
                dst->u + (size_t)(y / 2u) * dst->u_stride, dst->v + (size_t)(y / 2u) * dst->v_stride, dw,
                bgr_order);
    }
    return 0;
}

int tr_rgb32_scale_to_i420(tr_yuv_scaler_t *sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t sw,
                           uint32_t sh, size_t sstride, uint32_t dw, uint32_t dh, bool bgr_order,
                           bool y_invert, const tr_i420_t *dst) {
    return scale_to_i420_rows(sc, impl, src, sw, sh, sstride, dw, dh, bgr_order, y_invert, dst, 0, dh & ~1u);
}

static bool is_crop(uint32_t fw, uint32_t fh, uint32_t dw, uint32_t dh) {
    return fw >= dw && fh >= dh && fw - dw <= 1u && fh - dh <= 1u;
}

int tr_rgb32_frame_rows_to_i420_rows(uint32_t fw, uint32_t fh, uint32_t dw, uint32_t dh, bool y_invert,
                                     uint32_t sy0, uint32_t sy1, uint32_t *oy0, uint32_t *oy1) {
    *oy0 = *oy1 = 0;
    if (!fw || !fh || !dw || !dh || (dw & 1u) || (dh & 1u)) return -1;
    if (sy1 > fh) sy1 = fh;
    if (sy0 >= sy1) return 0;
    uint32_t a, b; /* output rows [a, b) before even alignment */
    if (is_crop(fw, fh, dw, dh)) {
        /* Output row y reads source row y, or fh - 1 - y when y-inverted. */
        if (y_invert) {
            a = fh - sy1;
            b = fh - sy0;
        } else {
            a = sy0;
            b = sy1;
        }
    } else {
        /* Scaled row j reads source rows tap and tap + 1 (taps rise monotonically with j). */
        uint32_t first = UINT32_MAX, last = 0;
        for (uint32_t j = 0; j < dh; ++j) {
            uint32_t t = scale_tap(fh, dh, j, NULL);
            if (t >= sy1) break;
            if (t + 1u >= sy0 || (fh == 1u && t >= sy0)) {
                if (first == UINT32_MAX) first = j;
                last = j;
            }
        }
        if (first == UINT32_MAX) return 0;
        if (y_invert) {
            a = dh - 1u - last;
            b = dh - first;
        } else {
            a = first;
            b = last + 1u;
        }
    }
    if (b > dh) b = dh;
    if (a >= b) return 0;
    *oy0 = a & ~1u;
    *oy1 = (b + 1u) & ~1u;
    return 0;
}

int tr_rgb32_frame_to_i420_rows(tr_yuv_scaler_t **sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t fw,
                                uint32_t fh, size_t stride, uint32_t dw, uint32_t dh, bool bgr_order,
                                bool y_invert, const tr_i420_t *dst, uint32_t sy0, uint32_t sy1) {
    if (!sc || !src || !dst || (dw & 1u) || (dh & 1u) || !dw || !dh) return -1;
    uint32_t oy0 = 0, oy1 = 0;
    if (tr_rgb32_frame_rows_to_i420_rows(fw, fh, dw, dh, y_invert, sy0, sy1, &oy0, &oy1) != 0) return -1;
    if (oy0 >= oy1) return 0;
    if (is_crop(fw, fh, dw, dh)) {
        /* The dropped row is the picture's bottom row: the first source row when y-inverted. */
        if (y_invert) src += stride * (fh - dh);
        convert_rows(kernels_for(impl), src, stride, dw, dh, bgr_order, y_invert, dst, oy0, oy1);
        return 0;
    }
    if (!*sc) *sc = tr_yuv_scaler_create();
    if (!*sc) return -1;
    return scale_to_i420_rows(*sc, impl, src, fw, fh, stride, dw, dh, bgr_order, y_invert, dst, oy0, oy1);
}

int tr_rgb32_frame_to_i420(tr_yuv_scaler_t **sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t fw,
                           uint32_t fh, size_t stride, uint32_t dw, uint32_t dh, bool bgr_order,
                           bool y_invert, const tr_i420_t *dst) {
    return tr_rgb32_frame_to_i420_rows(sc, impl, src, fw, fh, stride, dw, dh, bgr_order, y_invert, dst, 0, fh);
}
