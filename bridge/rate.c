// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * rate.c: keeps the analog source's JPEG stream near target_kbps (contract "jpeg").
 *
 * Quality follows each frame's size toward the per-frame budget, down to a floor below which a
 * picture turns to blocks. A picture that stays over budget at that floor (a weak signal, mostly
 * grain) is encoded at half width and height, which also averages much of the grain away; one
 * that is still too big there (snow) keeps its quality and loses frames instead: a frame is only
 * encoded while the token bucket holds credit, so the bitrate never exceeds the target.
 */
#include "rate.h"
#include "../gen/tg_screencast_contract.h"

#define BYTES_PER_S ((int64_t)TG_JPEG_TARGET_KBPS * 1000 / 8)
#define BUDGET (BYTES_PER_S / TG_JPEG_FPS)
#define BURST (BYTES_PER_S * TG_JPEG_BURST_MS / 1000)

void rate_init(rate_t *r, uint64_t now_us) {
    r->quality = TG_JPEG_QUALITY_START;
    r->half = 0;
    r->over = 0;
    r->calm = 0;
    r->credit = BUDGET;
    r->last_us = now_us;
}

int rate_admit(rate_t *r, uint64_t now_us) {
    const uint64_t dt = now_us > r->last_us ? now_us - r->last_us : 0;
    r->last_us = now_us;
    r->credit += (int64_t)dt * BYTES_PER_S / 1000000;
    if (r->credit > BURST) r->credit = BURST;
    return r->credit >= 0;
}

static void steer_quality(rate_t *r, long bytes) {
    if (bytes > BUDGET * 115 / 100) {
        int step = (int)((bytes - BUDGET) * 6 / BUDGET);
        if (step < 1) step = 1;
        if (step > 8) step = 8;
        r->quality -= step;
        return;
    }
    if (bytes < BUDGET / 2) {
        r->quality += 3;
        return;
    }
    if (bytes < BUDGET * 3 / 4) r->quality += 1;
}

void rate_spent(rate_t *r, long bytes) {
    r->credit -= bytes;
    steer_quality(r, bytes);
    if (r->quality > TG_JPEG_QUALITY_MAX) r->quality = TG_JPEG_QUALITY_MAX;
    const int floor = r->half ? TG_JPEG_HALF_QUALITY_FLOOR : TG_JPEG_QUALITY_FLOOR;
    int stuck = 0;
    if (r->quality <= floor) {
        r->quality = floor;
        stuck = bytes > BUDGET * 115 / 100;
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
    if (r->quality >= TG_JPEG_QUALITY_START && bytes * 4 < BUDGET * 3 / 4) r->calm++;
    else r->calm = 0;
    if (r->calm < TG_JPEG_FULL_AFTER) return;
    r->half = 0;
    r->calm = 0;
    r->quality = TG_JPEG_QUALITY_FLOOR + 10;
}
