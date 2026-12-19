// SPDX-License-Identifier: AGPL-3.0-or-later
/* encoder.h: what turns the analog source's NV12 frames into the frames it publishes (bridge/analog.c).
 * JPEG on the hardware core or the CPU; an H.264 encoder goes behind the same call. */
#ifndef TG_CAST_ENCODER_H
#define TG_CAST_ENCODER_H
#include <stddef.h>
#include <stdint.h>
#include "rate.h"

typedef struct {
    uint32_t pixfmt;        /* what the viewers get: SCREENCAST_PIXFMT_MJPEG or _H264 */
    /* 1: every frame stands alone (JPEG): rate.c steers quality, size and frames. 0 (H.264): the encoder
     * keeps rate.c's bitrate (r->kbps) itself and every frame is encoded; a lost one costs the frames
     * up to the next key frame. */
    int independent;
    /* One w x h NV12 frame (Y at y, interleaved UV at uv, both at stride) at the rate's quality or
     * bitrate, into out (cap bytes); want_key: a viewer waits for a key frame. The size, or -1 when it
     * does not fit; *key: it decodes alone. */
    long (*encode)(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, const rate_t *r,
                   int want_key, uint8_t *out, size_t cap, int *key);
} cast_encoder_t;

extern const cast_encoder_t cast_jpeg_encoder;
/* A test build may supply its own encoder for the analog source (test/sim); NULL: the goggles' */
const cast_encoder_t *analog_test_encoder(int w, int h) __attribute__((weak));
#endif
