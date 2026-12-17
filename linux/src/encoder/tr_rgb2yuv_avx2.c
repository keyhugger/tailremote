/*
 * AVX2 kernels for tr_rgb2yuv. Compiled for AVX2 via a target pragma (the rest of the build
 * stays baseline x86-64) and only called after tr_yuv_impl_available(TR_YUV_IMPL_AVX2) checked
 * the CPU at runtime. Same exact integer math as the SSE2/scalar kernels.
 */
#include "tr_rgb2yuv.h"

#if defined(__x86_64__)

#pragma GCC target("avx2")
#include <immintrin.h>

#define C2(lo, hi) _mm256_set1_epi32((int)(((uint32_t)(uint16_t)(int16_t)(hi) << 16) | (uint16_t)(int16_t)(lo)))

typedef struct {
    __m256i y_br, y_g, u_br, u_g, v_br, v_g;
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

static inline __m256i luma8(__m256i br, __m256i gx, const coefs_t *c) {
    __m256i s = _mm256_add_epi32(_mm256_madd_epi16(br, c->y_br), _mm256_madd_epi16(gx, c->y_g));
    return _mm256_srli_epi32(_mm256_add_epi32(s, _mm256_set1_epi32(128 + (16 << 8))), 8);
}

static inline __m256i chroma8(__m256i br, __m256i gx, __m256i cbr, __m256i cg) {
    __m256i s = _mm256_add_epi32(_mm256_madd_epi16(br, cbr), _mm256_madd_epi16(gx, cg));
    return _mm256_srli_epi32(_mm256_add_epi32(s, _mm256_set1_epi32(512 + (128 << 10))), 10);
}

/* Two 128-bit loads: pixels [p .. p+3] in the low lane and [p+8 .. p+11] in the high lane. With
 * A = (0-3 | 8-11) and B = (4-7 | 12-15), 256-bit packs and shuffles (which work per lane)
 * come out in pixel order without any cross-lane permute on the chroma side. */
static inline __m256i load_split(const uint8_t *p) {
    return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)p)),
                                   _mm_loadu_si128((const __m128i *)(p + 32)), 1);
}

static inline __m256i even_px(__m256i a, __m256i b) {
    return _mm256_castps_si256(
        _mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), _MM_SHUFFLE(2, 0, 2, 0)));
}
static inline __m256i odd_px(__m256i a, __m256i b) {
    return _mm256_castps_si256(
        _mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), _MM_SHUFFLE(3, 1, 3, 1)));
}

static void row2_avx2(const uint8_t *s0, const uint8_t *s1, uint8_t *y0, uint8_t *y1, uint8_t *u, uint8_t *v,
                      uint32_t w, bool bgr_order) {
    const coefs_t c = coefs(bgr_order);
    const __m256i m = _mm256_set1_epi32(0x00ff00ff);
    uint32_t x = 0;
    for (; x + 16u <= w; x += 16u) {
        const uint8_t *p0 = s0 + x * 4u, *p1 = s1 + x * 4u;
        __m256i a0 = load_split(p0), b0 = load_split(p0 + 16); /* row 0: (0-3|8-11), (4-7|12-15) */
        __m256i a1 = load_split(p1), b1 = load_split(p1 + 16); /* row 1 */
        __m256i bra0 = _mm256_and_si256(a0, m), gxa0 = _mm256_srli_epi16(a0, 8);
        __m256i brb0 = _mm256_and_si256(b0, m), gxb0 = _mm256_srli_epi16(b0, 8);
        __m256i bra1 = _mm256_and_si256(a1, m), gxa1 = _mm256_srli_epi16(a1, 8);
        __m256i brb1 = _mm256_and_si256(b1, m), gxb1 = _mm256_srli_epi16(b1, 8);

        /* packs(A, B) per lane -> (Y0-7 | Y8-15) as int16 */
        __m256i yr0 = _mm256_packs_epi32(luma8(bra0, gxa0, &c), luma8(brb0, gxb0, &c));
        __m256i yr1 = _mm256_packs_epi32(luma8(bra1, gxa1, &c), luma8(brb1, gxb1, &c));
        /* bytes: (r0 0-7, r1 0-7 | r0 8-15, r1 8-15) -> qwords (0, 2, 1, 3) */
        __m256i yy = _mm256_permute4x64_epi64(_mm256_packus_epi16(yr0, yr1), _MM_SHUFFLE(3, 1, 2, 0));
        _mm_storeu_si128((__m128i *)(y0 + x), _mm256_castsi256_si128(yy));
        _mm_storeu_si128((__m128i *)(y1 + x), _mm256_extracti128_si256(yy, 1));

        __m256i bva = _mm256_add_epi16(bra0, bra1), bvb = _mm256_add_epi16(brb0, brb1);
        __m256i gva = _mm256_add_epi16(gxa0, gxa1), gvb = _mm256_add_epi16(gxb0, gxb1);
        /* even/odd of (0-3|8-11),(4-7|12-15) -> pixels (0,2,4,6 | 8,10,12,14): blocks (0-3 | 4-7) */
        __m256i bs = _mm256_add_epi16(even_px(bva, bvb), odd_px(bva, bvb));
        __m256i gs = _mm256_add_epi16(even_px(gva, gvb), odd_px(gva, gvb));
        __m256i uv16 = _mm256_packs_epi32(chroma8(bs, gs, c.u_br, c.u_g), chroma8(bs, gs, c.v_br, c.v_g));
        /* (U0-3 V0-3 | U4-7 V4-7) int16 -> bytes; dwords d0=U0-3 d1=V0-3 d4=U4-7 d5=V4-7 */
        __m256i uv8 = _mm256_packus_epi16(uv16, uv16);
        __m128i uv = _mm_unpacklo_epi32(_mm256_castsi256_si128(uv8), _mm256_extracti128_si256(uv8, 1));
        _mm_storel_epi64((__m128i *)(u + x / 2u), uv);
        _mm_storel_epi64((__m128i *)(v + x / 2u), _mm_srli_si128(uv, 8));
    }
    if (x < w) {
        /* <= 14 pixels left: the SSE2 kernel is exact too and finishes 8+ of them vectorised. */
        tr_yuv_kernels_sse2.row2(s0 + x * 4u, s1 + x * 4u, y0 + x, y1 + x, u + x / 2u, v + x / 2u, w - x,
                                 bgr_order);
    }
}

static void vblend_avx2(const uint8_t *r0, const uint8_t *r1, uint32_t wy, uint16_t *out, uint32_t n) {
    const __m256i wv = _mm256_set1_epi16((short)wy);
    uint32_t i = 0;
    for (; i + 16u <= n; i += 16u) {
        __m256i a = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(r0 + i)));
        __m256i b = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(r1 + i)));
        __m256i r = _mm256_add_epi16(_mm256_slli_epi16(a, 8), _mm256_mullo_epi16(_mm256_sub_epi16(b, a), wv));
        _mm256_storeu_si256((__m256i *)(out + i), r);
    }
    if (i < n) tr_yuv_kernels_scalar.vblend(r0 + i, r1 + i, wy, out + i, n - i);
}

/* Two output pixels: x in the low lane, x+1 in the high lane. */
static inline __m256i hpix2(const uint16_t *v, uint32_t o0, uint32_t o1, __m256i w) {
    __m256i t = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)(v + o0))),
                                        _mm_loadu_si128((const __m128i *)(v + o1)), 1);
    t = _mm256_unpacklo_epi16(t, _mm256_srli_si256(t, 8)); /* per lane: B0 B1 G0 G1 R0 R1 X0 X1 */
    t = _mm256_xor_si256(t, _mm256_set1_epi16((short)0x8000));
    __m256i s = _mm256_madd_epi16(t, w);
    return _mm256_srli_epi32(_mm256_add_epi32(s, _mm256_set1_epi32(32768 * 256 + 32768)), 16);
}

static void hblend_avx2(const uint16_t *v, const uint32_t *xoff, const uint32_t *wpack, uint8_t *dst, uint32_t dw) {
    const __m256i rgb = _mm256_set1_epi32(0x00ffffff);
    const __m256i i01 = _mm256_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1);
    const __m256i i23 = _mm256_setr_epi32(2, 2, 2, 2, 3, 3, 3, 3);
    const __m256i order = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);
    uint32_t x = 0;
    for (; x + 4u <= dw; x += 4u) {
        __m256i wp = _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)(wpack + x)));
        __m256i ab = hpix2(v, xoff[x], xoff[x + 1], _mm256_permutevar8x32_epi32(wp, i01));
        __m256i cd = hpix2(v, xoff[x + 2], xoff[x + 3], _mm256_permutevar8x32_epi32(wp, i23));
        /* packs per lane: (px0, px2 | px1, px3) -> bytes dwords d0=px0 d1=px2 d4=px1 d5=px3 */
        __m256i p = _mm256_packus_epi16(_mm256_packs_epi32(ab, cd), _mm256_setzero_si256());
        p = _mm256_permutevar8x32_epi32(p, order);
        _mm_storeu_si128((__m128i *)(dst + x * 4u), _mm_and_si128(_mm256_castsi256_si128(p), _mm256_castsi256_si128(rgb)));
    }
    if (x < dw) tr_yuv_kernels_scalar.hblend(v, xoff + x, wpack + x, dst + x * 4u, dw - x);
}

const tr_yuv_kernels_t tr_yuv_kernels_avx2 = { row2_avx2, vblend_avx2, hblend_avx2 };

#else
typedef int tr_rgb2yuv_avx2_unused; /* ISO C forbids an empty translation unit */
#endif
