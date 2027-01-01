// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * screencast_bridge — streams the drone's video (the liveview, or the camera picture) to a PC
 * over a link stream (tg_stream.h) or TCP.
 *
 * Wire format: records of a 4-byte big-endian length and a payload that starts with a 4-byte
 * ASCII tag; integers big-endian. A record is at most TG_LIMIT_SCREENCAST_RECORD_MAX bytes
 * (contract/device.json, the PC's reader checks the same limit).
 *
 *   PC -> goggles
 *     HELO  u32 version, u32 nonce, u32 pixfmt, u32 scale, u32 fps
 *           (0 for pixfmt, scale or fps: the bridge's default; pixfmt 0 is H264; with pixfmt
 *           H264, the liveview stream, scale and fps must be 0; with pixfmt NV12, the drone's
 *           camera picture, scale and fps thin it)
 *     PING  u64 pc_us
 *     QUIT
 *   goggles -> PC
 *     INFO  u32 version, u32 nonce, u32 w, u32 h, u32 fps, u32 pixfmt
 *     FRAM  u64 pts_us, u32 seq, frame (with pixfmt H264 one Annex-B
 *           access unit of the liveview stream: an IDR frame comes with its SPS/PPS in front,
 *           and the first frame of a session is one; seq counts the frames sent, so a gap
 *           never appears; the stream resumes at an IDR frame after a drop; with pixfmt NV12 one
 *           frame of the drone's camera, w x h from INFO: w*h bytes of Y, then w*h/2 bytes of
 *           interleaved U and V, no padding; INFO comes after the first frame is in, so w x h
 *           are the real size; the newest frame wins when the PC is behind; with pixfmt MJPEG
 *           one complete baseline JPEG file of the clean analog picture, every frame independent
 *           (no key frame dependency), scale and fps must be 0)
 *     PONG  u64 pc_us, u64 device_us
 *     STAT  u64 device_us (when the source's counters were read), u32 interval_ms, then over that interval: u32 in (frames the source
 *           made: MDC callbacks), u32 sent (FRAM records), u32 dropped
 *           (frames the bridge threw away or skipped), u32 queue (frames waiting now), u32 bytes
 *           (frame bytes sent), u32 min_frame, u32 max_frame, u32 keys (IDR frames sent),
 *           u32 lag_us (mean time from a frame's pts to the end of its socket write, to the USB
 *           pump or the TCP client; not delivery), u32 write_max_us (longest such write); once a second
 *     DONE  reason (text)
 *
 * A connection starts empty, but a PC may send more than one HELO. The bridge skips everything
 * before a HELO record; the PC skips everything before the INFO that carries its HELO's nonce. Both records have a fixed size, so their first 8 bytes are a
 * constant to look for. A stale HELO may be the one the bridge accepts: a later HELO with the
 * same request gets an INFO with its own nonce (the liveview resumes at an IDR frame), one with
 * another request ends the session. A record that went out in part is never followed by another.
 */
#ifndef TG_SCREENCAST_BRIDGE_H
#define TG_SCREENCAST_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#include "tg_contract.h"
#include "tg_screencast_contract.h"

#define SCREENCAST_VERSION      5u
#define SCREENCAST_PIXFMT_H264  1u
#define SCREENCAST_PIXFMT_NV12  2u
#define SCREENCAST_PIXFMT_MJPEG 3u
#define SCREENCAST_HELO_BODY    20u
#define SCREENCAST_INFO_BODY    24u
#define SCREENCAST_STAT_BODY    52u
#define SCREENCAST_FRAM_HEAD    20u    /* length, tag, pts, seq */

_Static_assert(SCREENCAST_FRAM_HEAD + TG_LIMIT_LIVEVIEW_AU_MAX + TG_LIMIT_LIVEVIEW_EXTRA_MAX <= TG_LIMIT_SCREENCAST_RECORD_MAX,
               "a liveview access unit fits a record");
_Static_assert(SCREENCAST_FRAM_HEAD + TG_LIVEVIEW_CLEAN_FRAME_MAX <= TG_LIMIT_SCREENCAST_RECORD_MAX,
               "a drone frame fits a record");

uint64_t now_us(void);
/* the bridge's log (bridge.log, under its quota) */
void vlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* the bridge was asked to exit (SIGTERM or SIGINT) */
int stopping(void);
/* $TG_RUN_DIR/<name>, default tinkerglass's run/screencast */
const char *tmp_path(const char *name);

/* ---- transports (WP1: every transport goes through these) ----------------------------------- */

/* One socket writer: fd, whether a record went out in part (nothing may follow), and the time a
 * DONE after a stop may still go out until. */
/* newer: a listening socket whose next connection takes this one's place (the link stream), or 0 */
typedef struct { int fd; int broken; uint64_t close_by; uint32_t stall_ms; int newer; } io_t;
/* 0, or -1 (stalled, closed, replaced or stopping): the record-level writer below must mark io->broken. */
int io_write(io_t *io, const void *data, size_t n);
void wire_put32(uint8_t *p, uint32_t v);        /* big-endian */
void wire_put64(uint8_t *p, uint64_t v);
/* Runs on a connection thread; it owns fd and closes it. */
typedef void (*conn_fn)(int fd, const char *peer);
/* A TCP listener on the link's address that the main loop binds when the bridge serves the network,
 * rebinds on a config change and closes with the link. The port is conf_key in $TG_CONFIG_FILE,
 * default_port when unset. fn gets a thread from the pool of connections_max (the same pool as the cast's
 * own connections; over it the connection is closed unanswered). Call it before the bridge starts
 * serving, from any thread. */
void bridge_listen(const char *conf_key, int default_port, conn_fn fn);
/* The port conf_key is bound to now, or 0 (not bound: no link, a failed bind). */
int bridge_listen_port(const char *conf_key);
/* changed(port) runs on the main loop's thread each time that listener binds or moves (port > 0) and
 * when it closes (0). Set it right after bridge_listen, before the bridge serves. */
void bridge_listen_watch(const char *conf_key, void (*changed)(int port));

typedef struct {
    unsigned long callbacks;    /* buffers MDC delivered since open */
    unsigned long dropped;      /* frames the source threw away: unusable, over the requested rate */
    unsigned queue;             /* frames in the fan-out's ring (set by the fan-out) */
    uint64_t t;                 /* now_us() when these were read */
} lv_counters_t;

/* ---- wire records, the one writer every transport uses ---- */
/* one record: a 4-byte length, the tag, a fixed head, then data. 0, or -1 with io->broken set: a record that
 * went out in part is never followed by another. */
int io_record(io_t *io, const char tag[4], const uint8_t *head, size_t head_n, const uint8_t *data, size_t data_n);
int io_info(io_t *io, uint32_t nonce, int w, int h, int fps, uint32_t pixfmt);
void io_done(io_t *io, const char *why);
/* STAT: what a viewer sent over the last second. Reset with the source's counters, add each FRAM, and
 * call io_stat each time round: it writes a record once a second. */
typedef struct {
    uint64_t due, in0, drop0;
    uint32_t sent, bytes, minb, maxb, keys;
    uint64_t lag;
    uint32_t wmax;
} stat_acc_t;
void stat_reset(stat_acc_t *a, const lv_counters_t *src);
/* n bytes of a frame, key or not, lag_us from its pts to now, write_us the write took */
void stat_frame(stat_acc_t *a, size_t n, int key, uint64_t lag_us, uint64_t write_us);
int io_stat(io_t *io, stat_acc_t *a, const lv_counters_t *src);

/* ---- the sources: each copies a frame out of DJI's mapping once, into a cast_frame it publishes
 * into the fan-out's ring (fanout.h), from DJI's callback thread. Opened with the first viewer. */

/* liveview.c: the encoded liveview stream of dji_media_server (contract "liveview"). 0, or -1 with the reason in why */
int  liveview_open(char *why, size_t n);
void liveview_counters(lv_counters_t *c);
void liveview_close(void);

/* drone.c: the drone's camera picture, NV12 frames (contract "liveview_clean"; each w*h*3/2 bytes:
 * the Y plane, then interleaved UV, no padding). scale 1, 2 or 4; fps frames a second on average, at
 * most N+1 in any N/fps seconds. 0 once a first frame is published, or -1 with the reason in why */
int  drone_open(int scale, int fps, char *why, size_t n);
void drone_counters(lv_counters_t *c);
void drone_close(void);

/* analog.c: the clean analog picture of the Analog mod (contract "analog_api") as baseline JPEG
 * frames (pixfmt MJPEG, every frame a key frame, w x h from INFO). 0 once the ring is mapped (its
 * first frame sets the shape), or -1 with the reason in why */
/* the codec a viewer asks for; the first viewer's decides while the source runs */
enum { CAST_CODEC_ANY = 0, CAST_CODEC_JPEG = 1, CAST_CODEC_H264 = 2 };
/* or'ed into a codec: picked by hand, so it overrides the codec a source runs for viewers that did not pick */
#define CAST_CODEC_PICK 0x10
#define CAST_CODEC(c) ((c) & 0x0f)
int  analog_open(int scale, int fps, int codec, char *why, size_t n);
void analog_want_key(void);         /* a viewer needs a key frame soon (H.264); any thread */
int  analog_h264_usable(void);      /* 1 while a source asked for H.264 may get it */
int  analog_fps(void);              /* the open source's frame rate (30 or 60) */
void analog_counters(lv_counters_t *c);
uint32_t analog_pixfmt(void);       /* its encoder's, once open */
void analog_close(void);

#endif
