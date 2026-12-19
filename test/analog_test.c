// SPDX-License-Identifier: AGPL-3.0-or-later
/* bridge/analog.c on the host: a slot overwritten after its last seq check keeps the timestamp read
 * inside that check, not the next slot's timestamp. The fake encoder and frame allocator place the
 * writer exactly between the check and the frame's publication. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../bridge/analog.c"

static atomic_int alloc_entered, alloc_release, published;
static uint64_t published_pts;

uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

cast_frame *cast_frame_new(size_t n) {
    atomic_store(&alloc_entered, 1);
    while (!atomic_load(&alloc_release)) usleep(1000);
    cast_frame *f = calloc(1, sizeof *f + n);
    assert(f);
    atomic_init(&f->refs, 1);
    f->n = n;
    return f;
}

void cast_unref(cast_frame *f) {
    if (f && atomic_fetch_sub(&f->refs, 1) == 1) free(f);
}

void cast_publish(cast_frame *f) {
    published_pts = f->pts_us;
    atomic_fetch_add(&published, 1);
    cast_unref(f);
    atomic_store(&A.stop, 1);
    char byte = 1;
    (void)!write(A.wake[1], &byte, 1);
}

void cast_gap(void) {}
void cast_source_died(const char *why) { (void)why; }
const cast_encoder_t *hwenc_start(int kind, int max_w, int max_h, int fps, int kbps) {
    (void)kind; (void)max_w; (void)max_h; (void)fps; (void)kbps;
    return NULL;
}
void hwenc_stop(void) {}
int hwenc_usable(int kind) { (void)kind; return 0; }
long jpeg_encode_nv12(const uint8_t *y, int y_stride, const uint8_t *uv, int uv_stride, int w, int h, int quality,
                      uint8_t *out, size_t cap) {
    (void)y; (void)y_stride; (void)uv; (void)uv_stride; (void)w; (void)h; (void)quality; (void)out; (void)cap;
    return -1;
}

static long encode(const uint8_t *y, const uint8_t *uv, int stride, int w, int h, const rate_t *r,
                   int want_key, uint8_t *out, size_t cap, int *key) {
    (void)y; (void)uv; (void)stride; (void)w; (void)h; (void)r; (void)want_key;
    assert(cap >= 4);
    memcpy(out, "test", 4);
    *key = 1;
    return 4;
}

int main(void) {
    const size_t slot_size = 64 + 16 * 16 * 3 / 2;
    memset(&A, 0, sizeof A);
    A.map_size = 64 + 3 * slot_size;
    A.map = calloc(1, A.map_size);
    assert(A.map);
    A.base_off = A.data_off = 64;
    A.slot_size = slot_size;
    A.slots = 3;
    A.width = A.height = A.stride = 16;
    A.fps = 60;
    A.enc_cap = 64;
    A.enc = malloc(A.enc_cap);
    assert(A.enc);
    static const cast_encoder_t encoder = { SCREENCAST_PIXFMT_H264, 0, encode };
    A.encoder = &encoder;
    A.sock = A.wake[0] = A.wake[1] = -1;
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    A.sock = sv[0];
    assert(pipe(A.wake) == 0);
    rate_init(&A.rate, now_us(), A.fps);

    cast_hdr_t *hdr = (cast_hdr_t *)A.map;
    cast_slot_t *slot = (cast_slot_t *)(A.map + A.base_off);
    atomic_store(&hdr->latest_seq, 1);
    atomic_store(&slot->seq, 1);
    slot->pts_us = 1000;

    pthread_t thread;
    assert(pthread_create(&thread, NULL, analog_thread, NULL) == 0);
    while (!atomic_load(&alloc_entered)) usleep(1000);

    /* The encoder and the last seq check are done; the frame allocator is blocked. Replace the slot. */
    atomic_store(&slot->seq, 0);
    slot->pts_us = 2000;
    memset(A.map + A.base_off + A.data_off, 0x5a, 16 * 16 * 3 / 2);
    atomic_store(&slot->seq, 2);
    atomic_store(&hdr->latest_seq, 2);
    atomic_store(&alloc_release, 1);
    pthread_join(thread, NULL);

    assert(atomic_load(&published) == 1);
    assert(published_pts == 1000);
    close(sv[0]);
    close(sv[1]);
    close(A.wake[0]);
    close(A.wake[1]);
    free(A.enc);
    free(A.map);
    puts("ok");
    return 0;
}
