// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * rate.c: keeps the analog source's JPEG stream within the bitrate its viewers' links take (contract
 * "jpeg"): from start_kbps, cut on queueing and raised while the links stay calm, min_kbps..max_kbps.
 *
 * Quality follows each frame's size toward the per-frame budget, down to a floor below which a
 * picture turns to blocks. A picture that stays over budget at that floor (a weak signal, mostly
 * grain) is encoded at half width and height, which also averages much of the grain away; one
 * that is still too big there (snow) keeps its quality and loses frames instead: a frame is only
 * encoded while the token bucket holds credit, so the bitrate never exceeds the target.
 */
#include "rate.h"
#include "../gen/tg_screencast_contract.h"

#include <stdatomic.h>

#define BYTES_PER_S(r) ((int64_t)(r)->kbps * 1000 / 8)
#define BUDGET(r) (BYTES_PER_S(r) / (r)->fps)
#define BURST(r) (BYTES_PER_S(r) * TG_JPEG_BURST_MS / 1000)

static atomic_int g_congested;

void rate_link_congested(void) { atomic_fetch_add_explicit(&g_congested, 1, memory_order_relaxed); }

/* Every link_check_ms: down by a fifth on any report of queueing, else up by step_kbps once
 * calm_ms have passed since the last cut (additive increase, multiplicative decrease). */
static void judge_link(rate_t *r, uint64_t now_us) {
    if (now_us < r->judged_us + TG_JPEG_LINK_CHECK_MS * 1000u) return;
    r->judged_us = now_us;
    if (atomic_exchange_explicit(&g_congested, 0, memory_order_relaxed) > 0) {
        r->kbps = r->kbps * 4 / 5;
        if (r->kbps < TG_JPEG_MIN_KBPS) r->kbps = TG_JPEG_MIN_KBPS;
        r->cut_us = now_us;
        return;
    }
    if (now_us < r->cut_us + TG_JPEG_CALM_MS * 1000u) return;
    r->kbps += TG_JPEG_STEP_KBPS;
    if (r->kbps > TG_JPEG_MAX_KBPS) r->kbps = TG_JPEG_MAX_KBPS;
}

void rtt_watch_init(rtt_watch_t *w) {
    w->best_us = w->best_prev_us = UINT32_MAX;
    w->window_us = 0;
}

/* The best round trip ages out over rtt_window_ms (two halves, the older dropped as a new one begins):
 * a viewer that walks away or a link that slows has a longer path, not a queue. The slack follows the
 * link's own jitter, so a jittery link is not read as queueing either. */
int rtt_queued(rtt_watch_t *w, uint64_t now_us, uint32_t rtt_us, uint32_t rttvar_us) {
    if (!rtt_us) return 0;
    const uint64_t half = (uint64_t)TG_JPEG_RTT_WINDOW_MS * 1000u / 2;
    if (!w->window_us) w->window_us = now_us;
    if (now_us >= w->window_us + half) {
        w->best_prev_us = w->best_us;
        w->best_us = UINT32_MAX;
        w->window_us = now_us;
    }
    if (rtt_us < w->best_us) w->best_us = rtt_us;
    uint32_t best = w->best_us;
    if (w->best_prev_us < best) best = w->best_prev_us;
    uint64_t slack = (uint64_t)TG_JPEG_RTT_SLACK_MS * 1000u;
    const uint64_t jitter = (uint64_t)rttvar_us * TG_JPEG_RTT_VAR_MULT;
    if (jitter > slack) slack = jitter;
    return (uint64_t)rtt_us > best + slack;
}

int pace_take(uint64_t *last_us, uint64_t pts_us, int fps) {
    if (fps <= 0) return 1;
    const uint64_t period = 1000000u / (uint64_t)fps, half_field = 1000000u / 120u;
    if (*last_us && pts_us + half_field < *last_us + period) return 0;
    *last_us = pts_us;
    return 1;
}

void rate_init(rate_t *r, uint64_t now_us, int fps) {
    r->fps = fps > 0 ? fps : TG_JPEG_FPS;
    r->quality = TG_JPEG_QUALITY_START;
    r->half = 0;
    r->over = 0;
    r->calm = 0;
    r->kbps = TG_JPEG_START_KBPS;
    r->credit = BUDGET(r);
    r->last_us = now_us;
    r->judged_us = now_us;
    r->cut_us = now_us;
    atomic_store_explicit(&g_congested, 0, memory_order_relaxed);
}

void rate_link(rate_t *r, uint64_t now_us) { judge_link(r, now_us); }

int rate_admit(rate_t *r, uint64_t now_us) {
    const uint64_t dt = now_us > r->last_us ? now_us - r->last_us : 0;
    r->last_us = now_us;
    judge_link(r, now_us);
    r->credit += (int64_t)dt * BYTES_PER_S(r) / 1000000;
    if (r->credit > BURST(r)) r->credit = BURST(r);
    return r->credit >= 0;
}

static void steer_quality(rate_t *r, long bytes) {
    if (bytes > BUDGET(r) * 115 / 100) {
        int step = (int)((bytes - BUDGET(r)) * 6 / BUDGET(r));
        if (step < 1) step = 1;
        if (step > 8) step = 8;
        r->quality -= step;
        return;
    }
    if (bytes < BUDGET(r) / 2) {
        r->quality += 3;
        return;
    }
    if (bytes < BUDGET(r) * 3 / 4) r->quality += 1;
}

void rate_spent(rate_t *r, long bytes) {
    r->credit -= bytes;
    steer_quality(r, bytes);
    if (r->quality > TG_JPEG_QUALITY_MAX) r->quality = TG_JPEG_QUALITY_MAX;
    const int floor = r->half ? TG_JPEG_HALF_QUALITY_FLOOR : TG_JPEG_QUALITY_FLOOR;
    int stuck = 0;
    if (r->quality <= floor) {
        r->quality = floor;
        stuck = bytes > BUDGET(r) * 115 / 100;
    }
    r->over = stuck ? r->over + 1 : 0;
    if (!r->half) {
        if (r->over < TG_JPEG_HALF_AFTER) return;
        r->over = 0;
        r->half = 1;
        r->quality = TG_JPEG_QUALITY_START;
        r->calm = 0;
        return;
    }
    /* a half-size frame is about a quarter of the full one at the same quality */
    if (r->quality >= TG_JPEG_QUALITY_START && bytes * 4 < BUDGET(r) * 3 / 4) r->calm++;
    else r->calm = 0;
    if (r->calm < TG_JPEG_FULL_AFTER) return;
    r->half = 0;
    r->calm = 0;
    r->quality = TG_JPEG_QUALITY_FLOOR + 10;
}
