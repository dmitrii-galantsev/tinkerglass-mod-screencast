// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * jpeg.c: baseline sequential DCT JPEG, 4:2:0, standard Annex K Huffman and quantization tables.
 * The forward DCT is the Arai-Agui-Nakajima factorisation (5 multiplies per 1-D transform) in
 * fixed point; its output scale is folded into per-quality reciprocal quantizers, so the per-block
 * path has no division. On the goggles' Cortex-A55 the direct form took 34-50 ms for 640x480.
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
static int ready;

static void build_tables(void) {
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

#define FIX_BITS 14
#define FIX_0_382683433 6270
#define FIX_0_541196100 8867
#define FIX_0_707106781 11585
#define FIX_1_306562965 21407
#define MUL(v, c) (((v) * (c)) >> FIX_BITS)

#define RECIP_BITS 16
/* above this a quantizer of 1 makes a reciprocal that no longer fits 16 bits */
#define JPEG_QUALITY_TOP 90
/* recip[u * 8 + v] (transposed, like the transform's output) = 2^RECIP_BITS / (8 q[k] s(u) s(v)), s(0) = 1, s(k) = sqrt(2) cos(k pi / 16):
 * the scale the AAN output carries on top of the true coefficient. */
static void build_recip(const uint8_t *q, uint16_t *recip) {
    double s[8];
    s[0] = 1.0;
    for (int k = 1; k < 8; k++) s[k] = sqrt(2.0) * cos(k * 3.14159265358979323846 / 16.0);
    for (int v = 0; v < 8; v++)
        for (int u = 0; u < 8; u++)
            recip[u * 8 + v] = (uint16_t)lrint((double)(1 << RECIP_BITS) / (8.0 * q[v * 8 + u] * s[u] * s[v]));
}

typedef struct { uint8_t *p; size_t cap, n; uint64_t acc; int bits; int bad; } bw_t;

static void out_byte(bw_t *b, uint8_t v) {
    if (b->n >= b->cap) { b->bad = 1; return; }
    b->p[b->n++] = v;
}

static inline void bw_bits(bw_t *b, uint32_t code, int len) {
    b->acc = (b->acc << len) | (code & ((1u << len) - 1));
    b->bits += len;
    if (b->bits < 32) return;
    if (b->n + 8 > b->cap) { b->bad = 1; b->bits = 0; return; }
    while (b->bits >= 8) {
        b->bits -= 8;
        const uint8_t v = (uint8_t)(b->acc >> b->bits);
        b->p[b->n++] = v;
        if (v == 0xff) b->p[b->n++] = 0;
    }
}

static void bw_flush(bw_t *b) {
    if (b->bits & 7) bw_bits(b, (1u << (8 - (b->bits & 7))) - 1, 8 - (b->bits & 7));
    while (b->bits >= 8) {
        b->bits -= 8;
        const uint8_t v = (uint8_t)(b->acc >> b->bits);
        out_byte(b, v);
        if (v == 0xff) out_byte(b, 0);
    }
}

static void raw_u16(bw_t *b, uint16_t v) { out_byte(b, (uint8_t)(v >> 8)); out_byte(b, (uint8_t)v); }

static inline int nbits(int v) {
    unsigned a = (unsigned)(v < 0 ? -v : v);
    return a ? 32 - __builtin_clz(a) : 0;
}

#if defined(__aarch64__)
#include <arm_neon.h>

static inline void aan_rows16(int16x8_t *r) {
    const int16x8_t t0 = vaddq_s16(r[0], r[7]), t7 = vsubq_s16(r[0], r[7]);
    const int16x8_t t1 = vaddq_s16(r[1], r[6]), t6 = vsubq_s16(r[1], r[6]);
    const int16x8_t t2 = vaddq_s16(r[2], r[5]), t5 = vsubq_s16(r[2], r[5]);
    const int16x8_t t3 = vaddq_s16(r[3], r[4]), t4 = vsubq_s16(r[3], r[4]);
    const int16x8_t e10 = vaddq_s16(t0, t3), e13 = vsubq_s16(t0, t3), e11 = vaddq_s16(t1, t2), e12 = vsubq_s16(t1, t2);
    const int16x8_t z1 = vqrdmulhq_n_s16(vaddq_s16(e12, e13), 23170);           /* 0.707106781 in Q15 */
    r[0] = vaddq_s16(e10, e11);
    r[4] = vsubq_s16(e10, e11);
    r[2] = vaddq_s16(e13, z1);
    r[6] = vsubq_s16(e13, z1);
    const int16x8_t o10 = vaddq_s16(t4, t5), o11 = vaddq_s16(t5, t6), o12 = vaddq_s16(t6, t7);
    const int16x8_t z5 = vqrdmulhq_n_s16(vsubq_s16(o10, o12), 12540);           /* 0.382683433 */
    const int16x8_t z2 = vaddq_s16(vqrdmulhq_n_s16(o10, 17734), z5);            /* 0.541196100 */
    const int16x8_t z4 = vaddq_s16(vaddq_s16(o12, vqrdmulhq_n_s16(o12, 10045)), z5); /* 1.306562965 */
    const int16x8_t z3 = vqrdmulhq_n_s16(o11, 23170);
    const int16x8_t z11 = vaddq_s16(t7, z3), z13 = vsubq_s16(t7, z3);
    r[5] = vaddq_s16(z13, z2);
    r[3] = vsubq_s16(z13, z2);
    r[1] = vaddq_s16(z11, z4);
    r[7] = vsubq_s16(z11, z4);
}

static inline void transpose16(int16x8_t *r) {
    int16x8_t b[8];
    for (int i = 0; i < 8; i += 2) {
        b[i] = vtrn1q_s16(r[i], r[i + 1]);
        b[i + 1] = vtrn2q_s16(r[i], r[i + 1]);
    }
    int32x4_t c[8];
    for (int i = 0; i < 8; i += 4) {
        c[i] = vtrn1q_s32(vreinterpretq_s32_s16(b[i]), vreinterpretq_s32_s16(b[i + 2]));
        c[i + 2] = vtrn2q_s32(vreinterpretq_s32_s16(b[i]), vreinterpretq_s32_s16(b[i + 2]));
        c[i + 1] = vtrn1q_s32(vreinterpretq_s32_s16(b[i + 1]), vreinterpretq_s32_s16(b[i + 3]));
        c[i + 3] = vtrn2q_s32(vreinterpretq_s32_s16(b[i + 1]), vreinterpretq_s32_s16(b[i + 3]));
    }
    for (int i = 0; i < 4; i++) {
        r[i] = vreinterpretq_s16_s64(vtrn1q_s64(vreinterpretq_s64_s32(c[i]), vreinterpretq_s64_s32(c[i + 4])));
        r[i + 4] = vreinterpretq_s16_s64(vtrn2q_s64(vreinterpretq_s64_s32(c[i]), vreinterpretq_s64_s32(c[i + 4])));
    }
}

static inline uint64_t nonzero_mask(const int16_t *z) {
    static const uint8_t w[8] = { 1, 2, 4, 8, 16, 32, 64, 128 };
    const uint8x8_t bits = vld1_u8(w);
    uint64_t m = 0;
    for (int i = 0; i < 8; i++) {
        const uint8x8_t nz = vmovn_u16(vtstq_s16(vld1q_s16(z + i * 8), vld1q_s16(z + i * 8)));
        m |= (uint64_t)vaddv_u8(vand_u8(nz, bits)) << (i * 8);
    }
    return m;
}

/* 8x8 samples at src (row pitch stride; step 1, or 2 with comp 0/1 for interleaved UV) to quantized
 * coefficients, transposed (q[u * 8 + v]). */
static void block_coefs(const uint8_t *src, int stride, int step, int comp, const uint16_t *recip, int16_t *q) {
    int16x8_t r[8];
    const int16x8_t bias = vdupq_n_s16(128);
    for (int i = 0; i < 8; i++) {
        uint8x8_t px;
        if (step == 1) px = vld1_u8(src + (size_t)i * stride);
        else px = vld2_u8(src + (size_t)i * stride).val[comp];
        r[i] = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(px)), bias);
    }
    aan_rows16(r);
    transpose16(r);
    aan_rows16(r);
    for (int i = 0; i < 8; i++) {
        const uint16x8_t a = vreinterpretq_u16_s16(vabsq_s16(r[i]));
        const uint16x8_t rec = vld1q_u16(recip + i * 8);
        const uint16x8_t m = vcombine_u16(vrshrn_n_u32(vmull_u16(vget_low_u16(a), vget_low_u16(rec)), RECIP_BITS),
                                          vrshrn_n_u32(vmull_high_u16(a, rec), RECIP_BITS));
        const int16x8_t sm = vreinterpretq_s16_u16(m);
        vst1q_s16(q + i * 8, vbslq_s16(vcltzq_s16(r[i]), vnegq_s16(sm), sm));
    }
}
#else
static inline uint64_t nonzero_mask(const int16_t *z) {
    uint64_t m = 0;
    for (int k = 0; k < 64; k++) m |= (uint64_t)(z[k] != 0) << k;
    return m;
}

/* The AAN transform down each of the 8 columns of a row-major block, in place. One loop over the
 * columns, so the compiler runs all eight at once in vector lanes. */
static inline void aan_cols(int *restrict p) {
    for (int i = 0; i < 8; i++) {
        const int t0 = p[i] + p[56 + i], t7 = p[i] - p[56 + i];
        const int t1 = p[8 + i] + p[48 + i], t6 = p[8 + i] - p[48 + i];
        const int t2 = p[16 + i] + p[40 + i], t5 = p[16 + i] - p[40 + i];
        const int t3 = p[24 + i] + p[32 + i], t4 = p[24 + i] - p[32 + i];

        const int e10 = t0 + t3, e13 = t0 - t3, e11 = t1 + t2, e12 = t1 - t2;
        const int z1 = MUL(e12 + e13, FIX_0_707106781);
        p[i] = e10 + e11;
        p[32 + i] = e10 - e11;
        p[16 + i] = e13 + z1;
        p[48 + i] = e13 - z1;

        const int o10 = t4 + t5, o11 = t5 + t6, o12 = t6 + t7;
        const int z5 = MUL(o10 - o12, FIX_0_382683433);
        const int z2 = MUL(o10, FIX_0_541196100) + z5;
        const int z4 = MUL(o12, FIX_1_306562965) + z5;
        const int z3 = MUL(o11, FIX_0_707106781);
        const int z11 = t7 + z3, z13 = t7 - z3;
        p[40 + i] = z13 + z2;
        p[24 + i] = z13 - z2;
        p[8 + i] = z11 + z4;
        p[56 + i] = z11 - z4;
    }
}

static inline void transpose8(const int *restrict in, int *restrict out) {
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++) out[c * 8 + r] = in[r * 8 + c];
}

static void block_coefs(const uint8_t *src, int stride, int step, int comp, const uint16_t *recip, int16_t *q) {
    int blk[64], t[64];
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++) blk[r * 8 + c] = (int)src[(size_t)r * stride + c * step + comp] - 128;
    aan_cols(blk);
    transpose8(blk, t);
    aan_cols(t);
    for (int k = 0; k < 64; k++) {
        const uint32_t a = (uint32_t)(t[k] < 0 ? -t[k] : t[k]);
        const int m = (int)((a * recip[k] + (1u << (RECIP_BITS - 1))) >> RECIP_BITS);
        q[k] = (int16_t)(t[k] < 0 ? -m : m);
    }
}
#endif

/* q: quantized coefficients in the transposed order block_coefs leaves them in. */
static void encode_block(bw_t *b, const int16_t *q, int comp, int *prev_dc) {
    /* the zigzag order (from the transposed block) and a bit per non-zero coefficient: the loop below
     * visits only those, so a block costs about its size in the file, not 64 steps. Written out: a
     * gather through an index table cost more than the transform on the A55. */
    int16_t zc[64];
    zc[0] = q[0];
    zc[1] = q[8];
    zc[2] = q[1];
    zc[3] = q[2];
    zc[4] = q[9];
    zc[5] = q[16];
    zc[6] = q[24];
    zc[7] = q[17];
    zc[8] = q[10];
    zc[9] = q[3];
    zc[10] = q[4];
    zc[11] = q[11];
    zc[12] = q[18];
    zc[13] = q[25];
    zc[14] = q[32];
    zc[15] = q[40];
    zc[16] = q[33];
    zc[17] = q[26];
    zc[18] = q[19];
    zc[19] = q[12];
    zc[20] = q[5];
    zc[21] = q[6];
    zc[22] = q[13];
    zc[23] = q[20];
    zc[24] = q[27];
    zc[25] = q[34];
    zc[26] = q[41];
    zc[27] = q[48];
    zc[28] = q[56];
    zc[29] = q[49];
    zc[30] = q[42];
    zc[31] = q[35];
    zc[32] = q[28];
    zc[33] = q[21];
    zc[34] = q[14];
    zc[35] = q[7];
    zc[36] = q[15];
    zc[37] = q[22];
    zc[38] = q[29];
    zc[39] = q[36];
    zc[40] = q[43];
    zc[41] = q[50];
    zc[42] = q[57];
    zc[43] = q[58];
    zc[44] = q[51];
    zc[45] = q[44];
    zc[46] = q[37];
    zc[47] = q[30];
    zc[48] = q[23];
    zc[49] = q[31];
    zc[50] = q[38];
    zc[51] = q[45];
    zc[52] = q[52];
    zc[53] = q[59];
    zc[54] = q[60];
    zc[55] = q[53];
    zc[56] = q[46];
    zc[57] = q[39];
    zc[58] = q[47];
    zc[59] = q[54];
    zc[60] = q[61];
    zc[61] = q[62];
    zc[62] = q[55];
    zc[63] = q[63];
    const uint64_t nz = nonzero_mask(zc);
    const int dc = zc[0] - *prev_dc;
    *prev_dc = zc[0];
    const int dct = comp ? 2 : 0, act = comp ? 3 : 1;
    const int n = nbits(dc);
    const uint32_t dbits = dc < 0 ? (uint32_t)(dc + (1 << n) - 1) : (uint32_t)dc;
    bw_bits(b, ((uint32_t)huff_code[dct][n] << n) | (n ? dbits & ((1u << n) - 1) : 0), huff_len[dct][n] + n);
    uint64_t ac = nz & ~(uint64_t)1;
    int at = 0;
    while (ac) {
        const int k = __builtin_ctzll(ac);
        ac &= ac - 1;
        int run = k - at - 1;
        at = k;
        while (run >= 16) {
            bw_bits(b, huff_code[act][0xf0], huff_len[act][0xf0]);
            run -= 16;
        }
        const int val = zc[k];
        const int s = nbits(val);
        const int sym = (run << 4) | s;
        const uint32_t vbits = val < 0 ? (uint32_t)(val + (1 << s) - 1) : (uint32_t)val;
        bw_bits(b, ((uint32_t)huff_code[act][sym] << s) | (vbits & ((1u << s) - 1)), huff_len[act][sym] + s);
    }
    if (at < 63) bw_bits(b, huff_code[act][0x00], huff_len[act][0x00]);
}

/* An 8x8 block that crosses the picture's edge, the last row and column repeated, into tmp (pitch 8 * step). */
static void edge_block(const uint8_t *plane, int stride, int step, int w, int h, int x0, int y0, uint8_t *tmp) {
    for (int r = 0; r < 8; r++) {
        const int sy = y0 + r < h ? y0 + r : h - 1;
        for (int c = 0; c < 8; c++) {
            const int sx = x0 + c < w ? x0 + c : w - 1;
            for (int k = 0; k < step; k++) tmp[r * 8 * step + c * step + k] = plane[(size_t)sy * stride + sx * step + k];
        }
    }
}

long jpeg_encode_nv12(const uint8_t *y, int y_stride, const uint8_t *uv, int uv_stride, int w, int h, int quality,
                      uint8_t *out, size_t cap) {
    if (!ready) build_tables();
    if (!y || !uv || !out || w <= 0 || h <= 0 || w > 4096 || h > 4096 || y_stride < w || uv_stride < w) return -1;
    if (quality < 1) quality = 1;
    if (quality > JPEG_QUALITY_TOP) quality = JPEG_QUALITY_TOP;
    const int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    uint8_t ql[64], qc[64];
    for (int i = 0; i < 64; i++) {
        const int a = (q_luma[i] * scale + 50) / 100;
        const int c = (q_chroma[i] * scale + 50) / 100;
        ql[i] = (uint8_t)(a < 1 ? 1 : a > 255 ? 255 : a);
        qc[i] = (uint8_t)(c < 1 ? 1 : c > 255 ? 255 : c);
    }
    static int last_quality;
    static uint16_t rl[64], rc[64];
    if (quality != last_quality) {
        build_recip(ql, rl);
        build_recip(qc, rc);
        last_quality = quality;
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
    if (b.bad) return -1;

    int prev_y = 0, prev_cb = 0, prev_cr = 0;
    const int mcus_x = (w + 15) / 16, mcus_y = (h + 15) / 16;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    int16_t q[64];
    uint8_t tmp[128];
    for (int my = 0; my < mcus_y; my++) {
        for (int mx = 0; mx < mcus_x; mx++) {
            const int x0 = mx * 16, y0 = my * 16;
            for (int bk = 0; bk < 4; bk++) {
                const int bx = x0 + (bk & 1) * 8, by = y0 + (bk >> 1) * 8;
                if (bx + 8 <= w && by + 8 <= h) {
                    block_coefs(y + (size_t)by * y_stride + bx, y_stride, 1, 0, rl, q);
                } else {
                    edge_block(y, y_stride, 1, w, h, bx, by, tmp);
                    block_coefs(tmp, 8, 1, 0, rl, q);
                }
                encode_block(&b, q, 0, &prev_y);
            }
            const int cx = x0 / 2, cy = y0 / 2;
            const uint8_t *src = uv + (size_t)cy * uv_stride + (size_t)cx * 2;
            int pitch = uv_stride;
            if (cx + 8 > cw || cy + 8 > ch) {
                edge_block(uv, uv_stride, 2, cw, ch, cx, cy, tmp);
                src = tmp;
                pitch = 16;
            }
            block_coefs(src, pitch, 2, 0, rc, q);
            encode_block(&b, q, 1, &prev_cb);
            block_coefs(src, pitch, 2, 1, rc, q);
            encode_block(&b, q, 1, &prev_cr);
            if (b.bad) return -1;
        }
    }
    bw_flush(&b);
    raw_u16(&b, 0xffd9);
    if (b.bad) return -1;
    return (long)b.n;
}
