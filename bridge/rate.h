// SPDX-License-Identifier: AGPL-3.0-or-later
/* rate.h: the analog source's rate control (bridge/rate.c, contract "jpeg"). */
#ifndef TG_CAST_RATE_H
#define TG_CAST_RATE_H
#include <stdint.h>

typedef struct {
    int quality;            /* the next frame's JPEG quality */
    int half;               /* 1: the next frame is encoded at half width and height */
    int over;               /* frames in a row over budget at the floor quality */
    int calm;               /* frames in a row that would fit at full size */
    int64_t credit;         /* bytes the link may still take now; below 0 the next frame is skipped */
    uint64_t last_us;
    int kbps;               /* the bitrate now, between min_kbps and max_kbps */
    uint64_t judged_us, cut_us;
} rate_t;

/* A viewer's link is queueing (a frame dropped because the socket was full, or the round trip grew):
 * any thread; the source lowers its bitrate at its next frame. */
void rate_link_congested(void);

void rate_init(rate_t *r, uint64_t now_us);
/* Follows the viewers' links (rate_link_congested) into r->kbps; rate_admit does it too. */
void rate_link(rate_t *r, uint64_t now_us);
/* 1 when a frame may be encoded now; 0: skip it, the stream is over its bitrate. */
int  rate_admit(rate_t *r, uint64_t now_us);
/* An encoded frame of bytes: charges it and steers quality and size for the next one. */
void rate_spent(rate_t *r, long bytes);
#endif
