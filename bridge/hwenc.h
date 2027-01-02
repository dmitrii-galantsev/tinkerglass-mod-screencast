// SPDX-License-Identifier: AGPL-3.0-or-later
/* hwenc.h: the goggles' hardware encoders in helper processes (bridge/hwenc.c; the helpers are
 * hwjpeg_helper.c and h264hw_helper.c). */
#ifndef TG_CAST_HWENC_H
#define TG_CAST_HWENC_H
#include <stdint.h>
#include "encoder.h"

enum { HWENC_JPEG, HWENC_H264 };
#define HWENC_FORCE_KEY 1u      /* request: make this a key frame */
#define HWENC_KEY 1u            /* reply: it is one */

/* bridge -> helper: an NV12 frame of w x h (rows of w bytes) is at the start of the shared memory */
typedef struct { uint32_t w, h; int32_t qp; uint32_t kbps; uint32_t flags; uint32_t pad; uint64_t pts_us; } hwenc_req_t;
/* helper -> bridge: the frame's size after the input area, or -1; 0 once when the helper is ready */
typedef struct { int32_t size; uint32_t flags; } hwenc_reply_t;

/* Starts the helper of kind (beside the bridge's binary) for frames up to max_w x max_h; an H.264
 * one runs at fps and starts at kbps. The encoder, or NULL when the hardware is not there or did not
 * answer (the caller encodes JPEG on the CPU). A JPEG helper that fails later is stopped and its
 * frames go to the CPU encoder; an H.264 one that fails ends the source, and the next source starts
 * another (contract h264.tries per bridge run). */
const cast_encoder_t *hwenc_start(int kind, int max_w, int max_h, int fps, int kbps);
void hwenc_stop(void);
/* 0 once the helper of kind has failed as often as a bridge run allows, or the contract turns it off */
int hwenc_usable(int kind);
#endif
