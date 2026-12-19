// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * hwjpeg_helper.c: screencast_jpeghw, the goggles' hardware JPEG encoder (VC8000EJ, through DJI's
 * lib_vc_encoder.so) for the bridge's analog source (bridge/hwenc.c). A process of its own so that
 * DJI's HAL and encoder library never load into the bridge, and a hang or crash in them costs only
 * this process: the bridge then encodes on the CPU.
 *   screencast_jpeghw SOCKET_FD SHARED_FD IN_BYTES OUT_BYTES
 * The bridge writes an NV12 frame at the start of the shared memory and sends a request; the JPEG
 * comes back after IN_BYTES of it. The helper ends when the socket closes.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hwenc.h"

typedef struct { const char *name; void *attach, *detach, *rsv; } hal_dev_t;
static struct {
    int (*initialize)(hal_dev_t *);
    int (*device_open)(const char *, void *, void **);
    int (*device_start)(void *, void *);
    int (*mem_alloc)(void *, void **, uint32_t, uint32_t, uint32_t, uint32_t);
    int (*mem_map)(void *, void **);
    int (*mem_sync)(void *, uint32_t);
    int (*mem_phys)(void *, uint64_t *);
    int (*mem_free)(void *);
} H;

/* VeriSilicon's JpegEncCfg (VC8000E SDK jpegencapi.h, API 1.1); DJI's build reads past its end (a
 * perf-trace instance at 0x108), which stays zero. */
typedef struct {
    uint32_t inputWidth, inputHeight, xOffset, yOffset, codingWidth, codingHeight, restartInterval, qLevel;
    const uint8_t *qTableLuma, *qTableChroma;
    uint32_t frameType;
    struct { uint32_t type; uint16_t a, b, c, e, f, g, h, luma; } colorConversion;
    uint32_t rotation, mirror, codingType, codingMode, unitsType, markerType, xDensity, yDensity, comLength;
    const uint8_t *pCom;
    uint32_t lbEn, lbLoop, lbDepth, lbHw, lbAmount;
    void *lbCb, *lbData;
    uint32_t hashType;
    int32_t constChromaEn;
    uint32_t constCb, constCr, losslessEn, predictMode, ptransValue, targetBitPerSecond, frameRateNum, frameRateDenom,
             qpmin, qpmax;
    int32_t fixedQP;
    uint32_t rcMode;
    int32_t picQpDeltaMin, picQpDeltaMax;
    uint32_t expAlign, segMode, segAmount;
    void *segCb, *segData;
    uint8_t dji[0x100];
} jpeg_cfg_t;
_Static_assert(__builtin_offsetof(jpeg_cfg_t, frameType) == 0x30 && __builtin_offsetof(jpeg_cfg_t, expAlign) == 0xe0 &&
               __builtin_offsetof(jpeg_cfg_t, dji) == 0x100, "JpegEncCfg layout");

typedef struct {
    uint32_t frameHeader;
    uint64_t busLum, busCb, busCr;
    const uint8_t *pLum, *pCb, *pCr;
    uint8_t *pOutBuf[2];
    uint64_t busOutBuf[2];
    uint32_t outBufSize[2];
    uint32_t lineBufWrCnt;
    uint8_t spare[0x98];
} jpeg_in_t;
_Static_assert(__builtin_offsetof(jpeg_in_t, busOutBuf) == 0x48 && __builtin_offsetof(jpeg_in_t, outBufSize) == 0x58,
               "JpegEncIn layout");

typedef struct { uint32_t jfifSize, invalidTail; } jpeg_out_t;

static struct {
    int (*init)(const jpeg_cfg_t *, void **);
    int (*set_size)(void *, const jpeg_cfg_t *);
    int (*encode)(void *, const jpeg_in_t *, jpeg_out_t *);
    int (*release)(void *);
} J;

static void *inst;
static uint32_t inst_w, inst_h;
static int32_t inst_qp = -2;

static int load(void) {
    void *hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    void *enc = dlopen("lib_vc_encoder.so", RTLD_NOW);
    if (!hal || !enc) { fprintf(stderr, "jpeghw: %s\n", dlerror()); return -1; }
#define L(lib, f, n) if (!(*(void **)&f = dlsym(lib, n))) { fprintf(stderr, "jpeghw: no %s\n", n); return -1; }
    L(hal, H.initialize, "duss_hal_initialize") L(hal, H.device_open, "duss_hal_device_open")
    L(hal, H.device_start, "duss_hal_device_start") L(hal, H.mem_alloc, "duss_hal_mem_alloc")
    L(hal, H.mem_map, "duss_hal_mem_map") L(hal, H.mem_sync, "duss_hal_mem_sync")
    L(hal, H.mem_phys, "duss_hal_mem_get_phys_addr") L(hal, H.mem_free, "duss_hal_mem_free")
    L(enc, J.init, "JpegEncInit") L(enc, J.set_size, "JpegEncSetPictureSize") L(enc, J.encode, "JpegEncEncode")
    L(enc, J.release, "JpegEncRelease")
#undef L
    static hal_dev_t devs[2];
    devs[0] = (hal_dev_t){ "/dev/ion0", dlsym(hal, "duss_hal_attach_ion_mem"), dlsym(hal, "duss_hal_detach_ion_mem"), NULL };
    if (!devs[0].attach) return -1;
    (void)H.initialize(devs);
    return 0;
}

/* An instance for this size and quantizer: DJI's build reads both only at its start. */
static int instance(uint32_t w, uint32_t h, int32_t qp) {
    if (inst && w == inst_w && h == inst_h && qp == inst_qp) return 0;
    if (inst) J.release(inst);
    inst = NULL;
    jpeg_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.inputWidth = w;
    cfg.inputHeight = h;
    cfg.codingWidth = w;
    cfg.codingHeight = h;
    cfg.frameType = 1;          /* NV12 */
    cfg.xDensity = 1;
    cfg.yDensity = 1;
    cfg.fixedQP = qp;
    cfg.expAlign = 6;           /* lines start on 64 bytes, as DJI's own use of it (6 to 10); widths are multiples of 64 */
    if (J.init(&cfg, &inst) || J.set_size(inst, &cfg)) {
        if (inst) J.release(inst);
        inst = NULL;
        return -1;
    }
    inst_w = w;
    inst_h = h;
    inst_qp = qp;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 5) return 2;
    const int sock = atoi(argv[1]), shared = atoi(argv[2]);
    const uint32_t in_bytes = (uint32_t)strtoul(argv[3], NULL, 10), out_bytes = (uint32_t)strtoul(argv[4], NULL, 10);
    (void)setpriority(PRIO_PROCESS, 0, 10);
    uint8_t *map = mmap(NULL, (size_t)in_bytes + out_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
    if (map == MAP_FAILED || load() < 0) return 1;
    void *ion = NULL, *hin = NULL, *hout = NULL;
    uint8_t *vin = NULL, *vout = NULL;
    uint64_t pin = 0, pout = 0;
    uint32_t zero = 0;
    if (H.device_open("/dev/ion0", &zero, &ion) || H.device_start(ion, &zero) ||
        H.mem_alloc(ion, &hin, in_bytes, 0x80, 0, 0) || H.mem_map(hin, (void **)&vin) || H.mem_phys(hin, &pin) ||
        H.mem_alloc(ion, &hout, out_bytes, 0x80, 0, 0) || H.mem_map(hout, (void **)&vout) || H.mem_phys(hout, &pout) ||
        !pin || !pout) {
        fprintf(stderr, "jpeghw: no encoder memory\n");
        return 1;
    }
    hwenc_reply_t ready = { 0, 0 };
    if (send(sock, &ready, sizeof ready, MSG_NOSIGNAL) != sizeof ready) return 1;
    for (;;) {
        hwenc_req_t q;
        const ssize_t n = recv(sock, &q, sizeof q, 0);
        if (n == 0) break;
        if (n < 0 && errno == EINTR) continue;
        if (n != sizeof q) break;
        hwenc_reply_t a = { -1, HWENC_KEY };
        const size_t luma = (size_t)q.w * q.h;
        if (q.w && q.h && !(q.w & 63) && !(q.h & 1) && luma * 3 / 2 <= in_bytes && instance(q.w, q.h, q.qp) == 0) {
            memcpy(vin, map, luma * 3 / 2);
            H.mem_sync(hin, 1);
            jpeg_in_t in;
            memset(&in, 0, sizeof in);
            in.frameHeader = 1;
            in.busLum = pin;
            in.busCb = in.busCr = pin + luma;
            in.pLum = vin;
            in.pCb = in.pCr = vin + luma;
            in.pOutBuf[0] = vout;
            in.busOutBuf[0] = pout;
            in.outBufSize[0] = out_bytes;
            jpeg_out_t out = { 0, 0 };
            const int r = J.encode(inst, &in, &out);
            H.mem_sync(hout, 2);
            if (r >= 0 && out.jfifSize && out.jfifSize <= out_bytes) {
                memcpy(map + in_bytes, vout, out.jfifSize);
                a.size = (int32_t)out.jfifSize;
            }
        }
        if (send(sock, &a, sizeof a, MSG_NOSIGNAL) != sizeof a) break;
    }
    if (inst) J.release(inst);
    H.mem_free(hin);
    H.mem_free(hout);
    return 0;
}
