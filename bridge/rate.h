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
    int fps;                /* the source's frame rate: the per-frame budget is kbps over it */
    uint64_t judged_us, cut_us;
} rate_t;

/* A viewer's link is queueing (a frame dropped because the socket was full, or the round trip grew):
 * any thread; the source lowers its bitrate at its next frame. */
void rate_link_congested(void);

/* One viewer's round trips (TCP_INFO's smoothed RTT and its variation), read every link_check_ms. */
typedef struct {
    uint32_t best_us, best_prev_us; /* the best of this half-window and of the one before */
    uint64_t window_us;             /* when this half-window began */
} rtt_watch_t;
void rtt_watch_init(rtt_watch_t *w);
/* 1 when this round trip shows queueing: above the best of the last rtt_window_ms by more than the
 * slack, rtt_slack_ms or rtt_var_mult times rttvar, whichever is larger. */
int  rtt_queued(rtt_watch_t *w, uint64_t now_us, uint32_t rtt_us, uint32_t rttvar_us);

void rate_init(rate_t *r, uint64_t now_us, int fps);
/* 1 when a frame of pts_us is due at fps after the last one taken (*last_us, 0 before the first): at 30,
 * every second of Analog's fields; a frame early by less than half a field still counts as due. */
int  pace_take(uint64_t *last_us, uint64_t pts_us, int fps);
/* Follows the viewers' links (rate_link_congested) into r->kbps; rate_admit does it too. */
void rate_link(rate_t *r, uint64_t now_us);
/* 1 when a frame may be encoded now; 0: skip it, the stream is over its bitrate. */
int  rate_admit(rate_t *r, uint64_t now_us);
/* An encoded frame of bytes: charges it and steers quality and size for the next one. */
void rate_spent(rate_t *r, long bytes);
#endif
