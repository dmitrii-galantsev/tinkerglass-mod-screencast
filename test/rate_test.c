// SPDX-License-Identifier: AGPL-3.0-or-later
/* bridge/rate.c on a simulated clock: what the analog source does with a clean picture, grain, snow
 * and a link that queues. Exits non-zero on the first broken expectation. */
#include <assert.h>
#include <stdio.h>
#include "rate.h"
#include "../gen/tg_screencast_contract.h"

/* A picture whose JPEG is `full` bytes at quality 50 and full size: smaller at lower quality and a
 * quarter at half size, never below `floor_bytes` (grain does not compress away). */
static long frame_bytes(const rate_t *r, long full, long floor_bytes) {
    long b = full * (r->quality + 10) / 60;
    if (r->half) b /= 4;
    return b < floor_bytes ? floor_bytes : b;
}

typedef struct { int sent, half; long bytes; int kbps; } run_t;

static run_t run(rate_t *r, uint64_t *t, int seconds, long full, long floor_bytes, int congested) {
    run_t o = { 0, 0, 0, 0 };
    for (int i = 0; i < seconds * 30; i++) {
        *t += 33333;
        if (congested) rate_link_congested();
        if (!rate_admit(r, *t)) continue;
        const long b = frame_bytes(r, full, floor_bytes);
        rate_spent(r, b);
        o.sent++;
        o.bytes += b;
    }
    o.half = r->half;
    o.kbps = r->kbps;
    return o;
}

int main(void) {
    rate_t r;
    uint64_t t = 1000000;
    rate_init(&r, t, TG_JPEG_FPS);
    /* a clean picture that fits: every frame, full size */
    run_t a = run(&r, &t, 4, 6000, 1000, 0);
    printf("clean: %d frames/4 s, half %d, %ld kbit/s\n", a.sent, a.half, a.bytes * 8 / 4000);
    assert(a.sent >= 115 && !a.half);
    /* grain: over budget at the floor, so half size, still every frame */
    rate_init(&r, t, TG_JPEG_FPS);
    run_t g = run(&r, &t, 4, 40000, 3000, 0);
    run_t g2 = run(&r, &t, 2, 40000, 3000, 0);
    printf("grain: %d frames/2 s, half %d, %ld kbit/s\n", g2.sent, g2.half, g2.bytes * 8 / 2000);
    assert(g.half && g2.half && g2.sent >= 55);
    /* snow: too big even at half size and the floor, so fewer frames and never above the bitrate */
    rate_init(&r, t, TG_JPEG_FPS);
    (void)run(&r, &t, 2, 200000, 60000, 0);
    run_t s = run(&r, &t, 4, 200000, 60000, 0);
    const long kbit = s.bytes * 8 / 4000;
    printf("snow: %d frames/4 s, half %d, %ld kbit/s at %d\n", s.sent, s.half, kbit, s.kbps);
    assert(s.half && s.sent > 4 && s.sent < 60 && kbit <= s.kbps * 11 / 10);
    /* a queueing link: the bitrate falls to its floor; a calm one brings it back up */
    rate_init(&r, t, TG_JPEG_FPS);
    run_t c = run(&r, &t, 6, 6000, 1000, 1);
    printf("congested: %d kbit/s\n", c.kbps);
    assert(c.kbps == TG_JPEG_MIN_KBPS);
    run_t up = run(&r, &t, 10, 6000, 1000, 0);
    printf("calm again: %d kbit/s\n", up.kbps);
    assert(up.kbps > c.kbps);

    /* the round trips that read as queueing (rtt_queued), every link_check_ms as http.c reads them */
    rtt_watch_t w;
    rtt_watch_init(&w);
    uint64_t now = 1000000;
    const uint64_t step = TG_JPEG_LINK_CHECK_MS * 1000u;
    /* a fast path, then a longer one (measured in the 3 Mbit/s simulation: 117 to 151 ms, rttvar 14 to
     * 20 ms): queueing for one window at most while the old best ages out, then none */
    int cuts = 0, late_cuts = 0;
    for (int i = 0; i < 20; i++, now += step) cuts += rtt_queued(&w, now, 2000, 500);
    assert(cuts == 0);
    for (int i = 0; i < 60; i++, now += step) {
        const uint32_t rtt = 117000u + (uint32_t)(i * 7919 % 35) * 1000u;
        const int q = rtt_queued(&w, now, rtt, 14000u + (uint32_t)(i % 7) * 1000u);
        cuts += q;
        if ((uint64_t)i * step >= (uint64_t)TG_JPEG_RTT_WINDOW_MS * 1000u) late_cuts += q;
    }
    printf("longer path: %d queueing reads, %d after rtt_window_ms\n", cuts, late_cuts);
    assert(cuts <= TG_JPEG_RTT_WINDOW_MS / TG_JPEG_LINK_CHECK_MS && late_cuts == 0);
    /* a real queue on that path: the round trip past its best by more than the slack (the larger of
     * rtt_slack_ms and rtt_var_mult x rttvar) */
    uint32_t slack = TG_JPEG_RTT_SLACK_MS * 1000u;
    if (15000u * TG_JPEG_RTT_VAR_MULT > slack) slack = 15000u * TG_JPEG_RTT_VAR_MULT;
    assert(rtt_queued(&w, now, 117000u + slack + 20000u, 15000u));
    /* a jittery link: 4 x rttvar is the slack, so jitter is not queueing... */
    assert(!rtt_queued(&w, now, 117000u + 100000u, 30000u));
    /* ...but a round trip well past it is */
    assert(rtt_queued(&w, now, 117000u + 130000u, 30000u));
    /* no sample yet (rtt 0) says nothing */
    assert(!rtt_queued(&w, now, 0, 0));
    /* pacing Analog's fields (59.94 a second, pts 16683 us apart, with a little jitter) */
    uint64_t last = 0, pts = 5000000;
    int at30 = 0, at60 = 0;
    uint64_t last60 = 0;
    for (int i = 0; i < 600; i++) {
        pts += 16683 + (uint64_t)(i % 5) * 300 - 600;
        at30 += pace_take(&last, pts, 30);
        at60 += pace_take(&last60, pts, 60);
    }
    printf("10 s of fields: %d taken at 30, %d at 60\n", at30, at60);
    assert(at30 >= 298 && at30 <= 301 && at60 == 600);
    /* a source at 30 frames a second (an Analog that publishes every second field) passes at 30 whole */
    last = 0;
    at30 = 0;
    for (int i = 0; i < 300; i++) at30 += pace_take(&last, 5000000u + (uint64_t)i * 33367, 30);
    assert(at30 == 300);
    /* the budget per frame follows the rate: half at 60 */
    rate_t a30, a60;
    rate_init(&a30, t, 30);
    rate_init(&a60, t, 60);
    assert(a30.fps == 30 && a60.fps == 60);
    puts("ok");
    return 0;
}
