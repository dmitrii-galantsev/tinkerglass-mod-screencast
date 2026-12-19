// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * hwjpeg.c: the analog source's frames through the goggles' hardware JPEG encoder, which runs in the
 * screencast_jpeghw helper (hwjpeg_helper.c) beside the bridge's binary. Frames travel through one
 * shared memory file; a request and a reply on a socket pair. A helper that is missing, does not
 * start, answers late or not at all is stopped, and from then on this source encodes on the CPU.
 */
#define _GNU_SOURCE
#include "hwjpeg.h"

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
#include <unistd.h>

#include "bridge.h"
#include "jpeg.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001u
#endif

enum { HELPER_SOCK = 3, HELPER_SHM = 4 };

static struct {
    pid_t pid;
    int sock, shm;
    uint8_t *map;
    size_t in_bytes, out_bytes;
    int failed;
} W = { .pid = -1, .sock = -1, .shm = -1 };

static void helper_stop(void) {
    if (W.sock >= 0) close(W.sock);
    W.sock = -1;
    if (W.pid > 0) {
        /* it ends when its socket closes; a stuck one is killed */
        for (int i = 0; i < 30 && waitpid(W.pid, NULL, WNOHANG) == 0; i++) usleep(10000);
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

static int reply(hwjpeg_reply_t *a, int ms) {
    struct pollfd pf = { W.sock, POLLIN, 0 };
    if (poll(&pf, 1, ms) <= 0) return -1;
    return recv(W.sock, a, sizeof *a, 0) == sizeof *a ? 0 : -1;
}

/* JPEG quality (rate.c's scale) to the encoder's quantizer: matched by file size on analog
 * pictures (quality 12, 20, 30 about quantizer 40, 34, 30) */
static int32_t quantizer(int quality) {
    int32_t qp = 42 - quality * 2 / 5;
    if (qp < 0) qp = 0;
    if (qp > 51) qp = 51;
    return qp;
}

static void give_up(const char *why) {
    fprintf(stderr, "[screencast] hardware JPEG: %s; encoding on the CPU\n", why);
    W.failed = 1;
    helper_stop();
}

static long hw_frame(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, const rate_t *r,
                     uint8_t *out, size_t cap, int *key) {
    *key = 1;
    const size_t luma = (size_t)w * h;
    if (W.sock < 0 || (w & 63) || luma * 3 / 2 > W.in_bytes)
        return jpeg_encode_nv12(y, stride, uv, stride, w, h, r->quality, out, cap);
    for (int row = 0; row < h; row++) memcpy(W.map + (size_t)row * w, y + (size_t)row * stride, (size_t)w);
    for (int row = 0; row < h / 2; row++) memcpy(W.map + luma + (size_t)row * w, uv + (size_t)row * stride, (size_t)w);
    hwjpeg_req_t q = { (uint32_t)w, (uint32_t)h, quantizer(r->quality), 0 };
    hwjpeg_reply_t a;
    if (send(W.sock, &q, sizeof q, MSG_NOSIGNAL) != sizeof q || reply(&a, TG_JPEG_HARDWARE_TIMEOUT_MS) < 0) {
        give_up("the helper did not answer");
        return jpeg_encode_nv12(y, stride, uv, stride, w, h, r->quality, out, cap);
    }
    if (a.size <= 0 || (size_t)a.size > W.out_bytes) return -1;
    if ((size_t)a.size > cap) return -1;
    memcpy(out, W.map + W.in_bytes, (size_t)a.size);
    return a.size;
}

static const cast_encoder_t hw_encoder = { SCREENCAST_PIXFMT_MJPEG, 1, hw_frame };

const cast_encoder_t *hwjpeg_start(int max_w, int max_h) {
    if (!TG_JPEG_HARDWARE || W.failed) return NULL;
    const char *off = getenv("TG_SCREENCAST_HWJPEG");
    if (off && !strcmp(off, "0")) return NULL;
    char exe[256];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return NULL;
    exe[n] = 0;
    char helper[300];
    snprintf(helper, sizeof helper, "%s/%s", dirname(exe), TG_JPEG_HARDWARE_HELPER);
    if (access(helper, X_OK) != 0) return NULL;

    W.in_bytes = ((size_t)max_w * max_h * 3 / 2 + 4095) & ~(size_t)4095;
    W.out_bytes = TG_JPEG_MAX_BYTES;
    W.shm = (int)syscall(SYS_memfd_create, "tg-screencast-jpeghw", MFD_CLOEXEC);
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
    char a1[16], a2[16], a3[24], a4[24];
    snprintf(a1, sizeof a1, "%d", HELPER_SOCK);
    snprintf(a2, sizeof a2, "%d", HELPER_SHM);
    snprintf(a3, sizeof a3, "%zu", W.in_bytes);
    snprintf(a4, sizeof a4, "%zu", W.out_bytes);
    W.pid = fork();
    if (W.pid == 0) {
        /* only its socket and the memory cross exec: no listener of the bridge may outlive it in a helper */
        if (dup2(sv[1], HELPER_SOCK) < 0 || dup2(W.shm, HELPER_SHM) < 0) _exit(127);
        for (int fd = 3; fd < 1024; fd++)
            if (fd != HELPER_SOCK && fd != HELPER_SHM) close(fd);
        execl(helper, helper, a1, a2, a3, a4, (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    W.sock = sv[0];
    hwjpeg_reply_t ready;
    if (W.pid < 0 || reply(&ready, TG_JPEG_HARDWARE_START_MS) < 0 || ready.size != 0) {
        give_up("the helper did not start");
        return NULL;
    }
    fprintf(stderr, "[screencast] hardware JPEG encoder ready\n");
    return &hw_encoder;
}

void hwjpeg_stop(void) {
    helper_stop();
}
