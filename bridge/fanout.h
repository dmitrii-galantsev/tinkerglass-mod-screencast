// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Fan-out of the cast source to several viewers: one subscription, one shared ring of
 * reference-counted frames, a cursor per viewer. See HANDOFF-20261209.md, "Screen Cast for many
 * viewers", section 1.
 *
 * The source (liveview.c or drone.c) copies each frame out of DJI's mapping once, into a
 * cast_frame, and publishes it from DJI's callback thread. Viewers join with a transport and a
 * request; cast_next gives each of them the frames it has not seen yet. A viewer that falls out of
 * the ring or viewer_lag_ms behind a newer key frame jumps to that key frame and counts the
 * skipped ones as its own dropped; the others are not slowed.
 *
 * Locking: one mutex inside fanout.c. A source holds its own lock while it publishes, so fanout.c
 * never calls a source (open, close, counters) with its mutex held.
 */
#ifndef TG_SCREENCAST_FANOUT_H
#define TG_SCREENCAST_FANOUT_H

#include <netinet/in.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "bridge.h"

typedef struct cast_frame {
    atomic_int refs;
    uint64_t pts_us;
    uint32_t seq;               /* the source's count */
    int key;                    /* H.264: starts with SPS/PPS. NV12: always 1 */
    int w, h;                   /* NV12 */
    size_t n;
    uint8_t data[];
} cast_frame;

typedef struct cast_viewer cast_viewer;
/* What a viewer watches; the pixel format is the source's (the analog source's follows its encoder). */
typedef enum { CAST_LIVEVIEW = 1, CAST_DRONE = 2, CAST_ANALOG = 3 } cast_source_t;
typedef struct { char kind[8]; char addr[INET_ADDRSTRLEN]; uint32_t pixfmt; } cast_peer;

/* a frame with n bytes of data and one reference (the publisher's); NULL when out of memory */
cast_frame *cast_frame_new(size_t n);
void cast_publish(cast_frame *f);                 /* source threads; takes the reference */
/* kind "USB", "TCP", "HTTP". NULL with the reason: the cap, low memory, another source or shape running,
 * or the source failed to open (the first viewer opens it). scale/fps 0: the default, or the running shape. */
/* codec: CAST_CODEC_*; the analog source's first viewer chooses it (JPEG when H.264 is not there) */
cast_viewer *cast_join_source(const char *kind, const char *addr, cast_source_t src, int codec, int scale, int fps,
                              char *why, size_t n);
/* The wire's request by format: H.264 is the liveview, NV12 the drone source, MJPEG the analog source. */
cast_viewer *cast_join(const char *kind, const char *addr, uint32_t pixfmt, int scale, int fps, char *why, size_t n);
uint32_t cast_pixfmt(const cast_viewer *v);      /* what this viewer gets */
int  cast_next(cast_viewer *v, cast_frame **out, int ms);   /* 1 (release it), 0 none in ms, -1 ended (cast_why) */
void cast_unref(cast_frame *f);
void cast_restart(cast_viewer *v);
/* Drop what this viewer has not taken but the newest frame, which cast_next returns next: only for
 * sources whose every frame is a key frame (MJPEG). */
void cast_skip_to_latest(cast_viewer *v);
/* A frame cast_next gave this viewer that its sender threw away (its socket was full). */
void cast_dropped_one(cast_viewer *v);
void cast_counters(cast_viewer *v, lv_counters_t *c);
void cast_info(const cast_viewer *v, int *w, int *h, int *fps);
int  cast_scale(const cast_viewer *v);            /* the drone source's scale it was served at; 1 for H.264 */
const char *cast_why(const cast_viewer *v);
void cast_leave(cast_viewer *v);
int  cast_peers(cast_peer *out, int max);         /* who watches now: status file and /api/cast */

/* The cast as it is, for a reader that is not a viewer (/api/cast). */
typedef struct {
    int live;                   /* a source is open and not dead */
    uint32_t pixfmt;            /* of the source; 0 when not live */
    cast_source_t src;          /* 0 when not live */
    int w, h, fps;              /* the source's; 0 when not live */
    int viewers;                /* joined, all transports */
} cast_state_t;
void cast_state(cast_state_t *out);

/* For the sources and the bridge, beside the interface above. */
/* A frame never reached the ring: every viewer resumes at the next key frame. */
void cast_gap(void);
/* The source's service died: every viewer ends with why. */
void cast_source_died(const char *why);
/* The bridge is stopping: every viewer ends, and the source closes now. Returns once it is closed. */
void cast_shutdown(void);
/* A source was ever asked to open: DJI's client library may be loaded, so the process must leave with _exit. */
int  cast_source_tried(void);

#endif
