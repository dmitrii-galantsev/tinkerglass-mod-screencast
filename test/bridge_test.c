// SPDX-License-Identifier: AGPL-3.0-or-later
/* The bridge's session over a socketpair standing in for the link stream, with fake sources: a
 * stale HELO accepted first still lets the current PC start (also when that HELO's QUIT came with
 * it, or asked for the same stream in other words), a request the bridge cannot serve is refused, a
 * second request with other settings ends the session. No PC is waited for when the ready marker
 * cannot be written, and STAT's interval ends when the source's counters were read. */
#define _GNU_SOURCE
#include <sys/eventfd.h>
#include <assert.h>
#include <limits.h>
#include <signal.h>
#include <sys/un.h>
/* TG_TEST_STUCK_KIDS: the bridge's TERM and KILL to another process do not arrive, as for a process stuck in the kernel */
static int stuck_kill(pid_t pid, int sig);
#define kill stuck_kill
#include "../bridge/http.h"
/* the bridge registers its HTTP listener at start; only the HTTP tests (http_driver.c) want it bound */
#define http_listen() do { if (getenv("TG_TEST_HTTP")) (http_listen)(); } while (0)
/* the link stream (tg_stream.h, included here first so the bridge's include adds nothing) comes from the fakes below */
#include "tg_stream.h"
static int fake_stream_listen(const char *mod);
static int fake_stream_accept(int fd, int timeout_ms);
#define tg_stream_listen fake_stream_listen
#define tg_stream_accept fake_stream_accept
#define main bridge_main
#include "../bridge/screencast_bridge.c"
#undef main
#undef kill
#undef tg_stream_listen
#undef tg_stream_accept
static int stuck_kill(pid_t pid, int sig) {
    if (getenv("TG_TEST_STUCK_KIDS") && pid > 1 && pid != getpid() && (sig == SIGTERM || sig == SIGKILL)) return 0;
    return kill(pid, sig);
}

/* ---- fake sources and link stream ---- */
#include "fake_sources.h"
static int g_listens, g_accepts;
/* TG_TEST_USB_SOCK: each stream is a connection to the test's server (the PC); else none comes.
 * TG_TEST_NO_LINK: no link server to offer the stream to (tg_stream_listen fails). */
static int fake_stream_listen(const char *mod) {
    if (getenv("TG_TEST_REAL_STREAM")) return tg_stream_listen(mod);
    g_listens++;
    if (getenv("TG_TEST_NO_LINK")) {
        errno = ECONNREFUSED;
        return -1;
    }
    return eventfd(0, EFD_CLOEXEC);       /* never readable: no connection waits */
}
static int fake_stream_accept(int fd, int timeout_ms) {
    if (getenv("TG_TEST_REAL_STREAM")) return tg_stream_accept(fd, timeout_ms);
    g_accepts++;
    if (!getenv("TG_TEST_USB_SOCK")) {
        usleep((useconds_t)(timeout_ms < 0 ? 200 : timeout_ms) * 1000);
        errno = ETIMEDOUT;
        return -1;
    }
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", getenv("TG_TEST_USB_SOCK"));
    int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (c >= 0 && connect(c, (struct sockaddr *)&a, sizeof a) == 0) return c;
    int e = errno;
    if (c >= 0) close(c);
    errno = e;
    return -1;
}

/* ---- the PC side ---- */
static int g_pc;
static uint8_t g_batch[256];           /* records held back to go out in one write */
static size_t g_batch_n;
static int g_batching;

static void pc_send(const char tag[4], const uint32_t *v, int n) {
    uint8_t b[64];
    put32(b, (uint32_t)(4 + 4 * n));
    memcpy(b + 4, tag, 4);
    for (int i = 0; i < n; i++) put32(b + 8 + 4 * i, v[i]);
    if (g_batching) {
        assert(g_batch_n + (size_t)(8 + 4 * n) <= sizeof g_batch);
        memcpy(g_batch + g_batch_n, b, (size_t)(8 + 4 * n));
        g_batch_n += (size_t)(8 + 4 * n);
        return;
    }
    assert(write(g_pc, b, (size_t)(8 + 4 * n)) == 8 + 4 * n);
}

static void pc_flush(void) {
    assert(write(g_pc, g_batch, g_batch_n) == (ssize_t)g_batch_n);
    g_batch_n = 0;
    g_batching = 0;
}

static void helo(uint32_t nonce, uint32_t pixfmt, uint32_t scale, uint32_t fps) {
    const uint32_t v[5] = { SCREENCAST_VERSION, nonce, pixfmt, scale, fps };
    pc_send("HELO", v, 5);
}

static void read_exact(void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(g_pc, p, n);
        assert(r > 0);
        p += r;
        n -= (size_t)r;
    }
}

/* the next record: its tag, its body in `body` (NUL-terminated), its length */
static size_t next_record(char tag[5], uint8_t *body, size_t cap) {
    uint8_t h[8];
    read_exact(h, 8);
    size_t n = get32(h) - 4;
    memcpy(tag, h + 4, 4);
    tag[4] = 0;
    uint8_t *tmp = malloc(n + 1);
    read_exact(tmp, n);
    memcpy(body, tmp, n < cap - 1 ? n : cap - 1);
    body[n < cap - 1 ? n : cap - 1] = 0;
    free(tmp);
    return n;
}

/* bridge_listen's conn_fn for the tests: says who connected, then closes */
static void test_conn(int fd, const char *peer) {
    char line[64];
    int n = snprintf(line, sizeof line, "hello %s\n", peer);
    (void)!write(fd, line, (size_t)n);
    usleep(getenv("TG_TEST_LISTEN_HOLD_MS") ? (useconds_t)atoi(getenv("TG_TEST_LISTEN_HOLD_MS")) * 1000 : 50000);
    close(fd);
}

static conn_t *g_conn;
static void *run_session(void *unused) { (void)unused; session(g_conn); return NULL; }

static pthread_t start(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    g_conn = calloc(1, sizeof *g_conn);
    assert(g_conn);
    g_conn->io.fd = sv[0];
    g_conn->kind = "USB";
    g_conn->helo_s = 30;
    snprintf(g_conn->peer, sizeof g_conn->peer, "USB");
    g_pc = sv[1];
    pthread_t t;
    assert(pthread_create(&t, NULL, run_session, NULL) == 0);
    return t;
}

static void settle(void) { usleep((TG_CAST_NET_LINGER_MS + 150) * 1000); }

static void done(pthread_t t) {
    pthread_join(t, NULL);
    close(g_conn->io.fd);
    close(g_pc);
    free(g_conn);
    g_conn = NULL;
    settle();
}

/* reads up to DONE; the reason, and how many FRAM records came after INFO(nonce) (-1: no such INFO) */
static const char *until_done(uint32_t nonce, int *frames_after) {
    static uint8_t body[512];
    char tag[5];
    int seen = 0;
    *frames_after = 0;
    for (;;) {
        next_record(tag, body, sizeof body);
        if (!strcmp(tag, "INFO") && get32(body + 4) == nonce) seen = 1;
        else if (!strcmp(tag, "FRAM") && seen && ++*frames_after == 3) pc_send("QUIT", NULL, 0);
        else if (!strcmp(tag, "DONE")) { if (!seen) *frames_after = -1; return (const char *)body; }
    }
}

/* a USB bridge stuck where SIGTERM does not end it (DJI's library): it holds bridge.lock and says it serves USB */
static int hold_usb(void) {
    signal(SIGTERM, SIG_IGN);
    int fd = open(tmp_path(TG_FILE_SCREENCAST_LOCK), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    struct flock claim = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    if (fd < 0 || fcntl(fd, F_SETLK, &claim) < 0 || ftruncate(fd, 0) < 0 || pwrite(fd, "usb\n", 4, 0) != 4) return 1;
    close(open(tmp_path("held"), O_WRONLY | O_CREAT | O_CLOEXEC, 0644));
    for (;;) pause();
}

static atomic_int g_usb_done, g_usb_rc;
static void *run_usb(void *unused) { (void)unused; usb_session(); atomic_store(&g_usb_rc, 0); atomic_store(&g_usb_done, 1); return NULL; }

/* the link stream: offered once for the bridge's life; without a ready marker no PC is waited for */
static void interface_tests(void) {
    /* no ready marker (its temporary file cannot be made): the session gives up at once, not after FIRST_CLIENT_S */
    char dir[] = "/tmp/screencast-ready-XXXXXX";
    assert(mkdtemp(dir));
    setenv("TG_RUN_DIR", dir, 1);
    char blocker[320];
    snprintf(blocker, sizeof blocker, "%s.tmp", tmp_path(TG_FILE_APP_READY));
    assert(mkdir(blocker, 0755) == 0);
    g_listens = g_accepts = 0;
    uint64_t t0 = now_us();
    pthread_t t;
    assert(pthread_create(&t, NULL, run_usb, NULL) == 0);
    for (int i = 0; i < 300 && !atomic_load(&g_usb_done); i++) usleep(10000);
    assert(atomic_load(&g_usb_done));
    pthread_join(t, NULL);
    assert(g_listens == 1 && g_accepts == 0 && now_us() - t0 < 3000000u);
    rmdir(blocker);
    rmdir(dir);
    unsetenv("TG_RUN_DIR");
}

int main(int argc, char **argv) {
    if (getenv("TG_TEST_FRAME_BYTES")) atomic_store(&g_fake_frame_bytes, atoi(getenv("TG_TEST_FRAME_BYTES")));
    if (getenv("TG_TEST_PERIOD_US")) atomic_store(&g_fake_period_us, atoi(getenv("TG_TEST_PERIOD_US")));
    if (argc > 1 && !strcmp(argv[1], "--serve")) {
        if (getenv("TG_TEST_LISTEN")) bridge_listen("test_port", atoi(getenv("TG_TEST_LISTEN")), test_conn);
        return bridge_main(argc - 1, argv + 1);
    }
    if (argc > 1 && !strcmp(argv[1], "--hold-usb")) return hold_usb();
    signal(SIGPIPE, SIG_IGN);
    atexit(status_remove);
    int frames;

    interface_tests();

    /* a stale HELO first: the current PC still gets its INFO and its frames */
    pthread_t t = start();
    helo(111, SCREENCAST_PIXFMT_H264, 0, 0);
    helo(222, SCREENCAST_PIXFMT_H264, 0, 0);
    const char *why = until_done(222, &frames);
    done(t);
    assert(frames >= 3);
    assert(!strcmp(why, "the PC quit"));

    /* the default format (0, H.264) with drone controls is refused, not silently served */
    t = start();
    helo(333, 0, 2, 10);
    why = until_done(333, &frames);
    done(t);
    assert(frames == 0 && strstr(why, "scale and fps must be 0"));

    /* a later HELO with other settings ends the session */
    t = start();
    helo(444, SCREENCAST_PIXFMT_NV12, 2, 10);
    char tag[5];
    uint8_t body[64];
    next_record(tag, body, sizeof body);
    assert(!strcmp(tag, "INFO") && get32(body + 4) == 444 && get32(body + 8) == FAKE_DRONE_W / 2 && get32(body + 12) == FAKE_DRONE_H / 2);
    helo(555, SCREENCAST_PIXFMT_H264, 0, 0);
    why = until_done(555, &frames);
    done(t);
    assert(frames == 0 && strstr(why, "other settings"));   /* the current PC sees the reason, not a silence */

    /* a stale NV12 HELO with the defaults, then the current PC asking for them by value: the same stream */
    t = start();
    helo(666, SCREENCAST_PIXFMT_NV12, 0, 0);
    helo(777, SCREENCAST_PIXFMT_NV12, 2, 30);
    why = until_done(777, &frames);
    done(t);
    assert(frames >= 3 && !strcmp(why, "the PC quit"));

    /* the same at scale 4, where the drone's picture is not a whole fraction of the screen's width */
    t = start();
    helo(668, SCREENCAST_PIXFMT_NV12, 4, 30);
    helo(778, SCREENCAST_PIXFMT_NV12, 4, 30);
    why = until_done(778, &frames);
    done(t);
    assert(frames >= 3 && !strcmp(why, "the PC quit"));

    /* an earlier session's HELO and its QUIT, then the current HELO, all in one read: the QUIT is not the current PC's */
    t = start();
    g_batching = 1;
    helo(888, SCREENCAST_PIXFMT_H264, 0, 0);
    pc_send("QUIT", NULL, 0);
    helo(999, SCREENCAST_PIXFMT_H264, 0, 0);
    pc_flush();
    why = until_done(999, &frames);
    done(t);
    assert(frames >= 3 && !strcmp(why, "the PC quit"));

    /* the log past its cap: each rotation moves a full log to .1 */
    char dir[] = "/tmp/screencast-rotate-XXXXXX";
    assert(mkdtemp(dir));
    snprintf(g_log_path, sizeof g_log_path, "%s/bridge.log", dir);
    assert((g_log = fopen(g_log_path, "we")));
    g_quota = mmap(NULL, sizeof *g_quota, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(g_quota != MAP_FAILED);
    atomic_store(&g_quota->window_ms, (long long)(now_us() / 1000));
    atomic_store(&g_quota->lines, INT_MIN);
    for (int i = 0; i < 1500; i++) vlog("bridge %d %0400d", i, 0);
    char prev[320];
    snprintf(prev, sizeof prev, "%s.1", g_log_path);
    struct stat cur, old;
    assert(stat(g_log_path, &cur) == 0 && stat(prev, &old) == 0);
    assert(old.st_size > TG_LIMIT_LOG_BYTES && cur.st_size <= TG_LIMIT_LOG_BYTES + 1024);
    unlink(prev);
    assert(mkdir(prev, 0755) == 0);
    for (int i = 0; i < 1500; i++) vlog("bridge %d %0400d", i, 0);
    assert(!g_log && stat(g_log_path, &cur) == 0 && cur.st_size <= TG_LIMIT_LOG_BYTES + 1024);
    rmdir(prev);
    unlink(g_log_path);
    rmdir(dir);
    g_quota = NULL;

    /* STAT covers the interval up to when the counters were read, not up to when it went out */
    g_sample_age = 300000;
    t = start();
    helo(1010, SCREENCAST_PIXFMT_H264, 0, 0);
    for (;;) {
        uint8_t b[64];
        next_record(tag, b, sizeof b);
        if (strcmp(tag, "STAT")) continue;
        uint64_t at = (uint64_t)get32(b) << 32 | get32(b + 4);
        assert(now_us() - at >= g_sample_age);
        break;
    }
    pc_send("QUIT", NULL, 0);
    why = until_done(1010, &frames);
    done(t);
    g_sample_age = 0;

    puts("screencast bridge ok");
    return 0;
}
