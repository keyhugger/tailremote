/*
 * 32bpp RGB -> I420 (BT.709 limited range) colour conversion and bilinear downscale for the
 * software (libx264) encode path.
 *
 * Every implementation (scalar, SSE2, AVX2) produces bit-identical output: all arithmetic is
 * exact integer math with the same rounding as the scalar reference, so the SIMD paths are
 * pure speedups. The best implementation is picked at runtime from the CPU (AVX2 when the CPU
 * and OS support it, else SSE2 on x86-64, else scalar); TR_YUV_IMPL=scalar|sse2|avx2 overrides.
 */
#ifndef TR_RGB2YUV_H
#define TR_RGB2YUV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TR_YUV_IMPL_AUTO = 0, /* best available on this CPU (honours TR_YUV_IMPL) */
    TR_YUV_IMPL_SCALAR,
    TR_YUV_IMPL_SSE2,
    TR_YUV_IMPL_AVX2,
} tr_yuv_impl_t;

typedef struct {
    uint8_t *y, *u, *v;
    int y_stride, u_stride, v_stride;
} tr_i420_t;

/* Resolves AUTO (and unavailable choices) to a concrete implementation. */
tr_yuv_impl_t tr_yuv_impl_resolve(tr_yuv_impl_t impl);
bool tr_yuv_impl_available(tr_yuv_impl_t impl);
const char *tr_yuv_impl_name(tr_yuv_impl_t impl);

/*
 * Converts a w x h region of little-endian 32bpp pixels (memory order B,G,R,X; or R,G,B,X when
 * bgr_order) to I420 with 2x2 chroma averaging. w and h must be even. y_invert reads the source
 * bottom-up (row 0 of the output is source row h-1).
 */
void tr_rgb32_to_i420(tr_yuv_impl_t impl, const uint8_t *src, size_t stride, uint32_t w, uint32_t h,
                      bool bgr_order, bool y_invert, const tr_i420_t *dst);

/* Bilinear resampler state (coordinate tables and row scratch, reused across frames). */
typedef struct tr_yuv_scaler tr_yuv_scaler_t;

tr_yuv_scaler_t *tr_yuv_scaler_create(void);
void tr_yuv_scaler_destroy(tr_yuv_scaler_t *sc);

/*
 * Bilinear sw x sh -> dw x dh resample fused with the I420 conversion: scaled rows are produced
 * two at a time into a small scratch buffer and converted while still in L1, so no full-size
 * scaled RGB frame is ever written. dw and dh must be even; sw, sh >= 1. y_invert applies to
 * the scaled picture (orientation is preserved by scaling). Returns 0, or -1 on allocation
 * failure.
 */
int tr_rgb32_scale_to_i420(tr_yuv_scaler_t *sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t sw,
                           uint32_t sh, size_t sstride, uint32_t dw, uint32_t dh, bool bgr_order,
                           bool y_invert, const tr_i420_t *dst);

/*
 * Frame -> encoder picture: converts in place when fw x fh is dw x dh, or one larger in either
 * dimension (an odd size the encoder rounded down: the last column/row of the picture is
 * cropped instead of resampling every pixel by a fraction of a percent); otherwise scales with
 * *sc (created on first use; free with tr_yuv_scaler_destroy). dw, dh even. Returns 0 or -1.
 */
int tr_rgb32_frame_to_i420(tr_yuv_scaler_t **sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t fw,
                           uint32_t fh, size_t stride, uint32_t dw, uint32_t dh, bool bgr_order,
                           bool y_invert, const tr_i420_t *dst);

/*
 * Partial update of a picture produced by tr_rgb32_frame_to_i420() from a frame of the same
 * geometry: only source rows [sy0, sy1) changed, so only the picture rows that read them are
 * recomputed (every row a full conversion could change; the result is identical). Returns 0 or -1.
 */
int tr_rgb32_frame_to_i420_rows(tr_yuv_scaler_t **sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t fw,
                                uint32_t fh, size_t stride, uint32_t dw, uint32_t dh, bool bgr_order,
                                bool y_invert, const tr_i420_t *dst, uint32_t sy0, uint32_t sy1);

/* Picture rows [*oy0, *oy1) (even-aligned; empty when equal) that depend on source rows
 * [sy0, sy1) of an fw x fh frame converted to dw x dh. Returns 0, or -1 on bad geometry. */
int tr_rgb32_frame_rows_to_i420_rows(uint32_t fw, uint32_t fh, uint32_t dw, uint32_t dh, bool y_invert,
                                     uint32_t sy0, uint32_t sy1, uint32_t *oy0, uint32_t *oy1);

/* Scale only (32bpp out, X byte = 0, dst stride dstride); exposed for tests and benchmarks. */
int tr_rgb32_scale(tr_yuv_scaler_t *sc, tr_yuv_impl_t impl, const uint8_t *src, uint32_t sw, uint32_t sh,
                   size_t sstride, uint8_t *dst, uint32_t dw, uint32_t dh, size_t dstride);

/* ---- internal: per-ISA kernels (tr_rgb2yuv_sse2.c / tr_rgb2yuv_avx2.c) ---- */

typedef struct {
    /* Two source rows (w pixels, w even) -> two luma rows and one chroma row each for U and V. */
    void (*row2)(const uint8_t *s0, const uint8_t *s1, uint8_t *y0, uint8_t *y1, uint8_t *u, uint8_t *v,
                 uint32_t w, bool bgr_order);
    /* out[i] = r0[i] * (256 - wy) + r1[i] * wy for n bytes (exact in 16 bits). */
    void (*vblend)(const uint8_t *r0, const uint8_t *r1, uint32_t wy, uint16_t *out, uint32_t n);
    /* Horizontal pass: pixel x = (v[xoff[x]+c] * (256-wx) + v[xoff[x]+4+c] * wx + 32768) >> 16,
     * wpack[x] = (256 - wx) | wx << 16. Needs the second tap to exist (source width >= 2). */
    void (*hblend)(const uint16_t *v, const uint32_t *xoff, const uint32_t *wpack, uint8_t *dst, uint32_t dw);
} tr_yuv_kernels_t;

extern const tr_yuv_kernels_t tr_yuv_kernels_scalar;
#if defined(__x86_64__)
extern const tr_yuv_kernels_t tr_yuv_kernels_sse2;
extern const tr_yuv_kernels_t tr_yuv_kernels_avx2;
#endif

#ifdef __cplusplus
}
#endif

#endif
