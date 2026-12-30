// SPDX-License-Identifier: AGPL-3.0-or-later
/* fanout.c (bridge/fanout.c) with fake sources that publish from their own threads: three viewers
 * get the same frames from one open, each starts at a key frame, a slow viewer skips alone, the
 * caps and the source rules refuse with their reasons, the source closes linger_ms after the last
 * viewer and not before, the ring stays within its caps, and joining, leaving, publishing, dying
 * and stopping at once leave no frame, thread or descriptor behind. Built with -fsanitize too. */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TG_FANOUT_COUNT 1
#include "../bridge/fanout.c"

uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
#include "fake_sources.h"

/* ---- helpers ------------------------------------------------------------------------------- */
static cast_viewer *join(const char *kind, uint32_t pixfmt, int scale, int fps, char *why) {
    return cast_join(kind, "127.0.0.1", pixfmt, scale, fps, why, 200);
}
static void refuse(const char *kind, uint32_t pixfmt, int scale, int fps, const char *want) {
    char why[200] = "";
    cast_viewer *v = join(kind, pixfmt, scale, fps, why);
    assert(!v);
    if (!strstr(why, want)) fprintf(stderr, "wanted \"%s\", got \"%s\"\n", want, why);
    assert(strstr(why, want));
}
static unsigned long hash(const cast_frame *f) {
    unsigned long h = 1469598103934665603ul;
    for (size_t i = 0; i < f->n; i++) { h ^= f->data[i]; h *= 1099511628211ul; }
    return h;
}
static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static void leave_all(cast_viewer **v, int n) {
    for (int i = 0; i < n; i++) { cast_leave(v[i]); v[i] = NULL; }
}
static int count_dir(const char *path) {
    DIR *d = opendir(path);
    assert(d);
    int n = 0;
    while (readdir(d)) n++;
    closedir(d);
    return n - 2;
}
static int threads(void) { return count_dir("/proc/self/task"); }
static int fds(void) { return count_dir("/proc/self/fd"); }
static int state(void) { pthread_mutex_lock(&g_mu); int s = g_state; pthread_mutex_unlock(&g_mu); return s; }

static void wait_closed(int ms) {
    uint64_t t0 = now_ms();
    while (state() != SRC_CLOSED && now_ms() - t0 < (uint64_t)ms) sleep_ms(10);
    assert(state() == SRC_CLOSED);
}

/* the ring's caps, asserted from inside the fake after every publish */
static void ring_caps(void) {
    pthread_mutex_lock(&g_mu);
    size_t sum = 0;
    for (int i = 0; i < g_count; i++) sum += ring_at(i)->n;
    assert(g_count <= RING_FRAMES && g_bytes <= RING_BYTES && sum == g_bytes);
    pthread_mutex_unlock(&g_mu);
}

/* a frame published by hand while the fake source is stalled */
static void pub(int key, uint64_t pts, uint8_t tag) {
    cast_frame *f = cast_frame_new(8);
    assert(f);
    memset(f->data, tag, f->n);
    f->key = key;
    f->pts_us = pts;
    cast_publish(f);
}

static void reset(void) {
    atomic_store(&g_lv_opens, 0); atomic_store(&g_lv_closes, 0);
    atomic_store(&g_drone_opens, 0); atomic_store(&g_drone_closes, 0);
    atomic_store(&g_fake_stall, 0);
    atomic_store(&g_fake_frame_bytes, 64);
    atomic_store(&g_fake_period_us, 8000);
    atomic_store(&g_fake_key_every, 4);
    g_fake_fail[0] = 0;
    g_fake_after_publish = ring_caps;
}

static void finish(const char *name) {
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);
    assert(atomic_load(&g_fake_threads) == 0 && atomic_load(&g_fake_open_now) == 0);
    assert(atomic_load(&g_frames_live) == 0);
    printf("fanout %s ok\n", name);
}

/* ---- the tests ----------------------------------------------------------------------------- */
static void test_shared(void) {
    reset();
    char why[200];
    /* one open and close first: a sanitizer's runtime starts its own threads and descriptors on the first one */
    cast_viewer *warm = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(warm);
    cast_leave(warm);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);
    sleep_ms(200);
    atomic_store(&g_lv_opens, 0);
    atomic_store(&g_lv_closes, 0);
    int t0 = threads(), f0 = fds();
    cast_viewer *v[3] = { join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why),
                          join("USB", SCREENCAST_PIXFMT_H264, 0, 0, why),
                          join("HTTP", SCREENCAST_PIXFMT_H264, 0, 0, why) };
    for (int i = 0; i < 3; i++) assert(v[i]);
    assert(atomic_load(&g_lv_opens) == 1 && atomic_load(&g_drone_opens) == 0);
    unsigned long h[3][64];
    uint32_t seq[3][64];
    int n[3] = { 0, 0, 0 };
    for (int round = 0; round < 40; round++) {
        for (int i = 0; i < 3; i++) {
            cast_frame *f = NULL;
            assert(cast_next(v[i], &f, 2000) == 1);
            if (round == 0) assert(f->key);
            if (n[i] < 64) { seq[i][n[i]] = f->seq; h[i][n[i]] = hash(f); n[i]++; }
            cast_unref(f);
        }
    }
    for (int i = 1; i < 3; i++) {
        int same = 0;
        for (int a = 0; a < n[0]; a++) for (int b = 0; b < n[i]; b++) if (seq[0][a] == seq[i][b]) { assert(h[0][a] == h[i][b]); same++; }
        assert(same > 0);
    }
    cast_peer peers[8];
    assert(cast_peers(peers, 8) == 3);
    cast_state_t st;
    cast_state(&st);
    assert(st.live && st.viewers == 3 && st.pixfmt == SCREENCAST_PIXFMT_H264 && st.w == TG_SCREEN_W && st.fps == TG_LIVEVIEW_FPS_HINT);
    /* viewers_max counts network viewers only: USB is one more */
    cast_viewer *d = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    cast_viewer *e = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(d && e);
    refuse("TCP", SCREENCAST_PIXFMT_H264, 0, 0, "the network allows 4");
    refuse("HTTP", SCREENCAST_PIXFMT_H264, 0, 0, "the network allows 4");
    cast_viewer *usb2 = join("USB", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(usb2);
    leave_all((cast_viewer *[]){ d, e, usb2 }, 3);
    int w = 0, hh = 0, fps = 0;
    cast_info(v[0], &w, &hh, &fps);
    assert(w == TG_SCREEN_W && hh == TG_SCREEN_H && fps == TG_LIVEVIEW_FPS_HINT);
    refuse("TCP", SCREENCAST_PIXFMT_NV12, 4, 30, "runs the liveview for 3 viewers");
    sleep_ms(300);
    assert(atomic_load(&g_lv_closes) == 0);
    leave_all(v, 3);
    assert(cast_peers(peers, 8) == 0);
    /* linger: not before, and then by linger + a second; a viewer back within it does not resubscribe */
    uint64_t t_left = now_ms();
    sleep_ms(TG_CAST_NET_LINGER_MS / 2);
    assert(atomic_load(&g_lv_closes) == 0);
    cast_viewer *back = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(back && atomic_load(&g_lv_opens) == 1);
    cast_frame *f = NULL;
    assert(cast_next(back, &f, 2000) == 1 && f->key);
    cast_unref(f);
    sleep_ms(TG_CAST_NET_LINGER_MS + 300);
    assert(atomic_load(&g_lv_closes) == 0);
    cast_leave(back);
    t_left = now_ms();
    sleep_ms(TG_CAST_NET_LINGER_MS - 300);
    assert(atomic_load(&g_lv_closes) == 0);
    while (atomic_load(&g_lv_closes) == 0 && now_ms() - t_left < (uint64_t)TG_CAST_NET_LINGER_MS + 2000) sleep_ms(20);
    assert(atomic_load(&g_lv_closes) == 1);
    assert(now_ms() - t_left >= (uint64_t)TG_CAST_NET_LINGER_MS - 50);
    wait_closed(1000);
    cast_state(&st);
    assert(!st.live && st.viewers == 0);
    /* the one reaper thread of the last open may still be finishing: the count settles back */
    uint64_t t1 = now_ms();
    while ((threads() != t0 || fds() != f0) && now_ms() - t1 < 1000) sleep_ms(10);
    assert(threads() == t0 && fds() == f0);
    finish("shared");
}

static void test_slow(void) {
    reset();
    char why[200];
    cast_viewer *a = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    cast_viewer *b = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    cast_viewer *c = join("HTTP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(a && b && c);
    cast_viewer *all[3] = { a, b, c };
    for (int i = 0; i < 3; i++) {
        cast_frame *f = NULL;
        assert(cast_next(all[i], &f, 2000) == 1 && f->key);
        cast_unref(f);
    }
    /* a stops reading; b and c keep up and lose no frame: their seq runs without a gap */
    unsigned long drop_b0 = b->dropped, drop_c0 = c->dropped;
    uint32_t a_cursor0 = a->cursor;
    uint32_t last_b = b->cursor, last_c = c->cursor;
    for (int i = 0; i < 150; i++) {
        cast_frame *f = NULL;
        assert(cast_next(b, &f, 2000) == 1);
        assert(f->seq == last_b + 1);
        last_b = f->seq;
        cast_unref(f);
        cast_frame *g = NULL;
        assert(cast_next(c, &g, 2000) == 1);
        assert(g->seq == last_c + 1);
        last_c = g->seq;
        cast_unref(g);
    }
    assert(b->dropped == drop_b0 && c->dropped == drop_c0);
    /* a resumes at a key frame, with what it missed counted on it alone */
    cast_frame *f = NULL;
    assert(cast_next(a, &f, 2000) == 1 && f->key);
    assert(f->seq > last_b - 70);
    assert(a->dropped == f->seq - a_cursor0 - 1);      /* every frame it skipped, counted on it */
    cast_unref(f);
    assert(b->dropped == drop_b0 && c->dropped == drop_c0);
    leave_all(all, 3);
    finish("slow");
}

/* behind by more than viewer_lag_ms while a newer key frame is in the ring: skip to it, count it */
static void test_lag(void) {
    reset();
    atomic_store(&g_fake_stall, 1);
    char why[200];
    cast_viewer *v = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(v);
    uint64_t t = now_us();
    pub(1, t, 0);
    pub(0, t + 100000, 1);
    cast_frame *f = NULL;
    assert(cast_next(v, &f, 1000) == 1 && f->key);
    cast_unref(f);
    pub(0, t + 200000, 2);
    pub(0, t + 300000, 3);
    pub(1, t + 900000, 4);
    pub(0, t + 950000, 5);
    assert(cast_next(v, &f, 1000) == 1 && f->key && f->data[0] == 4);
    assert(v->dropped == 3);
    cast_unref(f);
    assert(cast_next(v, &f, 1000) == 1 && !f->key && f->data[0] == 5);
    cast_unref(f);
    /* within the lag nothing is skipped */
    pub(0, t + 1000000, 6);
    pub(0, t + 1100000, 7);
    assert(cast_next(v, &f, 1000) == 1 && f->data[0] == 6);
    cast_unref(f);
    assert(v->dropped == 3);
    cast_leave(v);
    finish("lag");
}

/* a frame that never reached the ring: no viewer decodes across it */
static void test_gap(void) {
    reset();
    atomic_store(&g_fake_stall, 1);
    char why[200];
    cast_viewer *v = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(v);
    uint64_t t = now_us();
    pub(0, t - 2000, 9);
    pub(0, t - 1000, 9);
    pub(1, t, 0);
    cast_frame *f = NULL;
    assert(cast_next(v, &f, 1000) == 1 && f->data[0] == 0);
    assert(v->dropped == 0);        /* a new viewer was owed nothing before its first key frame */
    cast_unref(f);
    pub(0, t + 1000, 1);
    assert(cast_next(v, &f, 1000) == 1 && f->data[0] == 1);
    cast_unref(f);
    cast_gap();
    pub(0, t + 2000, 2);
    pub(0, t + 3000, 3);
    assert(cast_next(v, &f, 100) == 0);
    pub(1, t + 4000, 4);
    assert(cast_next(v, &f, 1000) == 1 && f->key && f->data[0] == 4);
    assert(v->dropped == 2);
    cast_unref(f);
    /* a key frame already in the ring from before the gap is no restart point either */
    pub(1, t + 5000, 5);
    pub(0, t + 6000, 6);
    cast_viewer *w = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(w);
    cast_gap();
    pub(0, t + 7000, 7);
    assert(cast_next(w, &f, 100) == 0);
    cast_leave(w);
    /* a frame larger than the whole ring is a hole too */
    cast_frame *big = cast_frame_new(RING_BYTES + 1);
    assert(big);
    big->key = 1;
    cast_publish(big);
    cast_leave(v);
    finish("gap");
}

static void test_nv12(void) {
    reset();
    char why[200];
    cast_viewer *a = join("TCP", SCREENCAST_PIXFMT_NV12, 4, 30, why);
    assert(a);
    assert(atomic_load(&g_drone_opens) == 1 && g_drone_scale == 4);
    int w = 0, hh = 0, fps = 0;
    cast_info(a, &w, &hh, &fps);
    assert(w == (int)(FAKE_DRONE_W / 4 & ~1u) && hh == (int)(FAKE_DRONE_H / 4 & ~1u) && fps == 30);
    cast_frame *f = NULL;
    assert(cast_next(a, &f, 2000) == 1 && f->key && f->w == w && f->h == hh);
    cast_unref(f);
    refuse("TCP", SCREENCAST_PIXFMT_NV12, 2, 30, "the drone source runs at");
    refuse("TCP", SCREENCAST_PIXFMT_NV12, 4, 10, "the drone source runs at");
    cast_viewer *b = join("USB", SCREENCAST_PIXFMT_NV12, 0, 0, why);
    assert(b);
    assert(cast_next(b, &f, 2000) == 1 && f->key);
    cast_unref(f);
    refuse("TCP", SCREENCAST_PIXFMT_NV12, 4, 30, "at most 2");
    refuse("TCP", SCREENCAST_PIXFMT_H264, 0, 0, "runs the drone source for 2 viewers");
    cast_state_t st;
    cast_state(&st);
    assert(st.live && st.pixfmt == SCREENCAST_PIXFMT_NV12 && st.w == w && st.h == hh && st.fps == 30 && st.viewers == 2);
    cast_leave(a);
    a = NULL;
    cast_viewer *c = join("TCP", SCREENCAST_PIXFMT_NV12, 0, 0, why);
    assert(c);
    cast_frame *g = NULL;
    assert(cast_next(c, &g, 2000) == 1);
    cast_unref(g);
    leave_all((cast_viewer *[]){ b, c }, 2);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);
    /* a browser never gets the drone source; a network viewer asks for scale 4 only; a new run may take any shape */
    refuse("HTTP", SCREENCAST_PIXFMT_NV12, 0, 0, "browser");
    refuse("TCP", SCREENCAST_PIXFMT_NV12, 2, 30, "needs --scale=4");
    cast_viewer *u = join("USB", SCREENCAST_PIXFMT_NV12, 2, 10, why);
    assert(u && g_drone_scale == 2);
    cast_leave(u);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);
    /* the liveview running refuses NV12 (the refusal above came from the NV12 side) */
    cast_viewer *l = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(l);
    refuse("USB", SCREENCAST_PIXFMT_NV12, 2, 30, "runs the liveview for 1 viewers");
    cast_leave(l);
    finish("nv12");
}

static void test_low_memory(void) {
    reset();
    char dir[] = "/tmp/fanout-mem-XXXXXX";
    assert(mkdtemp(dir));
    char path[256];
    snprintf(path, sizeof path, "%s/meminfo", dir);
    FILE *f = fopen(path, "we");
    assert(f);
    fprintf(f, "MemTotal: 1000000 kB\nMemAvailable: 4096 kB\n");
    fclose(f);
    setenv("TG_TEST_MEMINFO", path, 1);
    refuse("TCP", SCREENCAST_PIXFMT_H264, 0, 0, "low memory: 4 MB available");
    refuse("USB", SCREENCAST_PIXFMT_H264, 0, 0, "low memory");
    assert(atomic_load(&g_lv_opens) == 0);
    f = fopen(path, "we");
    assert(f);
    fprintf(f, "MemTotal: 1000000 kB\nMemAvailable: 1000000 kB\n");
    fclose(f);
    char why[200];
    cast_viewer *v = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(v);
    cast_leave(v);
    unsetenv("TG_TEST_MEMINFO");
    unlink(path);
    rmdir(dir);
    finish("memory");
}

/* nobody reads: the ring holds at most its frames and its bytes, for small frames and for large ones */
static void test_ring(void) {
    reset();
    char why[200];
    atomic_store(&g_fake_period_us, 500);
    cast_viewer *v = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(v);
    unsigned long p0 = atomic_load(&g_fake_published);
    sleep_ms(200);
    assert(atomic_load(&g_fake_published) - p0 > RING_FRAMES);
    pthread_mutex_lock(&g_mu);
    assert(g_count == RING_FRAMES);
    pthread_mutex_unlock(&g_mu);
    cast_leave(v);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);
    atomic_store(&g_fake_frame_bytes, 1 << 20);
    atomic_store(&g_fake_period_us, 2000);
    v = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(v);
    p0 = atomic_load(&g_fake_published);
    sleep_ms(300);
    assert(atomic_load(&g_fake_published) - p0 > 20);
    pthread_mutex_lock(&g_mu);
    assert(g_count <= RING_BYTES / (1 << 20) && g_count >= 1);
    pthread_mutex_unlock(&g_mu);
    /* the slow viewer is told what it missed, and gets a key frame */
    cast_frame *f = NULL;
    assert(cast_next(v, &f, 2000) == 1 && f->key);
    cast_unref(f);
    assert(v->dropped > 0);
    cast_leave(v);
    finish("ring");
}

/* a source that fails to open, one that dies, the stop */
static void test_lifecycle(void) {
    reset();
    char why[200];
    snprintf(g_fake_fail, sizeof g_fake_fail, "liveview: cannot reach the media data service");
    refuse("TCP", SCREENCAST_PIXFMT_H264, 0, 0, "cannot reach the media data service");
    cast_peer peers[4];
    assert(cast_peers(peers, 4) == 0 && state() == SRC_CLOSED && g_nviewers == 0);
    g_fake_fail[0] = 0;

    /* the service dies under two viewers: both end with the reason; a new viewer is refused with it, then reopens */
    cast_viewer *a = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    cast_viewer *b = join("USB", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(a && b);
    cast_frame *f = NULL;
    assert(cast_next(a, &f, 2000) == 1);
    cast_unref(f);
    cast_source_died("liveview: the media data service died");
    assert(cast_next(a, &f, 2000) == -1 && strstr(cast_why(a), "service died"));
    assert(cast_next(b, &f, 2000) == -1 && strstr(cast_why(b), "service died"));
    refuse("TCP", SCREENCAST_PIXFMT_H264, 0, 0, "service died");
    cast_leave(a);
    assert(atomic_load(&g_lv_closes) == 0);
    cast_leave(b);
    wait_closed(1000);
    assert(atomic_load(&g_lv_closes) == 1);
    a = join("TCP", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(a && atomic_load(&g_lv_opens) == 2);
    assert(cast_next(a, &f, 2000) == 1 && f->key);
    cast_unref(f);

    /* a stop: every viewer ends with its reason, the source is closed and its thread gone */
    b = join("USB", SCREENCAST_PIXFMT_H264, 0, 0, why);
    assert(b);
    uint64_t t0 = now_ms();
    cast_shutdown();
    assert(now_ms() - t0 < 500);
    assert(state() == SRC_CLOSED && atomic_load(&g_lv_closes) == 2 && atomic_load(&g_fake_threads) == 0);
    assert(cast_next(a, &f, 2000) == -1 && !strcmp(cast_why(a), "the bridge was stopped"));
    assert(cast_next(b, &f, 2000) == -1);
    refuse("TCP", SCREENCAST_PIXFMT_H264, 0, 0, "the bridge is stopping");
    cast_leave(a);
    cast_leave(b);
    assert(atomic_load(&g_frames_live) == 0);
    g_shutdown = 0;
    finish("lifecycle");
}

/* A viewer that asks for H.264 of the analog picture while it runs as JPEG: the JPEG viewers end with
 * switch_why, the source reopens for H.264 and they come back to it. A source that was asked for
 * H.264 and runs JPEG (no encoder) is never restarted, so asking again cannot make it flap. */
static cast_viewer *join_analog_at(int codec, int fps, char *why) {
    return cast_join_source("HTTP", "127.0.0.1", CAST_ANALOG, codec, 0, fps, why, 200);
}
static cast_viewer *join_analog(int codec, char *why) { return join_analog_at(codec, 0, why); }
static int fps_of(cast_viewer *v) { int w, h, fps; cast_info(v, &w, &h, &fps); return fps; }
/* the viewer's frames until it ends: -1 */
static int drain(cast_viewer *v) {
    cast_frame *f = NULL;
    int r;
    for (int i = 0; i < 1000 && (r = cast_next(v, &f, 2000)) == 1; i++) cast_unref(f);
    return r;
}
static cast_viewer *g_switcher;
static void *switch_join(void *unused) {
    (void)unused;
    char why[200] = "";
    g_switcher = join_analog(CAST_CODEC_H264, why);
    return NULL;
}

static void test_switch(void) {
    reset();
    char why[200] = "";
    const int opens0 = atomic_load(&g_analog_opens);
    cast_frame *f = NULL;
    cast_viewer *a = join_analog(CAST_CODEC_JPEG, why);
    cast_viewer *b = join_analog(CAST_CODEC_ANY, why);
    assert(a && b && cast_pixfmt(a) == SCREENCAST_PIXFMT_MJPEG);
    assert(cast_next(a, &f, 2000) == 1);
    cast_unref(f);

    pthread_t t;
    assert(pthread_create(&t, NULL, switch_join, NULL) == 0);
    assert(drain(a) == -1 && !strcmp(cast_why(a), "switching to H.264"));
    assert(drain(b) == -1 && !strcmp(cast_why(b), "switching to H.264"));
    cast_leave(a);
    cast_leave(b);
    pthread_join(t, NULL);
    cast_viewer *c = g_switcher;
    assert(c && cast_pixfmt(c) == SCREENCAST_PIXFMT_H264 && atomic_load(&g_analog_opens) == opens0 + 2);
    assert(cast_next(c, &f, 2000) == 1);
    cast_unref(f);

    /* the JPEG pages come back to the H.264 source; nobody restarts it */
    a = join_analog(CAST_CODEC_JPEG, why);
    cast_viewer *d = join_analog(CAST_CODEC_H264, why);
    assert(a && d && cast_pixfmt(a) == SCREENCAST_PIXFMT_H264 && atomic_load(&g_analog_opens) == opens0 + 2);
    cast_leave(a);
    cast_leave(c);
    cast_leave(d);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);

    /* no H.264 encoder: a source asked for H.264 runs JPEG and stays, whoever asks */
    atomic_store(&g_analog_h264_usable, 0);
    a = join_analog(CAST_CODEC_H264, why);
    assert(a && cast_pixfmt(a) == SCREENCAST_PIXFMT_MJPEG);
    b = join_analog(CAST_CODEC_H264, why);
    assert(b && atomic_load(&g_analog_opens) == opens0 + 3);
    assert(cast_next(a, &f, 2000) == 1);
    cast_unref(f);
    cast_leave(b);
    cast_leave(a);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);

    /* a JPEG source while the encoder is gone (its helper failed too often): not restarted either */
    a = join_analog(CAST_CODEC_JPEG, why);
    b = join_analog(CAST_CODEC_H264, why);
    assert(a && b && cast_pixfmt(b) == SCREENCAST_PIXFMT_MJPEG && atomic_load(&g_analog_opens) == opens0 + 4);
    cast_leave(a);
    cast_leave(b);
    atomic_store(&g_analog_h264_usable, 1);
    finish("switch");
}

/* joins `codec` at `fps` while the source runs for `v`: v ends with `why` and the new viewer gets the
 * restarted source, or (why NULL) the new viewer joins as it runs */
static cast_viewer *g_over;
static int g_join_codec, g_join_fps;
static char g_join_why[200];
static atomic_int g_join_started, g_join_done;
static void *join_thread(void *unused) {
    (void)unused;
    char why[200] = "";
    atomic_store(&g_join_started, 1);
    g_over = join_analog_at(g_join_codec, g_join_fps, why);
    snprintf(g_join_why, sizeof g_join_why, "%s", why);
    atomic_store(&g_join_done, 1);
    return NULL;
}
static cast_viewer *join_over(cast_viewer *v, int codec, int fps, const char *why) {
    if (!why) return join_analog_at(codec, fps, (char[200]){ 0 });
    g_join_codec = codec;
    g_join_fps = fps;
    g_over = NULL;
    atomic_store(&g_join_started, 0);
    atomic_store(&g_join_done, 0);
    pthread_t t;
    assert(pthread_create(&t, NULL, join_thread, NULL) == 0);
    assert(drain(v) == -1);
    if (strcmp(cast_why(v), why)) fprintf(stderr, "wanted \"%s\", got \"%s\"\n", why, cast_why(v));
    assert(!strcmp(cast_why(v), why));
    cast_leave(v);
    pthread_join(t, NULL);
    assert(g_over);
    return g_over;
}

/* Codec picked by hand and the frame rate: a pick moves the source unless another viewer picked the
 * running codec first; the rate only goes up; an Analog that publishes 30 frames sets the rate. */
static void test_pick(void) {
    reset();
    char why[200] = "";
    const int opens0 = atomic_load(&g_analog_opens);
    const int PICK_JPEG = CAST_CODEC_JPEG | CAST_CODEC_PICK, PICK_H264 = CAST_CODEC_H264 | CAST_CODEC_PICK;
    cast_viewer *a = join_analog_at(CAST_CODEC_JPEG, 30, why);
    assert(a && fps_of(a) == 30 && cast_pixfmt(a) == SCREENCAST_PIXFMT_MJPEG);

    /* 60 fps asked: the rate goes up once; the codec stays */
    cast_viewer *b = join_over(a, PICK_JPEG, 60, "switching to 60 fps");
    assert(fps_of(b) == 60 && cast_pixfmt(b) == SCREENCAST_PIXFMT_MJPEG && atomic_load(&g_analog_opens) == opens0 + 2);
    /* 30 asked on it: served from it, no restart */
    a = join_analog_at(CAST_CODEC_JPEG, 30, why);
    assert(a && fps_of(a) == 60 && atomic_load(&g_analog_opens) == opens0 + 2);
    /* b picked JPEG: a page that switched itself to H.264, and even a pick of H.264, join JPEG */
    cast_viewer *c = join_over(NULL, CAST_CODEC_H264, 60, NULL);
    cast_viewer *d = join_over(NULL, PICK_H264, 60, NULL);
    assert(c && d && cast_pixfmt(d) == SCREENCAST_PIXFMT_MJPEG && atomic_load(&g_analog_opens) == opens0 + 2);
    cast_leave(c);
    cast_leave(d);
    cast_leave(a);

    /* once b is gone a pick of H.264 moves the (lingering) source, at the rate it had */
    cast_leave(b);
    cast_viewer *e = join_analog_at(PICK_H264, 30, why);
    assert(cast_pixfmt(e) == SCREENCAST_PIXFMT_H264 && fps_of(e) == 60 && atomic_load(&g_analog_opens) == opens0 + 3);
    /* a page that did not pick, asking JPEG, never moves it back; one that picked JPEG cannot while e holds H.264 */
    a = join_over(NULL, CAST_CODEC_JPEG, 30, NULL);
    b = join_over(NULL, PICK_JPEG, 30, NULL);
    assert(a && b && cast_pixfmt(a) == SCREENCAST_PIXFMT_H264 && cast_pixfmt(b) == SCREENCAST_PIXFMT_H264);
    assert(atomic_load(&g_analog_opens) == opens0 + 3);
    cast_leave(a);
    cast_leave(b);
    /* a pick of JPEG with nobody holding H.264 by hand moves it to JPEG */
    cast_leave(e);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);
    a = join_analog_at(CAST_CODEC_H264, 60, why);
    assert(a && cast_pixfmt(a) == SCREENCAST_PIXFMT_H264);
    b = join_over(a, PICK_JPEG, 60, "switching to JPEG");
    assert(cast_pixfmt(b) == SCREENCAST_PIXFMT_MJPEG);
    cast_leave(b);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);

    /* an Analog that publishes 30 frames: the source runs at 30 though 60 was asked, and asking 60 again does not restart it */
    atomic_store(&g_analog_publish_fps, 30);
    a = join_analog_at(CAST_CODEC_JPEG, 60, why);
    assert(a && fps_of(a) == 30);
    const int opens1 = atomic_load(&g_analog_opens);
    b = join_analog_at(CAST_CODEC_JPEG, 60, why);
    assert(b && atomic_load(&g_analog_opens) == opens1);
    cast_leave(a);
    cast_leave(b);
    atomic_store(&g_analog_publish_fps, 60);

    /* a rate the analog source does not have is refused with its reason */
    assert(!join_analog_at(CAST_CODEC_JPEG, 25, why) && strstr(why, "30 or 60 fps"));
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);

    /* a rate increase keeps the codec actually running when an H.264 open fell back to JPEG */
    atomic_store(&g_analog_h264_usable, 0);
    a = join_analog_at(CAST_CODEC_H264, 30, why);
    assert(a && cast_pixfmt(a) == SCREENCAST_PIXFMT_MJPEG);
    atomic_store(&g_analog_h264_usable, 1);
    b = join_over(a, CAST_CODEC_JPEG, 60, "switching to 60 fps");
    assert(cast_pixfmt(b) == SCREENCAST_PIXFMT_MJPEG);
    cast_leave(b);
    wait_closed(TG_CAST_NET_LINGER_MS + 3000);

    /* a viewer over the cap is refused before its request can restart the source for the others */
    reset();
    cast_viewer *v[TG_CAST_NET_VIEWERS_MAX];
    for (int i = 0; i < TG_CAST_NET_VIEWERS_MAX; i++) {
        v[i] = join_analog_at(PICK_JPEG, 30, why);
        assert(v[i]);
    }
    const int opens2 = atomic_load(&g_analog_opens);
    g_join_codec = PICK_H264;
    g_join_fps = 60;
    g_over = NULL;
    atomic_store(&g_join_started, 0);
    atomic_store(&g_join_done, 0);
    pthread_t t;
    assert(pthread_create(&t, NULL, join_thread, NULL) == 0);
    while (!atomic_load(&g_join_started)) sched_yield();
    sleep_ms(100);
    cast_frame *f = NULL;
    assert(cast_next(v[0], &f, 100) == 1);
    cast_unref(f);
    pthread_join(t, NULL);
    assert(atomic_load(&g_join_done) && !g_over && strstr(g_join_why, "the network allows 4"));
    assert(atomic_load(&g_analog_opens) == opens2);
    leave_all(v, TG_CAST_NET_VIEWERS_MAX);
    finish("pick");
}

/* ---- concurrency: run under ThreadSanitizer and AddressSanitizer ------------------------------ */
static atomic_int g_net_now, g_net_max, g_go, g_bad;

static void *churn(void *arg) {
    int id = (int)(long)arg;
    while (!atomic_load(&g_go)) sched_yield();
    unsigned seed = (unsigned)id * 7919u;
    for (int i = 0; i < 150; i++) {
        char why[200];
        seed = seed * 1103515245u + 12345u;
        int usb = id == 0;
        cast_viewer *v = cast_join(usb ? "USB" : "TCP", "127.0.0.1", SCREENCAST_PIXFMT_H264, 0, 0, why, sizeof why);
        if (!v) { sched_yield(); continue; }
        if (!usb) {
            int now = atomic_fetch_add(&g_net_now, 1) + 1;
            int mx = atomic_load(&g_net_max);
            while (now > mx && !atomic_compare_exchange_weak(&g_net_max, &mx, now)) {}
            if (now > TG_CAST_NET_VIEWERS_MAX) atomic_store(&g_bad, 1);
        }
        int reads = (int)((seed >> 16) % 6);
        for (int k = 0; k < reads; k++) {
            cast_frame *f = NULL;
            int r = cast_next(v, &f, 30);
            if (r == 1) { if (f->n != 64) atomic_store(&g_bad, 1); cast_unref(f); }
            if (r < 0) break;
        }
        if (!usb) atomic_fetch_sub(&g_net_now, 1);
        cast_leave(v);
        if ((seed >> 8) % 5 == 0) sleep_ms((int)(seed >> 20) % 3);
    }
    return NULL;
}

static void *peeker(void *arg) {
    atomic_int *stop = arg;
    while (!atomic_load(stop)) {
        cast_peer p[8];
        cast_state_t st;
        cast_peers(p, 8);
        cast_state(&st);
        cast_gap();
        sleep_ms(1);
    }
    return NULL;
}

static void test_race(void) {
    reset();
    atomic_store(&g_fake_period_us, 1000);
    enum { N = 8 };
    pthread_t t[N], pk;
    atomic_int stop = 0;
    for (long i = 0; i < N; i++) assert(pthread_create(&t[i], NULL, churn, (void *)i) == 0);
    assert(pthread_create(&pk, NULL, peeker, &stop) == 0);
    atomic_store(&g_go, 1);
    for (int i = 0; i < N; i++) pthread_join(t[i], NULL);
    atomic_store(&stop, 1);
    pthread_join(pk, NULL);
    assert(!atomic_load(&g_bad));
    assert(atomic_load(&g_net_max) <= TG_CAST_NET_VIEWERS_MAX);
    assert(atomic_load(&g_lv_opens) >= 1);
    /* every viewer that joined left: the caps' count is back to nothing */
    pthread_mutex_lock(&g_mu);
    assert(g_nviewers == 0 && g_viewers == NULL);
    pthread_mutex_unlock(&g_mu);
    finish("race");
}

/* joins at the same moment, with the cap one place short: exactly that many get in */
static atomic_int g_got;
static cast_viewer *g_joined[16];
static void *grab(void *arg) {
    int id = (int)(long)arg;
    while (!atomic_load(&g_go)) sched_yield();
    char why[200];
    g_joined[id] = cast_join("TCP", "127.0.0.1", SCREENCAST_PIXFMT_H264, 0, 0, why, sizeof why);
    if (g_joined[id]) atomic_fetch_add(&g_got, 1);
    return NULL;
}

static void test_cap_race(void) {
    reset();
    atomic_store(&g_go, 0);
    enum { N = 10 };
    pthread_t t[N];
    for (long i = 0; i < N; i++) assert(pthread_create(&t[i], NULL, grab, (void *)i) == 0);
    atomic_store(&g_go, 1);
    for (int i = 0; i < N; i++) pthread_join(t[i], NULL);
    assert(atomic_load(&g_got) == TG_CAST_NET_VIEWERS_MAX);
    assert(atomic_load(&g_lv_opens) == 1);
    for (int i = 0; i < N; i++) cast_leave(g_joined[i]);
    finish("caprace");
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "shared";
    static const struct { const char *name; void (*fn)(void); } all[] = {
        { "shared", test_shared }, { "slow", test_slow }, { "lag", test_lag }, { "gap", test_gap }, { "nv12", test_nv12 },
        { "memory", test_low_memory }, { "ring", test_ring }, { "lifecycle", test_lifecycle }, { "race", test_race },
        { "caprace", test_cap_race }, { "switch", test_switch }, { "pick", test_pick },
    };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++)
        if (!strcmp(which, all[i].name)) { all[i].fn(); return 0; }
    fprintf(stderr, "unknown test %s\n", which);
    return 2;
}
