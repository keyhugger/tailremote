/*
 * Software H.264 fallback encoder (libx264) for hosts without NVENC / VA-API,
 * e.g. GPU-less Proxmox nodes running tailremote-pve.
 *
 * Input: SHM XRGB8888 / ARGB8888 / XBGR8888 / ABGR8888 frames (DMA-BUF is rejected so the
 * caller falls back to SHM capture). Output: Annex-B access units, IDR on demand, no B-frames.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <x264.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_XBGR8888 TR_FOURCC('X', 'B', '2', '4')
#define TR_DRM_ABGR8888 TR_FOURCC('A', 'B', '2', '4')

typedef struct {
    x264_t *h;
    x264_param_t param;
    x264_picture_t pic;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    char name[32];
    tr_packet_cb on_pkt;
    void *userdata;
    pthread_mutex_t lock;
    /* Scaled RGB staging buffer (only used when frame size != encode size). */
    uint8_t *scaled;
    size_t scaled_cap;
} tr_x264_ctx_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void apply_rate_control(x264_param_t *p, uint32_t bitrate_bps, uint32_t fps) {
    uint32_t kbps = bitrate_bps / 1000u;
    if (kbps < 300u) kbps = 300u;
    p->rc.i_rc_method = X264_RC_ABR;
    p->rc.i_bitrate = (int)kbps;
    p->rc.i_vbv_max_bitrate = (int)kbps;
    /* ~4 frames of VBV: keeps per-frame size bounded for low latency without starving IDRs. */
    uint32_t vbv = (kbps * 4u) / (fps ? fps : 30u);
    if (vbv < kbps / 8u) vbv = kbps / 8u;
    if (vbv < 64u) vbv = 64u;
    p->rc.i_vbv_buffer_size = (int)vbv;
    p->rc.f_vbv_buffer_init = 0.9f;
}

static const char *profile_name(uint8_t idc) {
    switch (idc) {
    case 66: return "baseline";
    case 77: return "main";
    default: return "high";
    }
}

static const char *pick_preset(uint32_t w, uint32_t h, uint32_t fps) {
    const char *env = getenv("TR_X264_PRESET");
    if (env && env[0]) return env;
    /* Above ~1080p30 worth of pixels/s, trade compression for CPU headroom. */
    uint64_t pps = (uint64_t)w * h * (fps ? fps : 30u);
    return pps > (uint64_t)1920u * 1080u * 30u ? "ultrafast" : "superfast";
}

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->codec != TR_CODEC_H264) return NULL;
    if (getenv("TR_DISABLE_X264")) return NULL;
    uint32_t w = cfg->width & ~1u;
    uint32_t h = cfg->height & ~1u;
    if (w < 16u || h < 16u) return NULL;
    uint32_t fps = cfg->fps ? cfg->fps : 30u;

    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) return NULL;
    enc->width = w;
    enc->height = h;
    enc->fps = fps;
    enc->on_pkt = on_pkt;
    enc->userdata = userdata;
    pthread_mutex_init(&enc->lock, NULL);

    x264_param_t *p = &enc->param;
    const char *preset = pick_preset(w, h, fps);
    if (x264_param_default_preset(p, preset, "zerolatency") < 0 &&
        x264_param_default_preset(p, "superfast", "zerolatency") < 0) {
        goto fail;
    }
    p->i_log_level = X264_LOG_ERROR;
    p->i_csp = X264_CSP_I420;
    p->i_width = (int)w;
    p->i_height = (int)h;
    p->i_fps_num = fps;
    p->i_fps_den = 1;
    /* VFR input makes x264 hold every frame until it sees the next timestamp (+1 frame of
     * latency). CFR rate control at the session fps keeps output 1:1 with input. */
    p->b_vfr_input = 0;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int threads = ncpu > 1 ? (int)(ncpu > 4 ? 4 : ncpu) : 1;
    const char *tenv = getenv("TR_X264_THREADS");
    if (tenv && atoi(tenv) > 0) threads = atoi(tenv);
    p->i_threads = threads;
    p->b_sliced_threads = 1;
    p->i_keyint_max = X264_KEYINT_MAX_INFINITE; /* IDR only on demand (PLI / settle) */
    p->i_keyint_min = 1;
    p->b_intra_refresh = 0;
    p->i_bframe = 0;
    p->b_annexb = 1;
    p->b_repeat_headers = 1;
    p->b_aud = 0;
    /* BT.709 limited range, matching the converter below. */
    p->vui.b_fullrange = 0;
    p->vui.i_colorprim = 1;
    p->vui.i_transfer = 1;
    p->vui.i_colmatrix = 1;
    apply_rate_control(p, cfg->bitrate_bps ? cfg->bitrate_bps : 8000000u, fps);
    enc->bitrate_bps = cfg->bitrate_bps;

    if (x264_param_apply_profile(p, profile_name(cfg->h264_profile_idc)) < 0) goto fail;

    enc->h = x264_encoder_open(p);
    if (!enc->h) goto fail;
    if (x264_picture_alloc(&enc->pic, X264_CSP_I420, (int)w, (int)h) < 0) {
        x264_encoder_close(enc->h);
        goto fail;
    }
    snprintf(enc->name, sizeof(enc->name), "x264_h264");
    return enc;

fail:
    pthread_mutex_destroy(&enc->lock);
    free(enc);
    return NULL;
}

/* Bilinear RGB32 resample into enc->scaled (dst stride = dw * 4). */
static const uint8_t *scale_rgb32(tr_x264_ctx_t *enc, const uint8_t *src, uint32_t sw, uint32_t sh,
                                  uint32_t sstride, uint32_t dw, uint32_t dh) {
    size_t need = (size_t)dw * dh * 4u;
    if (enc->scaled_cap < need) {
        uint8_t *n = (uint8_t *)realloc(enc->scaled, need);
        if (!n) return NULL;
        enc->scaled = n;
        enc->scaled_cap = need;
    }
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
        uint8_t *d = enc->scaled + (size_t)y * dw * 4u;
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
    return enc->scaled;
}

/* XRGB/XBGR (little-endian 32bpp) -> I420, BT.709 limited range, 2x2 chroma average. */
static void rgb32_to_i420(const uint8_t *src, uint32_t stride, uint32_t w, uint32_t h, bool bgr_order,
                          bool y_invert, x264_image_t *img) {
    /* Byte offsets of R, G, B within a pixel. XRGB8888 LE = B,G,R,X in memory. */
    const int ri = bgr_order ? 0 : 2;
    const int gi = 1;
    const int bi = bgr_order ? 2 : 0;
    uint8_t *yp = img->plane[0];
    uint8_t *up = img->plane[1];
    uint8_t *vp = img->plane[2];
    const int ys = img->i_stride[0];
    const int us = img->i_stride[1];
    const int vs = img->i_stride[2];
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
}

int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx;
    if (!enc || !frame) return -1;
    if (frame->is_dmabuf || !frame->shm_data) return -1;
    const bool bgr = frame->drm_format == TR_DRM_XBGR8888 || frame->drm_format == TR_DRM_ABGR8888;
    if (frame->drm_format != 0 && !bgr && frame->drm_format != TR_DRM_XRGB8888 &&
        frame->drm_format != TR_DRM_ARGB8888) {
        return -1;
    }
    if (frame->width < 2u || frame->height < 2u) return -1;
    uint32_t stride = frame->stride ? frame->stride : frame->width * 4u;
    if ((size_t)stride * (frame->height - 1u) + (size_t)frame->width * 4u > frame->shm_size &&
        frame->shm_size != 0) {
        return -1;
    }

    pthread_mutex_lock(&enc->lock);
    double t0 = mono_ms();
    const uint8_t *src = frame->shm_data;
    bool y_invert = frame->y_invert;
    if (frame->width != enc->width || frame->height != enc->height) {
        /* Scaling preserves orientation; y_invert is applied when converting the scaled copy. */
        src = scale_rgb32(enc, src, frame->width, frame->height, stride, enc->width, enc->height);
        if (!src) {
            pthread_mutex_unlock(&enc->lock);
            return -1;
        }
        stride = enc->width * 4u;
    }
    rgb32_to_i420(src, stride, enc->width, enc->height, bgr, y_invert, &enc->pic.img);

    enc->pic.i_pts = frame->pts_us;
    enc->pic.i_type = force_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;
    x264_nal_t *nals = NULL;
    int nnal = 0;
    x264_picture_t out;
    int size = x264_encoder_encode(enc->h, &nals, &nnal, &enc->pic, &out);
    double encode_ms = mono_ms() - t0;
    if (size < 0) {
        pthread_mutex_unlock(&enc->lock);
        return -1;
    }
    if (size > 0 && nnal > 0) {
        /* x264 guarantees NAL payloads are contiguous in memory. */
        tr_encoded_pkt_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.data = nals[0].p_payload;
        pkt.size = (size_t)size;
        pkt.pts_us = frame->pts_us;
        pkt.is_keyframe = out.b_keyframe != 0;
        pkt.encode_ms = encode_ms;
        enc->on_pkt(&pkt, enc->userdata);
    }
    pthread_mutex_unlock(&enc->lock);
    return 0;
}

int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx;
    if (!enc || bitrate_bps == 0) return -1;
    pthread_mutex_lock(&enc->lock);
    int rc = 0;
    uint32_t prev = enc->bitrate_bps;
    uint32_t diff = prev > bitrate_bps ? prev - bitrate_bps : bitrate_bps - prev;
    /* Skip reconfig for <5% changes; x264_encoder_reconfig is not free. */
    if (prev == 0 || diff * 20u > prev) {
        apply_rate_control(&enc->param, bitrate_bps, enc->fps);
        rc = x264_encoder_reconfig(enc->h, &enc->param) < 0 ? -1 : 0;
        if (rc == 0) enc->bitrate_bps = bitrate_bps;
    }
    pthread_mutex_unlock(&enc->lock);
    return rc;
}

const char *tr_x264_backend_name(const void *ctx) {
    const tr_x264_ctx_t *enc = (const tr_x264_ctx_t *)ctx;
    return enc ? enc->name : "x264";
}

void tr_x264_destroy(void *ctx) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx;
    if (!enc) return;
    pthread_mutex_lock(&enc->lock);
    if (enc->h) {
        x264_picture_clean(&enc->pic);
        x264_encoder_close(enc->h);
        enc->h = NULL;
    }
    free(enc->scaled);
    enc->scaled = NULL;
    pthread_mutex_unlock(&enc->lock);
    pthread_mutex_destroy(&enc->lock);
    free(enc);
}

bool tr_x264_supports_hevc(void) {
    return false;
}
