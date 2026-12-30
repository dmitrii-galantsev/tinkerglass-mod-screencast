// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * h264hw_helper.c: screencast_h264hw, a second H.264 session on the goggles' H.264 core for the
 * bridge's analog source (bridge/hwenc.c). Opens the encoder itself, after exec: the kernel frees
 * the core's reservation when this process closes the encoder's file, also when it dies, so it
 * can never keep DJI's liveview waiting.
 *   screencast_h264hw SOCKET_FD SHARED_FD IN_BYTES OUT_BYTES W H FPS KBPS IDR
 * Requests and replies as hwenc.h; the helper stops the session and ends when the socket closes.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hwenc.h"
#include "venc.h"
#include "../gen/tg_screencast_contract.h"

static venc_hal_t H;

static int load(void) {
    void *hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    void *vc = dlopen("libduml_vcodec.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hal || !vc) { fprintf(stderr, "h264hw: %s\n", dlerror()); return -1; }
#define L(lib, f, n) if (!(*(void **)&H.f = dlsym(lib, n))) { fprintf(stderr, "h264hw: no %s\n", n); return -1; }
    L(hal, initialize, "duss_hal_initialize") L(hal, deinitialize, "duss_hal_deinitialize")
    L(hal, device_open, "duss_hal_device_open") L(hal, device_start, "duss_hal_device_start")
    L(hal, device_stop, "duss_hal_device_stop") L(hal, device_close, "duss_hal_device_close")
    L(hal, device_set_cfg, "duss_hal_device_set_cfg") L(hal, mem_alloc, "duss_hal_mem_alloc")
    L(hal, mem_map, "duss_hal_mem_map") L(hal, mem_sync_ext, "duss_hal_mem_sync_ext")
    L(hal, mem_free, "duss_hal_mem_free")
    L(vc, venc_encfrm, "duss_hal_venc_encfrm") L(vc, venc_get_info, "duss_hal_venc_get_info")
    L(vc, venc_get_ratectrl, "duss_hal_venc_get_ratectrl") L(vc, venc_set_ratectrl, "duss_hal_venc_set_ratectrl")
#undef L
    void *ion_attach = dlsym(hal, "duss_hal_attach_ion_mem"), *ion_detach = dlsym(hal, "duss_hal_detach_ion_mem");
    void *venc_attach = dlsym(vc, "duss_hal_attach_dji_venc"), *venc_detach = dlsym(vc, "duss_hal_detach_dji_venc");
    if (!ion_attach || !venc_attach) return -1;
    H.devs[0] = (venc_dev_desc_t){ "/dev/ion0", ion_attach, ion_detach, NULL };
    static const char *const names[] = { "/dev/venc0", "/dev/venc1", "/dev/venc2", "/dev/venc3" };
    for (int i = 0; i < 4; i++) H.devs[1 + i] = (venc_dev_desc_t){ names[i], venc_attach, venc_detach, NULL };
    return 0;
}

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv) {
    if (argc < 10) return 2;
    const int sock = atoi(argv[1]), shared = atoi(argv[2]);
    const size_t in_bytes = strtoul(argv[3], NULL, 10), out_bytes = strtoul(argv[4], NULL, 10);
    const int w = atoi(argv[5]), h = atoi(argv[6]), fps = atoi(argv[7]), kbps = atoi(argv[8]), idr = atoi(argv[9]);
    (void)setpriority(PRIO_PROCESS, 0, 10);
    /* SIGTERM ends the loop, and the session stops cleanly; SIGKILL still frees the core (the kernel) */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    uint8_t *map = mmap(NULL, in_bytes + out_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
    if (map == MAP_FAILED || load() < 0) return 1;
    char why[160];
    venc_t *v = venc_open(&H, w, h, fps, kbps, idr, why, sizeof why);
    if (!v) {
        fprintf(stderr, "h264hw: %s\n", why);
        return 1;
    }
    hwenc_reply_t ready = { 0, 0 };
    int rc = 0;
    if (send(sock, &ready, sizeof ready, MSG_NOSIGNAL) != sizeof ready) g_stop = 1;
    while (!g_stop) {
        hwenc_req_t q;
        const ssize_t n = recv(sock, &q, sizeof q, 0);
        if (n == 0) break;
        if (n < 0 && errno == EINTR) continue;
        if (n != sizeof q) break;
        hwenc_reply_t a = { -1, 0 };
        if ((int)q.w == w && (int)q.h == h && (size_t)w * h * 3 / 2 <= in_bytes) {
            int key = 0;
            const long size = venc_encode(v, map, q.pts_us, (q.flags & HWENC_FORCE_KEY) != 0, (int)q.kbps, map + in_bytes,
                                          out_bytes, &key, TG_H264_TIMEOUT_MS);
            a.size = (int32_t)size;
            a.flags = key ? HWENC_KEY : 0;
            if (size < 0) rc = 1;
        }
        if (send(sock, &a, sizeof a, MSG_NOSIGNAL) != sizeof a) break;
        if (rc) break;          /* the encoder stopped answering: stop it, and the bridge ends the source */
    }
    venc_close(v);
    return rc;
}
