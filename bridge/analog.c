// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * analog.c: the clean analog picture of the Analog mod (contract "analog_api", copied from the
 * Analog mod's "cast") as a Screen Cast source. Connects to run/analog/cast.sock, receives the
 * shared-memory ring as one memfd (SCM_RIGHTS), reads the newest completed NV12 frame (skipping
 * stale ones), encodes it as baseline JPEG with adaptive quality toward target_kbps, and publishes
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"
#include "fanout.h"
#include "jpeg.h"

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
    int quality;
    int target_bytes;
} A;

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

static void tune_quality(long n) {
    const int target = A.target_bytes;
    if (n > target * 11 / 10) {
        int step = (int)((n - target) * 8 / (target > 0 ? target : 1));
        if (step < 1) step = 1;
        if (step > 8) step = 8;
        A.quality -= step;
    } else if (n < target * 3 / 4) {
        A.quality += 2;
    }
    if (A.quality < TG_JPEG_QUALITY_MIN) A.quality = TG_JPEG_QUALITY_MIN;
    if (A.quality > TG_JPEG_QUALITY_MAX) A.quality = TG_JPEG_QUALITY_MAX;
}

static void *analog_thread(void *unused) {
    (void)unused;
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
        const uint8_t *nv12 = A.map + off + A.data_off;
        long n = jpeg_encode_nv12(nv12, (int)A.stride, nv12 + (size_t)A.stride * A.height, (int)A.stride,
                                  (int)A.width, (int)A.height, A.quality, A.enc, A.enc_cap);
        if (atomic_load_explicit(&s->seq, memory_order_acquire) != seq) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        if (n <= 0 || (size_t)n > A.enc_cap) {
            A.quality -= 12;
            if (A.quality < TG_JPEG_QUALITY_MIN) A.quality = TG_JPEG_QUALITY_MIN;
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        tune_quality(n);
        cast_frame *f = cast_frame_new((size_t)n);
        if (!f) {
            atomic_fetch_add_explicit(&A.dropped, 1, memory_order_relaxed);
            continue;
        }
        memcpy(f->data, A.enc, (size_t)n);
        f->pts_us = s->pts_us;
        f->key = 1;
        f->w = (int)A.width;
        f->h = (int)A.height;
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
}

int analog_open(int scale, int fps, char *why, size_t n) {
    if (scale || fps) {
        snprintf(why, n, "the analog stream has the size and rate the goggles publish: scale and fps must be 0");
        return -1;
    }
    memset(&A, 0, sizeof A);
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
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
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
    A.slots = hdr->slots;
    A.slot_size = hdr->slot_size;
    A.enc_cap = (size_t)TG_JPEG_MAX_BYTES;
    A.enc = malloc(A.enc_cap);
    if (!A.enc || pipe2(A.wake, O_CLOEXEC | O_NONBLOCK) < 0) {
        snprintf(why, n, "analog: out of memory");
        close_objects();
        return -1;
    }
    A.quality = TG_JPEG_QUALITY_START;
    A.target_bytes = TG_JPEG_TARGET_KBPS * 1000 / 8 / TG_JPEG_FPS;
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
