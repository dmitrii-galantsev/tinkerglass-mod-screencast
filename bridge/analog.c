// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * analog.c: the clean analog picture of the Analog mod (contract "analog_api", copied from the
 * Analog mod's "cast") as a Screen Cast source. Connects to run/analog/cast.sock, receives the
 * shared-memory ring as one memfd (SCM_RIGHTS), reads the newest completed NV12 frame (skipping
 * stale ones), encodes it as baseline JPEG under rate.c's quality, size and bitrate, and publishes
 * it into the fan-out ring. No frame queues toward a viewer: each JPEG is independent and the ring
 * keeps the newest frames.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"
#include "fanout.h"
#include "encoder.h"
#include "jpeg.h"
#include "hwenc.h"
#include "rate.h"

typedef struct {
    uint32_t magic, version, slots, width, height, stride, slot_size, fps;
    _Atomic uint32_t latest_seq;
    uint32_t pad[6];
} cast_hdr_t;

typedef struct {
    _Atomic uint32_t seq;
    uint32_t pad;
    uint64_t pts_us;
} cast_slot_t;

static struct {
    pthread_t thread;
    int started;
    int sock;
    int wake[2];
    int fd;
    uint8_t *map;
    size_t map_size, slot_size, data_off, base_off;
    uint32_t width, height, stride, slots;
    _Atomic int stop;
    atomic_ulong callbacks, dropped;
    uint8_t *enc;
    size_t enc_cap;
    uint8_t *small;         /* a half-size NV12 frame */
    rate_t rate;
    const cast_encoder_t *encoder;
    atomic_int want_key;        /* a viewer waits for a key frame (H.264) */
    int fps;                    /* frames a second taken from Analog's ring: every field at 60, every second at 30 */
    uint64_t paced_us;          /* pts of the last frame taken */
    uint64_t key_forced_us;
} A;

static long jpeg_frame(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, const rate_t *r,
                       int want_key, uint8_t *out, size_t cap, int *key) {
    (void)want_key;
    *key = 1;
    return jpeg_encode_nv12(y, stride, uv, stride, w, h, r->quality, out, cap);
}

const cast_encoder_t cast_jpeg_encoder = { SCREENCAST_PIXFMT_MJPEG, 1, jpeg_frame };

/* A key frame for a viewer that joined or lost a frame, at most one per force_key_min_ms: a viewer
 * waits that long at most beyond the encoder's own key frames, and several joining at once share one. */
static int take_want_key(int independent) {
    if (independent || !atomic_load_explicit(&A.want_key, memory_order_relaxed)) return 0;
    const uint64_t now = now_us();
    if (now < A.key_forced_us + (uint64_t)TG_H264_FORCE_KEY_MIN_MS * 1000u) return 0;
    atomic_store_explicit(&A.want_key, 0, memory_order_relaxed);
    A.key_forced_us = now;
    return 1;
}

void analog_want_key(void) {
    atomic_store_explicit(&A.want_key, 1, memory_order_relaxed);
}

static size_t align_up(size_t n, size_t a) { return (n + a - 1) & ~(a - 1); }

static int socket_path(char *out, size_t n) {
    const char *root = getenv("TG_RUN_ROOT");
    if (!root || !*root) root = TG_PATH_RUN;
    int k = snprintf(out, n, "%s/%s/%s", root, TG_ANALOG_API_RUN_DIR, TG_ANALOG_API_SOCKET);
    return k > 0 && (size_t)k < n ? 0 : -1;
}

static void wake_thread(void) {
    char c = 1;
    if (A.wake[1] >= 0) (void)!write(A.wake[1], &c, 1);
}

/* w x h NV12 to w/2 x h/2 (both even), each output pixel the mean of 2x2. */
static void halve(const uint8_t *src, int stride, int w, int h, uint8_t *dst) {
    const int hw = w / 2, hh = h / 2;
    for (int y = 0; y < hh; y++) {
        const uint8_t *a = src + (size_t)(2 * y) * stride, *b = a + stride;
        uint8_t *d = dst + (size_t)y * hw;
        for (int x = 0; x < hw; x++) d[x] = (uint8_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
    }
    const uint8_t *uv = src + (size_t)stride * h;
    uint8_t *duv = dst + (size_t)hw * hh;
    for (int y = 0; y < hh / 2; y++) {
        const uint8_t *a = uv + (size_t)(2 * y) * stride, *b = a + stride;
        uint8_t *d = duv + (size_t)y * hw;
        for (int x = 0; x < hw / 2; x++) {
            d[2 * x] = (uint8_t)((a[4 * x] + a[4 * x + 2] + b[4 * x] + b[4 * x + 2] + 2) >> 2);
            d[2 * x + 1] = (uint8_t)((a[4 * x + 1] + a[4 * x + 3] + b[4 * x + 1] + b[4 * x + 3] + 2) >> 2);
        }
    }
}

static void *analog_thread(void *unused) {
    (void)unused;
    /* the encoder must yield to the Analog decoder and to DJI's UI on the same cores */
    (void)setpriority(PRIO_PROCESS, (id_t)gettid(), 10);
    uint32_t last = 0;
    for (;;) {
        if (atomic_load_explicit(&A.stop, memory_order_acquire)) break;
        struct pollfd pf[2] = {
            { .fd = A.wake[0], .events = POLLIN },
            { .fd = A.sock, .events = POLLIN | POLLHUP | POLLERR },
        };
        int r = poll(pf, 2, 8);
        if (r < 0 && errno != EINTR) break;
        if (pf[0].revents) break;
        if (pf[1].revents) {
            char b[8];
            ssize_t got = recv(A.sock, b, sizeof b, MSG_DONTWAIT);
            if (got <= 0 && !(got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                cast_source_died("analog: the Analog picture stopped");
                break;
            }
        }
        const cast_hdr_t *hdr = (const cast_hdr_t *)A.map;
        uint32_t seq = atomic_load_explicit(&hdr->latest_seq, memory_order_acquire);
        if (!seq || seq == last) continue;
        if (seq > last + 1 && last) atomic_fetch_add_explicit(&A.dropped, (unsigned long)(seq - last - 1), memory_order_relaxed);
        last = seq;
        const size_t off = A.base_off + (size_t)((seq - 1) % A.slots) * A.slot_size;
        const cast_slot_t *s = (const cast_slot_t *)(A.map + off);
        if (atomic_load_explicit(&s->seq, memory_order_acquire) != seq) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        /* pts_us is plain shared memory: read it between seq checks and keep that validated copy. An
         * acquire load does not hold back the reads before it; the fence does, so on ARM64 a read the
         * writer overlapped is caught by the next check (Analog's Audience ring reads the same way). */
        const uint64_t pts_us = s->pts_us;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&s->seq, memory_order_relaxed) != seq) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        if (!pace_take(&A.paced_us, pts_us, A.fps)) continue;
        const int independent = A.encoder->independent;
        if (!independent) rate_link(&A.rate, now_us());
        if (independent && !rate_admit(&A.rate, now_us())) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        const uint8_t *nv12 = A.map + off + A.data_off;
        int w = (int)A.width, h = (int)A.height, stride = (int)A.stride;
        if (independent && A.rate.half) {
            halve(nv12, stride, w, h, A.small);
            nv12 = A.small;
            w /= 2;
            h /= 2;
            stride = w;
        }
        int key = 0;
        long n = A.encoder->encode(nv12, nv12 + (size_t)stride * h, stride, w, h, &A.rate, take_want_key(independent),
                                   A.enc, A.enc_cap, &key);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&s->seq, memory_order_relaxed) != seq) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        if (!independent && (n <= 0 || (size_t)n >= A.enc_cap)) {
            cast_gap();                         /* the frames after it need it: resume at a key frame */
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        if (n <= 0) n = (long)A.enc_cap;       /* charged as the largest frame, so quality falls */
        if (independent) rate_spent(&A.rate, n);
        if ((size_t)n >= A.enc_cap) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        cast_frame *f = cast_frame_new((size_t)n);
        if (!f) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        memcpy(f->data, A.enc, (size_t)n);
        f->pts_us = pts_us;
        f->key = key;
        f->w = w;
        f->h = h;
        cast_publish(f);
        atomic_fetch_add_explicit(&A.callbacks, 1, memory_order_relaxed);
    }
    return NULL;
}

static void close_objects(void) {
    if (A.map && A.map != MAP_FAILED) munmap(A.map, A.map_size);
    A.map = NULL;
    if (A.fd >= 0) close(A.fd);
    A.fd = -1;
    if (A.sock >= 0) close(A.sock);
    A.sock = -1;
    if (A.wake[0] >= 0) close(A.wake[0]);
    if (A.wake[1] >= 0) close(A.wake[1]);
    A.wake[0] = A.wake[1] = -1;
    free(A.enc);
    A.enc = NULL;
    free(A.small);
    A.small = NULL;
    hwenc_stop();
}

/* Without a signal the Analog mod publishes a frame a second at most, or none: a black first frame gives the viewer
 * the picture's shape at once. */
static int publish_black(void) {
    const size_t luma = (size_t)A.stride * A.height;
    uint8_t *nv12 = malloc(luma * 3 / 2);
    if (!nv12) return -1;
    memset(nv12, 16, luma);
    memset(nv12 + luma, 128, luma / 2);
    int key = 0;
    long len = A.encoder->encode(nv12, nv12 + luma, (int)A.stride, (int)A.width, (int)A.height, &A.rate, 1, A.enc,
                                 A.enc_cap, &key);
    free(nv12);
    if (len <= 0) return -1;
    cast_frame *f = cast_frame_new((size_t)len);
    if (!f) return -1;
    memcpy(f->data, A.enc, (size_t)len);
    f->pts_us = now_us();
    f->key = key;
    f->w = (int)A.width;
    f->h = (int)A.height;
    cast_publish(f);
    return 0;
}

int analog_open(int scale, int fps, int codec, char *why, size_t n) {
    (void)scale;
    memset(&A, 0, sizeof A);
    A.fps = fps > 0 ? fps : TG_JPEG_FPS;
    A.sock = A.fd = A.wake[0] = A.wake[1] = -1;
    char path[300];
    if (socket_path(path, sizeof path) < 0) {
        snprintf(why, n, "analog: the cast socket path is too long");
        return -1;
    }
    A.sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (A.sock < 0) {
        snprintf(why, n, "analog: socket: %s", strerror(errno));
        return -1;
    }
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    (void)setsockopt(A.sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof addr.sun_path) {
        snprintf(why, n, "analog: the cast socket path is too long");
        close_objects();
        return -1;
    }
    memcpy(addr.sun_path, path, strlen(path) + 1);
    if (connect(A.sock, (struct sockaddr *)&addr, sizeof addr) < 0) {
        snprintf(why, n, "no analog picture (the Analog mod is not viewing)");
        close_objects();
        return -1;
    }
    char dummy = 0;
    struct iovec iov = { &dummy, 1 };
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } cb;
    memset(&cb, 0, sizeof cb);
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = cb.buf;
    m.msg_controllen = sizeof cb.buf;
    if (recvmsg(A.sock, &m, 0) != 1) {
        snprintf(why, n, "analog: no frame ring from the Analog mod");
        close_objects();
        return -1;
    }
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len >= CMSG_LEN(sizeof(int)))
            memcpy(&A.fd, CMSG_DATA(c), sizeof(int));
    if (A.fd < 0) {
        snprintf(why, n, "analog: no frame ring from the Analog mod");
        close_objects();
        return -1;
    }
    struct stat st;
    if (fstat(A.fd, &st) < 0 || (size_t)st.st_size < sizeof(cast_hdr_t)) {
        snprintf(why, n, "analog: the frame ring is not a shared memory file");
        close_objects();
        return -1;
    }
    A.map_size = (size_t)st.st_size;
    A.map = mmap(NULL, A.map_size, PROT_READ, MAP_SHARED, A.fd, 0);
    if (A.map == MAP_FAILED) {
        A.map = NULL;
        snprintf(why, n, "analog: cannot map the frame ring: %s", strerror(errno));
        close_objects();
        return -1;
    }
    const cast_hdr_t *hdr = (const cast_hdr_t *)A.map;
    A.base_off = align_up(sizeof(cast_hdr_t), 64);
    A.data_off = align_up(sizeof(cast_slot_t), 64);
    if (hdr->magic != (uint32_t)TG_ANALOG_API_MAGIC || hdr->version != (uint32_t)TG_ANALOG_API_VERSION ||
        hdr->slots < 2 || hdr->slots > 8 || hdr->width < 16 || hdr->height < 16 ||
        hdr->width > (uint32_t)TG_ANALOG_API_MAX_DIM * 3 || hdr->height > (uint32_t)TG_ANALOG_API_MAX_DIM ||
        (hdr->width & 1) || (hdr->height & 1) || hdr->stride != hdr->width ||
        hdr->slot_size < A.data_off + (size_t)hdr->width * hdr->height * 3 / 2 ||
        A.base_off + (size_t)hdr->slots * hdr->slot_size > A.map_size) {
        snprintf(why, n, "analog: the frame ring header does not fit (magic %08x, %ux%u)", hdr->magic, hdr->width, hdr->height);
        close_objects();
        return -1;
    }
    A.width = hdr->width;
    A.height = hdr->height;
    A.stride = hdr->stride;
    /* an Analog that publishes fewer frames than asked for (every second field) sets the rate */
    if (hdr->fps && (int)hdr->fps < A.fps) A.fps = (int)hdr->fps;
    /* the rate to publish at: one byte, 30 or 60 (an Analog before 60 fps ignores it) */
    const char rate = (char)A.fps;
    (void)!send(A.sock, &rate, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    A.slots = hdr->slots;
    A.slot_size = hdr->slot_size;
    A.enc_cap = (size_t)TG_JPEG_MAX_BYTES;
    A.enc = malloc(A.enc_cap);
    A.small = malloc((size_t)A.width * A.height * 3 / 8);
    if (!A.enc || !A.small || pipe2(A.wake, O_CLOEXEC | O_NONBLOCK) < 0) {
        snprintf(why, n, "analog: out of memory");
        close_objects();
        return -1;
    }
    rate_init(&A.rate, now_us(), A.fps);
    A.encoder = analog_test_encoder ? analog_test_encoder((int)A.width, (int)A.height) : NULL;
    if (!A.encoder && CAST_CODEC(codec) == CAST_CODEC_H264)
        A.encoder = hwenc_start(HWENC_H264, (int)A.width, (int)A.height, A.fps, A.rate.kbps);
    if (!A.encoder) A.encoder = hwenc_start(HWENC_JPEG, (int)A.width, (int)A.height, A.fps, A.rate.kbps);
    if (!A.encoder) A.encoder = &cast_jpeg_encoder;
    if (publish_black() < 0) {
        snprintf(why, n, "analog: out of memory");
        close_objects();
        return -1;
    }
    atomic_store(&A.callbacks, 0);
    atomic_store(&A.dropped, 0);
    atomic_store(&A.stop, 0);
    if (pthread_create(&A.thread, NULL, analog_thread, NULL) != 0) {
        snprintf(why, n, "analog: cannot start its thread: %s", strerror(errno));
        close_objects();
        return -1;
    }
    A.started = 1;
    return 0;
}

int analog_fps(void) {
    return A.fps;
}

int analog_h264_usable(void) {
    return hwenc_usable(HWENC_H264);
}

uint32_t analog_pixfmt(void) {
    return A.encoder ? A.encoder->pixfmt : SCREENCAST_PIXFMT_MJPEG;
}

void analog_counters(lv_counters_t *c) {
    c->callbacks = atomic_load_explicit(&A.callbacks, memory_order_relaxed);
    c->dropped = atomic_load_explicit(&A.dropped, memory_order_relaxed);
    c->queue = 0;
    c->t = now_us();
}

void analog_close(void) {
    if (!A.started) return;
    atomic_store(&A.stop, 1);
    wake_thread();
    pthread_join(A.thread, NULL);
    A.started = 0;
    close_objects();
}
