// SPDX-License-Identifier: AGPL-3.0-or-later
/* jpeg.h: a small baseline 4:2:0 JPEG encoder for NV12 frames (bridge/jpeg.c). */
#ifndef TG_CAST_JPEG_H
#define TG_CAST_JPEG_H
#include <stddef.h>
#include <stdint.h>

/* Encodes w x h NV12 (y: w*h bytes at y_stride, uv: interleaved at uv_stride, h/2 rows) as a
 * baseline JPEG file (quality 1..90; higher is taken as 90), into out (cap bytes). Returns the file
 * size, or -1 when the output does not fit or the arguments are unusable. */
long jpeg_encode_nv12(const uint8_t *y, int y_stride, const uint8_t *uv, int uv_stride, int w, int h, int quality,
                      uint8_t *out, size_t cap);
#endif
