/* x264 fallback encoder: Annex-B output, on-demand IDR, scaling, bitrate changes. */
#include "tr_encoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern void tr_x264_destroy(void *ctx);

static int g_fail = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            g_fail = 1;                                                       \
        }                                                                     \
    } while (0)

typedef struct {
    int packets;
    bool last_key;
    unsigned nal_mask; /* bit n set if NAL type n seen in last packet */
    uint32_t sps_w, sps_h_mbs;
} sink_t;

static void on_pkt(const tr_encoded_pkt_t *pkt, void *ud) {
    sink_t *s = (sink_t *)ud;
    s->packets++;
    s->last_key = pkt->is_keyframe;
    s->nal_mask = 0;
    for (size_t i = 0; i + 3 < pkt->size; ++i) {
        if (pkt->data[i] == 0 && pkt->data[i + 1] == 0 && pkt->data[i + 2] == 1) {
            s->nal_mask |= 1u << (pkt->data[i + 3] & 0x1f);
        }
    }
}

static void fill(uint8_t *buf, uint32_t w, uint32_t h, int frame) {
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = buf + ((size_t)y * w + x) * 4;
            p[0] = (uint8_t)(x + frame * 3);
            p[1] = (uint8_t)(y * 2);
            p[2] = (uint8_t)((x ^ y) + frame);
            p[3] = 0;
        }
}

static void run_fmt(uint32_t src_w, uint32_t src_h, uint32_t enc_w, uint32_t enc_h, uint32_t fmt, bool y_invert) {
    tr_encoder_cfg_t cfg = { .codec = TR_CODEC_H264, .width = enc_w, .height = enc_h, .fps = 30,
                             .bitrate_bps = 4000000, .h264_profile_idc = 100 };
    sink_t s;
    memset(&s, 0, sizeof(s));
    void *enc = tr_x264_create(&cfg, on_pkt, &s);
    CHECK(enc != NULL);
    if (!enc) return;
    uint8_t *buf = malloc((size_t)src_w * src_h * 4);
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = src_w;
    f.height = src_h;
    f.stride = src_w * 4;
    f.drm_format = fmt;
    f.y_invert = y_invert;
    f.shm_data = buf;
    f.shm_size = (size_t)src_w * src_h * 4;
    f.dmabuf_fd = -1;

    for (int i = 0; i < 10; ++i) {
        fill(buf, src_w, src_h, i);
        f.pts_us = i * 33333;
        bool idr = i == 0 || i == 7;
        CHECK(tr_x264_encode(enc, &f, idr) == 0);
        CHECK(s.packets == i + 1); /* zerolatency: one access unit out per frame in */
        if (idr) {
            CHECK(s.last_key);
            CHECK(s.nal_mask & (1u << 7)); /* SPS repeated on every IDR */
            CHECK(s.nal_mask & (1u << 8)); /* PPS */
            CHECK(s.nal_mask & (1u << 5)); /* IDR slice */
        } else {
            CHECK(!s.last_key);
            CHECK(s.nal_mask & (1u << 1)); /* non-IDR slice */
        }
        if (i == 4) CHECK(tr_x264_set_bitrate(enc, 1500000) == 0);
    }
    /* DMA-BUF frames are rejected so the host falls back to SHM capture. */
    f.is_dmabuf = true;
    CHECK(tr_x264_encode(enc, &f, false) != 0);
    tr_x264_destroy(enc);
    free(buf);
}

#define XR24 0x34325258u
#define AR24 0x34325241u
#define XB24 0x34324258u
#define AB24 0x34324241u

static void run(uint32_t src_w, uint32_t src_h, uint32_t enc_w, uint32_t enc_h) {
    run_fmt(src_w, src_h, enc_w, enc_h, XR24, false);
}

int main(void) {
    run(720, 400, 720, 400);    /* SeaBIOS text mode, native */
    run(1920, 1080, 1280, 720); /* downscale to an H.264 level limit */
    run(801, 601, 801, 601);    /* odd sizes get even-cropped encode dims */
    /* Every accepted pixel format, bottom-up frames, and odd sizes on both the crop and the
     * scale path (the latter mostly for the sanitizer build). */
    run_fmt(640, 480, 640, 480, AR24, true);
    run_fmt(640, 480, 640, 480, XB24, false);
    run_fmt(641, 479, 640, 478, AB24, true);
    run_fmt(1023, 767, 802, 602, XR24, true);
    run_fmt(1366, 768, 1366, 768, 0, false); /* drm_format 0 = XRGB */
    {
        /* Unsupported formats are rejected, not misread. */
        tr_encoder_cfg_t cfg = { .codec = TR_CODEC_H264, .width = 64, .height = 64, .fps = 30, .bitrate_bps = 1000000 };
        sink_t s;
        memset(&s, 0, sizeof(s));
        void *enc = tr_x264_create(&cfg, on_pkt, &s);
        CHECK(enc != NULL);
        uint8_t buf[64 * 64 * 4] = { 0 };
        tr_frame_t f;
        memset(&f, 0, sizeof(f));
        f.width = 64;
        f.height = 64;
        f.stride = 64 * 4;
        f.drm_format = 0x36314752; /* RG16 */
        f.shm_data = buf;
        f.shm_size = sizeof(buf);
        f.dmabuf_fd = -1;
        if (enc) CHECK(tr_x264_encode(enc, &f, true) != 0);
        tr_x264_destroy(enc);
    }
    tr_encoder_cfg_t hevc = { .codec = TR_CODEC_HEVC, .width = 640, .height = 480, .fps = 30 };
    CHECK(tr_x264_create(&hevc, on_pkt, NULL) == NULL);
    if (g_fail) return 1;
    printf("test_x264: OK\n");
    return 0;
}
