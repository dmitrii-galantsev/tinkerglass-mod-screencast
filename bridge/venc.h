// SPDX-License-Identifier: AGPL-3.0-or-later
/* venc.h: an H.264 session on the goggles' H.264 core (bridge/venc.c), for the helper process only. */
#ifndef TG_CAST_VENC_H
#define TG_CAST_VENC_H
#include <stddef.h>
#include <stdint.h>
#include "venc_hal.h"

typedef struct venc venc_t;

/* w x h NV12 (multiples of 16) at fps, CBR kbps, a key frame every idr frames. NULL with why. */
venc_t *venc_open(const venc_hal_t *hal, int w, int h, int fps, int kbps, int idr, char *why, size_t n);
/* One frame (NV12, rows of w bytes) to one Annex B access unit in out, SPS and PPS before a key
 * frame. kbps: the bitrate from now on (changed when it moves by a tenth). The size, or -1 when
 * the encoder refused it or did not answer within timeout_ms. */
long venc_encode(venc_t *v, const uint8_t *nv12, uint64_t pts_us, int force_idr, int kbps,
                 uint8_t *out, size_t cap, int *key, int timeout_ms);
int  venc_busy(venc_t *v);      /* input buffers the encoder still holds */
/* Stops the session (the encoder drains, then releases the core), frees its memory. */
void venc_close(venc_t *v);
void venc_fill_cfg(venc_cfg_t *c, int w, int h, int fps, int kbps, int idr);
#endif
