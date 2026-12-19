// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * jpeg.c: baseline sequential DCT JPEG, 4:2:0, standard Annex K Huffman and quantization tables.
 * The forward DCT is a fixed-point separable transform: K[u][x] = C(u)/2 cos((2x+1)u*pi/16) * 4096
 * folded over symmetric pairs, so each 1-D transform is 4 multiplies per output. It is written for
 * a small ARM core (no float in the per-block path); output size is steered by the quality argument.
 */
#include "jpeg.h"
#include <math.h>
#include <string.h>

#define ZIGZAG_LEN 64
static const uint8_t zigzag[ZIGZAG_LEN] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

static const uint8_t q_luma[64] = {
    16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99
};
static const uint8_t q_chroma[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99
};

/* Huffman tables (bits counts then symbols), Annex K. */
static const uint8_t dc_l_bits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t dc_l_vals[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t dc_c_bits[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t dc_c_vals[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t ac_l_bits[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125 };
static const uint8_t ac_l_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa
};
static const uint8_t ac_c_bits[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119 };
static const uint8_t ac_c_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x07, 0x51, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa
};

static const uint8_t *const huff_bits[4] = { dc_l_bits, ac_l_bits, dc_c_bits, ac_c_bits };
static const uint8_t *const huff_vals_l[4] = { dc_l_vals, ac_l_vals, dc_c_vals, ac_c_vals };
static const int huff_n[4] = { 12, 162, 12, 162 };
static uint16_t huff_code[4][256];
static uint8_t huff_len[4][256];
static int16_t kt[8][4];                /* K[u][x] for x = 0..3, folded */
static int ready;

static void build_tables(void) {
    static const double c_u[8] = { 0.7071067811865476, 1, 1, 1, 1, 1, 1, 1 };
    for (int u = 0; u < 8; u++)
        for (int x = 0; x < 4; x++)
            kt[u][x] = (int16_t)lrint((c_u[u] / 2.0) * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0) * 4096.0);
    for (int t = 0; t < 4; t++) {
        int code = 0, at = 0;
        memset(huff_code[t], 0, sizeof huff_code[t]);
        memset(huff_len[t], 0, sizeof huff_len[t]);
        for (int len = 1; len <= 16; len++) {
            for (int k = 0; k < huff_bits[t][len - 1]; k++) {
                uint8_t v = huff_vals_l[t][at++];
                huff_code[t][v] = (uint16_t)code;
                huff_len[t][v] = (uint8_t)len;
                code++;
            }
            code <<= 1;
        }
    }
    ready = 1;
}

static void dct1d(const int *in, int *out, int shift) {
    for (int u = 0; u < 8; u++) {
        int s = 0;
        if (u & 1)
            for (int x = 0; x < 4; x++) s += (int)kt[u][x] * (in[x] - in[7 - x]);
        else
            for (int x = 0; x < 4; x++) s += (int)kt[u][x] * (in[x] + in[7 - x]);
        out[u] = shift ? (s + (1 << (shift - 1))) >> shift : s;
    }
}

typedef struct { uint8_t *p; size_t cap, n; uint32_t acc; int bits; int bad; } bw_t;

static void out_byte(bw_t *b, uint8_t v) {
    if (b->n >= b->cap) { b->bad = 1; return; }
    b->p[b->n++] = v;
}

static void ent_byte(bw_t *b, uint8_t v) {
    out_byte(b, v);
    if (v == 0xff) out_byte(b, 0);
}

static void bw_bits(bw_t *b, uint32_t code, int len) {
    if (b->bad) return;
    b->acc = (b->acc << len) | (code & ((1u << len) - 1));
    b->bits += len;
    while (b->bits >= 8) {
        b->bits -= 8;
        ent_byte(b, (uint8_t)(b->acc >> b->bits));
    }
}

static void bw_flush(bw_t *b) {
    if (b->bad) return;
    if (b->bits > 0) {
        int pad = 8 - b->bits;
        bw_bits(b, (1u << pad) - 1, pad);
    }
}

static void raw_u16(bw_t *b, uint16_t v) { out_byte(b, (uint8_t)(v >> 8)); out_byte(b, (uint8_t)v); }

static int quant(int v, int q) {
    int d = q * 4096;
    if (v >= 0) return (v + d / 2) / d;
    return (v - d / 2) / d;
}

/* The real block transform and entropy coding. in[64] is row-major (row = y). */
static void encode_block(bw_t *b, const int *in, const uint8_t *qt, int comp, int *prev_dc) {
    int col_in[8], col_out[8];
    int f[64];       /* f[v*8+u] = 4096 * F(u,v) */
    /* pass 1: transform each column (vertical frequency v into rows of f) */
    for (int x = 0; x < 8; x++) {
        for (int y = 0; y < 8; y++) col_in[y] = in[y * 8 + x];
        dct1d(col_in, col_out, 12);
        for (int v = 0; v < 8; v++) f[v * 8 + x] = col_out[v];
    }
    /* pass 2: transform each row (horizontal frequency u) */
    int row_in[8], row_out[8], zz[64];
    for (int v = 0; v < 8; v++) {
        for (int x = 0; x < 8; x++) row_in[x] = f[v * 8 + x];
        dct1d(row_in, row_out, 0);
        for (int u = 0; u < 8; u++) zz[v * 8 + u] = quant(row_out[u], qt[v * 8 + u]);
    }
    int zc[64];
    for (int k = 0; k < 64; k++) zc[k] = zz[zigzag[k]];
    int dc = zc[0] - *prev_dc;
    *prev_dc = zc[0];
    int cat = dc < 0 ? -dc : dc, n = 0;
    while (cat) { n++; cat >>= 1; }
    bw_bits(b, huff_code[comp ? 2 : 0][n], huff_len[comp ? 2 : 0][n]);
    if (n) {
        uint32_t bits = dc < 0 ? (uint32_t)(dc + (1 << n) - 1) : (uint32_t)dc;
        bw_bits(b, bits, n);
    }
    int run = 0;
    const int ac = comp ? 3 : 1;
    for (int k = 1; k < 64; k++) {
        int val = zc[k];
        if (!val) { run++; continue; }
        while (run >= 16) {
            bw_bits(b, huff_code[ac][0xf0], huff_len[ac][0xf0]);
            run -= 16;
        }
        int sz = val < 0 ? -val : val, s = 0;
        while (sz) { s++; sz >>= 1; }
        uint8_t sym = (uint8_t)((run << 4) | s);
        bw_bits(b, huff_code[ac][sym], huff_len[ac][sym]);
        uint32_t bits = val < 0 ? (uint32_t)(val + (1 << s) - 1) : (uint32_t)val;
        bw_bits(b, bits, s);
        run = 0;
    }
    if (run) bw_bits(b, huff_code[ac][0x00], huff_len[ac][0x00]);
}

long jpeg_encode_nv12(const uint8_t *y, int y_stride, const uint8_t *uv, int uv_stride, int w, int h, int quality,
                      uint8_t *out, size_t cap) {
    if (!ready) build_tables();
    if (!y || !uv || !out || w <= 0 || h <= 0 || w > 4096 || h > 4096 || y_stride < w || uv_stride < w) return -1;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    uint8_t ql[64], qc[64];
    for (int i = 0; i < 64; i++) {
        int a = (q_luma[i] * scale + 50) / 100;
        int c = (q_chroma[i] * scale + 50) / 100;
        ql[i] = (uint8_t)(a < 1 ? 1 : a > 255 ? 255 : a);
        qc[i] = (uint8_t)(c < 1 ? 1 : c > 255 ? 255 : c);
    }
    bw_t b = { out, cap, 0, 0, 0, 0 };
    raw_u16(&b, 0xffd8);                                 /* SOI */
    raw_u16(&b, 0xffe0); raw_u16(&b, 16);
    static const uint8_t jfif[14] = { 'J','F','I','F',0, 1,1, 0, 0,1, 0,1, 0,0 };
    for (int i = 0; i < 14; i++) out_byte(&b, jfif[i]);
    raw_u16(&b, 0xffdb); raw_u16(&b, 2 + 65 * 2);
    out_byte(&b, 0); for (int k = 0; k < 64; k++) out_byte(&b, ql[zigzag[k]]);
    out_byte(&b, 1); for (int k = 0; k < 64; k++) out_byte(&b, qc[zigzag[k]]);
    raw_u16(&b, 0xffc0); raw_u16(&b, 17);                 /* SOF0: 8-bit, 3 components, 4:2:0 */
    out_byte(&b, 8); raw_u16(&b, (uint16_t)h); raw_u16(&b, (uint16_t)w);
    out_byte(&b, 3);
    out_byte(&b, 1); out_byte(&b, 0x22); out_byte(&b, 0);
    out_byte(&b, 2); out_byte(&b, 0x11); out_byte(&b, 1);
    out_byte(&b, 3); out_byte(&b, 0x11); out_byte(&b, 1);
    for (int t = 0; t < 4; t++) {
        raw_u16(&b, 0xffc4);
        raw_u16(&b, (uint16_t)(2 + 1 + 16 + huff_n[t]));
        static const uint8_t dht_id[4] = { 0x00, 0x10, 0x01, 0x11 };
        out_byte(&b, dht_id[t]);
        for (int i = 0; i < 16; i++) out_byte(&b, huff_bits[t][i]);
        for (int i = 0; i < huff_n[t]; i++) out_byte(&b, huff_vals_l[t][i]);
    }
    raw_u16(&b, 0xffda); raw_u16(&b, 12);
    out_byte(&b, 3);
    out_byte(&b, 1); out_byte(&b, 0x00);
    out_byte(&b, 2); out_byte(&b, 0x11);
    out_byte(&b, 3); out_byte(&b, 0x11);
    out_byte(&b, 0); out_byte(&b, 63); out_byte(&b, 0);

    int prev_y = 0, prev_cb = 0, prev_cr = 0;
    const int mcus_x = (w + 15) / 16, mcus_y = (h + 15) / 16;
    int blk[64];
    for (int my = 0; my < mcus_y; my++) {
        for (int mx = 0; mx < mcus_x; mx++) {
            const int x0 = mx * 16, y0 = my * 16;
            for (int bk = 0; bk < 4; bk++) {
                const int bx = x0 + (bk & 1) * 8, by = y0 + (bk >> 1) * 8;
                for (int r = 0; r < 8; r++) {
                    int sy = by + r;
                    if (sy >= h) sy = h - 1;
                    const uint8_t *src = y + (size_t)sy * y_stride;
                    for (int c = 0; c < 8; c++) {
                        int sx = bx + c;
                        if (sx >= w) sx = w - 1;
                        blk[r * 8 + c] = (int)src[sx] - 128;
                    }
                }
                encode_block(&b, blk, ql, 0, &prev_y);
            }
            const int cy0 = y0 / 2, cx0 = x0 / 2;
            for (int comp = 0; comp < 2; comp++) {
                for (int r = 0; r < 8; r++) {
                    int sy = cy0 + r;
                    if (sy >= h / 2) sy = h / 2 - 1;
                    const uint8_t *src = uv + (size_t)sy * uv_stride;
                    for (int c = 0; c < 8; c++) {
                        int sx = cx0 + c;
                        if (sx >= w / 2) sx = w / 2 - 1;
                        blk[r * 8 + c] = (int)src[sx * 2 + comp] - 128;
                    }
                }
                encode_block(&b, blk, qc, 1, comp ? &prev_cr : &prev_cb);
            }
            if (b.bad) return -1;
        }
    }
    bw_flush(&b);
    if (b.bad) return -1;
    raw_u16(&b, 0xffd9);
    if (b.bad) return -1;
    return (long)b.n;
}
