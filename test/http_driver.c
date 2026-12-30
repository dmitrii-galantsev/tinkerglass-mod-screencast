// SPDX-License-Identifier: AGPL-3.0-or-later
/* The real bridge (bridge_test.c's --serve: fan-out, listeners, HTTP, the bridge's own status and
 * portal files) over fake sources, with the HTTP listener registered. The fake liveview publishes the
 * access units of TG_TEST_CLIP (an Annex B file) round and round instead of its own bytes, so a
 * browser or ffprobe can decode what the bridge serves. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>

#include "bridge.h"
#include "fanout.h"

static void clip_publish(cast_frame *f);
#define cast_publish(f) clip_publish(f)
#include "bridge_test.c"
#undef cast_publish

typedef struct { uint8_t *p; size_t n; int key; } clip_au_t;
static clip_au_t *g_clip;
static size_t g_clip_n, g_clip_at;

/* Annex B access units, ended by a slice NAL (type 1 or 5), joined with 4-byte start codes */
static void clip_load(void) {
    const char *path = getenv("TG_TEST_CLIP");
    FILE *fp = path ? fopen(path, "rb") : NULL;
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    rewind(fp);
    uint8_t *d = malloc((size_t)size);
    if (!d || fread(d, 1, (size_t)size, fp) != (size_t)size) exit(3);
    fclose(fp);
    size_t cap = 0;
    int key = 0;
    uint8_t *au = malloc((size_t)size * 2);
    size_t an = 0;
    for (long i = 0; i + 3 < size;) {
        long sc = d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 ? 3 : d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 0 && d[i + 3] == 1 ? 4 : 0;
        if (!sc) { i++; continue; }
        long s = i + sc, e = s;
        while (e + 3 < size && !(d[e] == 0 && d[e + 1] == 0 && (d[e + 2] == 1 || (d[e + 2] == 0 && d[e + 3] == 1)))) e++;
        if (e + 3 >= size) e = size;
        int type = d[s] & 0x1f;
        memcpy(au + an, "\0\0\0\1", 4);
        memcpy(au + an + 4, d + s, (size_t)(e - s));
        an += 4 + (size_t)(e - s);
        if (type == 5) key = 1;
        if (type == 1 || type == 5) {
            if (g_clip_n == cap) g_clip = realloc(g_clip, (cap = cap ? cap * 2 : 64) * sizeof *g_clip);
            g_clip[g_clip_n++] = (clip_au_t){ memcpy(malloc(an), au, an), an, key };
            an = 0;
            key = 0;
        }
        i = e;
    }
    free(au);
    free(d);
}

static void clip_publish(cast_frame *f) {
    if (f->w) { (cast_publish)(f); return; }
    if (!g_clip_n) clip_load();
    if (!g_clip_n) { (cast_publish)(f); return; }
    clip_au_t *au = &g_clip[g_clip_at++ % g_clip_n];
    cast_frame *c = cast_frame_new(au->n);
    if (!c) { cast_unref(f); return; }
    memcpy(c->data, au->p, au->n);
    c->pts_us = f->pts_us;
    c->key = au->key;
    cast_unref(f);
    (cast_publish)(c);
}
