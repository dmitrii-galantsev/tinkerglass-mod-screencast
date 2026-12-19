// SPDX-License-Identifier: AGPL-3.0-or-later
/* hwjpeg.h: the hardware JPEG encoder in its helper process (bridge/hwjpeg.c, hwjpeg_helper.c). */
#ifndef TG_CAST_HWJPEG_H
#define TG_CAST_HWJPEG_H
#include <stdint.h>
#include "encoder.h"

/* bridge -> helper: an NV12 frame of w x h (stride w) is at the start of the shared memory */
typedef struct { uint32_t w, h; int32_t qp; uint32_t pad; } hwjpeg_req_t;
/* helper -> bridge: the JPEG's size after the input area, or -1; 0 once when the helper is ready */
typedef struct { int32_t size; } hwjpeg_reply_t;

/* Starts the helper next to the bridge's binary for frames up to max_w x max_h. The encoder to use,
 * or NULL when the hardware is not there or did not answer (the caller encodes on the CPU). A helper
 * that fails later is stopped and its frames go to the CPU encoder. */
const cast_encoder_t *hwjpeg_start(int max_w, int max_h);
void hwjpeg_stop(void);
#endif
