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
    rate_init(&r, t);
    /* a clean picture that fits: every frame, full size */
    run_t a = run(&r, &t, 4, 6000, 1000, 0);
    printf("clean: %d frames/4 s, half %d, %ld kbit/s\n", a.sent, a.half, a.bytes * 8 / 4000);
    assert(a.sent >= 115 && !a.half);
    /* grain: over budget at the floor, so half size, still every frame */
    rate_init(&r, t);
    run_t g = run(&r, &t, 4, 40000, 3000, 0);
    run_t g2 = run(&r, &t, 2, 40000, 3000, 0);
    printf("grain: %d frames/2 s, half %d, %ld kbit/s\n", g2.sent, g2.half, g2.bytes * 8 / 2000);
    assert(g.half && g2.half && g2.sent >= 55);
    /* snow: too big even at half size and the floor, so fewer frames and never above the bitrate */
    rate_init(&r, t);
    (void)run(&r, &t, 2, 200000, 60000, 0);
    run_t s = run(&r, &t, 4, 200000, 60000, 0);
    const long kbit = s.bytes * 8 / 4000;
    printf("snow: %d frames/4 s, half %d, %ld kbit/s at %d\n", s.sent, s.half, kbit, s.kbps);
    assert(s.half && s.sent > 4 && s.sent < 60 && kbit <= s.kbps * 11 / 10);
    /* a queueing link: the bitrate falls to its floor; a calm one brings it back up */
    rate_init(&r, t);
    run_t c = run(&r, &t, 6, 6000, 1000, 1);
    printf("congested: %d kbit/s\n", c.kbps);
    assert(c.kbps == TG_JPEG_MIN_KBPS);
    run_t up = run(&r, &t, 10, 6000, 1000, 0);
    printf("calm again: %d kbit/s\n", up.kbps);
    assert(up.kbps > c.kbps);
    puts("ok");
    return 0;
}
