/*
 * The original (pre-SIMD) scalar scaler and converter from tr_encoder_x264.c, kept verbatim
 * apart from their signatures. Tests compare every implementation against these; the benchmark
 * uses them as the "before" baseline.
 */
#ifndef PVE_TESTS_RGB2YUV_REF_H
#define PVE_TESTS_RGB2YUV_REF_H

#include "tr_rgb2yuv.h"

#include <stddef.h>
#include <stdint.h>

static void ref_scale_rgb32(uint8_t *scaled, const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t sstride,
                            uint32_t dw, uint32_t dh) {
    const uint32_t fx_step = (uint32_t)(((uint64_t)sw << 16) / dw);
    const uint32_t fy_step = (uint32_t)(((uint64_t)sh << 16) / dh);
    for (uint32_t y = 0; y < dh; ++y) {
        uint32_t fy = y * fy_step + (fy_step >> 1);
        fy = fy > (1u << 15) ? fy - (1u << 15) : 0u;
        uint32_t y0 = fy >> 16;
        if (y0 >= sh - 1u) y0 = sh > 1u ? sh - 2u : 0u;
        uint32_t wy = (fy >> 8) & 0xffu;
        if ((fy >> 16) >= sh - 1u) wy = 255u;
        const uint8_t *r0 = src + (size_t)y0 * sstride;
        const uint8_t *r1 = sh > 1u ? r0 + sstride : r0;
        uint8_t *d = scaled + (size_t)y * dw * 4u;
        for (uint32_t x = 0; x < dw; ++x) {
            uint32_t fx = x * fx_step + (fx_step >> 1);
            fx = fx > (1u << 15) ? fx - (1u << 15) : 0u;
            uint32_t x0 = fx >> 16;
            if (x0 >= sw - 1u) x0 = sw > 1u ? sw - 2u : 0u;
            uint32_t wx = (fx >> 8) & 0xffu;
            if ((fx >> 16) >= sw - 1u) wx = 255u;
            const uint8_t *a = r0 + x0 * 4u;
            const uint8_t *b = r1 + x0 * 4u;
            uint32_t x1off = sw > 1u ? 4u : 0u;
            for (int c = 0; c < 3; ++c) {
                uint32_t top = a[c] * (256u - wx) + a[c + x1off] * wx;
                uint32_t bot = b[c] * (256u - wx) + b[c + x1off] * wx;
                d[c] = (uint8_t)((top * (256u - wy) + bot * wy + (1u << 15)) >> 16);
            }
            d[3] = 0;
            d += 4;
        }
    }
}

static void ref_rgb32_to_i420(const uint8_t *src, uint32_t stride, uint32_t w, uint32_t h, bool bgr_order,
                              bool y_invert, const tr_i420_t *img) {
    const int ri = bgr_order ? 0 : 2;
    const int gi = 1;
    const int bi = bgr_order ? 2 : 0;
    uint8_t *yp = img->y;
    uint8_t *up = img->u;
    uint8_t *vp = img->v;
    const int ys = img->y_stride;
    const int us = img->u_stride;
    const int vs = img->v_stride;
    for (uint32_t y = 0; y < h; y += 2) {
        uint32_t sy0 = y_invert ? h - 1u - y : y;
        uint32_t sy1 = y_invert ? h - 2u - y : y + 1u;
        const uint8_t *s0 = src + (size_t)sy0 * stride;
        const uint8_t *s1 = src + (size_t)sy1 * stride;
        uint8_t *y0 = yp + (size_t)y * ys;
        uint8_t *y1 = y0 + ys;
        uint8_t *u = up + (size_t)(y / 2u) * us;
        uint8_t *v = vp + (size_t)(y / 2u) * vs;
        for (uint32_t x = 0; x < w; x += 2) {
            const uint8_t *p00 = s0 + x * 4u, *p01 = p00 + 4, *p10 = s1 + x * 4u, *p11 = p10 + 4;
            int r00 = p00[ri], g00 = p00[gi], b00 = p00[bi];
            int r01 = p01[ri], g01 = p01[gi], b01 = p01[bi];
            int r10 = p10[ri], g10 = p10[gi], b10 = p10[bi];
            int r11 = p11[ri], g11 = p11[gi], b11 = p11[bi];
            y0[x]     = (uint8_t)(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
            y0[x + 1] = (uint8_t)(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
            y1[x]     = (uint8_t)(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
            y1[x + 1] = (uint8_t)(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);
            int r = r00 + r01 + r10 + r11;
            int g = g00 + g01 + g10 + g11;
            int b = b00 + b01 + b10 + b11;
            u[x / 2u] = (uint8_t)(((-26 * r - 87 * g + 112 * b + 512) >> 10) + 128);
            v[x / 2u] = (uint8_t)(((112 * r - 102 * g - 10 * b + 512) >> 10) + 128);
        }
    }
}

#endif
