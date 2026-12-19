// SPDX-License-Identifier: AGPL-3.0-or-later
/* bridge/venc.c against a fake of DJI's encoder HAL: the session's configuration as the HAL reads it
 * (offsets, not just names), the order of the calls, frames through the looper thread's callbacks,
 * key frames (interval, forced, SPS/PPS before each), a full queue, a bitrate change, a HAL that stops
 * answering, and a teardown that stops the encoder before its memory goes. Exits non-zero on the
 * first broken expectation. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "venc.h"

/* ---- the fake HAL ---- */
typedef struct { uint8_t *p; uint32_t n; } mem_t;
static struct {
    char log[4096];
    uint8_t cfg[0x120];
    venc_stream_cb stream_cb; void *stream_ctx;
    venc_frame_cb frame_cb; void *frame_ctx;
    pthread_t looper;
    pthread_mutex_t mu; pthread_cond_t cv;
    venc_req_t queue[8]; int qn;
    int running, stopped, mute;
    int step, gate, dequeued;       /* step: hold each dequeued request until the test opens the gate */
    int frames, idr;
    int queue_full;             /* encfrm answers "queue full" this many times first */
    uint32_t bitrate;
    int ratectrl_sets;
    int mems, mem_freed_after_stop, mem_freed_before_stop;
    int deinit;
} F = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static const uint8_t SEQ[] = { 0, 0, 0, 1, 0x67, 0x64, 0, 30, 0xac, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80 };

static void logf_(const char *s) { strncat(F.log, s, sizeof F.log - strlen(F.log) - 1); strncat(F.log, " ", sizeof F.log - strlen(F.log) - 1); }

static int f_initialize(venc_dev_desc_t *d) { (void)d; logf_("init"); return 0; }
static int f_deinitialize(void) { F.deinit = 1; logf_("deinit"); return 0; }
static int f_open(const char *name, void *arg, void **dev) {
    (void)arg;
    if (strstr(name, "venc0")) return -1;          /* the first is DJI's: the client takes the next */
    *dev = strdup(name);
    logf_(strstr(name, "venc") ? "open-venc" : "open-ion");
    return 0;
}

static void *looper(void *unused) {
    (void)unused;
    pthread_mutex_lock(&F.mu);
    while (F.running) {
        if (!F.qn || F.mute) { pthread_cond_wait(&F.cv, &F.mu); continue; }
        venc_req_t r = F.queue[0];
        memmove(F.queue, F.queue + 1, sizeof F.queue[0] * (size_t)--F.qn);
        F.dequeued++;
        pthread_cond_broadcast(&F.cv);
        while (F.step && F.gate && F.running) pthread_cond_wait(&F.cv, &F.mu);
        if (!F.running) break;
        const int key = F.frames % F.idr == 0 || r.force_idr;
        F.frames++;
        pthread_mutex_unlock(&F.mu);
        /* a slice: a key frame starts with SPS/PPS only every second time, as the HAL may leave them out */
        venc_stream_t *s = r.out[0];
        mem_t *m = s->mem;
        uint8_t au[64];
        size_t n = 0;
        if (key && F.frames % 2) { memcpy(au, SEQ, sizeof SEQ); n = sizeof SEQ; }
        const uint8_t slice[] = { 0, 0, 0, 1, (uint8_t)(key ? 0x65 : 0x41), 0x88, (uint8_t)F.frames };
        memcpy(au + n, slice, sizeof slice);
        n += sizeof slice;
        s->data_offset = 64;
        memcpy(m->p + s->offset + s->data_offset, au, n);
        s->size = (uint32_t)n;
        s->ready = 1;
        s->pts_us = r.frame->pts_us;
        venc_packet_t pkt;
        memset(&pkt, 0, sizeof pkt);
        pkt.primary = s;
        pkt.flags = 0x20 | 0x0c;
        F.stream_cb(F.stream_ctx, &pkt);
        venc_frame_t *slot = r.frame;
        F.frame_cb(F.frame_ctx, &slot);
        pthread_mutex_lock(&F.mu);
        if (F.step) { F.gate = 1; pthread_cond_broadcast(&F.cv); }
    }
    pthread_mutex_unlock(&F.mu);
    return NULL;
}

static int f_start(void *dev, void *arg) {
    if (strstr(dev, "ion")) return 0;
    const venc_cfg_t *c = arg;
    F.stream_cb = c->stream_cb; F.stream_ctx = c->stream_ctx;
    F.frame_cb = c->frame_cb; F.frame_ctx = c->frame_ctx;
    F.idr = (int)c->idr_interval;
    F.bitrate = c->bitrate;
    F.running = 1;
    pthread_create(&F.looper, NULL, looper, NULL);
    logf_("start");
    return 0;
}
static int f_stop(void *dev, void *arg) {
    if (strstr(dev, "ion")) { logf_("stop-ion"); return 0; }
    assert(arg && *(uint32_t *)arg == VENC_STOP_GRACEFUL);
    pthread_mutex_lock(&F.mu);
    F.running = 0;
    F.mute = 0;
    pthread_cond_broadcast(&F.cv);
    pthread_mutex_unlock(&F.mu);
    pthread_join(F.looper, NULL);
    F.stopped = 1;
    logf_("stop");
    return 0;
}
static int f_close(void *dev) { logf_(strstr(dev, "venc") ? "close-venc" : "close-ion"); free(dev); return 0; }
static int f_set_cfg(void *dev, void *cfg) { (void)dev; memcpy(F.cfg, cfg, sizeof F.cfg); logf_("cfg"); return 0; }
static int f_alloc(void *ion, void **h, uint32_t n, uint32_t flags, uint32_t a, uint32_t b) {
    (void)ion; (void)a; (void)b;
    assert(flags == VENC_ALLOC_FLAGS);
    mem_t *m = malloc(sizeof *m);
    m->p = calloc(1, n);
    m->n = n;
    *h = m;
    F.mems++;
    return 0;
}
static int f_map(void *h, void **va) { *va = ((mem_t *)h)->p; return 0; }
static int f_sync(void *h, uint32_t dir, uint32_t off, uint32_t n) {
    assert(dir == 1 && off % 64 == 0 && n % 64 == 0 && off + n <= ((mem_t *)h)->n);
    return 0;
}
static int f_free(void *h) {
    if (F.stopped) F.mem_freed_after_stop++;
    else F.mem_freed_before_stop++;
    free(((mem_t *)h)->p);
    free(h);
    F.mems--;
    return 0;
}
static int f_encfrm(void *dev, venc_req_t *r) {
    (void)dev;
    if (F.queue_full > 0) { F.queue_full--; return VENC_ERR_QUEUE_FULL; }
    venc_frame_t *f = r->frame;
    assert(f && r->out[0] && !r->out[1] && !r->out2[0]);
    assert(f->pix_fmt == VENC_PIXFMT_NV12 && f->y_stride == 1024 && f->uv_stride == 1024 && f->planes == 2);
    assert(f->y_offset % VENC_PLANE_ALIGN == 0 && f->uv_offset % VENC_PLANE_ALIGN == 0 && f->uv_offset == 1024 * 480);
    assert(f->uv_height == 240 && f->y_height == 480);
    /* the frame's pixels are where the HAL reads them: row 1 of Y, row 1 of UV */
    const uint8_t *p = ((mem_t *)f->mem)->p;
    assert(p[1024] == 0x11 && p[1024 * 480 + 1024] == 0x22);
    pthread_mutex_lock(&F.mu);
    F.queue[F.qn++] = *r;
    pthread_cond_broadcast(&F.cv);
    pthread_mutex_unlock(&F.mu);
    return 0;
}
static int f_get_info(void *dev, venc_info_req_t *q) {
    (void)dev;
    if (q->id == VENC_INFO_SEQ_SIZE) *(uint32_t *)q->out = sizeof SEQ;
    else if (q->id == VENC_INFO_SEQ_COPY) memcpy(q->out, SEQ, sizeof SEQ);
    else *(uint32_t *)q->out = 1;
    return 0;
}
static int f_get_rate(void *dev, venc_rate_t *r) { (void)dev; r->bitrate = F.bitrate; r->fps_num = 30; r->fps_den = 1; return 0; }
static int f_set_rate(void *dev, venc_rate_t *r) {
    (void)dev;
    assert(r->bitrate && r->fps_num && r->fps_den);
    F.bitrate = r->bitrate;
    F.ratectrl_sets++;
    return 0;
}

static const venc_hal_t HAL = {
    f_initialize, f_deinitialize, f_open, f_start, f_stop, f_close, f_set_cfg, f_alloc, f_map, f_sync, f_free,
    f_encfrm, f_get_info, f_get_rate, f_set_rate, { { "/dev/ion0", NULL, NULL, NULL } },
};

static uint32_t u32_at(const uint8_t *b, size_t off) { uint32_t v; memcpy(&v, b + off, 4); return v; }

static int nal_at_start(const uint8_t *p) { return p[4] & 0x1f; }

static void wait_dequeued(int want) {
    for (int i = 0; i < 2000; i++) {
        pthread_mutex_lock(&F.mu);
        const int have = F.dequeued;
        pthread_mutex_unlock(&F.mu);
        if (have >= want) return;
        usleep(1000);
    }
    assert(!"the fake encoder did not dequeue a request");
}

static void wait_queued(int want) {
    for (int i = 0; i < 2000; i++) {
        pthread_mutex_lock(&F.mu);
        const int have = F.qn;
        pthread_mutex_unlock(&F.mu);
        if (have >= want) return;
        usleep(1000);
    }
    assert(!"the fake encoder did not queue a request");
}

static void open_gate(void) {
    pthread_mutex_lock(&F.mu);
    F.gate = 0;
    pthread_cond_broadcast(&F.cv);
    pthread_mutex_unlock(&F.mu);
}

typedef struct {
    venc_t *v;
    const uint8_t *frame;
    uint8_t *out;
    size_t cap;
    long n;
    atomic_int done;
} late_call_t;

static void *late_encode(void *arg) {
    late_call_t *c = arg;
    int key = 0;
    c->n = venc_encode(c->v, c->frame, 1000000, 0, 900, c->out, c->cap, &key, 500);
    atomic_store(&c->done, 1);
    return NULL;
}

int main(void) {
    /* the configuration, byte for byte where DJI's HAL reads it */
    venc_cfg_t c;
    venc_fill_cfg(&c, 640, 480, 30, 1500, 15);
    const uint8_t *b = (const uint8_t *)&c;
    assert(u32_at(b, 0x00) == 2 && u32_at(b, 0x04) == 640 && u32_at(b, 0x08) == 480 && u32_at(b, 0x0c) == 640);
    assert(u32_at(b, 0x14) == 30 && u32_at(b, 0x18) == 1 && u32_at(b, 0x28) == 0 && u32_at(b, 0x2c) == 1500000);
    assert(u32_at(b, 0x30) == 0 && u32_at(b, 0x34) == 1 && u32_at(b, 0x38) == 1 && u32_at(b, 0x3c) == 0xffffffffu);
    assert(u32_at(b, 0x40) == 0 && u32_at(b, 0x54) == 640 && u32_at(b, 0x58) == 480 && b[0x5c] == 0 && b[0x5d] == 0);
    assert(u32_at(b, 0xb0) == 8 && u32_at(b, 0xc0) == 15 && u32_at(b, 0xc4) == 1 && u32_at(b, 0xd8) == 1);
    assert(b[0xde] == 0 && u32_at(b, 0x104) == 0 && u32_at(b, 0x118) == 0 && b[0x11c] == 0);

    char why[160] = "";
    venc_t *v = venc_open(&HAL, 640, 480, 30, 1500, 15, why, sizeof why);
    assert(v);
    assert(u32_at(F.cfg, 0x2c) == 1500000 && u32_at(F.cfg, 0xc0) == 15);
    assert(strstr(F.log, "init open-ion open-venc cfg start"));

    static uint8_t frame[640 * 480 * 3 / 2], out[1 << 16];
    memset(frame, 0x11, 640 * 480);
    memset(frame + 640 * 480, 0x22, 640 * 240);
    int keys = 0, key;
    for (int i = 0; i < 40; i++) {
        if (i == 3) F.queue_full = 3;               /* a full queue is retried, not a lost frame */
        const int kbps = i < 20 ? 1500 : i < 30 ? 1550 : 900;   /* a tenth is not a change; 900 is */
        const long n = venc_encode(v, frame, (uint64_t)i * 33333, i == 7, kbps, out, sizeof out, &key, 200);
        assert(n > 0);
        const int idr_due = i % 15 == 0 || i == 7;
        assert(key == idr_due);
        if (key) {
            keys++;
            assert(nal_at_start(out) == 7);         /* SPS first, also where the encoder left it out */
            assert(memmem(out, (size_t)n, "\x00\x00\x00\x01\x65", 5));
        } else {
            assert(nal_at_start(out) == 1);
        }
    }
    assert(keys == 4);
    assert(F.ratectrl_sets == 1 && F.bitrate == 900000);
    assert(venc_busy(v) == 0);

    /* an encoder that stops answering: the frame times out, it does not hang. Its late last slice must not
     * complete the next frame or copy its bytes into that frame's access unit. */
    pthread_mutex_lock(&F.mu);
    F.mute = 1;
    pthread_mutex_unlock(&F.mu);
    const long n = venc_encode(v, frame, 0, 0, 900, out, sizeof out, &key, 100);
    assert(n == -1);

    pthread_mutex_lock(&F.mu);
    F.step = 1;
    F.gate = 1;
    F.dequeued = 0;
    F.mute = 0;
    pthread_cond_broadcast(&F.cv);
    pthread_mutex_unlock(&F.mu);
    wait_dequeued(1);               /* the timed-out request, held before its callback */
    late_call_t late = { v, frame, out, sizeof out, 0, 0 };
    atomic_init(&late.done, 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, late_encode, &late) == 0);
    wait_queued(1);                 /* the next request is waiting for the encoder */
    open_gate();                    /* the old request's last slice arrives now */
    wait_dequeued(2);               /* the next request is dequeued and held */
    assert(!atomic_load(&late.done));
    open_gate();
    pthread_join(thread, NULL);
    assert(late.n > 0 && venc_busy(v) == 0);
    pthread_mutex_lock(&F.mu);
    F.step = 0;
    pthread_mutex_unlock(&F.mu);

    venc_close(v);
    assert(F.stopped && F.mem_freed_before_stop == 0 && F.mem_freed_after_stop == 6 && F.mems == 0 && F.deinit);
    assert(strstr(F.log, "stop close-venc stop-ion close-ion deinit"));
    puts("ok");
    return 0;
}
