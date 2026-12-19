// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * hwenc.c: the analog source's frames through one of the goggles' hardware encoders, each run by a
 * helper beside the bridge's binary: screencast_jpeghw (the JPEG core, hwjpeg_helper.c) or
 * screencast_h264hw (a second session on the H.264 core, h264hw_helper.c). DJI's HAL never loads
 * into the bridge, and the H.264 core's reservation belongs to the helper's process, so a helper
 * that crashes or is killed frees it. Frames travel through one shared memory file; a request and
 * a reply on a socket pair. A helper that is missing, does not start, answers late or not at all
 * is stopped: JPEG goes on on the CPU; an H.264 source ends, and the next one is JPEG.
 */
#define _GNU_SOURCE
#include "hwenc.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"
#include "fanout.h"
#include "jpeg.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001u
#endif

enum { HELPER_SOCK = 3, HELPER_SHM = 4 };

static struct {
    int kind;
    pid_t pid;
    int sock, shm;
    uint8_t *map;
    size_t in_bytes, out_bytes;
    int failed[2];              /* by kind: helpers that failed in this bridge run */
} W = { .pid = -1, .sock = -1, .shm = -1 };

/* the helper of kind beside the bridge's binary: 0 when it is there to run */
static int helper_path(int kind, char *out, size_t n) {
    char exe[256];
    const ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (k <= 0) return -1;
    exe[k] = 0;
    snprintf(out, n, "%s/%s", dirname(exe), kind == HWENC_H264 ? TG_H264_HELPER : TG_JPEG_HARDWARE_HELPER);
    return access(out, X_OK) == 0 ? 0 : -1;
}

static void helper_stop(void) {
    if (W.sock >= 0) close(W.sock);
    W.sock = -1;
    if (W.pid > 0) {
        /* it ends when its socket closes (an H.264 helper first lets the encoder drain); a stuck one is killed */
        for (int i = 0; i < 150 && waitpid(W.pid, NULL, WNOHANG) == 0; i++) usleep(10000);
        if (waitpid(W.pid, NULL, WNOHANG) == 0) {
            kill(W.pid, SIGKILL);
            waitpid(W.pid, NULL, 0);
        }
    }
    W.pid = -1;
    if (W.map) munmap(W.map, W.in_bytes + W.out_bytes);
    W.map = NULL;
    if (W.shm >= 0) close(W.shm);
    W.shm = -1;
}

static int reply(hwenc_reply_t *a, int ms) {
    struct pollfd pf = { W.sock, POLLIN, 0 };
    if (poll(&pf, 1, ms) <= 0) return -1;
    return recv(W.sock, a, sizeof *a, 0) == sizeof *a ? 0 : -1;
}

/* JPEG quality (rate.c's scale) to the JPEG core's quantizer: matched by file size on analog
 * pictures (quality 12, 20, 30 about quantizer 40, 34, 30) */
static int32_t quantizer(int quality) {
    int32_t qp = 42 - quality * 2 / 5;
    if (qp < 0) qp = 0;
    if (qp > 51) qp = 51;
    return qp;
}

static void give_up(const char *why) {
    fprintf(stderr, "[screencast] hardware %s: %s\n", W.kind == HWENC_H264 ? "H.264" : "JPEG", why);
    W.failed[W.kind]++;
    helper_stop();
}

/* The frame to the helper and its answer back: the size, or -1 */
static long ask(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, hwenc_req_t *q, uint8_t *out,
                size_t cap, int *key, int timeout_ms) {
    const size_t luma = (size_t)w * h;
    for (int row = 0; row < h; row++) memcpy(W.map + (size_t)row * w, y + (size_t)row * stride, (size_t)w);
    for (int row = 0; row < h / 2; row++) memcpy(W.map + luma + (size_t)row * w, uv + (size_t)row * stride, (size_t)w);
    hwenc_reply_t a;
    if (send(W.sock, q, sizeof *q, MSG_NOSIGNAL) != sizeof *q || reply(&a, timeout_ms) < 0) return -2;
    if (a.size <= 0 || (size_t)a.size > W.out_bytes || (size_t)a.size > cap) return -1;
    memcpy(out, W.map + W.in_bytes, (size_t)a.size);
    *key = (a.flags & HWENC_KEY) != 0;
    return a.size;
}

static long jpeg_frame(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, const rate_t *r,
                       int want_key, uint8_t *out, size_t cap, int *key) {
    (void)want_key;
    *key = 1;
    if (W.sock < 0 || (w & 63) || (size_t)w * h * 3 / 2 > W.in_bytes)
        return jpeg_encode_nv12(y, stride, uv, stride, w, h, r->quality, out, cap);
    hwenc_req_t q = { (uint32_t)w, (uint32_t)h, quantizer(r->quality), 0, 0, 0, 0 };
    const long n = ask(y, uv, stride, w, h, &q, out, cap, key, TG_JPEG_HARDWARE_TIMEOUT_MS);
    if (n != -2) return n;
    give_up("the helper did not answer; encoding on the CPU");
    *key = 1;
    return jpeg_encode_nv12(y, stride, uv, stride, w, h, r->quality, out, cap);
}

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static long h264_frame(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, const rate_t *r,
                       int want_key, uint8_t *out, size_t cap, int *key) {
    *key = 0;
    if (W.sock < 0) return -1;
    hwenc_req_t q = { (uint32_t)w, (uint32_t)h, 0, (uint32_t)r->kbps, want_key ? HWENC_FORCE_KEY : 0, 0, mono_us() };
    const long n = ask(y, uv, stride, w, h, &q, out, cap, key, TG_H264_TIMEOUT_MS);
    if (n != -2) return n;
    give_up("the helper did not answer");
    cast_source_died("analog: the H.264 encoder stopped");
    return -1;
}

static const cast_encoder_t hw_jpeg = { SCREENCAST_PIXFMT_MJPEG, 1, jpeg_frame };
static const cast_encoder_t hw_h264 = { SCREENCAST_PIXFMT_H264, 0, h264_frame };

const cast_encoder_t *hwenc_start(int kind, int max_w, int max_h, int fps, int kbps) {
    if (kind == HWENC_JPEG && !TG_JPEG_HARDWARE) return NULL;
    if (kind == HWENC_H264 && !TG_H264_HARDWARE) return NULL;
    /* a JPEG helper that failed once is not tried again; an H.264 one that crashed gets the next source */
    const int tries = kind == HWENC_H264 ? TG_H264_TRIES : 1;
    if (W.failed[kind] >= tries || W.sock >= 0) return NULL;
    const char *off = getenv(kind == HWENC_H264 ? "TG_SCREENCAST_HWH264" : "TG_SCREENCAST_HWJPEG");
    if (off && !strcmp(off, "0")) return NULL;
    char helper[300];
    if (helper_path(kind, helper, sizeof helper) < 0) return NULL;

    W.kind = kind;
    W.in_bytes = ((size_t)max_w * max_h * 3 / 2 + 4095) & ~(size_t)4095;
    W.out_bytes = TG_JPEG_MAX_BYTES;
    W.shm = (int)syscall(SYS_memfd_create, "tg-screencast-hwenc", MFD_CLOEXEC);
    int sv[2];
    if (W.shm < 0 || ftruncate(W.shm, (off_t)(W.in_bytes + W.out_bytes)) < 0 ||
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) {
        helper_stop();
        return NULL;
    }
    W.map = mmap(NULL, W.in_bytes + W.out_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, W.shm, 0);
    if (W.map == MAP_FAILED) {
        W.map = NULL;
        close(sv[0]);
        close(sv[1]);
        helper_stop();
        return NULL;
    }
    char a[9][24];
    snprintf(a[0], sizeof a[0], "%d", HELPER_SOCK);
    snprintf(a[1], sizeof a[1], "%d", HELPER_SHM);
    snprintf(a[2], sizeof a[2], "%zu", W.in_bytes);
    snprintf(a[3], sizeof a[3], "%zu", W.out_bytes);
    snprintf(a[4], sizeof a[4], "%d", max_w);
    snprintf(a[5], sizeof a[5], "%d", max_h);
    snprintf(a[6], sizeof a[6], "%d", fps);
    snprintf(a[7], sizeof a[7], "%d", kbps);
    snprintf(a[8], sizeof a[8], "%d", fps * TG_H264_KEY_MS / 1000);
    W.pid = fork();
    if (W.pid == 0) {
        /* only its socket and the memory cross exec: no listener of the bridge may outlive it in a helper */
        if (dup2(sv[1], HELPER_SOCK) < 0 || dup2(W.shm, HELPER_SHM) < 0) _exit(127);
        for (int fd = 3; fd < 1024; fd++)
            if (fd != HELPER_SOCK && fd != HELPER_SHM) close(fd);
        execl(helper, helper, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    W.sock = sv[0];
    hwenc_reply_t ready;
    const int start_ms = kind == HWENC_H264 ? TG_H264_START_MS : TG_JPEG_HARDWARE_START_MS;
    if (W.pid < 0 || reply(&ready, start_ms) < 0 || ready.size != 0) {
        give_up("the helper did not start");
        return NULL;
    }
    fprintf(stderr, "[screencast] hardware %s encoder ready\n", kind == HWENC_H264 ? "H.264" : "JPEG");
    return kind == HWENC_H264 ? &hw_h264 : &hw_jpeg;
}

int hwenc_usable(int kind) {
    const char *off = getenv(kind == HWENC_H264 ? "TG_SCREENCAST_HWH264" : "TG_SCREENCAST_HWJPEG");
    if (off && !strcmp(off, "0")) return 0;
    char helper[300];
    if (helper_path(kind, helper, sizeof helper) < 0) return 0;
    if (kind == HWENC_H264) return TG_H264_HARDWARE && W.failed[kind] < TG_H264_TRIES;
    return TG_JPEG_HARDWARE && W.failed[kind] < 1;
}

void hwenc_stop(void) {
    helper_stop();
}
