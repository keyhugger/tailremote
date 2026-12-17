/*
 * SSE2 kernels for tr_rgb2yuv (x86-64 baseline, no runtime check needed). Bit-exact with the
 * scalar kernels: every step is exact integer math (pmaddwd sums in 32 bits, 16-bit products
 * that cannot exceed 65535) with the scalar rounding folded into the bias constants.
 */
#include "tr_rgb2yuv.h"

#if defined(__x86_64__)

#include <emmintrin.h>

/*
 * Pixel layout trick: a 32bpp pixel b0,b1,b2,b3 read as two 16-bit lanes. Masking with 0x00ff
 * leaves (b0, b2) = (B, R) for XRGB (or (R, B) for XBGR); a 16-bit right shift by 8 leaves
 * (b1, b3) = (G, X). pmaddwd with (cB, cR) and (cG, 0) then gives cB*B + cR*R + cG*G per pixel,
 * and the X/alpha byte is multiplied by zero.
 */

#define C2(lo, hi) _mm_set1_epi32((int)(((uint32_t)(uint16_t)(int16_t)(hi) << 16) | (uint16_t)(int16_t)(lo)))

typedef struct {
    __m128i y_br, y_g, u_br, u_g, v_br, v_g;
} coefs_t;

static inline coefs_t coefs(bool bgr) {
    coefs_t c;
    c.y_br = bgr ? C2(47, 16) : C2(16, 47);
    c.u_br = bgr ? C2(-26, 112) : C2(112, -26);
    c.v_br = bgr ? C2(112, -10) : C2(-10, 112);
    c.y_g = C2(157, 0);
    c.u_g = C2(-87, 0);
    c.v_g = C2(-102, 0);
    return c;
}

/* Y for 4 pixels, as int32: ((47R + 157G + 16B + 128) >> 8) + 16 == (... + 128 + 16*256) >> 8. */
static inline __m128i luma4(__m128i br, __m128i gx, const coefs_t *c) {
    __m128i s = _mm_add_epi32(_mm_madd_epi16(br, c->y_br), _mm_madd_epi16(gx, c->y_g));
    return _mm_srli_epi32(_mm_add_epi32(s, _mm_set1_epi32(128 + (16 << 8))), 8);
}

/* Chroma for 4 2x2 blocks from summed (B,R) and (G,X) lanes. The scalar ((s + 512) >> 10) + 128
 * uses an arithmetic shift; adding 128 << 10 first makes the sum non-negative (min -115260) so a
 * logical shift gives the same floor. */
static inline __m128i chroma4(__m128i br, __m128i gx, __m128i cbr, __m128i cg) {
    __m128i s = _mm_add_epi32(_mm_madd_epi16(br, cbr), _mm_madd_epi16(gx, cg));
    return _mm_srli_epi32(_mm_add_epi32(s, _mm_set1_epi32(512 + (128 << 10))), 10);
}

static inline __m128i even_px(__m128i a, __m128i b) {
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(2, 0, 2, 0)));
}
static inline __m128i odd_px(__m128i a, __m128i b) {
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(3, 1, 3, 1)));
}

static void row2_sse2(const uint8_t *s0, const uint8_t *s1, uint8_t *y0, uint8_t *y1, uint8_t *u, uint8_t *v,
                      uint32_t w, bool bgr_order) {
    const coefs_t c = coefs(bgr_order);
    const __m128i m = _mm_set1_epi32(0x00ff00ff);
    uint32_t x = 0;
    for (; x + 16u <= w; x += 16u) {
        __m128i br0[4], gx0[4], br1[4], gx1[4];
        for (int i = 0; i < 4; ++i) {
            __m128i p = _mm_loadu_si128((const __m128i *)(s0 + (x + 4u * (uint32_t)i) * 4u));
            __m128i q = _mm_loadu_si128((const __m128i *)(s1 + (x + 4u * (uint32_t)i) * 4u));
            br0[i] = _mm_and_si128(p, m);
            gx0[i] = _mm_srli_epi16(p, 8);
            br1[i] = _mm_and_si128(q, m);
            gx1[i] = _mm_srli_epi16(q, 8);
        }
        __m128i ya = _mm_packs_epi32(luma4(br0[0], gx0[0], &c), luma4(br0[1], gx0[1], &c));
        __m128i yb = _mm_packs_epi32(luma4(br0[2], gx0[2], &c), luma4(br0[3], gx0[3], &c));
        _mm_storeu_si128((__m128i *)(y0 + x), _mm_packus_epi16(ya, yb));
        ya = _mm_packs_epi32(luma4(br1[0], gx1[0], &c), luma4(br1[1], gx1[1], &c));
        yb = _mm_packs_epi32(luma4(br1[2], gx1[2], &c), luma4(br1[3], gx1[3], &c));
        _mm_storeu_si128((__m128i *)(y1 + x), _mm_packus_epi16(ya, yb));

        /* 2x2 sums: vertical in 16-bit lanes (<= 510), then even + odd pixel (<= 1020). */
        __m128i bv[4], gv[4];
        for (int i = 0; i < 4; ++i) {
            bv[i] = _mm_add_epi16(br0[i], br1[i]);
            gv[i] = _mm_add_epi16(gx0[i], gx1[i]);
        }
        __m128i bs_lo = _mm_add_epi16(even_px(bv[0], bv[1]), odd_px(bv[0], bv[1])); /* blocks 0-3 */
        __m128i bs_hi = _mm_add_epi16(even_px(bv[2], bv[3]), odd_px(bv[2], bv[3])); /* blocks 4-7 */
        __m128i gs_lo = _mm_add_epi16(even_px(gv[0], gv[1]), odd_px(gv[0], gv[1]));
        __m128i gs_hi = _mm_add_epi16(even_px(gv[2], gv[3]), odd_px(gv[2], gv[3]));
        __m128i uu = _mm_packs_epi32(chroma4(bs_lo, gs_lo, c.u_br, c.u_g), chroma4(bs_hi, gs_hi, c.u_br, c.u_g));
        __m128i vv = _mm_packs_epi32(chroma4(bs_lo, gs_lo, c.v_br, c.v_g), chroma4(bs_hi, gs_hi, c.v_br, c.v_g));
        __m128i uv = _mm_packus_epi16(uu, vv);
        _mm_storel_epi64((__m128i *)(u + x / 2u), uv);
        _mm_storel_epi64((__m128i *)(v + x / 2u), _mm_srli_si128(uv, 8));
    }
    if (x < w) {
        tr_yuv_kernels_scalar.row2(s0 + x * 4u, s1 + x * 4u, y0 + x, y1 + x, u + x / 2u, v + x / 2u, w - x,
                                   bgr_order);
    }
}

static void vblend_sse2(const uint8_t *r0, const uint8_t *r1, uint32_t wy, uint16_t *out, uint32_t n) {
    /* out = r0 * 256 + (r1 - r0) * wy, all mod 2^16; the true value is <= 65280 so it is exact. */
    const __m128i z = _mm_setzero_si128();
    const __m128i wv = _mm_set1_epi16((short)wy);
    uint32_t i = 0;
    for (; i + 16u <= n; i += 16u) {
        __m128i a = _mm_loadu_si128((const __m128i *)(r0 + i));
        __m128i b = _mm_loadu_si128((const __m128i *)(r1 + i));
        __m128i alo = _mm_unpacklo_epi8(a, z), ahi = _mm_unpackhi_epi8(a, z);
        __m128i blo = _mm_unpacklo_epi8(b, z), bhi = _mm_unpackhi_epi8(b, z);
        __m128i lo = _mm_add_epi16(_mm_slli_epi16(alo, 8), _mm_mullo_epi16(_mm_sub_epi16(blo, alo), wv));
        __m128i hi = _mm_add_epi16(_mm_slli_epi16(ahi, 8), _mm_mullo_epi16(_mm_sub_epi16(bhi, ahi), wv));
        _mm_storeu_si128((__m128i *)(out + i), lo);
        _mm_storeu_si128((__m128i *)(out + i + 8), hi);
    }
    if (i < n) tr_yuv_kernels_scalar.vblend(r0 + i, r1 + i, wy, out + i, n - i);
}

/* One output pixel: taps (v[o..o+3], v[o+4..o+7]) as u16 B,G,R,X each. pmaddwd is signed, so
 * the u16 values (<= 65280) are biased by -32768 (xor 0x8000) and the bias times the weight sum
 * (256) is added back with the rounding constant. */
static inline __m128i hpix(const uint16_t *v, uint32_t off, uint32_t wp) {
    __m128i t = _mm_loadu_si128((const __m128i *)(v + off));
    t = _mm_unpacklo_epi16(t, _mm_srli_si128(t, 8)); /* B0 B1 G0 G1 R0 R1 X0 X1 */
    t = _mm_xor_si128(t, _mm_set1_epi16((short)0x8000));
    __m128i s = _mm_madd_epi16(t, _mm_set1_epi32((int)wp));
    return _mm_srli_epi32(_mm_add_epi32(s, _mm_set1_epi32(32768 * 256 + 32768)), 16);
}

static void hblend_sse2(const uint16_t *v, const uint32_t *xoff, const uint32_t *wpack, uint8_t *dst, uint32_t dw) {
    const __m128i rgb = _mm_set1_epi32(0x00ffffff);
    uint32_t x = 0;
    for (; x + 4u <= dw; x += 4u) {
        __m128i a = _mm_packs_epi32(hpix(v, xoff[x], wpack[x]), hpix(v, xoff[x + 1], wpack[x + 1]));
        __m128i b = _mm_packs_epi32(hpix(v, xoff[x + 2], wpack[x + 2]), hpix(v, xoff[x + 3], wpack[x + 3]));
        _mm_storeu_si128((__m128i *)(dst + x * 4u), _mm_and_si128(_mm_packus_epi16(a, b), rgb));
    }
    if (x < dw) tr_yuv_kernels_scalar.hblend(v, xoff + x, wpack + x, dst + x * 4u, dw - x);
}

const tr_yuv_kernels_t tr_yuv_kernels_sse2 = { row2_sse2, vblend_sse2, hblend_sse2 };

#else
typedef int tr_rgb2yuv_sse2_unused; /* ISO C forbids an empty translation unit */
#endif
