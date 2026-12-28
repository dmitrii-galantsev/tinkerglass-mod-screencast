// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * http.c: one request per connection, read-only, on the link's address (see http.h).
 *
 * The endpoint table of the multi-viewer plan is the specification (HANDOFF-20261209.md, "Screen
 * Cast for many viewers", section 2). The listener, its thread pool (client_slots) and its
 * rebinding on a config change are the bridge's: this file is the conn_fn it registers.
 *
 * Everything read from a client is bounded: the head by http_head_bytes and one absolute deadline
 * of http_head_ms, every field by its own limit, and no client string is echoed except an Origin
 * that matched the CORS rule (printable ASCII only, so it cannot end the header line).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audience.h"
#include "bridge.h"
#include "fanout.h"
#include "http.h"
#include "rate.h"
#include "tg_status.h"

#define HEAD_MAX TG_CAST_NET_HTTP_HEAD_BYTES
#define TARGET_MAX 256
#define ORIGIN_MAX 256
#define CLOSE_MS (TG_CAST_NET_STOP_MS / 4)

/* ---- the registration ------------------------------------------------------------------------ */

static void portal_changed(int port) {
    const char *path = tmp_path(TG_NETWORK_API_PORTAL_ENTRY);
    if (port <= 0) {
        (void)unlink(path);
        return;
    }
    char self[160], text[320];
    int k = tg_status_self(self, sizeof self);
    if (k < 0 || (size_t)k >= sizeof self) return;
    snprintf(text, sizeof text, "%stitle=Screen Cast\nport=%d\npath=/\n", self, port);
    if (tg_status_store(path, text) < 0) fprintf(stderr, "[screencast] cannot write the portal registration: %s\n", strerror(errno));
}

static void http_conn(int fd, const char *peer);

void http_listen(void) {
    (void)unlink(tmp_path(TG_NETWORK_API_PORTAL_ENTRY));
    bridge_listen(TG_HTTP_CONF_KEY, TG_CAST_NET_HTTP_PORT, http_conn);
    bridge_listen_watch(TG_HTTP_CONF_KEY, portal_changed);
}

/* ---- answers --------------------------------------------------------------------------------- */

static const char *reason(int code) {
    switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 204: return "No Content";
    case 403: return "Forbidden";
    case 405: return "Method Not Allowed";
    case 421: return "Misdirected Request";
    default: return "Service Unavailable";
    }
}

/* The plan's headers on every answer. len < 0: a stream, no length. origin: a matched CORS origin. */
static int answer_head(io_t *io, int code, const char *ctype, long long len, const char *origin) {
    char head[640];
    int k = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\n", code, reason(code));
    if (len >= 0) k += snprintf(head + k, sizeof head - (size_t)k, "Content-Length: %lld\r\n", len);
    k += snprintf(head + k, sizeof head - (size_t)k, "Content-Type: %s\r\n", ctype);
    if (origin) k += snprintf(head + k, sizeof head - (size_t)k, "Access-Control-Allow-Origin: %s\r\nVary: Origin\r\n", origin);
    k += snprintf(head + k, sizeof head - (size_t)k,
                  "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n");
    if (k <= 0 || (size_t)k >= sizeof head) return -1;
    return io_write(io, head, (size_t)k);
}

static void answer(io_t *io, int code, const char *ctype, const char *origin, const void *body, size_t n) {
    if (answer_head(io, code, ctype, (long long)n, origin) == 0 && n) (void)io_write(io, body, n);
}

static void answer_text(io_t *io, int code, const char *origin, const char *text) {
    answer(io, code, "text/plain; charset=utf-8", origin, text, strlen(text));
}

/* ---- the request head ------------------------------------------------------------------------ */

typedef struct {
    char method[8];
    char target[TARGET_MAX];
    const char *host;
    size_t host_n;
    const char *origin;
    size_t origin_n;
    const char *control;
    size_t control_n;
} req_t;

/* The head including its closing blank line, or -1: larger than http_head_bytes, slower than
 * http_head_ms in all (one deadline for the whole head), or the peer is gone or we are stopping. */
static int read_head(int fd, char *buf, size_t cap) {
    size_t n = 0;
    uint64_t deadline = now_us() + (uint64_t)TG_CAST_NET_HTTP_HEAD_MS * 1000u;
    for (;;) {
        uint64_t t = now_us();
        if (stopping() || t >= deadline) return -1;
        uint64_t ms = (deadline - t) / 1000 + 1;
        struct pollfd pf = { fd, POLLIN, 0 };
        int r = poll(&pf, 1, (int)(ms < 100 ? ms : 100));
        if (r < 0 && errno != EINTR) return -1;
        if (r <= 0) continue;
        ssize_t got = recv(fd, buf + n, cap - n, 0);
        if (got <= 0) return -1;
        size_t from = n >= 3 ? n - 3 : 0;
        n += (size_t)got;
        for (size_t i = from; i + 3 < n; i++)
            if (!memcmp(buf + i, "\r\n\r\n", 4)) return (int)(i + 4);
        if (n >= cap) return -1;
    }
}

static const char *crlf(const char *p, const char *end) {
    for (; p + 1 < end; p++)
        if (p[0] == '\r' && p[1] == '\n') return p;
    return end;
}

static int printable(const char *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)p[i] < 0x21 || (unsigned char)p[i] > 0x7e) return 0;
    return 1;
}

static int name_is(const char *l, size_t n, const char *name) { return strlen(name) == n && !strncasecmp(l, name, n); }

/* 0, or -1 when the head is not a well formed HTTP/1.x request: a NUL or a bare CR or LF, a request
 * line that is not METHOD SP TARGET SP HTTP/1.x, a folded or nameless header, a second Host, Origin or control header. */
static int req_parse(const char *b, size_t hn, req_t *r) {
    memset(r, 0, sizeof *r);
    for (size_t i = 0; i < hn; i++) {
        if (!b[i]) return -1;
        if (b[i] == '\r' && (i + 1 >= hn || b[i + 1] != '\n')) return -1;
        if (b[i] == '\n' && (i == 0 || b[i - 1] != '\r')) return -1;
    }
    const char *end = b + hn - 4;                       /* before the closing blank line */
    const char *le = crlf(b, end), *p = b;
    while (p < le && *p != ' ') p++;
    size_t ml = (size_t)(p - b);
    if (ml == 0 || ml >= sizeof r->method || p == le) return -1;
    for (size_t i = 0; i < ml; i++)
        if (b[i] < 'A' || b[i] > 'Z') return -1;
    memcpy(r->method, b, ml);
    const char *t = ++p;
    while (p < le && *p != ' ') p++;
    size_t tl = (size_t)(p - t);
    if (tl == 0 || tl >= sizeof r->target || p == le || t[0] != '/' || !printable(t, tl)) return -1;
    memcpy(r->target, t, tl);
    p++;
    if (le - p != 8 || (memcmp(p, "HTTP/1.1", 8) && memcmp(p, "HTTP/1.0", 8))) return -1;
    while (le < end) {
        const char *l = le + 2;
        le = crlf(l, end);
        const char *colon = memchr(l, ':', (size_t)(le - l));
        if (le == l || *l == ' ' || *l == '\t' || !colon || colon == l || !printable(l, (size_t)(colon - l))) return -1;
        const char *v = colon + 1;
        size_t vn = (size_t)(le - v);
        while (vn && (*v == ' ' || *v == '\t')) { v++; vn--; }
        while (vn && (v[vn - 1] == ' ' || v[vn - 1] == '\t')) vn--;
        size_t nn = (size_t)(colon - l);
        if (name_is(l, nn, "Host")) {
            if (r->host) return -1;
            r->host = v;
            r->host_n = vn;
        } else if (name_is(l, nn, "Origin")) {
            if (r->origin) return -1;
            r->origin = v;
            r->origin_n = vn;
        } else if (name_is(l, nn, "X-Tinkerglass-Control")) {
            if (r->control) return -1;
            r->control = v;
            r->control_n = vn;
        }
    }
    return 0;
}

static int all_digits(const char *p, size_t n) {
    if (!n) return 0;
    for (size_t i = 0; i < n; i++)
        if (p[i] < '0' || p[i] > '9') return 0;
    return 1;
}

/* The plan's rule: the link's address, with or without a port, and nothing after it. */
static int host_ok(const char *h, size_t n, const char *ip) {
    size_t il = strlen(ip);
    if (!h || !il || n < il || memcmp(h, ip, il)) return 0;
    if (n == il) return 1;
    return h[il] == ':' && n - il - 1 <= 5 && all_digits(h + il + 1, n - il - 1);
}

/* https://<anything>, or http://localhost or http://127.0.0.1 with or without a port. */
static int cors_ok(const char *o, size_t n) {
    if (n == 0 || n >= ORIGIN_MAX || !printable(o, n)) return 0;
    if (n > 8 && !memcmp(o, "https://", 8)) return 1;
    static const char local[] = "http://localhost", loop[] = "http://127.0.0.1";
    size_t at;
    if (n >= sizeof local - 1 && !memcmp(o, local, sizeof local - 1)) at = sizeof local - 1;
    else if (n >= sizeof loop - 1 && !memcmp(o, loop, sizeof loop - 1)) at = sizeof loop - 1;
    else return 0;
    if (n == at) return 1;
    return o[at] == ':' && n - at - 1 <= 5 && all_digits(o + at + 1, n - at - 1);
}

/* The first key=<digits> of the query: 1 with *out set, 0 when absent, -1 when not a number up to max. */
static int query_u(const char *target, const char *key, uint64_t max, uint64_t *out) {
    const char *q = strchr(target, '?');
    size_t kl = strlen(key);
    for (q = q ? q + 1 : ""; *q;) {
        const char *amp = strchrnul(q, '&');
        if ((size_t)(amp - q) > kl && !memcmp(q, key, kl) && q[kl] == '=') {
            const char *v = q + kl + 1;
            size_t vn = (size_t)(amp - v);
            if (!all_digits(v, vn) || vn > 20) return -1;
            uint64_t x = 0;
            for (size_t i = 0; i < vn; i++) {
                uint64_t d = (uint64_t)(v[i] - '0');
                if (d > max || x > (max - d) / 10) return -1;
                x = x * 10 + d;
            }
            *out = x;
            return 1;
        }
        if (!*amp) break;
        q = amp + 1;
    }
    return 0;
}

/* The first key=<value> of the query: 1 with out set, 0 when absent, -1 when empty, too long or not printable. */
static int query_str(const char *target, const char *key, char *out, size_t cap) {
    const char *q = strchr(target, '?');
    size_t kl = strlen(key);
    for (q = q ? q + 1 : ""; *q;) {
        const char *amp = strchrnul(q, '&');
        if ((size_t)(amp - q) > kl && !memcmp(q, key, kl) && q[kl] == '=') {
            const char *v = q + kl + 1;
            size_t vn = (size_t)(amp - v);
            if (!vn || vn >= cap || !printable(v, vn)) return -1;
            memcpy(out, v, vn);
            out[vn] = 0;
            return 1;
        }
        if (!*amp) break;
        q = amp + 1;
    }
    return 0;
}

/* /cast/stream's src (0 the liveview, the default; 1 auto; 2 analog), the analog picture's codec (jpeg,
 * the default, or h264; pick=1: picked by hand, CAST_CODEC_PICK) and fps (30, the default, or 60). -1 when
 * any is something else. */
static int stream_choice(const char *target, int *mode, int *codec, int *fps) {
    char v[12];
    *mode = 0;
    *codec = CAST_CODEC_JPEG;
    uint64_t f = 0;
    if (query_u(target, "fps", TG_JPEG_FPS_HIGH, &f) < 0) return -1;
    if (f && f != TG_JPEG_FPS && f != TG_JPEG_FPS_HIGH) return -1;
    *fps = (int)f;
    uint64_t pick = 0;
    if (query_u(target, "pick", 1, &pick) < 0) return -1;
    int k = query_str(target, "src", v, sizeof v);
    if (k < 0) return -1;
    if (k > 0) {
        if (!strcmp(v, "auto")) *mode = 1;
        if (!strcmp(v, "analog")) *mode = 2;
        if (*mode == 0 && strcmp(v, "h264")) return -1;
    }
    k = query_str(target, "codec", v, sizeof v);
    if (k < 0) return -1;
    if (k > 0 && !strcmp(v, "h264")) *codec = CAST_CODEC_H264;
    if (k > 0 && *codec != CAST_CODEC_H264 && strcmp(v, "jpeg")) return -1;
    if (pick && k > 0) *codec |= CAST_CODEC_PICK;
    return 0;
}

/* ---- the endpoints --------------------------------------------------------------------------- */

static const char *format_json(const cast_state_t *s) {
    if (!s->live) return "null";
    if (s->pixfmt == SCREENCAST_PIXFMT_NV12) return "\"nv12\"";
    if (s->pixfmt == SCREENCAST_PIXFMT_MJPEG) return "\"mjpeg\"";
    return "\"h264\"";
}

/* the codec viewers get now, in words a page shows */
static const char *codec_json(const cast_state_t *s) {
    if (!s->live) return "null";
    if (s->pixfmt == SCREENCAST_PIXFMT_NV12) return "\"nv12\"";
    if (s->pixfmt == SCREENCAST_PIXFMT_MJPEG) return "\"jpeg\"";
    return "\"h264\"";
}

static const char *picture_json(const cast_state_t *s) {
    if (!s->live) return "null";
    if (s->src == CAST_DRONE) return "\"drone\"";
    if (s->src == CAST_ANALOG) return "\"analog\"";
    return "\"liveview\"";
}

static void api_cast(io_t *io, const char *origin) {
    cast_state_t s;
    cast_state(&s);
    cast_peer p[16];
    int n = cast_peers(p, (int)(sizeof p / sizeof p[0]));
    int usb = 0;
    for (int i = 0; i < n; i++) usb |= !strcmp(p[i].kind, "USB");
    char body[512];
    int k = snprintf(body, sizeof body,
                     "{\"app\":\"screencast\",\"version\":\"%s\",\"wire\":%u,\"state\":\"%s\",\"source\":%s,\"codec\":%s,\"picture\":%s,"
                     "\"w\":%d,\"h\":%d,\"fps\":%d,\"viewers\":%d,\"viewers_max\":%d,\"usb\":%s,"
                     "\"stream\":\"/cast/stream\",\"raw\":\"/cast/live.h264\"}",
                     TG_HTTP_APP_VERSION, (unsigned)SCREENCAST_VERSION, s.live ? "live" : "idle", format_json(&s), codec_json(&s),
                     picture_json(&s),
                     s.w, s.h, s.fps,
                     s.viewers, TG_CAST_NET_VIEWERS_MAX, usb ? "true" : "false");
    if (k > 0 && (size_t)k < sizeof body) answer(io, 200, "application/json", origin, body, (size_t)k);
}

static void api_ping(io_t *io, const char *target, const char *origin) {
    uint64_t t = 0;
    if (query_u(target, "t", (uint64_t)1 << 53, &t) < 0) {
        answer_text(io, 400, origin, "t is a number\n");
        return;
    }
    char body[96];
    int k = snprintf(body, sizeof body, "{\"t\":%llu,\"device_us\":%llu}", (unsigned long long)t, (unsigned long long)now_us());
    if (k > 0 && (size_t)k < sizeof body) answer(io, 200, "application/json", origin, body, (size_t)k);
}

/* GET /cast/audience: the tiles the Analog mod's Audience view shows; 404 while it does not run. */
static void api_audience(io_t *io, const char *origin) {
    char body[1536];
    int k = audience_json(body, sizeof body, NULL);
    if (k > 0) answer(io, 200, "application/json", origin, body, (size_t)k);
    else answer_text(io, 404, origin, "no audience\n");
}

/* POST /cast/audience/pick?slot=N changes what the goggles show, so it takes what the Network mod's control
 * routes take of a browser (X-Tinkerglass-Control: 1: a page on another origin cannot send it without a
 * preflight, which this bridge never answers) and an Origin, when sent, that is this page's own. The bridge
 * has no PIN: its stream is open to the link by design. */
static void api_audience_pick(io_t *io, const req_t *rq, const char *target, const char *origin) {
    if (!rq->control || rq->control_n != 1 || rq->control[0] != '1') {
        answer_text(io, 403, origin, "forbidden\n");
        return;
    }
    if (rq->origin) {
        char want[ORIGIN_MAX];
        int k = snprintf(want, sizeof want, "http://%.*s", (int)rq->host_n, rq->host);
        if (k <= 0 || (size_t)k >= sizeof want || rq->origin_n != (size_t)k || memcmp(rq->origin, want, (size_t)k)) {
            answer_text(io, 403, origin, "forbidden\n");
            return;
        }
    }
    uint64_t slot = 0;
    if (query_u(target, "slot", TG_AUDIENCE_API_TILES_MAX - 1, &slot) <= 0) {
        answer_text(io, 400, origin, "slot is the tile's number\n");
        return;
    }
    switch (audience_pick((unsigned)slot)) {
    case AUDIENCE_PICKED: answer(io, 204, "text/plain; charset=utf-8", origin, NULL, 0); break;
    case AUDIENCE_NONE: answer_text(io, 404, origin, "no audience\n"); break;
    case AUDIENCE_BAD_SLOT: answer_text(io, 400, origin, "slot is the tile's number\n"); break;
    default: answer_text(io, 503, origin, "the audience did not take it\n"); break;
    }
}

static void viewer_page(io_t *io, const char *origin) {
    char def[256];
    const char *path = getenv("TG_VIEWER_FILE");
    if (!path || !*path) {
        snprintf(def, sizeof def, "%s/mods/screencast/assets/viewer.html", TG_PATH_CURRENT);
        path = def;
    }
    static const char missing[] = "the viewer page is not installed\n";
    int f = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (f < 0 || fstat(f, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > TG_VIEWER_BYTES) {
        if (f >= 0) close(f);
        answer_text(io, 404, origin, missing);
        return;
    }
    size_t size = (size_t)st.st_size, got = 0;
    char *page = malloc(size);
    while (page && got < size) {
        ssize_t r = read(f, page + got, size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(f);
    if (got == size) answer(io, 200, "text/html; charset=utf-8", origin, page, size);
    else answer_text(io, 404, origin, missing);
    free(page);
}

static void finish_stream(io_t *io, const char *end) {
    if (stopping()) {
        end = "the bridge was stopped";
        io->close_by = now_us() + CLOSE_MS * 1000ull;
    }
    io_done(io, end);
}

/* Queueing in the link shows as round trips above the recent best (rtt_queued); the analog source then
 * lowers its bitrate (rate.c). Checked every link_check_ms. */
typedef struct { uint64_t next_us; rtt_watch_t rtt; } link_watch_t;

static void link_watch(link_watch_t *w, int fd) {
    const uint64_t now = now_us();
    if (now < w->next_us) return;
    w->next_us = now + TG_JPEG_LINK_CHECK_MS * 1000u;
    struct tcp_info ti;
    socklen_t n = sizeof ti;
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &n) < 0 || !ti.tcpi_rtt) return;
    if (rtt_queued(&w->rtt, now, ti.tcpi_rtt, ti.tcpi_rttvar)) rate_link_congested();
}

/* GET /cast/stream: INFO, the same FRAM and STAT records as the wire, DONE when this viewer ends.
 * src=h264 (default): the liveview; src=analog: the clean analog picture (JPEG, or H.264 with a
 * hardware encoder); src=auto: the analog picture when it is there, else the liveview. A connection
 * drops frames while its socket is full so it never queues stale pictures. */
static void stream_session(io_t *io, const char *peer, uint32_t nonce, const char *origin, int src_mode, int codec,
                           int want_fps) {
    if (answer_head(io, 200, "application/octet-stream", -1, origin) < 0) return;
    char why[200] = "";
    cast_viewer *v = NULL;
    if (src_mode != 0) v = cast_join_source("HTTP", peer, CAST_ANALOG, codec, 0, want_fps, why, sizeof why);
    if (!v && (src_mode == 0 || src_mode == 1)) {
        why[0] = 0;
        v = cast_join_source("HTTP", peer, CAST_LIVEVIEW, 0, 0, 0, why, sizeof why);
    }
    uint32_t pixfmt = SCREENCAST_PIXFMT_H264;
    if (v) pixfmt = cast_pixfmt(v);
    if (!v && src_mode == 2) pixfmt = SCREENCAST_PIXFMT_MJPEG;
    int w = 0, h = 0, fps = TG_LIVEVIEW_FPS_HINT;
    if (v) cast_info(v, &w, &h, &fps);
    /* the newest frame once the last is nearly out, so a slow link drops frames rather than queueing them */
    int one = 1, lowat = TG_JPEG_NOTSENT_LOWAT_BYTES;
    (void)setsockopt(io->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    (void)setsockopt(io->fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof lowat);
    io->stall_ms = TG_JPEG_WRITE_STALL_MS;
    /* JPEG frames stand alone: a viewer always gets the newest, and one that asked for fewer frames than
     * the source makes (another viewer asked for more) gets every second. H.264 frames need the ones
     * before: a frame dropped for a full socket sends this viewer on to the next key frame, about a second
     * away on the liveview, so a short stall of the link waits in the source's ring first. */
    const int independent = pixfmt == SCREENCAST_PIXFMT_MJPEG;
    int pace = 0;
    if (independent && want_fps && want_fps < fps) pace = want_fps;
    if (io_info(io, nonce, w, h, pace ? pace : fps, pixfmt) < 0) {
        if (v) cast_leave(v);
        return;
    }
    if (!v) {
        io_done(io, why);
        return;
    }
    lv_counters_t cnt;
    cast_counters(v, &cnt);
    stat_acc_t acc;
    stat_reset(&acc, &cnt);
    uint32_t seq = 0;
    const char *end = "stopped";
    uint64_t paced_us = 0;
    link_watch_t lw = { 0, { 0, 0, 0 } };
    rtt_watch_init(&lw.rtt);
    uint64_t room_us = now_us();
    while (!stopping()) {
        link_watch(&lw, io->fd);
        cast_counters(v, &cnt);
        struct pollfd pf = { io->fd, POLLOUT, 0 };
        const int writable = poll(&pf, 1, 0) > 0;
        if (writable && io_stat(io, &acc, &cnt) < 0) { end = "the viewer stopped reading"; break; }
        if (writable) room_us = now_us();
        else if (!independent && now_us() - room_us < TG_CAST_NET_H264_WAIT_MS * 1000u) {
            (void)poll(&pf, 1, 20);
            continue;
        }
        cast_frame *f = NULL;
        if (independent) cast_skip_to_latest(v);
        int r = cast_next(v, &f, 20);
        if (r < 0) { end = cast_why(v); break; }
        if (r == 0) continue;
        if (pace && !pace_take(&paced_us, f->pts_us, pace)) {
            cast_unref(f);
            continue;
        }
        if (!writable && poll(&pf, 1, 0) <= 0) {
            cast_unref(f);
            cast_dropped_one(v);
            if (!independent) cast_restart(v);
            rate_link_congested();
            continue;
        }
        uint8_t head[12];
        wire_put64(head, f->pts_us);
        wire_put32(head + 8, seq++);
        uint64_t w0 = now_us();
        int bad = io_record(io, "FRAM", head, sizeof head, f->data, f->n) < 0;
        stat_frame(&acc, f->n, f->key, w0 > f->pts_us ? w0 - f->pts_us : 0, now_us() - w0);
        cast_unref(f);
        if (bad) { end = "the viewer stopped reading"; break; }
    }
    finish_stream(io, end);
    cast_leave(v);
}

/* GET /cast/live.h264: Annex B bytes from the next key frame; a refusal is 503 with its reason. */
static void live_session(io_t *io, const char *peer, const char *origin) {
    char why[200] = "";
    cast_viewer *v = cast_join("HTTP", peer, SCREENCAST_PIXFMT_H264, 0, 0, why, sizeof why);
    if (!v) {
        answer_text(io, 503, origin, why);
        return;
    }
    if (answer_head(io, 200, "video/h264", -1, origin) == 0) {
        while (!stopping()) {
            cast_frame *f = NULL;
            int r = cast_next(v, &f, 20);
            if (r < 0) break;
            if (r == 0) continue;
            int bad = io_write(io, f->data, f->n) < 0;
            cast_unref(f);
            if (bad) break;
        }
    }
    cast_leave(v);
}

static void serve_one(io_t *io, const char *peer, const char *ip) {
    char head[HEAD_MAX];
    int n = read_head(io->fd, head, sizeof head);
    if (n <= 0) return;
    req_t rq;
    if (req_parse(head, (size_t)n, &rq) < 0) {
        answer_text(io, 400, NULL, "bad request\n");
        return;
    }
    char origin[ORIGIN_MAX];
    const char *cors = NULL;
    if (rq.origin && cors_ok(rq.origin, rq.origin_n)) {
        memcpy(origin, rq.origin, rq.origin_n);
        origin[rq.origin_n] = 0;
        cors = origin;
    }
    if (!host_ok(rq.host, rq.host_n, ip)) {
        answer_text(io, 421, cors, "this bridge answers only on the link's address\n");
        return;
    }
    char path[TARGET_MAX];
    size_t pl = strcspn(rq.target, "?");
    memcpy(path, rq.target, pl);
    path[pl] = 0;
    if (!strcmp(rq.method, "POST") && !strcmp(path, "/cast/audience/pick")) {
        api_audience_pick(io, &rq, rq.target, cors);
        return;
    }
    if (strcmp(rq.method, "GET")) {
        answer_text(io, 405, cors, "this bridge is read-only: GET only\n");
        return;
    }
    uint64_t nonce = 0;
    if (!strcmp(path, "/")) viewer_page(io, cors);
    else if (!strcmp(path, "/api/cast")) api_cast(io, cors);
    else if (!strcmp(path, "/api/ping")) api_ping(io, rq.target, cors);
    else if (!strcmp(path, "/cast/audience")) api_audience(io, cors);
    else if (!strcmp(path, "/cast/stream")) {
        int mode, codec, fps;
        if (stream_choice(rq.target, &mode, &codec, &fps) < 0) {
            answer_text(io, 400, cors, "src is auto, analog or h264; codec is jpeg or h264; fps is 30 or 60; pick is 0 or 1\n");
            return;
        }
        if (query_u(rq.target, "nonce", 0xffffffffu, &nonce) < 0) answer_text(io, 400, cors, "nonce is a 32-bit number\n");
        else stream_session(io, peer, (uint32_t)nonce, cors, mode, codec, fps);
    } else if (!strcmp(path, "/cast/live.h264")) live_session(io, peer, cors);
    else answer_text(io, 404, cors, "no such resource\n");
}

/* bridge_listen's conn_fn: runs on a pool thread, owns fd. The address the client reached is the
 * listener's own, the link's address. */
static void http_conn(int fd, const char *peer) {
    struct sockaddr_in me;
    socklen_t ml = sizeof me;
    char ip[INET_ADDRSTRLEN] = "";
    if (getsockname(fd, (struct sockaddr *)&me, &ml) == 0 && me.sin_family == AF_INET) inet_ntop(AF_INET, &me.sin_addr, ip, sizeof ip);
    io_t io = { fd, 0, 0, 0 };
    serve_one(&io, peer, ip);
    shutdown(fd, SHUT_WR);
    uint64_t end = now_us() + 200000u;
    char b[256];
    for (uint64_t t = now_us(); t < end; t = now_us()) {
        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, (int)((end - t) / 1000) + 1) <= 0 || recv(fd, b, sizeof b, 0) <= 0) break;
    }
    close(fd);
}
