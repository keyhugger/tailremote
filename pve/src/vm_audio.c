/*
 * tr_audio.h implementation for VMs: the guest's sound card output (QEMU D-Bus audio backend) is
 * encoded with the in-tree TailOpus encoder and sent over the session's WebRTC audio track.
 * Linked in place of the PipeWire capture. Audio follows the session's display.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_audio.h"
#include "TailOpus.h"
#include "vm.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FRAME 960                /* 20 ms at 48 kHz */
#define BITRATE 128000
#define MAX_PACKET 1500
#define GAP_RESET_US 100000      /* re-anchor timestamps after >100 ms without audio */

struct tr_audio {
    pthread_mutex_t mu;
    char display_id[64];
    tr_vm_conn_t *conn;
    bool running;
    tr_audio_pkt_cb on_pkt;
    void *userdata;
    TailOpusEncoder *opus;
    float accum[FRAME * 2];
    size_t accum_frames;
    int64_t next_pts_us;
    int64_t last_emit_us;
};

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* PCM from the VM (its D-Bus thread). */
static void on_pcm(const float *pcm, size_t frames, void *userdata) {
    tr_audio_t *a = (tr_audio_t *)userdata;
    pthread_mutex_lock(&a->mu);
    while (frames > 0) {
        size_t take = FRAME - a->accum_frames;
        if (take > frames) take = frames;
        memcpy(a->accum + a->accum_frames * 2, pcm, take * 2 * sizeof(float));
        a->accum_frames += take;
        pcm += take * 2;
        frames -= take;
        if (a->accum_frames < FRAME) break;
        a->accum_frames = 0;
        uint8_t pkt[MAX_PACKET];
        int len = tailopus_encode_float(a->opus, a->accum, FRAME, pkt, (int)sizeof(pkt));
        if (len <= 0) continue;
        int64_t t = now_us();
        /* Guests stop sending while silent: continuing the old timeline after a pause would make
         * the browser's jitter buffer hold audio back, so start again from "now". */
        if (a->last_emit_us == 0 || t - a->last_emit_us > GAP_RESET_US || a->next_pts_us > t + GAP_RESET_US) {
            a->next_pts_us = t;
        }
        a->last_emit_us = t;
        a->on_pkt(pkt, (size_t)len, a->next_pts_us, a->userdata);
        a->next_pts_us += 20000;
    }
    pthread_mutex_unlock(&a->mu);
}

tr_audio_t *tr_audio_create(tr_audio_pkt_cb on_opus_pkt, void *userdata) {
    (void)on_opus_pkt;
    (void)userdata;
    return NULL; /* there is no machine-wide audio on a hypervisor; see tr_audio_create_for_display */
}

tr_audio_t *tr_audio_create_for_display(const char *display_id, tr_audio_pkt_cb on_opus_pkt, void *userdata) {
    if (!on_opus_pkt) return NULL;
    tr_audio_t *a = (tr_audio_t *)calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->opus = tailopus_create(48000, 2, BITRATE);
    if (!a->opus) {
        free(a);
        return NULL;
    }
    pthread_mutex_init(&a->mu, NULL);
    snprintf(a->display_id, sizeof(a->display_id), "%s", display_id ? display_id : "");
    a->on_pkt = on_opus_pkt;
    a->userdata = userdata;
    return a;
}

int tr_audio_start(tr_audio_t *a) {
    if (!a) return -1;
    if (a->running) return 0;
    a->conn = tr_vm_acquire(a->display_id);
    if (!a->conn) return -1;
    if (tr_vm_audio_subscribe(a->conn, on_pcm, a) != 0) {
        tr_vm_release(a->conn);
        a->conn = NULL;
        return -1;
    }
    a->running = true;
    return 0;
}

void tr_audio_stop(tr_audio_t *a) {
    if (!a || !a->running) return;
    tr_vm_audio_unsubscribe(a->conn, on_pcm, a); /* on_pcm is not running after this */
    tr_vm_release(a->conn);
    a->conn = NULL;
    a->running = false;
    pthread_mutex_lock(&a->mu);
    a->accum_frames = 0;
    a->last_emit_us = 0;
    pthread_mutex_unlock(&a->mu);
}

void tr_audio_set_display(tr_audio_t *a, const char *display_id) {
    if (!a || !display_id || strcmp(a->display_id, display_id) == 0) return;
    bool was_running = a->running;
    tr_audio_stop(a);
    snprintf(a->display_id, sizeof(a->display_id), "%s", display_id);
    if (was_running) tr_audio_start(a);
}

void tr_audio_destroy(tr_audio_t *a) {
    if (!a) return;
    tr_audio_stop(a);
    tailopus_destroy(a->opus);
    pthread_mutex_destroy(&a->mu);
    free(a);
}
