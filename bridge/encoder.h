// SPDX-License-Identifier: AGPL-3.0-or-later
/* encoder.h: what turns the analog source's NV12 frames into the frames it publishes (bridge/analog.c).
 * The CPU JPEG encoder is the one there is; a hardware encoder goes behind the same call (an H.264
 * one also needs its pixfmt in cast_join and key frames in the fan-out, which MJPEG never waits for). */
#ifndef TG_CAST_ENCODER_H
#define TG_CAST_ENCODER_H
#include <stddef.h>
#include <stdint.h>
#include "rate.h"

typedef struct {
    /* One w x h NV12 frame (Y at y, interleaved UV at uv, both at stride) at the rate's quality or
     * bitrate, into out (cap bytes). The size, or -1 when it does not fit; *key: it decodes alone. */
    long (*encode)(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, const rate_t *r,
                   uint8_t *out, size_t cap, int *key);
} cast_encoder_t;

extern const cast_encoder_t cast_jpeg_encoder;
#endif
