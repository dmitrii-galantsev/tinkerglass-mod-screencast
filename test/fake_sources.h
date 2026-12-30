// SPDX-License-Identifier: AGPL-3.0-or-later
/* Fake liveview and drone sources for the host tests: each open starts a thread that publishes
 * frames into the fan-out the way DJI's callback does, each close joins it. The test sets what the
 * next open does (fails, how big the frames are, whether they flow) and reads how often each source
 * was opened and closed. Needs now_us() and the fan-out's declarations before it. */
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* the air units' decoded picture (mods/screencast/README.md), not the goggles' screen */
#define FAKE_DRONE_W 1440u
#define FAKE_DRONE_H 1080u

static atomic_int g_lv_opens, g_lv_closes, g_drone_opens, g_drone_closes;
static atomic_int g_fake_open_now;          /* sources open right now (never above 1) */
static atomic_int g_fake_stall;             /* the source makes no frames while set */
static atomic_int g_fake_frame_bytes = 64;
static atomic_int g_fake_period_us = 8000;
static atomic_int g_fake_key_every = 4;
static atomic_int g_fake_threads;           /* publisher threads alive */
static char g_fake_fail[200];               /* the next open fails with this */
static int g_drone_scale = 2;
static uint64_t g_sample_age;               /* how long ago the fake counters were read */
static atomic_ulong g_fake_published;
static void (*g_fake_after_publish)(void);  /* the fan-out test checks the ring's caps here */

enum { FAKE_H264, FAKE_NV12, FAKE_MJPEG };
typedef struct { pthread_t t; atomic_int stop; int kind; } fake_src_t;
static fake_src_t g_fake;

static void fake_publish_one(int kind, unsigned long n) {
    int bytes = atomic_load(&g_fake_frame_bytes);
    cast_frame *f;
    if (kind == FAKE_NV12) {
        int w = (int)(FAKE_DRONE_W / (unsigned)g_drone_scale & ~1u), h = (int)(FAKE_DRONE_H / (unsigned)g_drone_scale & ~1u);
        f = cast_frame_new((size_t)w * h * 3 / 2);
        if (!f) return;
        memset(f->data, (int)n, f->n);
        f->w = w;
        f->h = h;
        f->key = 1;
    } else {
        f = cast_frame_new((size_t)bytes);
        if (!f) return;
        for (size_t i = 0; i < f->n; i++) f->data[i] = (uint8_t)(n * 7 + i);
        if (f->n >= 4) memcpy(f->data, &n, 4);       /* the source's count, so a viewer can see a lost frame */
        int every = atomic_load(&g_fake_key_every);
        f->key = n == 1 || (every && n % (unsigned long)every == 0);
        if (kind == FAKE_MJPEG) {           /* every frame stands alone, with the analog picture's size */
            f->key = 1;
            f->w = 640;
            f->h = 480;
        }
    }
    f->pts_us = now_us();
    cast_publish(f);
    atomic_fetch_add(&g_fake_published, 1);
    if (g_fake_after_publish) g_fake_after_publish();
}

static void *fake_thread(void *arg) {
    fake_src_t *s = arg;
    atomic_fetch_add(&g_fake_threads, 1);
    unsigned long n = 0;
    while (!atomic_load(&s->stop)) {
        if (!atomic_load(&g_fake_stall)) fake_publish_one(s->kind, ++n);
        usleep((useconds_t)atomic_load(&g_fake_period_us));
    }
    atomic_fetch_sub(&g_fake_threads, 1);
    return NULL;
}

static int fake_open(int kind, char *why, size_t n) {
    if (g_fake_fail[0]) {
        snprintf(why, n, "%s", g_fake_fail);
        return -1;
    }
    assert(atomic_fetch_add(&g_fake_open_now, 1) == 0);   /* one subscription at a time */
    atomic_store(&g_fake.stop, 0);
    g_fake.kind = kind;
    if (kind != FAKE_H264) fake_publish_one(kind, 0);     /* the source returns once a first frame is published */
    assert(pthread_create(&g_fake.t, NULL, fake_thread, &g_fake) == 0);
    return 0;
}

static void fake_close(void) {
    atomic_store(&g_fake.stop, 1);
    pthread_join(g_fake.t, NULL);
    atomic_fetch_sub(&g_fake_open_now, 1);
}

/* TG_TEST_ATEXIT_FILE: the process ran its exit handlers after a source was opened, which DJI's library does not survive */
static void fake_atexit(void) {
    int fd = open(getenv("TG_TEST_ATEXIT_FILE"), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
}

int liveview_open(char *why, size_t n) {
    static atomic_int registered;
    if (getenv("TG_TEST_ATEXIT_FILE") && !atomic_exchange(&registered, 1)) atexit(fake_atexit);
    int rc = fake_open(FAKE_H264, why, n);
    if (rc == 0) atomic_fetch_add(&g_lv_opens, 1);
    return rc;
}
void liveview_close(void) { fake_close(); atomic_fetch_add(&g_lv_closes, 1); }
void liveview_counters(lv_counters_t *c) { memset(c, 0, sizeof *c); c->callbacks = atomic_load(&g_fake_published); c->t = now_us() - g_sample_age; }
int drone_open(int scale, int fps, char *why, size_t n) {
    (void)fps;
    g_drone_scale = scale;
    int rc = fake_open(FAKE_NV12, why, n);
    if (rc == 0) atomic_fetch_add(&g_drone_opens, 1);
    return rc;
}
void drone_close(void) { fake_close(); atomic_fetch_add(&g_drone_closes, 1); }
void drone_counters(lv_counters_t *c) { memset(c, 0, sizeof *c); c->callbacks = atomic_load(&g_fake_published); c->t = now_us() - g_sample_age; }

#ifndef TG_SIM_ANALOG     /* the simulation (test/sim) links the real analog.c */
static atomic_int g_analog_opens, g_analog_closes;
static atomic_int g_analog_want_keys, g_analog_codec, g_analog_h264_usable = 1;
static atomic_int g_analog_fps, g_analog_publish_fps = 60;   /* asked at open; what the fake Analog publishes */
int analog_fps(void) {
    const int asked = atomic_load(&g_analog_fps), most = atomic_load(&g_analog_publish_fps);
    return asked < most ? asked : most;
}
int analog_h264_usable(void) { return atomic_load(&g_analog_h264_usable); }
void analog_want_key(void) { atomic_fetch_add(&g_analog_want_keys, 1); }
int analog_open(int scale, int fps, int codec, char *why, size_t n) {
    (void)scale;
    atomic_store(&g_analog_codec, CAST_CODEC(codec));
    atomic_store(&g_analog_fps, fps);
    int rc = fake_open(FAKE_MJPEG, why, n);
    if (rc == 0) atomic_fetch_add(&g_analog_opens, 1);
    return rc;
}
void analog_close(void) { fake_close(); atomic_fetch_add(&g_analog_closes, 1); }
void analog_counters(lv_counters_t *c) { memset(c, 0, sizeof *c); c->callbacks = atomic_load(&g_fake_published); c->t = now_us() - g_sample_age; }
/* H.264 when the open asked for it and the fake encoder is usable, as analog.c chooses */
uint32_t analog_pixfmt(void) {
    if (atomic_load(&g_analog_codec) == CAST_CODEC_H264 && atomic_load(&g_analog_h264_usable)) return SCREENCAST_PIXFMT_H264;
    return SCREENCAST_PIXFMT_MJPEG;
}
#endif
