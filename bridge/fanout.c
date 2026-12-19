// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * fanout.c — one source subscription, one ring, a cursor per viewer (see fanout.h).
 *
 * Everything shared sits behind g_mu. The source states are CLOSED, OPENING (a first viewer is
 * opening the source; frames may already arrive), OPEN and CLOSING; opening and closing call into
 * liveview.c or drone.c and so run with g_mu released.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "fanout.h"
#include "tg_contract.h"

#define RING_FRAMES TG_LIMIT_LIVEVIEW_QUEUE_MAX
#define RING_BYTES  TG_LIMIT_LIVEVIEW_QUEUE_BYTES
#define DRONE_DEFAULT_SCALE 2
#define DRONE_DEFAULT_FPS 30
#define SHAPE_WAIT_MS 1000

enum { SRC_CLOSED, SRC_OPENING, SRC_OPEN, SRC_CLOSING };

struct cast_viewer {
    char kind[8];
    char addr[INET_ADDRSTRLEN];
    int net;                    /* TCP or HTTP: counts toward viewers_max */
    cast_source_t src;
    uint32_t pixfmt;            /* served: the source's, H264, NV12 or MJPEG */
    int scale, fps, w, h;
    uint32_t cursor;            /* last seq handed out */
    int need_key;
    int pick;                   /* the analog codec this viewer picked by hand (CAST_CODEC_*), or 0 */
    int pending;                /* counted against the caps, not yet returned by cast_join */
    char why[200];
    unsigned long sent, dropped, keys;
    struct cast_viewer *next;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static cast_frame *g_ring[RING_FRAMES];
static int g_head, g_count;
static size_t g_bytes;
static uint32_t g_seq;          /* last published seq */
static uint32_t g_keymin;       /* a viewer resumes only at a key frame newer than this (a gap came after it) */

static int g_state;
static int g_src_dead;
static int g_src_codec;             /* the codec the analog source was opened for */
static int g_src_fps_asked;         /* the frame rate it was opened for (Analog may publish fewer) */
/* how long a viewer that switches the analog source to H.264 waits for the JPEG one's viewers to leave */
#define SWITCH_WAIT_MS 3000
static int g_shutdown;
static cast_source_t g_src;
static uint32_t g_src_pixfmt;
static int g_src_scale, g_src_fps, g_src_w, g_src_h;
static int g_nviewers;
static char g_src_why[200];
static uint64_t g_linger_until;
static int g_linger_armed;
static cast_viewer *g_viewers;
static atomic_int g_source_tried;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* g_mu held. A signal does not move a wait: every wait is a slice. */
static void wait_slice_locked(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)ms * 1000000L;
    while (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
    pthread_cond_timedwait(&g_cv, &g_mu, &ts);
}

#ifdef TG_FANOUT_COUNT
static atomic_long g_frames_live;       /* host tests: frames allocated and not yet freed */
#define COUNT(d) atomic_fetch_add(&g_frames_live, (d))
#else
#define COUNT(d) ((void)0)
#endif

cast_frame *cast_frame_new(size_t n) {
    cast_frame *f = malloc(sizeof *f + n);
    if (!f) return NULL;
    COUNT(1);
    atomic_init(&f->refs, 1);
    f->pts_us = 0;
    f->seq = 0;
    f->key = 0;
    f->w = f->h = 0;
    f->n = n;
    return f;
}

void cast_unref(cast_frame *f) {
    if (!f) return;
    if (atomic_fetch_sub(&f->refs, 1) == 1) {
        COUNT(-1);
        free(f);
    }
}

static void ring_evict_locked(void) {
    cast_frame *f = g_ring[g_head];
    g_ring[g_head] = NULL;
    g_head = (g_head + 1) % RING_FRAMES;
    g_count--;
    g_bytes -= f->n;
    cast_unref(f);
}

static void ring_flush_locked(void) {
    while (g_count) ring_evict_locked();
    g_head = 0;
    g_bytes = 0;
}

static cast_frame *ring_at(int i) { return g_ring[(g_head + i) % RING_FRAMES]; }

static void set_why(cast_viewer *v, const char *why) {
    if (!v->why[0]) snprintf(v->why, sizeof v->why, "%s", why);
}

static void gap_locked(void) {
    g_keymin = g_seq;
    for (cast_viewer *v = g_viewers; v; v = v->next) v->need_key = 1;
}

void cast_gap(void) {
    pthread_mutex_lock(&g_mu);
    if (g_state == SRC_OPENING || g_state == SRC_OPEN) gap_locked();
    pthread_mutex_unlock(&g_mu);
}

void cast_source_died(const char *why) {
    pthread_mutex_lock(&g_mu);
    if (g_state == SRC_OPENING || g_state == SRC_OPEN) {
        g_src_dead = 1;
        snprintf(g_src_why, sizeof g_src_why, "%s", why);
        g_linger_armed = 1;
        g_linger_until = 0;
        pthread_cond_broadcast(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
}

void cast_publish(cast_frame *f) {
    if (!f) return;
    pthread_mutex_lock(&g_mu);
    if (g_state != SRC_OPENING && g_state != SRC_OPEN) {
        pthread_mutex_unlock(&g_mu);
        cast_unref(f);
        return;
    }
    f->seq = ++g_seq;
    if (f->n > RING_BYTES) {
        gap_locked();           /* the stream has a hole: nothing in the ring is evicted for it */
        pthread_mutex_unlock(&g_mu);
        cast_unref(f);
        return;
    }
    while (g_count && (g_count >= RING_FRAMES || g_bytes + f->n > RING_BYTES)) ring_evict_locked();
    if (!g_src_w && f->w > 0) { g_src_w = f->w; g_src_h = f->h; }
    g_ring[(g_head + g_count) % RING_FRAMES] = f;
    g_count++;
    g_bytes += f->n;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

/* ---- the source ------------------------------------------------------------------------- */

/* MemAvailable of /proc/meminfo in MB; TG_TEST_MEMINFO names another file (the host tests). */
static long mem_available_mb(void) {
    const char *path = getenv("TG_TEST_MEMINFO");
    char line[256];
    int fd = open(path && *path ? path : "/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, line, sizeof line - 1);
    close(fd);
    if (n <= 0) return 0;
    line[n] = 0;
    char *p = strstr(line, "MemAvailable:");
    if (!p) p = strstr(line, "MemFree:");
    if (!p) return 0;
    p = strchr(p, ':') + 1;
    return strtol(p, NULL, 10) / 1024;
}

/* *pixfmt: what the source delivers; the analog source's depends on its encoder */
static int source_open(cast_source_t src, int scale, int fps, int codec, uint32_t *pixfmt, char *why, size_t n) {
    atomic_store(&g_source_tried, 1);
    if (src == CAST_LIVEVIEW) {
        *pixfmt = SCREENCAST_PIXFMT_H264;
        return liveview_open(why, n);
    }
    if (src == CAST_DRONE) {
        *pixfmt = SCREENCAST_PIXFMT_NV12;
        return drone_open(scale, fps, why, n);
    }
    const int rc = analog_open(scale, fps, codec, why, n);
    *pixfmt = analog_pixfmt();
    return rc;
}

static void source_close(cast_source_t src) {
    if (src == CAST_DRONE) drone_close();
    else if (src == CAST_ANALOG) analog_close();
    else liveview_close();
}

static const char *source_name(cast_source_t src) {
    if (src == CAST_DRONE) return "drone source";
    if (src == CAST_ANALOG) return "analog source";
    return "liveview";
}

/* g_mu held, state CLOSING or OPENING with a source to drop: closes it with g_mu released */
static void close_from_locked(cast_source_t src) {
    g_state = SRC_CLOSING;
    g_linger_armed = 0;
    pthread_mutex_unlock(&g_mu);
    source_close(src);
    pthread_mutex_lock(&g_mu);
    ring_flush_locked();
    g_src_w = g_src_h = 0;
    g_state = SRC_CLOSED;
    pthread_cond_broadcast(&g_cv);
}

/* One per open source, detached: the source closes linger_ms after the last viewer, at once when it
 * died, and when the bridge stops; the thread ends with it. */
static void *reaper_thread(void *unused) {
    (void)unused;
    pthread_mutex_lock(&g_mu);
    while (!g_shutdown && !(g_nviewers == 0 && g_src_dead) &&
           !(g_nviewers == 0 && g_linger_armed && now_ms() >= g_linger_until))
        wait_slice_locked(50);
    close_from_locked(g_src);
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

static void unlink_viewer_locked(cast_viewer *v) {
    for (cast_viewer **pp = &g_viewers; *pp; pp = &(*pp)->next) {
        if (*pp == v) { *pp = v->next; g_nviewers--; return; }
    }
}

static void arm_linger_locked(void) {
    if (g_nviewers == 0 && g_state == SRC_OPEN) {
        g_linger_armed = 1;
        g_linger_until = g_src_dead ? 0 : now_ms() + TG_CAST_NET_LINGER_MS;
        pthread_cond_broadcast(&g_cv);
    }
}

/* g_mu held, state OPEN or about to be: the viewer's first frame is the next key frame */
static void finish_join_locked(cast_viewer *v) {
    v->w = g_src_w;
    v->h = g_src_h;
    v->fps = g_src_fps;
    v->scale = g_src_scale;
    v->pixfmt = g_src_pixfmt;
    v->need_key = 1;
    if (v->pixfmt == SCREENCAST_PIXFMT_NV12 && g_count) v->cursor = ring_at(g_count - 1)->seq - 1;   /* the newest picture is whole */
    if (g_src == CAST_ANALOG) analog_want_key();   /* an H.264 encoder's next key frame may be a half second away */
    else v->cursor = g_seq;
    v->pending = 0;
}

static int picked_locked(int codec) {
    for (cast_viewer *v = g_viewers; v; v = v->next)
        if (v->src == CAST_ANALOG && v->pick == codec) return 1;
    return 0;
}

/* g_mu held, the analog source open for other viewers: 1 when a viewer that asks for codec (with
 * CAST_CODEC_PICK when picked by hand) at fps restarts it, with the codec and rate to reopen at and the
 * reason its viewers end with. Never flaps:
 * - a codec picked by hand wins, unless another viewer picked the running one first;
 * - a page that did not pick only moves JPEG to H.264, and not where H.264 was asked and failed;
 * - the rate only goes up (a lower one is served from it). */
static int analog_restart_locked(int codec, int fps, int *new_codec, int *new_fps, char *why, size_t n) {
    if (g_state != SRC_OPEN || g_src_dead || g_src != CAST_ANALOG) return 0;
    const int want = CAST_CODEC(codec);
    const int running = g_src_pixfmt == SCREENCAST_PIXFMT_MJPEG ? CAST_CODEC_JPEG : CAST_CODEC_H264;
    *new_codec = running;
    *new_fps = g_src_fps_asked;
    int change = 0;
    if (want && want != running && !picked_locked(running)) {
        int move = (codec & CAST_CODEC_PICK) != 0;
        if (want == CAST_CODEC_H264 && g_src_codec != CAST_CODEC_H264) move = 1;
        if (want == CAST_CODEC_H264 && !analog_h264_usable()) move = 0;
        if (move) {
            *new_codec = want;
            change = 1;
        }
    }
    if (fps > g_src_fps_asked) {
        *new_fps = fps;
        change |= 2;
    }
    if (!change) return 0;
    const char *to = *new_codec == CAST_CODEC_H264 ? " H.264" : " JPEG";
    if (change == 2) to = "";
    char rate[16] = "";
    if (change & 2) snprintf(rate, sizeof rate, "%s%d fps", change & 1 ? " at " : " ", fps);
    snprintf(why, n, "%s%s%s", TG_H264_SWITCH_WHY, to, rate);
    return 1;
}

/* a viewer is placed before its source is open: the caps count it from the start, so two joins at
 * once cannot both pass the cap */
cast_viewer *cast_join_source(const char *kind, const char *addr, cast_source_t src, int codec, int scale, int fps,
                              char *why, size_t n) {
    int net = strcmp(kind, "TCP") == 0 || strcmp(kind, "HTTP") == 0;
    if (src == CAST_ANALOG) {
        if (scale || (fps && fps != TG_JPEG_FPS && fps != TG_JPEG_FPS_HIGH)) {
            snprintf(why, n, "the analog stream has the size the goggles publish and runs at %d or %d fps: scale must be 0",
                     TG_JPEG_FPS, TG_JPEG_FPS_HIGH);
            return NULL;
        }
        if (!fps) fps = TG_JPEG_FPS;
    } else if (src == CAST_LIVEVIEW) {
        if (scale || fps) {
            snprintf(why, n, "the liveview stream has the size and rate the goggles encode it at: scale and fps must be 0");
            return NULL;
        }
    } else if (src != CAST_DRONE) {
        snprintf(why, n, "unsupported request: source %d, scale %d, %d fps", (int)src, scale, fps);
        return NULL;
    } else if (strcmp(kind, "HTTP") == 0) {
        snprintf(why, n, "a browser does not get the drone source: it is raw NV12");
        return NULL;
    }
    long mem_mb = mem_available_mb();
    if (mem_mb && mem_mb < TG_CAST_NET_MEM_FLOOR_MB) {
        snprintf(why, n, "low memory: %ld MB available, a viewer needs %d MB", mem_mb, TG_CAST_NET_MEM_FLOOR_MB);
        return NULL;
    }
    cast_viewer *v = calloc(1, sizeof *v);
    if (!v) {
        snprintf(why, n, "out of memory");
        return NULL;
    }
    snprintf(v->kind, sizeof v->kind, "%s", kind);
    snprintf(v->addr, sizeof v->addr, "%s", addr ? addr : "");
    v->net = net;
    v->src = src;
    if (src == CAST_ANALOG && (codec & CAST_CODEC_PICK)) v->pick = CAST_CODEC(codec);

    const int asked_codec = codec, asked_fps = fps;
    char msg[200] = "";
    int new_codec, new_fps, n_net;
    pthread_mutex_lock(&g_mu);
check_source:
    msg[0] = 0;
    while (g_state == SRC_OPENING || g_state == SRC_CLOSING) wait_slice_locked(50);
    if (g_shutdown) {
        snprintf(msg, sizeof msg, "the bridge is stopping");
        goto refuse;
    }
    n_net = 0;
    for (cast_viewer *o = g_viewers; o; o = o->next) n_net += o->net;
    if (net && n_net >= TG_CAST_NET_VIEWERS_MAX) {
        snprintf(msg, sizeof msg, "%d viewers already watch: the network allows %d", n_net, TG_CAST_NET_VIEWERS_MAX);
        goto refuse;
    }
    if (src == CAST_ANALOG && analog_restart_locked(asked_codec, asked_fps, &new_codec, &new_fps, g_src_why, sizeof g_src_why)) {
        /* its viewers end with the switch's reason and come back for the source this viewer opens */
        codec = new_codec;
        fps = new_fps;
        g_src_dead = 1;
        pthread_cond_broadcast(&g_cv);
        const uint64_t end = now_ms() + SWITCH_WAIT_MS;
        while (g_state != SRC_CLOSED && !g_shutdown && now_ms() < end) wait_slice_locked(20);
        while (g_state == SRC_OPENING || g_state == SRC_CLOSING) wait_slice_locked(50);
        goto check_source;       /* another viewer may have opened the source meanwhile: arbitrate again */
    }
    if (g_state == SRC_OPEN && g_src_dead) {
        snprintf(msg, sizeof msg, "%s", g_src_why);
        goto refuse;
    }
    int n_drone = 0, n_src = 0;
    n_net = 0;
    for (cast_viewer *o = g_viewers; o; o = o->next) {
        n_net += o->net;
        n_drone += o->src == CAST_DRONE;
        n_src += o->src == g_src;
    }
    if (net && n_net >= TG_CAST_NET_VIEWERS_MAX) {
        snprintf(msg, sizeof msg, "%d viewers already watch: the network allows %d", n_net, TG_CAST_NET_VIEWERS_MAX);
        goto refuse;
    }
    if (g_state == SRC_OPEN) {
        if (src != g_src) {
            snprintf(msg, sizeof msg, "the cast runs the %s for %d viewers: ask for that, or stop them",
                     source_name(g_src), n_src);
            goto refuse;
        }
        if (src == CAST_DRONE && ((scale && scale != g_src_scale) || (fps && fps != g_src_fps))) {
            snprintf(msg, sizeof msg, "the drone source runs at %dx%d, %d fps for another viewer: ask for that",
                     g_src_w, g_src_h, g_src_fps);
            goto refuse;
        }
    } else if (src == CAST_DRONE) {
        if (net && scale && scale != 4) {
            snprintf(msg, sizeof msg, "NV12 over the network needs --scale=4");
            goto refuse;
        }
        scale = scale ? scale : net ? 4 : DRONE_DEFAULT_SCALE;
        fps = fps ? fps : DRONE_DEFAULT_FPS;
        static const int ok[] = TG_LIMIT_SCREENCAP_SCALES;
        int valid = 0;
        for (int i = 0; i < TG_LIMIT_SCREENCAP_SCALES_COUNT; i++) valid |= ok[i] == scale;
        if (!valid || fps < 1 || fps > TG_LIMIT_SCREENCAST_FPS_MAX) {
            snprintf(msg, sizeof msg, "unsupported request: scale %d, %d fps", scale, fps);
            goto refuse;
        }
    }
    if (src == CAST_DRONE && n_drone >= TG_CAST_NET_NV12_VIEWERS_MAX) {
        snprintf(msg, sizeof msg, "%d viewers already watch the drone source: at most %d", n_drone, TG_CAST_NET_NV12_VIEWERS_MAX);
        goto refuse;
    }

    v->pending = 1;
    v->next = g_viewers;
    g_viewers = v;
    g_nviewers++;
    g_linger_armed = 0;
    if (g_state == SRC_OPEN) {
        finish_join_locked(v);
        pthread_mutex_unlock(&g_mu);
        return v;
    }

    /* the first viewer opens the source */
    g_state = SRC_OPENING;
    g_src_dead = 0;
    g_src_why[0] = 0;
    g_seq = g_keymin = 0;
    ring_flush_locked();
    g_src = src;
    g_src_codec = CAST_CODEC(codec);
    g_src_fps_asked = fps;
    g_src_scale = src == CAST_DRONE ? scale : 1;
    g_src_fps = src == CAST_DRONE || src == CAST_ANALOG ? fps : TG_LIVEVIEW_FPS_HINT;
    /* the liveview's size is the screen's; the others' comes with their first frame */
    g_src_w = src == CAST_LIVEVIEW ? TG_SCREEN_W : 0;
    g_src_h = src == CAST_LIVEVIEW ? TG_SCREEN_H : 0;
    pthread_mutex_unlock(&g_mu);

    char owhy[200] = "";
    uint32_t pixfmt = 0;
    int rc = source_open(src, g_src_scale, g_src_fps, codec, &pixfmt, owhy, sizeof owhy);

    pthread_mutex_lock(&g_mu);
    g_src_pixfmt = pixfmt;
    if (rc == 0 && src == CAST_ANALOG) g_src_fps = analog_fps();
    if (rc == 0 && src != CAST_LIVEVIEW) {
        uint64_t end = now_ms() + SHAPE_WAIT_MS;
        while (!g_src_w && !g_src_dead && !g_shutdown && now_ms() < end) wait_slice_locked(20);
        if (!g_src_w) snprintf(owhy, sizeof owhy, src == CAST_ANALOG
            ? "analog: no frame from the Analog mod" : "drone: the first frame went away");
    }
    if (rc == 0 && (g_src_dead || g_shutdown || !g_src_w)) {
        if (g_src_dead) snprintf(owhy, sizeof owhy, "%s", g_src_why);
        else if (g_shutdown) snprintf(owhy, sizeof owhy, "the bridge is stopping");
        close_from_locked(src);
        rc = -1;
    } else if (rc == 0) {
        g_state = SRC_OPEN;
        pthread_t reaper;
        if (pthread_create(&reaper, NULL, reaper_thread, NULL) != 0) {
            snprintf(owhy, sizeof owhy, "cannot start the cast's source thread: %s", strerror(errno));
            close_from_locked(src);
            rc = -1;
        } else {
            pthread_detach(reaper);
        }
    } else {
        g_state = SRC_CLOSED;
        ring_flush_locked();
    }
    if (rc < 0) {
        unlink_viewer_locked(v);
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
        snprintf(why, n, "%s", owhy);
        free(v);
        return NULL;
    }
    finish_join_locked(v);
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    return v;

refuse:
    pthread_mutex_unlock(&g_mu);
    snprintf(why, n, "%s", msg);
    free(v);
    return NULL;
}

cast_viewer *cast_join(const char *kind, const char *addr, uint32_t pixfmt, int scale, int fps, char *why, size_t n) {
    if (!pixfmt || pixfmt == SCREENCAST_PIXFMT_H264) return cast_join_source(kind, addr, CAST_LIVEVIEW, 0, scale, fps, why, n);
    if (pixfmt == SCREENCAST_PIXFMT_NV12) return cast_join_source(kind, addr, CAST_DRONE, 0, scale, fps, why, n);
    if (pixfmt == SCREENCAST_PIXFMT_MJPEG) return cast_join_source(kind, addr, CAST_ANALOG, CAST_CODEC_JPEG, scale, fps, why, n);
    snprintf(why, n, "unsupported request: format %u, scale %d, %d fps", pixfmt, scale, fps);
    return NULL;
}

uint32_t cast_pixfmt(const cast_viewer *v) { return v->pixfmt; }

/* ---- the viewers ---------------------------------------------------------------------------- */

int cast_next(cast_viewer *v, cast_frame **out, int ms) {
    *out = NULL;
    uint64_t end = now_ms() + (uint64_t)(ms < 0 ? 0 : ms);
    pthread_mutex_lock(&g_mu);
    for (;;) {
        if (g_shutdown) {
            set_why(v, "the bridge was stopped");
            pthread_mutex_unlock(&g_mu);
            return -1;
        }
        if (g_state != SRC_OPEN || g_src_dead) {
            set_why(v, g_src_dead && g_src_why[0] ? g_src_why : "the source is gone");
            pthread_mutex_unlock(&g_mu);
            return -1;
        }
        int choose = -1;
        if (g_count) {
            uint32_t oldest = ring_at(0)->seq;
            if (v->cursor + 1 < oldest) {
                /* fell out of the ring: what it missed is its own, and it starts over at a key frame */
                v->dropped += oldest - 1 - v->cursor;
                v->cursor = oldest - 1;
                v->need_key = 1;
            }
            int first = -1;
            for (int i = 0; i < g_count; i++) {
                if (ring_at(i)->seq > v->cursor) { first = i; break; }
            }
            if (first >= 0 && v->need_key) {
                int key = -1;
                for (int i = first; i < g_count; i++) {
                    cast_frame *f = ring_at(i);
                    if (f->key && f->seq > g_keymin) { key = i; break; }
                }
                if (key >= 0) {
                    if (v->sent) v->dropped += (unsigned long)(key - first);   /* a new viewer was owed nothing before its first key frame */
                    choose = key;
                }
            } else if (first >= 0) {
                choose = first;
                cast_frame *newest = ring_at(g_count - 1), *cur = ring_at(first);
                if (newest->pts_us > cur->pts_us && newest->pts_us - cur->pts_us > (uint64_t)TG_CAST_NET_VIEWER_LAG_MS * 1000u) {
                    /* more than viewer_lag_ms behind while a newer key frame waits: jump to it */
                    for (int i = g_count - 1; i > first; i--) {
                        if (ring_at(i)->key) {
                            v->dropped += (unsigned long)(i - first);
                            choose = i;
                            break;
                        }
                    }
                }
            }
        }
        if (choose >= 0) {
            cast_frame *f = ring_at(choose);
            atomic_fetch_add(&f->refs, 1);
            v->cursor = f->seq;
            v->need_key = 0;
            v->sent++;
            if (f->key) v->keys++;
            *out = f;
            pthread_mutex_unlock(&g_mu);
            return 1;
        }
        uint64_t t = now_ms();
        if (t >= end) {
            pthread_mutex_unlock(&g_mu);
            return 0;
        }
        wait_slice_locked((int)(end - t > 100 ? 100 : end - t));
    }
}

void cast_restart(cast_viewer *v) {
    pthread_mutex_lock(&g_mu);
    v->need_key = 1;
    if (v->src == CAST_ANALOG) analog_want_key();
    pthread_mutex_unlock(&g_mu);
}

void cast_skip_to_latest(cast_viewer *v) {
    pthread_mutex_lock(&g_mu);
    if (g_count) {
        cast_frame *newest = ring_at(g_count - 1);
        if (newest->seq > v->cursor + 1) {
            v->dropped += (unsigned long)(newest->seq - 1 - v->cursor);
            v->cursor = newest->seq - 1;
            v->need_key = 0;
        }
    }
    pthread_mutex_unlock(&g_mu);
}

void cast_dropped_one(cast_viewer *v) {
    pthread_mutex_lock(&g_mu);
    v->dropped++;
    pthread_mutex_unlock(&g_mu);
}

void cast_counters(cast_viewer *v, lv_counters_t *c) {
    lv_counters_t src;
    memset(&src, 0, sizeof src);
    if (v->src == CAST_DRONE) drone_counters(&src);
    else if (v->src == CAST_ANALOG) analog_counters(&src);
    else liveview_counters(&src);
    pthread_mutex_lock(&g_mu);
    c->callbacks = src.callbacks;
    c->dropped = src.dropped + v->dropped;
    c->queue = (unsigned)g_count;
    c->t = src.t ? src.t : now_us();
    pthread_mutex_unlock(&g_mu);
}

void cast_info(const cast_viewer *v, int *w, int *h, int *fps) {
    if (w) *w = v->w;
    if (h) *h = v->h;
    if (fps) *fps = v->fps;
}

int cast_scale(const cast_viewer *v) { return v->scale; }

int cast_source_tried(void) { return atomic_load(&g_source_tried); }

const char *cast_why(const cast_viewer *v) { return v->why; }

void cast_leave(cast_viewer *v) {
    if (!v) return;
    pthread_mutex_lock(&g_mu);
    unlink_viewer_locked(v);
    arm_linger_locked();
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    free(v);
}

int cast_peers(cast_peer *out, int max) {
    int n = 0;
    pthread_mutex_lock(&g_mu);
    for (cast_viewer *v = g_viewers; v && n < max; v = v->next) {
        if (v->pending) continue;
        memset(&out[n], 0, sizeof out[n]);
        snprintf(out[n].kind, sizeof out[n].kind, "%s", v->kind);
        snprintf(out[n].addr, sizeof out[n].addr, "%s", v->addr);
        out[n].pixfmt = v->pixfmt;
        n++;
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}

void cast_state(cast_state_t *out) {
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_mu);
    for (cast_viewer *v = g_viewers; v; v = v->next) out->viewers += !v->pending;
    if (g_state == SRC_OPEN && !g_src_dead) {
        out->live = 1;
        out->pixfmt = g_src_pixfmt;
        out->src = g_src;
        out->w = g_src_w;
        out->h = g_src_h;
        out->fps = g_src_fps;
    }
    pthread_mutex_unlock(&g_mu);
}

void cast_shutdown(void) {
    pthread_mutex_lock(&g_mu);
    g_shutdown = 1;
    pthread_cond_broadcast(&g_cv);
    while (g_state != SRC_CLOSED) wait_slice_locked(20);
    pthread_mutex_unlock(&g_mu);
}
