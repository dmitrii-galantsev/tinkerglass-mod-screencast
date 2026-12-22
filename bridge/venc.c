// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * venc.c: one H.264 session on the goggles' H.264 core through DJI's encoder HAL (venc_hal.h),
 * beside DJI's own liveview session. Runs only in the screencast_h264hw helper process: the
 * kernel releases the core's reservation when the process that holds the encoder's file closes
 * it, so the helper opens it itself and never forks with it open.
 *
 * One frame at a time: a frame goes into a free input buffer, the HAL's looper thread calls back
 * with the encoded slices and when the input buffer is free again, and venc_encode returns the
 * access unit. SPS and PPS come before every key frame.
 */
#define _GNU_SOURCE
#include "venc.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FRAMES 3
#define STREAMS 3
#define SEQ_MAX 256
#define QUEUE_FULL_TRIES 50

struct venc {
    const venc_hal_t *hal;
    void *ion, *dev;
    int w, h, fps, kbps;
    venc_frame_t frame[FRAMES];
    uint8_t *frame_cpu[FRAMES];
    int frame_busy[FRAMES];
    venc_stream_t stream[STREAMS];
    uint8_t *stream_cpu[STREAMS];
    int stream_busy[STREAMS];
    uint8_t seq[SEQ_MAX];
    size_t seq_n;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *au;                /* the access unit being collected (the caller's buffer) */
    size_t au_cap, au_n;
    int au_stream;              /* the only stream whose callbacks belong to this access unit */
    int au_done, au_bad;
    int started;
};

static size_t align(size_t n, size_t a) { return (n + a - 1) & ~(a - 1); }

static int stream_index(venc_t *v, const venc_stream_t *s) {
    for (int i = 0; i < STREAMS; i++)
        if (&v->stream[i] == s) return i;
    return -1;
}

/* The HAL's looper thread: slices of the frame in flight; the last one completes it. */
static int on_stream(void *ctx, venc_packet_t *pkt) {
    venc_t *v = ctx;
    const int i = pkt ? stream_index(v, pkt->primary) : -1;
    if (i < 0) return -1;
    venc_stream_t *s = &v->stream[i];
    const uint32_t start = s->offset + s->data_offset;
    v->hal->mem_sync_ext(s->mem, 1, start & ~63u, (uint32_t)align(s->size + (start & 63u), 64));
    pthread_mutex_lock(&v->mu);
    const int active = v->au && i == v->au_stream;
    if (active && start <= s->capacity && s->size <= s->capacity - start) {
        if (v->au_n + s->size <= v->au_cap) {
            memcpy(v->au + v->au_n, v->stream_cpu[i] + start, s->size);
            v->au_n += s->size;
        } else {
            v->au_bad = 1;
        }
    }
    if (pkt->flags & VENC_PACKET_LAST) {
        v->stream_busy[i] = 0;
        if (active) {
            v->au_done = 1;
            pthread_cond_broadcast(&v->cv);
        }
    }
    pthread_mutex_unlock(&v->mu);
    return 0;
}

static void on_frame(void *ctx, venc_frame_t **slot) {
    venc_t *v = ctx;
    pthread_mutex_lock(&v->mu);
    for (int i = 0; slot && i < FRAMES; i++)
        if (&v->frame[i] == *slot) v->frame_busy[i] = 0;
    pthread_cond_broadcast(&v->cv);
    pthread_mutex_unlock(&v->mu);
}

static void on_stat(void *ctx, const void *stat) {
    (void)ctx;
    (void)stat;
}

static int alloc_buffers(venc_t *v) {
    const uint32_t stride = (uint32_t)align((size_t)v->w, VENC_ROW_ALIGN);
    const uint32_t luma = stride * (uint32_t)v->h;
    const uint32_t frame_bytes = (uint32_t)align((size_t)luma * 3 / 2, 4096);
    for (int i = 0; i < FRAMES; i++) {
        venc_frame_t *f = &v->frame[i];
        if (v->hal->mem_alloc(v->ion, &f->mem, frame_bytes, VENC_ALLOC_FLAGS, 0, 0) ||
            v->hal->mem_map(f->mem, (void **)&v->frame_cpu[i]) || !v->frame_cpu[i])
            return -1;
        f->pix_fmt = VENC_PIXFMT_NV12;
        f->width = (uint32_t)v->w;
        f->height = (uint32_t)v->h;
        f->y_stride = stride;
        f->y_offset = 0;
        f->y_height = (uint32_t)v->h;
        f->uv_stride = stride;
        f->uv_offset = luma;            /* a multiple of VENC_PLANE_ALIGN: the HAL refuses others */
        f->uv_height = (uint32_t)v->h / 2;
        f->planes = 2;
    }
    const uint32_t stream_bytes = (uint32_t)align((size_t)v->w * v->h, 4096);
    for (int i = 0; i < STREAMS; i++) {
        venc_stream_t *s = &v->stream[i];
        if (v->hal->mem_alloc(v->ion, &s->mem, stream_bytes, VENC_ALLOC_FLAGS, 0, 0) ||
            v->hal->mem_map(s->mem, (void **)&v->stream_cpu[i]) || !v->stream_cpu[i])
            return -1;
        s->capacity = stream_bytes;
    }
    return 0;
}

static void free_buffers(venc_t *v) {
    for (int i = 0; i < FRAMES; i++)
        if (v->frame[i].mem) v->hal->mem_free(v->frame[i].mem);
    for (int i = 0; i < STREAMS; i++)
        if (v->stream[i].mem) v->hal->mem_free(v->stream[i].mem);
}

void venc_fill_cfg(venc_cfg_t *c, int w, int h, int fps, int kbps, int idr) {
    memset(c, 0, sizeof *c);
    c->pix_fmt = VENC_PIXFMT_NV12;
    c->width = (uint32_t)w;
    c->height = (uint32_t)h;
    c->stride = (uint32_t)w;
    c->fps_num = (uint32_t)fps;
    c->fps_den = 1;
    c->codec = VENC_CODEC_H264;
    c->bitrate = (uint32_t)kbps * 1000u;
    c->enc_mode = VENC_MODE_STORAGE;
    c->rc_mode = VENC_RC_CBR;
    c->fps_ctrl = 1;
    c->lp_ctrl = 0xffffffffu;
    c->work_mode = VENC_WORK_OFFLINE;
    c->enc_width = (uint32_t)w;
    c->enc_height = (uint32_t)h;
    c->bit_depth = 8;
    c->idr_interval = (uint32_t)idr;
    c->config_num = 1;
    c->core_num = 1;
}

venc_t *venc_open(const venc_hal_t *hal, int w, int h, int fps, int kbps, int idr, char *why, size_t n) {
    if (w <= 0 || h <= 0 || (w & 15) || (h & 15) || fps <= 0 || kbps <= 0) {
        snprintf(why, n, "unusable session %dx%d %d fps %d kbit/s", w, h, fps, kbps);
        return NULL;
    }
    venc_t *v = calloc(1, sizeof *v);
    if (!v) {
        snprintf(why, n, "out of memory");
        return NULL;
    }
    v->hal = hal;
    v->au_stream = -1;
    v->w = w;
    v->h = h;
    v->fps = fps;
    v->kbps = kbps;
    pthread_mutex_init(&v->mu, NULL);
    pthread_cond_init(&v->cv, NULL);
    (void)hal->initialize((venc_dev_desc_t *)hal->devs);
    uint32_t zero = 0;
    if (hal->device_open("/dev/ion0", &zero, &v->ion) || hal->device_start(v->ion, &zero)) {
        snprintf(why, n, "no ION device");
        goto fail;
    }
    if (alloc_buffers(v) < 0) {
        snprintf(why, n, "no encoder memory");
        goto fail;
    }
    /* the first free of DJI's four encoder channels (its liveview holds one) */
    static const char *const names[] = { "/dev/venc0", "/dev/venc1", "/dev/venc2", "/dev/venc3" };
    for (int i = 0; i < 4 && !v->dev; i++)
        if (hal->device_open(names[i], &zero, &v->dev)) v->dev = NULL;
    if (!v->dev) {
        snprintf(why, n, "no free encoder device");
        goto fail;
    }
    venc_cfg_t cfg;
    venc_fill_cfg(&cfg, w, h, fps, kbps, idr);
    cfg.stream_cb = on_stream;
    cfg.stream_ctx = v;
    cfg.frame_cb = on_frame;
    cfg.frame_ctx = v;
    cfg.stat_cb = on_stat;
    cfg.stat_ctx = v;
    uint32_t tasks = 0, inst = 0, seq_n = 0;
    venc_info_req_t q = { VENC_INFO_TASKS, 0, 0, &tasks };
    if (hal->device_set_cfg(v->dev, &cfg) || hal->venc_get_info(v->dev, &q) || hal->device_start(v->dev, &cfg)) {
        snprintf(why, n, "the encoder refused the session");
        goto fail;
    }
    v->started = 1;
    q = (venc_info_req_t){ VENC_INFO_INSTANCE, 0, 0, &inst };
    (void)hal->venc_get_info(v->dev, &q);
    q = (venc_info_req_t){ VENC_INFO_SEQ_SIZE, 0, 0, &seq_n };
    if (hal->venc_get_info(v->dev, &q) || !seq_n || seq_n > SEQ_MAX) {
        snprintf(why, n, "no SPS/PPS from the encoder");
        goto fail;
    }
    q = (venc_info_req_t){ VENC_INFO_SEQ_COPY, 0, 0, v->seq };
    if (hal->venc_get_info(v->dev, &q)) {
        snprintf(why, n, "no SPS/PPS from the encoder");
        goto fail;
    }
    v->seq_n = seq_n;
    return v;

fail:
    venc_close(v);
    return NULL;
}

static int nal_type_present(const uint8_t *p, size_t n, int type) {
    for (size_t i = 0; i + 3 < n; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 0x1f) == type) return 1;
    return 0;
}

static int wait_until(venc_t *v, int *flag, int want, int ms) {
    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += ms / 1000;
    end.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (end.tv_nsec >= 1000000000L) { end.tv_sec++; end.tv_nsec -= 1000000000L; }
    while (*flag != want)
        if (pthread_cond_timedwait(&v->cv, &v->mu, &end) == ETIMEDOUT) return -1;
    return 0;
}

static void set_rate(venc_t *v, int kbps) {
    if (kbps <= 0 || (kbps * 10 > v->kbps * 9 && kbps * 10 < v->kbps * 11)) return;
    venc_rate_t r = { 0, 0, 0 };
    if (v->hal->venc_get_ratectrl(v->dev, &r) || !r.fps_num || !r.fps_den) {
        r.fps_num = (uint32_t)v->fps;
        r.fps_den = 1;
    }
    r.bitrate = (uint32_t)kbps * 1000u;
    if (v->hal->venc_set_ratectrl(v->dev, &r) == 0) v->kbps = kbps;
}

long venc_encode(venc_t *v, const uint8_t *nv12, uint64_t pts_us, int force_idr, int kbps,
                 uint8_t *out, size_t cap, int *key, int timeout_ms) {
    *key = 0;
    set_rate(v, kbps);
    pthread_mutex_lock(&v->mu);
    int fi = -1, si = -1;
    for (int i = 0; i < FRAMES && fi < 0; i++)
        if (!v->frame_busy[i]) fi = i;
    for (int i = 0; i < STREAMS && si < 0; i++)
        if (!v->stream_busy[i]) si = i;
    if (fi < 0 || si < 0) {
        pthread_mutex_unlock(&v->mu);
        return -1;
    }
    v->frame_busy[fi] = v->stream_busy[si] = 1;
    /* SPS and PPS first, then the slices: a key frame that lacks them gets them below */
    v->au = out;
    v->au_cap = cap;
    v->au_n = 0;
    v->au_stream = si;
    v->au_done = v->au_bad = 0;
    pthread_mutex_unlock(&v->mu);

    venc_frame_t *f = &v->frame[fi];
    uint8_t *dst = v->frame_cpu[fi];
    for (int row = 0; row < v->h; row++) memcpy(dst + (size_t)row * f->y_stride, nv12 + (size_t)row * v->w, (size_t)v->w);
    const uint8_t *uv = nv12 + (size_t)v->w * v->h;
    for (int row = 0; row < v->h / 2; row++)
        memcpy(dst + f->uv_offset + (size_t)row * f->uv_stride, uv + (size_t)row * v->w, (size_t)v->w);
    f->pts_us = pts_us;
    venc_stream_t *s = &v->stream[si];
    s->offset = s->size = s->data_offset = s->ready = 0;

    venc_req_t req;
    memset(&req, 0, sizeof req);
    req.frame = f;
    req.out[0] = s;
    req.force_idr = force_idr ? 1 : 0;
    int rc = VENC_ERR_QUEUE_FULL;
    for (int t = 0; t < QUEUE_FULL_TRIES && rc == VENC_ERR_QUEUE_FULL; t++) {
        rc = v->hal->venc_encfrm(v->dev, &req);
        if (rc == VENC_ERR_QUEUE_FULL) usleep(1000);
    }
    pthread_mutex_lock(&v->mu);
    if (rc != 0) {
        v->frame_busy[fi] = v->stream_busy[si] = 0;
        v->au = NULL;
        v->au_stream = -1;
        pthread_mutex_unlock(&v->mu);
        return -1;
    }
    const int ok = wait_until(v, &v->au_done, 1, timeout_ms) == 0 && !v->au_bad;
    const size_t got = v->au_n;
    v->au = NULL;
    v->au_stream = -1;
    pthread_mutex_unlock(&v->mu);
    if (!ok || !got) return -1;

    *key = nal_type_present(out, got, 5);
    if (!*key || nal_type_present(out, got, 7)) return (long)got;
    if (got + v->seq_n > cap) return -1;
    memmove(out + v->seq_n, out, got);
    memcpy(out, v->seq, v->seq_n);
    return (long)(got + v->seq_n);
}

int venc_busy(venc_t *v) {
    pthread_mutex_lock(&v->mu);
    int n = 0;
    for (int i = 0; i < FRAMES; i++) n += v->frame_busy[i];
    pthread_mutex_unlock(&v->mu);
    return n;
}

void venc_close(venc_t *v) {
    if (!v) return;
    const venc_hal_t *hal = v->hal;
    if (v->dev) {
        uint32_t behavior = VENC_STOP_GRACEFUL;
        /* stop drains the looper: no callback runs after it, so the buffers can go */
        if (v->started) hal->device_stop(v->dev, &behavior);
        hal->device_close(v->dev);
    }
    free_buffers(v);
    if (v->ion) {
        hal->device_stop(v->ion, NULL);
        hal->device_close(v->ion);
    }
    hal->deinitialize();
    pthread_cond_destroy(&v->cv);
    pthread_mutex_destroy(&v->mu);
    free(v);
}
