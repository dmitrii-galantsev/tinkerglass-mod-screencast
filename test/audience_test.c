// SPDX-License-Identifier: AGPL-3.0-or-later
/* bridge/audience.c on the host: a status fixture becomes the exact JSON, whatever the contract does not
 * describe (or an old file) is "no audience", and a pick reaches a fake audience.sock as `pick N\n` after
 * the greeting with its memfd. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>

#include "../bridge/audience.c"

uint64_t now_us(void) { return 0; }

static char dir[128], analog[160], status[200], sock[200];

static void put(const char *text) {
    FILE *f = fopen(status, "w");
    assert(f && fputs(text, f) >= 0);
    fclose(f);
}

static const char GOOD[] =
    "tiles=4 cycle=17 selected=2 hop_ms=162\n"
    "0 R 1 5658 live ntsc -52 140\n"
    "1 R 2 5695 none - -90 0\n"
    "2 R 5 5806 stale pal -71 2300\n"
    "3 R 8 5917 live - -60 90\n";

static void bad(const char *why, const char *text) {
    put(text);
    char out[2048];
    if (audience_json(out, sizeof out, NULL) != -1) { fprintf(stderr, "accepted: %s\n", why); exit(1); }
}

/* the fake child: the greeting with a memfd, then the first line it is sent, written to `got` */
static pid_t fake_child(int listener, const char *got, int greet) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid) return pid;
    int c = accept(listener, NULL, NULL);
    assert(c >= 0);
    if (greet) {
        int m = memfd_create("ring", MFD_CLOEXEC);
        assert(m >= 0 && ftruncate(m, 4096) == 0);
        char one = 1;
        struct iovec iov = { &one, 1 };
        union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } cb;
        memset(&cb, 0, sizeof cb);
        struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.buf, .msg_controllen = sizeof cb.buf };
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &m, sizeof m);
        assert(sendmsg(c, &mh, MSG_NOSIGNAL) == 1);
    }
    char line[64];
    ssize_t n = read(c, line, sizeof line - 1);
    assert(n >= 0);
    FILE *f = fopen(got, "w");
    fwrite(line, 1, (size_t)n, f);
    fclose(f);
    _exit(0);
}

static void read_all(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    assert(f);
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
}

int main(void) {
    snprintf(dir, sizeof dir, "/tmp/audience-test-%d", (int)getpid());
    assert(mkdir(dir, 0700) == 0);
    snprintf(analog, sizeof analog, "%s/%s", dir, TG_AUDIENCE_API_RUN_DIR);
    assert(mkdir(analog, 0700) == 0);
    snprintf(status, sizeof status, "%s/%s", analog, TG_AUDIENCE_API_STATUS);
    snprintf(sock, sizeof sock, "%s/%s", analog, TG_AUDIENCE_API_SOCKET);
    setenv("TG_RUN_ROOT", dir, 1);
    char out[2048];
    int tiles = 0;

    assert(audience_json(out, sizeof out, &tiles) == -1);              /* absent */
    assert(audience_pick(0) == AUDIENCE_NONE);

    put(GOOD);
    int n = audience_json(out, sizeof out, &tiles);
    const char want[] =
        "{\"tiles\":[{\"slot\":0,\"band\":\"R\",\"ch\":1,\"mhz\":5658,\"state\":\"live\",\"dbm\":-52,\"age_ms\":140},"
        "{\"slot\":1,\"band\":\"R\",\"ch\":2,\"mhz\":5695,\"state\":\"none\",\"dbm\":-90,\"age_ms\":0},"
        "{\"slot\":2,\"band\":\"R\",\"ch\":5,\"mhz\":5806,\"state\":\"stale\",\"dbm\":-71,\"age_ms\":2300},"
        "{\"slot\":3,\"band\":\"R\",\"ch\":8,\"mhz\":5917,\"state\":\"live\",\"dbm\":-60,\"age_ms\":90}],\"selected\":2}";
    if (n != (int)strlen(want) || strcmp(out, want)) { fprintf(stderr, "json: %s\n", out); return 1; }
    assert(tiles == 4);

    /* a file the contract does not describe is no audience */
    bad("nine tiles", "tiles=9 cycle=1 selected=0 hop_ms=1\n0 R 1 5658 live ntsc -52 1\n");
    bad("short", "tiles=4 cycle=17 selected=2 hop_ms=162\n0 R 1 5658 live ntsc -52 140\n");
    bad("extra row", "tiles=1 cycle=1 selected=0 hop_ms=1\n0 R 1 5658 live ntsc -52 1\n1 R 2 5695 none - -90 0\n");
    bad("slot order", "tiles=2 cycle=1 selected=0 hop_ms=1\n1 R 1 5658 live ntsc -52 1\n0 R 2 5695 none - -90 0\n");
    bad("state word", "tiles=1 cycle=1 selected=0 hop_ms=1\n0 R 1 5658 dead ntsc -52 1\n");
    bad("channel 0", "tiles=1 cycle=1 selected=0 hop_ms=1\n0 R 0 5658 live ntsc -52 1\n");
    bad("selected out of range", "tiles=1 cycle=1 selected=1 hop_ms=1\n0 R 1 5658 live ntsc -52 1\n");
    bad("trailing words", "tiles=1 cycle=1 selected=0 hop_ms=1\n0 R 1 5658 live ntsc -52 1 \"x\n");
    bad("band", "tiles=1 cycle=1 selected=0 hop_ms=1\n0 \"} 1 5658 live ntsc -52 1\n");
    bad("empty", "");
    bad("no header", "0 R 1 5658 live ntsc -52 1\n");

    /* a leftover file of a child that died */
    put(GOOD);
    struct utimbuf old = { time(NULL) - 60, time(NULL) - 60 };
    assert(utime(status, &old) == 0);
    assert(audience_json(out, sizeof out, NULL) == -1);
    assert(audience_pick(1) == AUDIENCE_NONE);

    put(GOOD);
    assert(audience_pick(4) == AUDIENCE_BAD_SLOT);                     /* 4 tiles: 0 to 3 */
    assert(audience_pick(3) == AUDIENCE_NONE);                         /* nobody listens */

    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, sock);
    assert(bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 4) == 0);
    char got[220], text[64];
    snprintf(got, sizeof got, "%s/got", dir);

    pid_t pid = fake_child(l, got, 1);
    assert(audience_pick(3) == AUDIENCE_PICKED);
    int st;
    waitpid(pid, &st, 0);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    read_all(got, text, sizeof text);
    if (strcmp(text, "pick 3\n")) { fprintf(stderr, "got %s", text); return 1; }

    pid = fake_child(l, got, 0);                                        /* a child with no greeting */
    assert(audience_pick(0) == AUDIENCE_PICKED);
    waitpid(pid, &st, 0);
    read_all(got, text, sizeof text);
    assert(!strcmp(text, "pick 0\n"));

    close(l);
    assert(audience_pick(1) == AUDIENCE_NONE);                          /* a socket file nobody listens on */
    unlink(sock);
    unlink(status);
    unlink(got);
    rmdir(analog);
    rmdir(dir);
    puts("ok");
    return 0;
}
