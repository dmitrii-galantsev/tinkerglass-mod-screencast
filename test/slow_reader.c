// SPDX-License-Identifier: AGPL-3.0-or-later
/* A viewer on a slow link for http.test.ts: GET /cast/stream?src=SRC with a small receive buffer,
 * read at most KBPS, for SECONDS. Prints one line: frames, the bridge's dropped total from STAT, the
 * age of the frames that arrived in the last second (now - pts; same CLOCK_MONOTONIC as the bridge on
 * one host), and for H.264 the frames after a hole (pts more than PERIOD_US * 1.5 apart) that were not
 * key frames.
 * With STALL_MS it stops reading that long once a second, as a link that hiccups.
 *   slow_reader PORT NONCE KBPS SECONDS [SRC [PERIOD_US [STALL_MS]]] */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

int main(int argc, char **argv) {
    if (argc < 5) return 2;
    const int port = atoi(argv[1]), kbps = atoi(argv[3]), secs = atoi(argv[4]);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int rcv = 8192;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) return 1;
    char req[200];
    const char *src = argc > 5 ? argv[5] : "analog";
    const uint64_t period = argc > 6 ? strtoull(argv[6], NULL, 10) : 33333;
    const uint64_t stall = argc > 7 ? strtoull(argv[7], NULL, 10) * 1000u : 0;
    int n = snprintf(req, sizeof req, "GET /cast/stream?nonce=%s&src=%s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n", argv[2], src, port);
    if (write(fd, req, (size_t)n) != n) return 1;
    static uint8_t buf[1 << 22];
    size_t have = 0, at = 0;
    int head = 0;
    unsigned frames = 0, dropped = 0, holes = 0, bad_resume = 0;
    uint64_t last_pts = 0;
    uint64_t age_max_last = 0;
    const uint64_t t0 = now_us(), end = t0 + (uint64_t)secs * 1000000u;
    double credit = 0;
    uint64_t last = t0;
    while (now_us() < end) {
        usleep(5000);
        const uint64_t t = now_us();
        if ((t - t0) % 1000000u < stall && t - t0 > 1000000u) continue;
        credit += (double)(t - last) * kbps / 8000.0;
        last = t;
        if (credit < 512) continue;
        size_t want = (size_t)credit;
        if (want > sizeof buf - have) want = sizeof buf - have;
        ssize_t r = recv(fd, buf + have, want, MSG_DONTWAIT);
        if (r == 0) break;
        if (r < 0) continue;
        credit -= (double)r;
        have += (size_t)r;
        if (!head) {
            uint8_t *e = memmem(buf, have, "\r\n\r\n", 4);
            if (!e) continue;
            head = 1;
            at = (size_t)(e + 4 - buf);
        }
        while (have - at >= 8) {
            const uint32_t len = be32(buf + at);
            if (have - at < 4 + (size_t)len) break;
            const uint8_t *tag = buf + at + 4, *body = buf + at + 8;
            if (!memcmp(tag, "FRAM", 4)) {
                frames++;
                const uint64_t pts = be64(body);
                const uint64_t age = now_us() - pts;
                if (last_pts && pts > last_pts + period * 3 / 2) {
                    holes++;
                    /* the first NAL after the 12-byte head: SPS (7) or IDR (5) starts a key frame */
                    const uint8_t *nal = body + 12;
                    const int t = nal[nal[2] == 1 ? 3 : 4] & 0x1f;
                    if (strcmp(src, "analog") && t != 7 && t != 5) bad_resume++;
                }
                last_pts = pts;
                if (end - now_us() < 1000000u && age > age_max_last) age_max_last = age;
            }
            if (!memcmp(tag, "STAT", 4)) dropped += be32(body + 20);
            at += 4 + len;
        }
        if (at == have) at = have = 0;
        if (at > sizeof buf / 2) { memmove(buf, buf + at, have - at); have -= at; at = 0; }
    }
    printf("frames=%u dropped=%u age_ms=%llu holes=%u bad_resume=%u\n", frames, dropped,
           (unsigned long long)(age_max_last / 1000), holes, bad_resume);
    close(fd);
    return 0;
}
