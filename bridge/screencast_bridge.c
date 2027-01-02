// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * screencast_bridge: goggles side of Screen Cast: the drone's video to PCs over USB or the network,
 * several viewers at once from one source subscription (fanout.c).
 *
 *   dji_media_server ── liveview channel (MDC, H.264) ──► liveview.c ──┐
 *   dji_media_server ── wireless-decoder channel (NV12) ─► drone.c ────┴─► fanout.c ring
 *                                                                             │ one thread per
 *                       a link stream (core.link) / TCP connections ──┘ viewer
 *
 * Started by a launch request (tg run screencast, the web panel, both through the control link): USB;
 * with --network (tg run screencast --serve) the network's link or, when none is up, nothing; with --stop
 * (tg run screencast --stop) it only stops a running bridge; or by a press on its page in More → tinkerglass → Mods ($TG_LAUNCHED_BY=menu): it stops a running bridge, or else serves on
 * the network mod's link when it is up or coming up (the Network switch), else USB. A bridge holds
 * $TG_RUN_DIR/bridge.lock for its lifetime; one that starts asks the holder to exit first.
 * USB: it offers a link stream (tg_stream.h: StreamOpen "screencast" on a link interface or over
 * ADB), writes its pid to $TG_RUN_DIR/ready, serves the first PC that opens it and exits: when
 * that PC leaves, or when none opens it and says HELO within FIRST_CLIENT_S each.
 * Network: the bridge reads the network mod's link with `network status` (net_ask.c; only the Network
 * switch starts or stops it), listens on TCP on the link's address and answers UDP discovery on its
 * interface (net.c), writes ready, and serves until stopped or idle without a viewer or discovery
 * request. The bridge leaves the display alone; it writes only its run dir.
 *
 * A network bridge serves one thread per connection (connections_max of them) and, on a `usb` request
 * file in its run directory, accepts the link stream and serves the PC that opens it as one
 * more viewer without ending the others (the next PC to open the stream takes its place); it stays while it serves the network. Wire format: bridge.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <net/if.h>
#include <dirent.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"
#include "fanout.h"
#include "net.h"
#include "net_ask.h"
#include "http.h"
#include "tg_contract.h"
#include "tg_status.h"
#include "tg_stream.h"

#define FIRST_CLIENT_S TG_LIMIT_SCREENCAST_FIRST_CLIENT_S      /* a PC opens the stream and says HELO within this each */
#define TAKEOVER_S TG_LIMIT_SCREENCAST_TAKEOVER_S              /* an older Screen Cast bridge has this long to exit */
#define SEND_STALL_MS TG_LIMIT_SCREENCAST_SEND_STALL_MS        /* the PC stopped reading: the session ends */
#define CONFIG_MAX 4096
#define NET_EXIT_MS (TG_NETWORK_API_HOLD_POLL_MS + TG_NETWORK_API_STOP_WAIT_MS)
_Static_assert(NET_EXIT_MS + TG_LIMIT_SCREENCAST_TAKEOVER_S * 1000 <= TG_LIMIT_LINK_READY_MAX_MS, "a USB launch outwaits a network bridge");
#define CLOSE_MS (TG_CAST_NET_STOP_MS / 4)       /* a stopped or replaced session's DONE: within the stop's grace, with close_stream */
#define MAX_CONNS TG_CAST_NET_CONNECTIONS_MAX

static FILE *g_log;
static char g_log_path[256];
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_int g_exit;              /* stop: set by the signal handler and by the main loop, read by every thread */
static volatile sig_atomic_t g_sig;    /* the signal itself, for net_current's wait */
static int g_lock = -1;
static pthread_mutex_t g_lock_mu = PTHREAD_MUTEX_INITIALIZER;   /* the lock file's content */
static atomic_int g_live_used;         /* DJI's client library ran in this process */
static atomic_int g_net_serving;       /* this bridge serves the network link */
static atomic_int g_usb_running;       /* our thread offers or serves the link stream */
static atomic_int g_usb_rc;            /* how that thread's last session ended: 0 or 1 */
static atomic_int g_usb_handback;      /* that thread's PC has left */
static atomic_int g_usb_again;         /* a usb request came during the hand-back: serve the next PC at once */
static char g_link_ip[INET_ADDRSTRLEN];/* the address the listeners are bound to (g_status_mu) */
static char g_net_portal[8];           /* the Network state's portal= port, empty when off (g_status_mu) */
static int g_net_port;                 /* the bound TCP port, for the waiting line (g_status_mu) */

uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

const char *tmp_path(const char *name) {
    static __thread char p[4][256];
    static __thread int i;
    const char *d = getenv("TG_RUN_DIR");
    char *out = p[i++ & 3];
    snprintf(out, sizeof p[0], "%s/%s", d && *d ? d : TG_PATH_RUN "/screencast", name);
    return out;
}

/* The bridge and its connection threads share the log. I7: the lines that reach /data are counted
 * across them, so a connection rate does not become a write rate. */
typedef struct { atomic_llong window_ms; atomic_int lines, left_out; } log_quota_t;
static log_quota_t *g_quota;

static int log_quota(void) {
    if (!g_quota) return -1;
    long long t = (long long)(now_us() / 1000), w = atomic_load(&g_quota->window_ms);
    int left = 0;
    if (t - w >= 60000 && atomic_compare_exchange_strong(&g_quota->window_ms, &w, t)) {
        atomic_store(&g_quota->lines, 0);
        left = atomic_exchange(&g_quota->left_out, 0);
    }
    if (atomic_fetch_add(&g_quota->lines, 1) < TG_CAST_NET_LOG_LINES_PER_MIN) return left;
    atomic_fetch_add(&g_quota->left_out, 1);
    return -1;
}

static int same_file(const struct stat *a, const struct stat *b) { return a->st_dev == b->st_dev && a->st_ino == b->st_ino; }

static void log_follow(void) {
    struct stat ours, cur;
    if (fstat(fileno(g_log), &ours) == 0 && lstat(g_log_path, &cur) == 0 && same_file(&ours, &cur)) return;
    int fd = open(g_log_path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "a");
    if (!f) {
        if (fd >= 0) close(fd);
        return;
    }
    fclose(g_log);
    g_log = f;
}

void vlog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_mu);
    fprintf(stderr, "[screencast] %s\n", buf);
    int left = g_log ? log_quota() : -1;
    if (left >= 0) {
        log_follow();
        unsigned long long t = now_us() / 1000;
        if (left) fprintf(g_log, "%llu (%d lines left out: over %d a minute)\n", t, left, TG_CAST_NET_LOG_LINES_PER_MIN);
        fprintf(g_log, "%llu %s\n", t, buf);
        fflush(g_log);
        struct stat ours, cur;
        int fd = fileno(g_log);
        struct flock lk = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
        if (fstat(fd, &ours) == 0 && ours.st_size > TG_LIMIT_LOG_BYTES) {
            if (fcntl(fd, F_SETLKW, &lk) == 0) {
                char prev[300];
                snprintf(prev, sizeof prev, "%s.1", g_log_path);
                if (lstat(g_log_path, &cur) == 0 && same_file(&ours, &cur)) rename(g_log_path, prev);
                lk.l_type = F_UNLCK;
                fcntl(fd, F_SETLK, &lk);
                log_follow();
            }
            if (fstat(fileno(g_log), &cur) != 0 || cur.st_size > TG_LIMIT_LOG_BYTES) {
                fclose(g_log);
                g_log = NULL;
            }
        }
    }
    pthread_mutex_unlock(&g_log_mu);
}

/* ---- Home's row and card -------------------------------------------------------------------- */

static char g_status[TG_HOME_STATUS_MAX];
static int g_status_closed;             /* the bridge is leaving: no thread writes the file again */
static uint64_t g_status_at;            /* when the file was last written */
static pthread_mutex_t g_status_mu = PTHREAD_MUTEX_INITIALIZER;
/* I7: viewers come and go at the rate of connections; the main loop's next pass writes what changed since */
#define STATUS_MIN_US 1000000u

static void status_put(int tone, const char *value, const char *detail, const char *shortv, int viewers, const char *peers) {
    static const char *const tones[] = { "grey", "green", "amber", "red", "blue" };
    char text[TG_HOME_STATUS_MAX], count[12] = "-";
    if (viewers > 0) snprintf(count, sizeof count, "%d", viewers);
    int self = tg_status_self(text, sizeof text);
    if (self < 0 || (size_t)self >= sizeof text) return;
    int n = snprintf(text + self, sizeof text - (size_t)self, "tone=%s\nvalue=%s\ndetail=%s\nshort=%s\npill=cast %s %s\n%s",
                     tones[tone], value, detail, shortv, tones[tone], count, peers);
    if (n < 0 || (size_t)n >= sizeof text - (size_t)self) return;
    n += self;
    pthread_mutex_lock(&g_status_mu);
    uint64_t t = now_us();
    if (g_status_closed || !strcmp(text, g_status) || (g_status_at && t - g_status_at < STATUS_MIN_US)) {
        pthread_mutex_unlock(&g_status_mu);
        return;
    }
    g_status_at = t;
    if (tg_status_store(tmp_path(TG_HOME_STATUS), text) == 0) memcpy(g_status, text, (size_t)n + 1);
    else vlog("cannot write the status: %s", strerror(errno));
    pthread_mutex_unlock(&g_status_mu);
}

static void status_remove(void) {
    pthread_mutex_lock(&g_status_mu);
    g_status_closed = 1;
    if (g_status[0]) unlink(tmp_path(TG_HOME_STATUS));
    g_status[0] = 0;
    pthread_mutex_unlock(&g_status_mu);
}

/* value=USB, LAN or USB + LAN; one viewer line per viewer (plan, "USB and network at once") */
static void status_update(void) {
    cast_peer p[16];
    int n = cast_peers(p, (int)(sizeof p / sizeof p[0]));
    int usb = 0, net = 0;
    char peers[TG_HOME_PEERS * 96] = "";
    size_t at = 0;
    for (int i = 0; i < n; i++) {
        int is_usb = !strcmp(p[i].kind, "USB");
        const char *label = is_usb ? "USB" : !strcmp(p[i].kind, "HTTP") ? "web" : "TCP";
        const char *fmt = p[i].pixfmt == SCREENCAST_PIXFMT_NV12 ? "NV12" : "H.264";
        usb |= is_usb;
        net |= !is_usb;
        if (i < TG_HOME_PEERS) {
            int k = snprintf(peers + at, sizeof peers - at, "viewer=%s\t%s %s\n", is_usb ? "USB" : p[i].addr, fmt, label);
            if (k > 0 && (size_t)k < sizeof peers - at) at += (size_t)k;
            else peers[at] = 0;
        }
    }
    char detail[TG_STATUS_TEXT];
    if (n) {
        snprintf(detail, sizeof detail, "%d watching", n);
        status_put(TG_TONE_GREEN, usb && net ? "USB + LAN" : usb ? "USB" : "LAN", detail, "Casting", n, peers);
    } else if (g_net_serving) {
        int web = bridge_listen_port(TG_HTTP_CONF_KEY);
        pthread_mutex_lock(&g_status_mu);
        if (web && g_net_portal[0]) snprintf(detail, sizeof detail, "http://%s or tg run screencast --discover", g_link_ip);
        else if (web) snprintf(detail, sizeof detail, "http://%s:%d or tg run screencast --discover", g_link_ip, web);
        else snprintf(detail, sizeof detail, "Waiting for a viewer on %s:%d", g_link_ip, g_net_port);
        pthread_mutex_unlock(&g_status_mu);
        status_put(TG_TONE_BLUE, "LAN", detail, "On", 0, "");
    } else {
        status_put(TG_TONE_BLUE, "USB", "Waiting for a PC", "On", 0, "");
    }
}

static void on_signal(int sig) { (void)sig; g_sig = 1; g_exit = 1; }
int stopping(void) { return g_exit; }

/* ---- io and records ------------------------------------------------------------------------- */

static int conn_waits(int ls) {
    struct pollfd pf = { ls, POLLIN, 0 };
    return ls > 0 && poll(&pf, 1, 0) == 1 && (pf.revents & POLLIN);
}

static int replaced(const io_t *io) { return io->ended && atomic_load(io->ended); }

int io_write(io_t *io, const void *data, size_t n) {
    const uint8_t *p = data;
    const uint32_t stall_ms = io->stall_ms ? io->stall_ms : SEND_STALL_MS;
    uint64_t deadline = now_us() + (uint64_t)stall_ms * 1000ull;
    while (n) {
        if (io->fd < 0 || io->broken) return -1;
        ssize_t w = send(io->fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w > 0) { p += w; n -= (size_t)w; deadline = now_us() + (uint64_t)stall_ms * 1000ull; continue; }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
        uint64_t t = now_us(), end = io->close_by && io->close_by < deadline ? io->close_by : deadline;
        if (t >= end || (!io->close_by && (g_exit || replaced(io)))) return -1;
        struct pollfd pf = { io->fd, POLLOUT, 0 };
        int ms = (int)((end - t) / 1000) + 1;
        poll(&pf, 1, io->ended && ms > 50 ? 50 : ms);       /* a newer PC is looked at every 50 ms */
    }
    return 0;
}

void wire_put32(uint8_t *p, uint32_t v) { v = htonl(v); memcpy(p, &v, 4); }
void wire_put64(uint8_t *p, uint64_t v) { wire_put32(p, (uint32_t)(v >> 32)); wire_put32(p + 4, (uint32_t)v); }
#define put32 wire_put32
#define put64 wire_put64
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return ntohl(v); }

/* one record: tag, a fixed head, then data; a partial record is never followed by another */
int io_record(io_t *io, const char tag[4], const uint8_t *head, size_t head_n, const uint8_t *data, size_t data_n) {
    if (io->broken) return -1;
    uint8_t pre[8];
    put32(pre, (uint32_t)(4 + head_n + data_n));
    memcpy(pre + 4, tag, 4);
    if (io_write(io, pre, sizeof pre) < 0 || (head_n && io_write(io, head, head_n) < 0) || (data_n && io_write(io, data, data_n) < 0)) {
        io->broken = 1;
        return -1;
    }
    return 0;
}

/* ---- a connection --------------------------------------------------------------------------- */

typedef struct conn {
    io_t io;
    uint8_t rx[4096];
    size_t rx_n;
    char peer[INET_ADDRSTRLEN];
    const char *kind;           /* "USB", "TCP", "HTTP" */
    int helo_s;                 /* a PC says HELO within this, else the connection closes and no viewer was ever placed */
    cast_viewer *cv;
    uint32_t nonce, pixfmt;
    int w, h, fps;
    int req_scale, req_fps;
    int quit;                   /* QUIT or a refused second HELO */
    int done_sent;
    uint32_t seq;
    stat_acc_t acc;
} conn_t;

static atomic_int g_conn_count;

void stat_reset(stat_acc_t *a, const lv_counters_t *src) {
    memset(a, 0, sizeof *a);
    a->due = src->t + 1000000u;
    a->in0 = src->callbacks;
    a->drop0 = src->dropped;
}

void stat_frame(stat_acc_t *a, size_t n, int key, uint64_t lag, uint64_t write_us) {
    a->minb = a->sent && a->minb < n ? a->minb : (uint32_t)n;
    if (n > a->maxb) a->maxb = (uint32_t)n;
    a->sent++;
    a->bytes += (uint32_t)n;
    a->keys += (uint32_t)key;
    a->lag += lag;
    if (write_us > a->wmax) a->wmax = (uint32_t)write_us;
}

int io_stat(io_t *io, stat_acc_t *a, const lv_counters_t *src) {
    uint64_t t = src->t, in = src->callbacks, dropped = src->dropped;
    uint32_t queue = src->queue;
    if (t < a->due) return 0;
    uint8_t b[SCREENCAST_STAT_BODY];
    uint32_t ms = (uint32_t)((t - (a->due - 1000000u)) / 1000u);
    put64(b, t);
    put32(b + 8, ms);
    put32(b + 12, (uint32_t)(in - a->in0));
    put32(b + 16, a->sent);
    put32(b + 20, (uint32_t)(dropped - a->drop0));
    put32(b + 24, queue);
    put32(b + 28, a->bytes);
    put32(b + 32, a->minb);
    put32(b + 36, a->maxb);
    put32(b + 40, a->keys);
    put32(b + 44, a->sent ? (uint32_t)(a->lag / a->sent) : 0);
    put32(b + 48, a->wmax);
    int r = io_record(io, "STAT", b, sizeof b, NULL, 0);
    stat_reset(a, src);
    return r;
}

int io_info(io_t *io, uint32_t nonce, int w, int h, int fps, uint32_t pixfmt) {
    uint8_t info[SCREENCAST_INFO_BODY];
    put32(info, SCREENCAST_VERSION);
    put32(info + 4, nonce);
    put32(info + 8, (uint32_t)w);
    put32(info + 12, (uint32_t)h);
    put32(info + 16, (uint32_t)fps);
    put32(info + 20, pixfmt);
    return io_record(io, "INFO", info, sizeof info, NULL, 0);
}

void io_done(io_t *io, const char *why) {
    io_record(io, "DONE", (const uint8_t *)why, strlen(why), NULL, 0);
}

static int send_info(conn_t *c, uint32_t nonce) { return io_info(&c->io, nonce, c->w, c->h, c->fps, c->pixfmt); }
static void usb_left(conn_t *c);
static void send_done(conn_t *c, const char *why) {
    usb_left(c);                /* first: the PC that reads this may ask for the stream again at once */
    io_done(&c->io, why);
}

/* bytes from the PC, buffered: 1 added, 0 nothing within ms, -1 the stream ended */
static int rx_more(conn_t *c, int ms) {
    if (c->rx_n == sizeof c->rx) return -1;
    struct pollfd pf = { c->io.fd, POLLIN, 0 };
    int r = poll(&pf, 1, ms);
    if (r < 0) return errno == EINTR ? 0 : -1;
    if (r == 0) return 0;
    ssize_t n = recv(c->io.fd, c->rx + c->rx_n, sizeof c->rx - c->rx_n, 0);
    if (n < 0) return errno == EINTR || errno == EAGAIN ? 0 : -1;
    if (n == 0) return -1;
    c->rx_n += (size_t)n;
    return 1;
}

static void rx_drop(conn_t *c, size_t n) {
    memmove(c->rx, c->rx + n, c->rx_n - n);
    c->rx_n -= n;
}

/* Skip the bytes before a HELO (an earlier session's leftovers); its body, or -1. */
static int await_hello(conn_t *c, uint8_t body[SCREENCAST_HELO_BODY], uint64_t deadline) {
    static const uint8_t magic[8] = { 0, 0, 0, 4 + SCREENCAST_HELO_BODY, 'H', 'E', 'L', 'O' };
    size_t skipped = 0;
    while (!g_exit) {
        size_t at = 0;
        while (at + sizeof magic <= c->rx_n && memcmp(c->rx + at, magic, sizeof magic)) at++;
        if (at + sizeof magic <= c->rx_n) {
            if (at) { skipped += at; rx_drop(c, at); }
            if (sizeof magic + SCREENCAST_HELO_BODY <= c->rx_n) {
                memcpy(body, c->rx + sizeof magic, SCREENCAST_HELO_BODY);
                rx_drop(c, sizeof magic + SCREENCAST_HELO_BODY);
                if (skipped) vlog("skipped %zu bytes before HELO", skipped);
                return 0;
            }
        } else if (c->rx_n >= sizeof magic) {
            size_t keep = sizeof magic - 1;
            skipped += c->rx_n - keep;
            rx_drop(c, c->rx_n - keep);
        }
        uint64_t t = now_us();
        if (t >= deadline || replaced(&c->io)) return -1;
        uint64_t left = (deadline - t) / 1000 + 1;
        if (rx_more(c, (int)(left < 100 ? left : 100)) < 0) return -1;     /* a stop is looked at every 100 ms */
    }
    return -1;
}

static int rx_record(conn_t *c, char tag[4], uint8_t *body, size_t cap, size_t *len) {
    if (c->rx_n < 8) return 0;
    uint32_t n = get32(c->rx);
    if (n < 4 || n - 4 > cap) return -1;
    if (c->rx_n < 4 + (size_t)n) return 0;
    memcpy(tag, c->rx + 4, 4);
    *len = n - 4;
    memcpy(body, c->rx + 8, *len);
    rx_drop(c, 4 + n);
    return 1;
}

/* A HELO after the accepted one: same request -> its own INFO, the stream resuming at a key frame;
 * another request ends the session (the plan's rule: one source, one shape). */
/* 1: this connection is over (its DONE went out here) */
static int second_hello(conn_t *c, const uint8_t *body) {
    uint32_t pixfmt = get32(body + 8) ? get32(body + 8) : SCREENCAST_PIXFMT_H264, scale = get32(body + 12), fps = get32(body + 16);
    uint32_t run_scale = (uint32_t)cast_scale(c->cv);
    int same = get32(body) == SCREENCAST_VERSION && pixfmt == c->pixfmt &&
               (pixfmt == SCREENCAST_PIXFMT_H264 ? !scale && !fps
                : (!scale || scale == run_scale) && (!fps || fps == (uint32_t)c->fps));
    if (!same) {
        send_info(c, get32(body + 4));
        vlog("the PC asked again with other settings: ending its session");
        send_done(c, "the PC asked again with other settings: start the cast again");
        c->done_sent = 1;
        return 1;
    }
    vlog("a new HELO with the same request: answering it");
    cast_restart(c->cv);
    if (send_info(c, get32(body + 4)) < 0) {
        send_done(c, "the PC stopped reading");
        c->done_sent = 1;
        return 1;
    }
    return 0;
}


/* PING, QUIT and a later HELO, without waiting. 1: the session is over (a DONE went out). */
static int handle_pc(conn_t *c) {
    char tag[4];
    uint8_t body[64];
    size_t len;
    int r;
    while (rx_more(c, 0) > 0) {}
    while ((r = rx_record(c, tag, body, sizeof body, &len)) == 1) {
        if (!memcmp(tag, "PING", 4) && len >= 8) {
            uint8_t pong[16];
            memcpy(pong, body, 8);
            put64(pong + 8, now_us());
            if (io_record(&c->io, "PONG", pong, sizeof pong, NULL, 0) < 0) {
                send_done(c, "the PC stopped reading");
                c->done_sent = 1;
                return 1;
            }
        } else if (!memcmp(tag, "QUIT", 4)) {
            /* a QUIT followed by a HELO in what has arrived is an earlier session's: the
             * later PC's cast goes on */
            c->quit = 1;
        } else if (!memcmp(tag, "HELO", 4) && len == SCREENCAST_HELO_BODY) {
            c->quit = 0;
            if (second_hello(c, body)) return 1;
        }
    }
    if (c->quit) {
        send_done(c, "the PC quit");
        c->done_sent = 1;
        return 1;
    }
    if (r < 0) {
        send_done(c, "malformed record from the PC");
        c->done_sent = 1;
        return 1;
    }
    struct pollfd pf = { c->io.fd, POLLIN, 0 };
    if (poll(&pf, 1, 0) == 1 && rx_more(c, 0) < 0) {
        send_done(c, "the PC is gone");
        c->done_sent = 1;
        return 1;
    }
    return 0;
}

/* ---- the PCs on the link stream ------------------------------------------------------------- */

/* One of them watches. Another that opens the stream takes its place once it said HELO and has its INFO; until then, and
 * when it never does (gone, silent, refused: also for asking for the other source), the one that watches notices nothing. */
#define USB_PCS 4
typedef struct {
    conn_t c;
    int used;               /* g_usb_mu */
    int watching;           /* g_usb_mu: it has its INFO */
    _Atomic int ended;      /* another took its place */
    int left;               /* g_usb_mu: its session is over */
    int done;               /* g_usb_mu: its thread is through with it */
} usb_pc_t;
static usb_pc_t g_usb_pcs[USB_PCS];
static pthread_mutex_t g_usb_mu = PTHREAD_MUTEX_INITIALIZER;

/* c has its INFO and watches: the others that did are ended, and a first PC that used its longer time for HELO
 * (FIRST_CLIENT_S) without a word. Nothing when another took c's place meanwhile. */
static void usb_take(conn_t *c) {
    pthread_mutex_lock(&g_usb_mu);
    for (int i = 0; i < USB_PCS && !replaced(&c->io); i++) {
        usb_pc_t *p = &g_usb_pcs[i];
        if (&p->c == c) p->watching = 1;
        else if (p->used && !p->left && (p->watching || p->c.helo_s > TG_CAST_NET_HELLO_S)) atomic_store(&p->ended, 1);
    }
    pthread_mutex_unlock(&g_usb_mu);
}

/* c's session is over; a request for the stream from now on is for the next PC. */
static void usb_left(conn_t *c) {
    if (!c->io.ended) return;
    int more = 0;
    pthread_mutex_lock(&g_usb_mu);
    for (int i = 0; i < USB_PCS; i++) {
        if (&g_usb_pcs[i].c == c) g_usb_pcs[i].left = 1;
        more |= g_usb_pcs[i].used && !g_usb_pcs[i].left;
    }
    if (!more) atomic_store(&g_usb_handback, 1);
    pthread_mutex_unlock(&g_usb_mu);
}

static int hung_up(int fd) {
    struct pollfd pf = { fd, 0, 0 };
    return poll(&pf, 1, 0) == 1 && (pf.revents & (POLLHUP | POLLERR));
}

/* One viewer on one connection (a link stream or TCP). The caller closes the fd. */
static void session(conn_t *c) {
    uint8_t h[SCREENCAST_HELO_BODY];
    c->quit = 0;
    if (await_hello(c, h, now_us() + (uint64_t)c->helo_s * 1000000ull) < 0) {
        vlog(g_exit ? "stopped" : replaced(&c->io) ? "no HELO, and another PC watches" : "no PC within %d s", c->helo_s);
        return;
    }
    uint32_t version = get32(h), nonce = get32(h + 4), pixfmt = get32(h + 8), scale = get32(h + 12), fps = get32(h + 16);
    if (!pixfmt) pixfmt = SCREENCAST_PIXFMT_H264;
    char why[200] = "";
    if (version != SCREENCAST_VERSION) {
        snprintf(why, sizeof why, "the PC speaks protocol %u, this bridge %u: update the mods or the PC side",
                 version, SCREENCAST_VERSION);
    } else if (pixfmt == SCREENCAST_PIXFMT_H264 && (scale || fps)) {
        snprintf(why, sizeof why, "the liveview stream has the size and rate the goggles encode it at: scale and fps must be 0");
    } else if (pixfmt != SCREENCAST_PIXFMT_H264 && pixfmt != SCREENCAST_PIXFMT_NV12) {
        snprintf(why, sizeof why, "unsupported request: format %u, scale %u, %u fps", pixfmt, scale, fps);
    }
    c->nonce = nonce;
    c->pixfmt = pixfmt;
    c->req_scale = (int)scale;
    c->req_fps = (int)fps;
    if (!why[0] && c->io.ended && hung_up(c->io.fd)) {
        vlog("the PC left right after its HELO");
        return;
    }
    if (!why[0]) c->cv = cast_join(c->kind, c->peer, pixfmt, (int)scale, (int)fps, why, sizeof why);
    if (c->cv) {
        cast_info(c->cv, &c->w, &c->h, &c->fps);
    } else {
        c->w = c->h = 0;
        c->fps = pixfmt == SCREENCAST_PIXFMT_NV12 ? (fps ? (int)fps : 30) : TG_LIVEVIEW_FPS_HINT;
    }
    if (send_info(c, nonce) < 0) {
        vlog("the PC is not reading");
        if (c->cv) cast_leave(c->cv);
        c->cv = NULL;
        return;
    }
    if (!c->cv) {
        vlog("%s", why);
        send_done(c, why);
        return;
    }
    if (c->io.ended) usb_take(c);
    atomic_store(&g_live_used, 1);
    status_update();
    if (c->pixfmt == SCREENCAST_PIXFMT_H264) vlog("casting the liveview stream, H.264 %dx%d", c->w, c->h);
    else vlog("casting the drone's picture, NV12 %dx%d at up to %d fps", c->w, c->h, c->fps);

    lv_counters_t cnt;
    cast_counters(c->cv, &cnt);
    stat_reset(&c->acc, &cnt);
    unsigned long sent = 0, dropped = cnt.dropped;
    uint64_t bytes = 0, delay = 0, report = now_us() + 5000000u;
    uint32_t seq = 0;
    const char *end = "stopped";
    while (!g_exit && !replaced(&c->io)) {
        if (handle_pc(c)) break;
        cast_counters(c->cv, &cnt);
        if (io_stat(&c->io, &c->acc, &cnt) < 0) { end = "the PC stopped reading"; break; }
        cast_frame *f = NULL;
        int r = cast_next(c->cv, &f, 20);
        if (r < 0) { end = cast_why(c->cv); break; }
        if (r == 0) continue;
        uint8_t head[12];
        put64(head, f->pts_us);
        put32(head + 8, seq++);
        uint64_t w0 = now_us();
        int bad = io_record(&c->io, "FRAM", head, sizeof head, f->data, f->n) < 0;
        stat_frame(&c->acc, f->n, f->key, now_us() - f->pts_us, now_us() - w0);
        delay += now_us() - f->pts_us;
        bytes += f->n;
        sent++;
        cast_unref(f);
        if (bad) { end = "the PC stopped reading"; break; }
        if (now_us() >= report) {
            unsigned long d = cnt.dropped;
            vlog("%lu frames, %.1f Mbit/s in 5 s, %.1f ms from the source to the write, %lu dropped", sent,
                 (double)bytes * 8 / 5e6, sent ? (double)delay / (double)sent / 1000.0 : 0.0, d - dropped);
            dropped = d;
            sent = 0;
            bytes = delay = 0;
            report = now_us() + 5000000u;
        }
    }
    if (c->done_sent) {
        vlog("session ended: %s", end);
        cast_leave(c->cv);
        c->cv = NULL;
        status_update();
        return;
    }
    const int taken = replaced(&c->io);
    if (g_exit) end = "the bridge was stopped";
    else if (taken) end = "a newer viewer took the USB stream";
    vlog("session ended: %s", end);
    if (g_exit || taken) c->io.close_by = now_us() + CLOSE_MS * 1000ull;
    send_done(c, end);
    cast_leave(c->cv);
    c->cv = NULL;
    status_update();
}

/* ---- connection threads --------------------------------------------------------------------- */

static void close_stream(int fd) {
    shutdown(fd, SHUT_WR);
    uint64_t end = now_us() + 500000u;
    char b[512];
    for (uint64_t t = now_us(); t < end; t = now_us()) {
        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, (int)((end - t) / 1000) + 1) <= 0 || recv(fd, b, sizeof b, 0) <= 0) break;
    }
}

/* A detached thread with SIGTERM and SIGINT blocked, so the main loop's wait is the one they interrupt. */
static int thread_start(void *(*fn)(void *), void *arg) {
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    sigset_t blk, old;
    sigemptyset(&blk);
    sigaddset(&blk, SIGTERM);
    sigaddset(&blk, SIGINT);
    pthread_sigmask(SIG_BLOCK, &blk, &old);
    pthread_t t;
    int rc = pthread_create(&t, &at, fn, arg);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    pthread_attr_destroy(&at);
    return rc;
}

/* A TCP viewer: the cast protocol over the connection. */
static void tcp_conn(int fd, const char *peer) {
    conn_t c;
    memset(&c, 0, sizeof c);
    c.io.fd = fd;
    c.kind = "TCP";
    c.helo_s = TG_CAST_NET_HELLO_S;
    snprintf(c.peer, sizeof c.peer, "%s", peer);
    session(&c);
    close_stream(fd);
    close(fd);
}

typedef struct { int fd; char peer[INET_ADDRSTRLEN]; conn_fn fn; } task_t;

static void *task_thread(void *arg) {
    task_t t = *(task_t *)arg;
    free(arg);
    t.fn(t.fd, t.peer);
    atomic_fetch_sub(&g_conn_count, 1);
    status_update();
    return NULL;
}

/* A thread from the pool of connections_max for fn(fd, peer), which closes fd. Over the cap the
 * connection is closed unanswered. */
static void spawn_conn(int fd, const char *peer, conn_fn fn) {
    int n = atomic_load(&g_conn_count);
    while (n < MAX_CONNS && !atomic_compare_exchange_weak(&g_conn_count, &n, n + 1)) {}
    if (n >= MAX_CONNS) {
        vlog("too many connections: dropped one");
        close(fd);
        return;
    }
    task_t *t = calloc(1, sizeof *t);
    if (t) {
        t->fd = fd;
        t->fn = fn;
        snprintf(t->peer, sizeof t->peer, "%s", peer ? peer : "");
        int rc = thread_start(task_thread, t);
        if (rc == 0) return;
        vlog("cannot start a connection thread: %s", strerror(rc));
        free(t);
    }
    atomic_fetch_sub(&g_conn_count, 1);
    close(fd);
}

/* ---- the lock file and the ready marker ----------------------------------------------------- */

/* bridge.lock says what this bridge serves: usb, net or usb+net */
static void lock_mode_update(void) {
    pthread_mutex_lock(&g_lock_mu);
    int usb = atomic_load(&g_usb_running), net = atomic_load(&g_net_serving);
    const char *m = usb && net ? "usb+net\n" : net ? "net\n" : "usb\n";
    size_t n = strlen(m);
    if (pwrite(g_lock, m, n, 0) != (ssize_t)n || ftruncate(g_lock, (off_t)n) < 0)
        vlog("cannot write %s: %s", TG_FILE_SCREENCAST_LOCK, strerror(errno));
    pthread_mutex_unlock(&g_lock_mu);
}

/* the app-ready marker stands while this bridge serves anything: the network, the USB interface */
static pthread_mutex_t g_ready_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_ready_users;
static char g_ready[300];

/* ---- the link stream ------------------------------------------------------------------------ */

static pid_t read_pid(const char *path) {
    char b[16] = "";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    (void)!read(fd, b, sizeof b - 1);
    close(fd);
    return (pid_t)atoi(b);
}

static int pid_write(char *path, size_t n, const char *name) {
    snprintf(path, n, "%s", tmp_path(name));
    char tmp[310], b[16];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int len = snprintf(b, sizeof b, "%d\n", (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int ok = fd >= 0 && write(fd, b, (size_t)len) == len;
    if (fd >= 0 && close(fd) < 0) ok = 0;
    if (!ok || rename(tmp, path) < 0) {
        vlog("cannot write %s: %s", path, strerror(errno));
        unlink(tmp);
        path[0] = 0;
        return -1;
    }
    return 0;
}

static void pid_remove(const char *path) {
    if (path[0] && read_pid(path) == getpid()) unlink(path);
}

static int ready_hold(void) {
    pthread_mutex_lock(&g_ready_mu);
    int rc = g_ready_users == 0 ? pid_write(g_ready, sizeof g_ready, TG_FILE_APP_READY) : 0;
    if (rc == 0) g_ready_users++;
    pthread_mutex_unlock(&g_ready_mu);
    return rc;
}

static void ready_release(void) {
    pthread_mutex_lock(&g_ready_mu);
    if (g_ready_users > 0 && --g_ready_users == 0) pid_remove(g_ready);
    pthread_mutex_unlock(&g_ready_mu);
}

static void ready_clear(void) {
    pthread_mutex_lock(&g_ready_mu);
    g_ready_users = 0;
    pid_remove(g_ready);
    pthread_mutex_unlock(&g_ready_mu);
}

static pid_t bridge_owner(void) {
    struct flock f = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    if (fcntl(g_lock, F_GETLK, &f) < 0) return -1;
    return f.l_type == F_UNLCK ? 0 : f.l_pid;
}

static int owner_serves_usb(void) {
    char m[10] = "";
    ssize_t r = pread(g_lock, m, sizeof m - 1, 0);
    return r > 0 && !strncmp(m, "usb", 3);
}

static int signal_owner(int pfd, pid_t pid, int sig) {
#ifdef SYS_pidfd_send_signal
    if (pfd >= 0) return syscall(SYS_pidfd_send_signal, pfd, sig, NULL, 0) == 0;
#endif
    (void)pfd;
    return kill(pid, sig) == 0;
}

static unsigned long long start_of(pid_t pid) {
    char p[48], b[512];
    snprintf(p, sizeof p, "/proc/%d/stat", (int)pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    unsigned long long t = 0;
    const char *rp = strrchr(b, ')');
    if (!rp || sscanf(rp + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu", &t) != 1) return 0;
    return t;
}

/* the file name of the program a process runs, "" when gone: a bridge whose binary an install replaced is still one
 * (its exe reads "<path> (deleted)") */
static void exe_name(pid_t pid, char *out, size_t n) {
    char p[48], path[256];
    snprintf(p, sizeof p, "/proc/%d/exe", (int)pid);
    ssize_t r = readlink(p, path, sizeof path - 1);
    out[0] = 0;
    if (r <= 0) return;
    path[r] = 0;
    char *del = strstr(path, " (deleted)");
    if (del) *del = 0;
    const char *base = strrchr(path, '/');
    snprintf(out, n, "%s", base ? base + 1 : path);
}

static int same_program(pid_t pid) {
    char ours[256], theirs[256];
    exe_name(getpid(), ours, sizeof ours);
    exe_name(pid, theirs, sizeof theirs);
    return ours[0] && !strcmp(ours, theirs);
}

static int take_over(void) {
    pid_t pid = bridge_owner();
    if (pid <= 1) return pid == 0 ? 0 : -1;
    int pfd = -1;
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    pfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pfd < 0 && errno != ENOSYS) return errno == ESRCH ? 0 : -1;
#endif
    unsigned long long started = start_of(pid);
    if (!same_program(pid) || bridge_owner() != pid || !signal_owner(pfd, pid, SIGTERM)) {
        if (pfd >= 0) close(pfd);
        return bridge_owner() == pid ? -1 : 0;
    }
    int usb = owner_serves_usb();
    uint64_t deadline = now_us() + (usb ? TAKEOVER_S * 1000ull : NET_EXIT_MS) * 1000ull;
    while (bridge_owner() == pid && now_us() < deadline && !g_exit) usleep(50000);
    int still = bridge_owner() == pid && (pfd >= 0 || (started && start_of(pid) == started && same_program(pid) &&
                bridge_owner() == pid));
    if (usb && still && !g_exit && signal_owner(pfd, pid, SIGKILL)) {
        fprintf(stderr, "[screencast] the running Screen Cast bridge did not exit: killed it\n");
        deadline = now_us() + 3000000u;
        while (bridge_owner() == pid && now_us() < deadline) usleep(50000);
    }
    if (pfd >= 0) close(pfd);
    return bridge_owner() == pid ? -1 : 1;
}

/* The link stream's listener (tg_stream.h: StreamOpen "screencast" on a link interface or over ADB). It stays
 * open while the bridge runs: a host that opens the stream before the USB thread takes it waits in the backlog. */
static int g_sls = -1;

static void *usb_pc_thread(void *arg) {
    usb_pc_t *p = arg;
    session(&p->c);
    usb_left(&p->c);
    close_stream(p->c.io.fd);
    close(p->c.io.fd);
    pthread_mutex_lock(&g_usb_mu);
    p->done = 1;
    pthread_mutex_unlock(&g_usb_mu);
    return NULL;
}

/* A thread for the PC on fd, which says HELO within helo_s. */
static void usb_pc_start(int fd, int helo_s) {
    /* Linux doubles the requested buffer. A whole liveview key frame should fit in one send. */
    int sndbuf = TG_CAST_NET_SENDBUF_BYTES;
    socklen_t len = sizeof sndbuf;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf) < 0 ||
        getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, &len) < 0)
        vlog("link stream send buffer: %s", strerror(errno));
    else
        vlog("link stream send buffer %d KB", sndbuf / 1024);
    pthread_mutex_lock(&g_usb_mu);
    usb_pc_t *p = NULL;
    for (int i = 0; i < USB_PCS && !p; i++) if (!g_usb_pcs[i].used) p = &g_usb_pcs[i];
    if (p) {
        memset(p, 0, sizeof *p);
        p->used = 1;
        p->c.io.fd = fd;
        p->c.io.ended = &p->ended;
        p->c.kind = "USB";
        p->c.helo_s = helo_s;
        snprintf(p->c.peer, sizeof p->c.peer, "USB");
        atomic_store(&g_usb_handback, 0);
    }
    pthread_mutex_unlock(&g_usb_mu);
    int rc = p ? thread_start(usb_pc_thread, p) : EAGAIN;
    if (rc == 0) return;
    vlog("no thread for the PC on the link stream: %s", strerror(rc));
    close(fd);
    if (!p) return;
    pthread_mutex_lock(&g_usb_mu);
    p->used = 0;
    pthread_mutex_unlock(&g_usb_mu);
}

/* PCs on the link stream, the first with FIRST_CLIENT_S to open it. Returns 0 when the last one left or none came,
 * 1 when it never started. */
static int usb_session(void) {
    if (g_sls < 0 && (g_sls = tg_stream_listen("screencast")) < 0) {
        vlog("cannot offer the link stream: %s", strerror(errno));
        return 1;
    }
    if (ready_hold() < 0) return 1;
    status_update();
    vlog("waiting for a PC (%d s)", FIRST_CLIENT_S);
    uint64_t deadline = now_us() + FIRST_CLIENT_S * 1000000ull;
    int fd;
    do fd = tg_stream_accept(g_sls, 200); while (fd < 0 && (errno == ETIMEDOUT || errno == EINTR) && !g_exit && now_us() < deadline);
    if (fd < 0) {
        int e = errno;
        ready_release();
        if (g_exit) vlog("stopped");
        else if (e == ETIMEDOUT || e == EINTR) vlog("no PC opened the link stream within %d s", FIRST_CLIENT_S);
        else vlog("the link stream: %s", strerror(e));
        return 0;
    }
    atomic_store(&g_live_used, 1);
    usb_pc_start(fd, FIRST_CLIENT_S);
    for (;;) {
        int used = 0;
        pthread_mutex_lock(&g_usb_mu);
        for (int i = 0; i < USB_PCS; i++) {
            if (g_usb_pcs[i].done) g_usb_pcs[i].used = g_usb_pcs[i].done = 0;
            used += g_usb_pcs[i].used;
        }
        pthread_mutex_unlock(&g_usb_mu);
        if (!used) break;
        if (g_exit || used == USB_PCS || !conn_waits(g_sls)) {
            usleep(20000);
            continue;
        }
        fd = tg_stream_accept(g_sls, 0);
        if (fd >= 0) usb_pc_start(fd, TG_CAST_NET_HELLO_S);
    }
    ready_release();
    return 0;
}

static void *usb_thread(void *unused) {
    (void)unused;
    int rc;
    do {
        atomic_store(&g_usb_handback, 0);
        atomic_store(&g_usb_again, 0);
        rc = usb_session();
    } while (rc == 0 && !g_exit && (atomic_load(&g_usb_again) || conn_waits(g_sls)));
    atomic_store(&g_usb_rc, rc);
    atomic_store(&g_usb_running, 0);
    if (!g_exit) lock_mode_update();
    status_update();
    return NULL;
}

/* 0: serving it now (this call or an earlier one); -1: the thread did not start */
static int usb_start(void) {
    int idle = 0;
    if (!atomic_compare_exchange_strong(&g_usb_running, &idle, 1)) {
        if (atomic_load(&g_usb_handback)) {
            vlog("usb: the link stream's PC has left: the next PC gets it");
            atomic_store(&g_usb_again, 1);
        } else {
            vlog("usb: this bridge already offers the link stream");
        }
        return 0;
    }
    lock_mode_update();
    int rc = thread_start(usb_thread, NULL);
    if (rc != 0) {
        vlog("cannot start the USB session thread: %s", strerror(rc));
        atomic_store(&g_usb_rc, 1);
        atomic_store(&g_usb_running, 0);
        lock_mode_update();
        return -1;
    }
    return 0;
}

/* ---- request files -------------------------------------------------------------------------- */

#define REQ_MAX_AGE_S 60        /* a request nobody was waiting for any more is not acted on */

static const char *run_dir(void) {
    const char *d = getenv("TG_RUN_DIR");
    return d && *d ? d : TG_PATH_RUN "/screencast";
}

/* `run/screencast/req-<writer>-<pid>-<n>`, one line: usb or net. Read, then renamed away: a writer
 * never sees half a request and a request is taken once. */
static int ends_with(const char *s, const char *tail) {
    size_t n = strlen(s), t = strlen(tail);
    return n >= t && !strcmp(s + n - t, tail);
}

static void handle_request(const char *name, int *asked_usb, int *asked_net) {
    /* core.link's write_file writes <name>.part and renames it: taking that file would fail the writer's rename */
    if (ends_with(name, ".part") || ends_with(name, ".taken")) return;
    char path[400], line[32] = "";
    snprintf(path, sizeof path, "%s/%s", run_dir(), name);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return;
    struct stat st;
    int regular = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    ssize_t n = regular ? read(fd, line, sizeof line - 1) : -1;
    close(fd);
    if (n <= 0) {
        /* not yet written: left for the next pass, unless it is not a request at all or its writer is long gone */
        if ((!regular || time(NULL) - st.st_mtime > REQ_MAX_AGE_S) && unlink(path) == 0)
            vlog("removed a request file that %s: %s", regular ? "stayed empty" : "is not a regular file", name);
        return;
    }
    line[n] = 0;
    char *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    char gone[420];
    snprintf(gone, sizeof gone, "%s.taken", path);
    if (rename(path, gone) < 0) unlink(path);
    else unlink(gone);
    if (time(NULL) - st.st_mtime > REQ_MAX_AGE_S) vlog("ignored a request file older than %d s: %s", REQ_MAX_AGE_S, line);
    else if (!strcmp(line, "usb")) *asked_usb = 1;
    else if (!strcmp(line, "net")) *asked_net = 1;
    else vlog("ignored a request file: %s", line);
}

static void take_requests(int *asked_usb, int *asked_net) {
    DIR *d = opendir(run_dir());
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)))
        if (!strncmp(e->d_name, TG_REQUESTS_PREFIX, strlen(TG_REQUESTS_PREFIX)))
            handle_request(e->d_name, asked_usb, asked_net);
    closedir(d);
}

static int g_inotify = -1;

static int watch_run_dir(void) {
    g_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_inotify < 0) return -1;
    if (inotify_add_watch(g_inotify, run_dir(), IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE) < 0) {
        close(g_inotify);
        g_inotify = -1;
        return -1;
    }
    return 0;
}

/* ---- the network ---------------------------------------------------------------------------- */

typedef struct {
    int port;
    int discovery;
    int discovery_port;
} cast_cfg_t;

static int port_or(const char *key, const char *s, int def, char *bad, size_t n) {
    char *end;
    if (!*s) return def;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (*s && !*end && !errno && v >= 1 && v <= 65535) return (int)v;
    size_t l = strlen(bad);
    snprintf(bad + l, n - l, "%s%s=%.20s", l ? ", " : "", key, s);
    return def;
}

/* $TG_CONFIG_FILE (the mod's screencast.conf): its text, or "" */
static void conf_text(char *text, size_t n) {
    char path[300];
    const char *env = getenv("TG_CONFIG_FILE");
    snprintf(path, sizeof path, "%s", env && *env ? env : TG_PATH_CONFIG "/screencast.conf");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r = fd < 0 ? -1 : read(fd, text, n - 1);
    if (fd >= 0) close(fd);
    text[r > 0 ? r : 0] = 0;
}

static void cast_config(cast_cfg_t *c) {
    static char reported[100];
    *c = (cast_cfg_t){ TG_CAST_NET_PORT, 1, TG_CAST_NET_DISCOVERY_PORT };
    char text[CONFIG_MAX], v[32], bad[100] = "";
    conf_text(text, sizeof text);
    if (conf_value(text, "port", v, sizeof v)) c->port = port_or("port", v, c->port, bad, sizeof bad);
    if (conf_value(text, "discovery", v, sizeof v)) c->discovery = strcmp(v, "0") != 0;
    if (conf_value(text, "discovery_port", v, sizeof v))
        c->discovery_port = port_or("discovery_port", v, c->discovery_port, bad, sizeof bad);
    if (strcmp(bad, reported) && bad[0]) vlog("not a port from 1 to 65535: %s (the default is used)", bad);
    snprintf(reported, sizeof reported, "%s", bad);
}

typedef struct {
    int tcp, port, udp, udp_port;
    char tcp_why[200], udp_why[200];
} listeners_t;

static void bind_failed(char *last, size_t n, const char *why) {
    if (strcmp(last, why)) vlog("%s", why);
    snprintf(last, n, "%s", why);
}

static void listeners_apply(listeners_t *l, const char *ip, const cast_cfg_t *cfg) {
    char why[200];
    if (l->tcp < 0 || cfg->port != l->port) {
        int fd = net_listen(ip, cfg->port, why, sizeof why);
        if (fd >= 0) {
            if (l->tcp >= 0) close(l->tcp);
            l->tcp = fd;
            l->port = cfg->port;
            l->tcp_why[0] = 0;
            vlog("listening on %s TCP %d", ip, l->port);
        } else bind_failed(l->tcp_why, sizeof l->tcp_why, why);
    }
    if (l->tcp < 0) return;
    if (!cfg->discovery) {
        if (l->udp >= 0) { close(l->udp); l->udp = -1; }
    } else if (l->udp < 0 || cfg->discovery_port != l->udp_port) {
        int fd = net_discovery_open(cfg->discovery_port, why, sizeof why);
        if (fd >= 0) {
            if (l->udp >= 0) close(l->udp);
            l->udp = fd;
            l->udp_port = cfg->discovery_port;
            l->udp_why[0] = 0;
            vlog("discovery on UDP %d", cfg->discovery_port);
        } else bind_failed(l->udp_why, sizeof l->udp_why, why);
    }
}

/* ---- bridge_listen: more listeners on the link, kept by the main loop ----------------------- */

#define MAX_EXTRA 4
typedef struct {
    char key[32];
    int default_port, fd, port;
    conn_fn fn;
    void (*changed)(int port);
    char why[200];
} extra_t;
static extra_t g_extra[MAX_EXTRA];
static int g_nextra;
static pthread_mutex_t g_extra_mu = PTHREAD_MUTEX_INITIALIZER;

void bridge_listen(const char *conf_key, int default_port, conn_fn fn) {
    pthread_mutex_lock(&g_extra_mu);
    if (g_nextra == MAX_EXTRA) {
        pthread_mutex_unlock(&g_extra_mu);
        vlog("bridge_listen: no room for %s", conf_key);
        return;
    }
    extra_t *e = &g_extra[g_nextra];
    memset(e, 0, sizeof *e);
    snprintf(e->key, sizeof e->key, "%s", conf_key);
    e->default_port = default_port;
    e->fd = -1;
    e->fn = fn;
    g_nextra++;
    pthread_mutex_unlock(&g_extra_mu);
}

int bridge_listen_port(const char *conf_key) {
    int port = 0;
    pthread_mutex_lock(&g_extra_mu);
    for (int i = 0; i < g_nextra; i++)
        if (!strcmp(g_extra[i].key, conf_key) && g_extra[i].fd >= 0) port = g_extra[i].port;
    pthread_mutex_unlock(&g_extra_mu);
    return port;
}

void bridge_listen_watch(const char *conf_key, void (*changed)(int port)) {
    pthread_mutex_lock(&g_extra_mu);
    for (int i = 0; i < g_nextra; i++)
        if (!strcmp(g_extra[i].key, conf_key)) g_extra[i].changed = changed;
    pthread_mutex_unlock(&g_extra_mu);
}

/* bound on the link's address, moved to a changed port, the same pass as the cast's own listener */
static void extras_apply(const char *ip) {
    char text[CONFIG_MAX], v[32];
    conf_text(text, sizeof text);
    struct { void (*fn)(int); int port; } told[MAX_EXTRA];
    int ntold = 0;
    pthread_mutex_lock(&g_extra_mu);
    for (int i = 0; i < g_nextra; i++) {
        extra_t *e = &g_extra[i];
        char bad[100] = "", why[200];
        int port = e->default_port;
        if (conf_value(text, e->key, v, sizeof v)) port = port_or(e->key, v, port, bad, sizeof bad);
        if (bad[0]) vlog("not a port from 1 to 65535: %s (the default is used)", bad);
        if (e->fd >= 0 && port == e->port) continue;
        int fd = net_listen(ip, port, why, sizeof why);
        if (fd >= 0) {
            if (e->fd >= 0) close(e->fd);
            e->fd = fd;
            e->port = port;
            e->why[0] = 0;
            vlog("listening on %s TCP %d", ip, port);
            if (e->changed) told[ntold++] = (typeof(told[0])){ e->changed, port };
        } else bind_failed(e->why, sizeof e->why, why);
    }
    pthread_mutex_unlock(&g_extra_mu);
    for (int i = 0; i < ntold; i++) told[i].fn(told[i].port);
}

static void extras_close(void) {
    void (*told[MAX_EXTRA])(int);
    int ntold = 0;
    pthread_mutex_lock(&g_extra_mu);
    for (int i = 0; i < g_nextra; i++) {
        if (g_extra[i].fd < 0) continue;
        close(g_extra[i].fd);
        g_extra[i].fd = -1;
        if (g_extra[i].changed) told[ntold++] = g_extra[i].changed;
    }
    pthread_mutex_unlock(&g_extra_mu);
    for (int i = 0; i < ntold; i++) told[i](0);
}

static void accept_peer(int ls, const char *kind, conn_fn fn) {
    int fd = net_accept(ls);
    if (fd < 0) {
        if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED && errno != EPROTO) {
            vlog("accept: %s", strerror(errno));
            usleep(200000);
        }
        return;
    }
    struct sockaddr_in peer;
    socklen_t plen = sizeof peer;
    char addr[INET_ADDRSTRLEN] = "";
    if (getpeername(fd, (struct sockaddr *)&peer, &plen) == 0 && peer.sin_family == AF_INET)
        inet_ntop(AF_INET, &peer.sin_addr, addr, sizeof addr);
    vlog("%s connected: a thread for %s", kind, addr);
    spawn_conn(fd, addr, fn);
}

/* ---- the main loop -------------------------------------------------------------------------- */

typedef struct {
    int on;
    net_link_t link;
    unsigned ifindex;
    struct in_addr ip;
    listeners_t l;
    cast_cfg_t cfg;
    net_probe_t probe;
} net_t;

/* Bind the cast's listeners on the link. 0, or -1 with the reason logged. */
static int net_up(net_t *n, const net_link_t *link) {
    vlog("%s %s, interface %s, address %s", link->link, link->mode, link->ifname, link->ip);
    cast_config(&n->cfg);
    n->link = *link;
    n->ifindex = if_nametoindex(link->ifname);
    n->l = (listeners_t){ .tcp = -1, .udp = -1 };
    if (!n->ifindex) { vlog("the network's interface is gone"); return -1; }
    if (inet_pton(AF_INET, link->ip, &n->ip) != 1) { vlog("the network's address %s is not IPv4", link->ip); return -1; }
    pthread_mutex_lock(&g_status_mu);
    snprintf(g_link_ip, sizeof g_link_ip, "%s", link->ip);
    snprintf(g_net_portal, sizeof g_net_portal, "%s", link->portal);
    pthread_mutex_unlock(&g_status_mu);
    listeners_apply(&n->l, link->ip, &n->cfg);
    extras_apply(link->ip);
    if (n->l.tcp < 0) { extras_close(); return -1; }
    pthread_mutex_lock(&g_status_mu);
    g_net_port = n->l.port;
    pthread_mutex_unlock(&g_status_mu);
    if (ready_hold() < 0) { close(n->l.tcp); if (n->l.udp >= 0) close(n->l.udp); extras_close(); return -1; }
    n->on = 1;
    atomic_store(&g_net_serving, 1);
    lock_mode_update();
    return 0;
}

/* the listeners go with the link */
static void net_down(net_t *n) {
    if (n->l.udp >= 0) close(n->l.udp);
    if (n->l.tcp >= 0) close(n->l.tcp);
    n->l.udp = n->l.tcp = -1;
    extras_close();
    net_probe_kill(&n->probe);
}

static int probe_answer(net_t *n) {
    int held = n->probe.pid ? net_probe_step(&n->probe, &n->link) : -1;
    if (held == 0) {
        vlog("the network mod does not confirm the link this bridge got (holder %s): stopping", n->link.holder);
        return 1;
    }
    if (held == 1) {
        char portal[sizeof g_net_portal] = "";
        conf_value(n->probe.out, "portal", portal, sizeof portal);
        pthread_mutex_lock(&g_status_mu);
        snprintf(g_net_portal, sizeof g_net_portal, "%s", portal);
        pthread_mutex_unlock(&g_status_mu);
        cast_config(&n->cfg);
        listeners_apply(&n->l, n->link.ip, &n->cfg);
        extras_apply(n->link.ip);
    }
    return 0;
}

/* One loop for every transport: the cast's network listeners when asked for, request files, the
 * link check. A bridge with no network leaves when its USB session ends. */
static int run(const net_link_t *first_link, int usb_first) {
    net_t n;
    memset(&n, 0, sizeof n);
    n.l.tcp = n.l.udp = -1;
    watch_run_dir();
    /* StreamOpen can beat the request file's inotify event. Listen before advertising network readiness. */
    if (first_link) g_sls = tg_stream_listen("screencast");
    if (first_link && net_up(&n, first_link) < 0) return g_exit ? 0 : 1;
    int asked_usb = usb_first, asked_net = 0;
    take_requests(&asked_usb, &asked_net);
    uint64_t active = now_us(), check = 0;
    int rc = 0;
    while (!g_exit) {
        uint64_t now = now_us();
        if (asked_usb) { asked_usb = 0; usb_start(); active = now; }
        if (asked_net) {
            asked_net = 0;
            net_link_t lk;
            if (n.on) {
                vlog("net: this bridge already serves the network");
            } else if (!net_current(&g_sig, &lk)) {
                if (!g_exit) vlog("net: the network mod has no link to give (switch Network on and wait for it to join)");
            } else if (net_up(&n, &lk) < 0) {
                vlog("net: not serving the network");
            } else {
                active = now;
                check = 0;
            }
        }
        if (n.on) {
            if (probe_answer(&n)) break;
            if (now >= check && !n.probe.pid) {
                if (!net_link_matches(n.l.tcp, n.link.ifname, n.ifindex, n.ip)) {
                    vlog("%s no longer has %s: restart Screen Cast on the new link", n.link.ifname, n.link.ip);
                    break;
                }
                if (net_probe_start(&n.probe) < 0) {
                    vlog("cannot run the network program: stopping");
                    break;
                }
                check = now + TG_NETWORK_API_HOLD_POLL_MS * 1000ull;
            }
        }
        status_update();
        if (atomic_load(&g_conn_count) > 0 || atomic_load(&g_usb_running)) active = now;
        if (!n.on && !atomic_load(&g_usb_running)) {
            /* a request that came as the session ended still gets its turn */
            take_requests(&asked_usb, &asked_net);
            if (!asked_usb && !asked_net) { rc = atomic_load(&g_usb_rc); break; }
            continue;
        }
        if (n.on && now - active >= TG_CAST_NET_IDLE_S * 1000000ull) {
            vlog("no viewer for %d s: leaving", TG_CAST_NET_IDLE_S);
            break;
        }
        struct pollfd pf[4 + MAX_EXTRA];
        conn_fn extra_fn[MAX_EXTRA];
        int nextra = 0;
        pf[0] = (struct pollfd){ n.on ? n.l.tcp : -1, POLLIN, 0 };
        pf[1] = (struct pollfd){ n.on ? n.l.udp : -1, POLLIN, 0 };
        pf[2] = (struct pollfd){ n.on && n.probe.pid ? net_probe_fd(&n.probe) : -1, POLLIN, 0 };
        pf[3] = (struct pollfd){ g_inotify, POLLIN, 0 };
        if (n.on) {
            pthread_mutex_lock(&g_extra_mu);
            for (int i = 0; i < g_nextra; i++) {
                extra_fn[nextra] = g_extra[i].fn;
                pf[4 + nextra++] = (struct pollfd){ g_extra[i].fd, POLLIN, 0 };
            }
            pthread_mutex_unlock(&g_extra_mu);
        }
        int wait_ms = !n.on ? 200 : n.probe.pid ? net_probe_wait_ms(&n.probe) : 1000;
        if (g_inotify < 0) take_requests(&asked_usb, &asked_net);
        struct timespec ts = { wait_ms / 1000, wait_ms % 1000 * 1000000L };
        int r = ppoll(pf, (nfds_t)(4 + nextra), &ts, NULL);
        if (r < 0 && errno != EINTR) { vlog("poll: %s", strerror(errno)); rc = 1; break; }
        if (r <= 0) continue;
        if (pf[3].revents & POLLIN) {
            char ev[4096];
            while (read(g_inotify, ev, sizeof ev) > 0) {}
            take_requests(&asked_usb, &asked_net);
        }
        if (!n.on) continue;
        if (probe_answer(&n)) break;
        if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) { vlog("the TCP listener failed"); rc = 1; break; }
        if (pf[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            vlog("discovery stopped: the UDP socket failed");
            close(n.l.udp);
            n.l.udp = -1;
        } else if (pf[1].revents & POLLIN) {
            if (net_discovery_handle(n.l.udp, n.l.port, n.ifindex, n.ip) > 0) active = now_us();
        }
        if (pf[0].revents & POLLIN) accept_peer(n.l.tcp, "PC", tcp_conn);
        for (int i = 0; i < nextra; i++)
            if (pf[4 + i].revents & POLLIN) accept_peer(pf[4 + i].fd, "viewer", extra_fn[i]);
    }
    vlog("stopping");
    g_exit = 1;              /* every viewer thread gets its DONE within stop_ms */
    ready_clear();
    status_remove();
    net_down(&n);
    if (g_inotify >= 0) close(g_inotify);
    uint64_t end = now_us() + TG_CAST_NET_STOP_MS * 1000ull;
    while ((atomic_load(&g_conn_count) > 0 || atomic_load(&g_usb_running)) && now_us() < end) usleep(20000);
    if (atomic_load(&g_conn_count) > 0) vlog("%d connection thread(s) still running", atomic_load(&g_conn_count));
    if (atomic_load(&g_usb_running)) vlog("the USB session thread is still running");
    cast_shutdown();
    if (!net_probe_reap(&n.probe, 200)) vlog("the network check %d does not exit", (int)n.probe.pid);
    return rc;
}

/* A launch that fails before it has a log of its own says so in the running bridge's, where tg run screencast --serve
 * looks for it (stderr goes nowhere from the menu). 1, the exit code. */
static int launch_failed(const char *fmt, ...) {
    char why[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, sizeof why, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[screencast] %s\n", why);
    int fd = open(tmp_path(TG_FILE_BRIDGE_LOG), O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd >= 0) {
        dprintf(fd, "%llu not serving: %s\n", (unsigned long long)(now_us() / 1000), why);
        close(fd);
    }
    return 1;
}

/* The DJI library: leaving without running exit handlers (it keeps binder threads). */
static int finish(int rc) {
    status_remove();
    pthread_mutex_lock(&g_log_mu);
    if (g_log) fclose(g_log);
    g_log = NULL;
    pthread_mutex_unlock(&g_log_mu);
    if (g_live_used || cast_source_tried()) _exit(rc);
    return rc;
}

int main(int argc, char **argv) {
    int only_net = argc == 2 && !strcmp(argv[1], "--network");
    int stop = argc == 2 && !strcmp(argv[1], "--stop");
    if (argc > 2 || (argc == 2 && !only_net && !stop)) {
        fprintf(stderr, "usage: %s [--network | --stop] (the PC chooses the source, size and rate in its HELO)\n", argv[0]);
        return 2;
    }
    const char *by = getenv("TG_LAUNCHED_BY");
    int tap = by && !strcmp(by, "menu");
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    g_lock = open(tmp_path(TG_FILE_SCREENCAST_LOCK), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    struct stat ls;
    if (g_lock < 0 || fstat(g_lock, &ls) < 0 || !S_ISREG(ls.st_mode) || ls.st_nlink != 1) {
        return launch_failed("cannot use %s: %s", tmp_path(TG_FILE_SCREENCAST_LOCK),
                             g_lock < 0 ? strerror(errno) : "not a regular file of its own");
    }
    uint64_t deadline = now_us() + 2 * NET_EXIT_MS * 1000ull;
    struct flock claim = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    while (fcntl(g_lock, F_SETLK, &claim) < 0) {
        if (errno != EAGAIN && errno != EACCES && errno != EINTR) {
            return launch_failed("cannot lock %s: %s", TG_FILE_SCREENCAST_LOCK, strerror(errno));
        }
        if (g_exit) return 0;
        int prev = take_over();
        if (prev < 0 || now_us() >= deadline) {
            return launch_failed("the running Screen Cast bridge does not exit");
        }
        if ((tap || stop) && prev > 0) {
            fprintf(stderr, "[screencast] stopped the running Screen Cast bridge\n");
            return 0;
        }
        if (!prev) usleep(50000);
    }
    if (stop) return 0;
    if (ftruncate(g_lock, 0) < 0) {
        return launch_failed("cannot write %s: %s", TG_FILE_SCREENCAST_LOCK, strerror(errno));
    }
    snprintf(g_log_path, sizeof g_log_path, "%s", tmp_path(TG_FILE_BRIDGE_LOG));
    char prevlog[300];
    snprintf(prevlog, sizeof prevlog, "%s.1", g_log_path);
    rename(g_log_path, prevlog);
    g_log = fopen(g_log_path, "we");
    void *quota = mmap(NULL, sizeof *g_quota, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    g_quota = quota == MAP_FAILED ? NULL : quota;

    net_link_t link;
    int net = 0;
    if (tap || only_net) net = net_current(&g_sig, &link);
    if (g_exit) return 0;
    if (only_net && !net) {
        vlog("not serving: the network mod has no link to give (switch Network on and wait for it to join)");
        if (g_log) fclose(g_log);
        return 1;
    }
    const char *mode = net ? "net\n" : "usb\n";
    if (pwrite(g_lock, mode, strlen(mode), 0) != (ssize_t)strlen(mode)) {
        vlog("cannot write %s: %s", TG_FILE_SCREENCAST_LOCK, strerror(errno));
        if (g_log) fclose(g_log);
        return 1;
    }
    vlog("mode %s", net ? (tap ? "network" : "network (asked)") : !tap ? "usb (asked)" : "usb (the network mod has no link to give)");
    status_put(TG_TONE_AMBER, "Starting…", net ? "Opening the network listener" : "Offering the link stream", "Starting", 0, "");
    http_listen();
    int rc = run(net ? &link : NULL, !net);
    return finish(rc);
}
