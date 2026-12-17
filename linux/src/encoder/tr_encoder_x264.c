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
#include "tr_rgb2yuv.h"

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
    /* Bilinear scaler state (only used when frame size != encode size). */
    tr_yuv_scaler_t *scaler;
    tr_yuv_impl_t yuv_impl;
    /* Geometry of the frame the picture currently holds, for damage-limited conversion. */
    bool pic_valid;
    uint32_t pic_fw, pic_fh, pic_stride;
    bool pic_bgr, pic_invert;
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

static const char *pick_preset(uint32_t w, uint32_t h, uint32_t fps, bool *is_auto) {
    const char *env = getenv("TR_X264_PRESET");
    *is_auto = !(env && env[0]);
    if (!*is_auto) return env;
    /* Above ~1080p30 worth of pixels/s, trade compression for CPU headroom. */
    uint64_t pps = (uint64_t)w * h * (fps ? fps : 30u);
    return pps > (uint64_t)1920u * 1080u * 30u ? "ultrafast" : "superfast";
}

/* TR_X264_OPTS="key=value:key=value" (ffmpeg x264-params syntax; values may contain commas, e.g.
 * partitions=i8x8,i4x4): x264 option overrides for field tuning, applied on top of the defaults;
 * e.g. TR_X264_OPTS=subme=1 restores quarter-pel refinement. Zero-latency settings are kept. */
static void apply_env_opts(x264_param_t *p) {
    const char *env = getenv("TR_X264_OPTS");
    if (!env || !env[0]) return;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", env);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ": ", &save); tok; tok = strtok_r(NULL, ": ", &save)) {
        char *eq = strchr(tok, '=');
        if (eq) *eq = '\0';
        if (x264_param_parse(p, tok, eq ? eq + 1 : NULL) < 0) {
            fprintf(stderr, "[x264] TR_X264_OPTS: ignoring '%s%s%s'\n", tok, eq ? "=" : "", eq ? eq + 1 : "");
        }
    }
}

static void log_config(const x264_param_t *p, const char *preset, tr_yuv_impl_t impl) {
    char caps[128] = "";
#if defined(__x86_64__)
    static const struct {
        uint32_t bit;
        const char *name;
    } k_caps[] = {
        { X264_CPU_SSE2, "SSE2" }, { X264_CPU_SSSE3, "SSSE3" }, { X264_CPU_SSE42, "SSE4.2" },
        { X264_CPU_AVX, "AVX" },   { X264_CPU_AVX2, "AVX2" },   { X264_CPU_AVX512, "AVX512" },
    };
    for (size_t i = 0; i < sizeof(k_caps) / sizeof(k_caps[0]); ++i) {
        if (p->cpu & k_caps[i].bit) {
            size_t n = strlen(caps);
            snprintf(caps + n, sizeof(caps) - n, "%s%s", n ? " " : "", k_caps[i].name);
        }
    }
#endif
    fprintf(stderr, "[x264] %dx%d@%d %s subme=%d, %d slice thread(s); x264 asm: %s; RGB->YUV: %s\n", p->i_width,
            p->i_height, p->i_fps_num, preset, p->analyse.i_subpel_refine, p->i_threads,
            p->cpu ? (caps[0] ? caps : "yes") : "NONE (C only)", tr_yuv_impl_name(impl));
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
    bool auto_preset = true;
    const char *preset = pick_preset(w, h, fps, &auto_preset);
    if (x264_param_default_preset(p, preset, "zerolatency") < 0) {
        preset = "superfast";
        auto_preset = true;
        if (x264_param_default_preset(p, preset, "zerolatency") < 0) goto fail;
    }
    if (auto_preset && p->analyse.i_subpel_refine > 0) {
        /* Desktop motion (scrolling, window drags) is whole-pixel, so quarter-pel refinement buys
         * nothing there: subme 0 measured 11-25% less x264 CPU at equal PSNR/SSIM on desktop
         * content (1280x800 and 1080p, 2-10 Mbps); only sub-pixel motion (video in the guest) at
         * high bitrates loses ~2 dB PSNR (49 -> 47 dB). superfast is subme 1, ultrafast already 0. */
        p->analyse.i_subpel_refine = 0;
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
    /* BT.709 limited range, matching the converter in tr_rgb2yuv.c. */
    p->vui.b_fullrange = 0;
    p->vui.i_colorprim = 1;
    p->vui.i_transfer = 1;
    p->vui.i_colmatrix = 1;
    apply_rate_control(p, cfg->bitrate_bps ? cfg->bitrate_bps : 8000000u, fps);
    enc->bitrate_bps = cfg->bitrate_bps;
    apply_env_opts(p);
    /* Zero latency is not negotiable (one access unit out per frame in), whatever the overrides. */
    p->i_bframe = 0;
    p->rc.i_lookahead = 0;
    p->i_sync_lookahead = 0;
    p->b_vfr_input = 0;
    if (p->i_threads != 1) p->b_sliced_threads = 1;

    if (x264_param_apply_profile(p, profile_name(cfg->h264_profile_idc)) < 0) goto fail;

    enc->h = x264_encoder_open(p);
    if (!enc->h) goto fail;
    if (x264_picture_alloc(&enc->pic, X264_CSP_I420, (int)w, (int)h) < 0) {
        x264_encoder_close(enc->h);
        goto fail;
    }
    enc->yuv_impl = tr_yuv_impl_resolve(TR_YUV_IMPL_AUTO);
    log_config(p, preset, enc->yuv_impl);
    snprintf(enc->name, sizeof(enc->name), "x264_h264");
    return enc;

fail:
    pthread_mutex_destroy(&enc->lock);
    free(enc);
    return NULL;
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
    const bool y_invert = frame->y_invert;
    const x264_image_t *img = &enc->pic.img;
    const tr_i420_t dst = { img->plane[0], img->plane[1], img->plane[2],
                            img->i_stride[0], img->i_stride[1], img->i_stride[2] };
    /* The picture persists between frames (x264 copies its input), so with a damage hint for
     * the same geometry only the changed rows need converting. */
    const bool partial = frame->damage_valid && enc->pic_valid && enc->pic_fw == frame->width &&
                         enc->pic_fh == frame->height && enc->pic_stride == stride && enc->pic_bgr == bgr &&
                         enc->pic_invert == y_invert;
    const uint32_t sy0 = partial ? frame->damage_y0 : 0u;
    const uint32_t sy1 = partial ? frame->damage_y1 : frame->height;
    enc->pic_valid = false;
    if (tr_rgb32_frame_to_i420_rows(&enc->scaler, enc->yuv_impl, src, frame->width, frame->height, stride,
                                    enc->width, enc->height, bgr, y_invert, &dst, sy0, sy1) != 0) {
        pthread_mutex_unlock(&enc->lock);
        return -1;
    }
    if (partial && getenv("TR_DAMAGE_VERIFY")) {
        /* Test/debug aid: the partially updated picture must equal a full conversion. */
        uint8_t *chk = (uint8_t *)malloc((size_t)enc->width * enc->height * 3u / 2u);
        if (chk) {
            const tr_i420_t full = { chk, chk + (size_t)enc->width * enc->height,
                                     chk + (size_t)enc->width * enc->height * 5u / 4u, (int)enc->width,
                                     (int)enc->width / 2, (int)enc->width / 2 };
            tr_yuv_scaler_t *sc = NULL;
            if (tr_rgb32_frame_to_i420(&sc, enc->yuv_impl, src, frame->width, frame->height, stride, enc->width,
                                       enc->height, bgr, y_invert, &full) == 0) {
                for (uint32_t y = 0; y < enc->height; ++y) {
                    if (memcmp(full.y + (size_t)y * full.y_stride, dst.y + (size_t)y * dst.y_stride, enc->width) ||
                        memcmp(full.u + (size_t)(y / 2u) * full.u_stride, dst.u + (size_t)(y / 2u) * dst.u_stride,
                               enc->width / 2u) ||
                        memcmp(full.v + (size_t)(y / 2u) * full.v_stride, dst.v + (size_t)(y / 2u) * dst.v_stride,
                               enc->width / 2u)) {
                        fprintf(stderr, "[x264] damage mismatch at picture row %u (source rows %u..%u)\n", y, sy0, sy1);
                        break;
                    }
                }
            }
            tr_yuv_scaler_destroy(sc);
            free(chk);
        }
    }
    enc->pic_valid = true;
    enc->pic_fw = frame->width;
    enc->pic_fh = frame->height;
    enc->pic_stride = stride;
    enc->pic_bgr = bgr;
    enc->pic_invert = y_invert;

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
    tr_yuv_scaler_destroy(enc->scaler);
    enc->scaler = NULL;
    pthread_mutex_unlock(&enc->lock);
    pthread_mutex_destroy(&enc->lock);
    free(enc);
}

bool tr_x264_supports_hevc(void) {
    return false;
}
