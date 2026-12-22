// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * audience.c: see audience.h. The status file is replaced atomically once a round by the Analog mod
 * (line based, columns: slot band ch mhz live|stale|none ntsc|pal|- dbm age_ms), so a read is whole or
 * the file is absent.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "audience.h"
#include "bridge.h"

#define TILES_MAX TG_AUDIENCE_API_TILES_MAX
#define LINE_MAX_BYTES 160
#define FILE_MAX 2048

typedef struct {
    int slot, ch, mhz, dbm;
    long age_ms;
    char band;
    const char *state;
} tile_t;

static int path_of(char *out, size_t n, const char *name) {
    const char *root = getenv("TG_RUN_ROOT");
    if (!root || !*root) root = TG_PATH_RUN;
    int k = snprintf(out, n, "%s/%s/%s", root, TG_AUDIENCE_API_RUN_DIR, name);
    return k > 0 && (size_t)k < n ? 0 : -1;
}

/* key=<int> in a header line */
static int header_int(const char *line, const char *key, long *out) {
    const size_t kl = strlen(key);
    for (const char *p = line; (p = strstr(p, key)); p += kl) {
        if ((p != line && p[-1] != ' ') || p[kl] != '=') continue;
        char *end;
        errno = 0;
        long v = strtol(p + kl + 1, &end, 10);
        if (errno || end == p + kl + 1 || (*end && *end != ' ')) return -1;
        *out = v;
        return 0;
    }
    return -1;
}

static const char *state_of(const char *w) {
    if (!strcmp(w, "live")) return "live";
    if (!strcmp(w, "stale")) return "stale";
    if (!strcmp(w, "none")) return "none";
    return NULL;
}

/* One tile row of the file. 0 or -1 when it is not what the contract says. */
static int parse_tile(const char *line, int slot, tile_t *t) {
    char band[8], state[16], std[8];
    int ch, mhz, dbm;
    long age;
    int used = 0;
    if (sscanf(line, "%d %7s %d %d %15s %7s %d %ld%n", &t->slot, band, &ch, &mhz, state, std, &dbm, &age, &used) != 8) return -1;
    while (line[used] == ' ') used++;
    if (line[used]) return -1;
    t->state = state_of(state);
    if (t->slot != slot || !t->state || band[1] || !((band[0] >= 'A' && band[0] <= 'Z') || (band[0] >= 'a' && band[0] <= 'z'))) return -1;
    if (ch < 1 || ch > 8 || mhz < 1000 || mhz > 9999 || dbm < -128 || dbm > 127 || age < 0 || age > 3600000) return -1;
    t->band = band[0];
    t->ch = ch;
    t->mhz = mhz;
    t->dbm = dbm;
    t->age_ms = age;
    return 0;
}

static int read_status(tile_t *tiles, int *selected) {
    char path[300];
    if (path_of(path, sizeof path, TG_AUDIENCE_API_STATUS) < 0) return -1;
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    struct stat st;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    long long age_ms = fstat(fileno(f), &st) < 0 ? -1
                       : ((long long)now.tv_sec - (long long)st.st_mtim.tv_sec) * 1000 + (now.tv_nsec - st.st_mtim.tv_nsec) / 1000000;
    char buf[FILE_MAX + 1];
    size_t n = fread(buf, 1, FILE_MAX + 1, f);
    fclose(f);
    if (age_ms < -(long long)TG_AUDIENCE_API_STALE_MS || age_ms > TG_AUDIENCE_API_STALE_MS || n == 0 || n > FILE_MAX) return -1;
    buf[n] = 0;
    if (memchr(buf, 0, n)) return -1;
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    long count = 0, sel = 0;
    if (!line || strlen(line) > LINE_MAX_BYTES || header_int(line, "tiles", &count) < 0 || header_int(line, "selected", &sel) < 0 ||
        count < 1 || count > TILES_MAX || sel < 0 || sel >= count)
        return -1;
    for (int i = 0; i < count; i++) {
        line = strtok_r(NULL, "\n", &save);
        if (!line || strlen(line) > LINE_MAX_BYTES || parse_tile(line, i, &tiles[i]) < 0) return -1;
    }
    if (strtok_r(NULL, "\n", &save)) return -1;
    *selected = (int)sel;
    return (int)count;
}

int audience_json(char *out, size_t cap, int *tiles) {
    tile_t t[TILES_MAX];
    int sel = 0;
    int n = read_status(t, &sel);
    if (n < 0) return -1;
    size_t at = 0;
    int k = snprintf(out, cap, "{\"tiles\":[");
    if (k < 0 || (size_t)k >= cap) return -1;
    at = (size_t)k;
    for (int i = 0; i < n; i++) {
        k = snprintf(out + at, cap - at, "%s{\"slot\":%d,\"band\":\"%c\",\"ch\":%d,\"mhz\":%d,\"state\":\"%s\",\"dbm\":%d,\"age_ms\":%ld}",
                     i ? "," : "", t[i].slot, t[i].band, t[i].ch, t[i].mhz, t[i].state, t[i].dbm, t[i].age_ms);
        if (k < 0 || (size_t)k >= cap - at) return -1;
        at += (size_t)k;
    }
    k = snprintf(out + at, cap - at, "],\"selected\":%d}", sel);
    if (k < 0 || (size_t)k >= cap - at) return -1;
    if (tiles) *tiles = n;
    return (int)(at + (size_t)k);
}

/* The child sends one message with a memfd on connect (the tile ring); the bridge has no use for it, but the
 * child's send should not meet a closed peer, so it is taken and dropped. */
static void drop_greeting(int s) {
    struct pollfd pf = { s, POLLIN, 0 };
    if (poll(&pf, 1, 300) <= 0) return;
    char b[8];
    union { char buf[CMSG_SPACE(sizeof(int) * 4)]; struct cmsghdr align; } cb;
    struct iovec iov = { b, sizeof b };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.buf, .msg_controllen = sizeof cb.buf };
    if (recvmsg(s, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) <= 0) return;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            for (size_t o = CMSG_LEN(0); o + sizeof(int) <= c->cmsg_len; o += sizeof(int)) {
                int fd;
                memcpy(&fd, (char *)c + o, sizeof fd);
                close(fd);
            }
}

int audience_pick(unsigned slot) {
    tile_t t[TILES_MAX];
    int sel;
    int n = read_status(t, &sel);
    if (n < 0) return AUDIENCE_NONE;
    if (slot >= (unsigned)n) return AUDIENCE_BAD_SLOT;
    char path[300];
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (path_of(path, sizeof path, TG_AUDIENCE_API_SOCKET) < 0 || strlen(path) >= sizeof a.sun_path) return AUDIENCE_FAILED;
    memcpy(a.sun_path, path, strlen(path) + 1);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return AUDIENCE_FAILED;
    int rc = AUDIENCE_FAILED;
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
        if (errno == ENOENT || errno == ECONNREFUSED) rc = AUDIENCE_NONE;
    } else {
        drop_greeting(s);
        char line[24];
        int k = snprintf(line, sizeof line, "pick %u\n", slot);
        if (send(s, line, (size_t)k, MSG_NOSIGNAL) == k) rc = AUDIENCE_PICKED;
    }
    close(s);
    return rc;
}
