// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * venc_hal.h: the parts of DJI's video encoder HAL (libduml_hal.so, libduml_vcodec.so) that the
 * H.264 helper (h264hw_helper.c, venc.c) uses, as reverse engineered from the goggles' firmware
 * 01.00.1600 (field names and layouts are ours; sizes and offsets are DJI's, pinned by the static
 * asserts). Only what a 640x480 NV12 H.264 storage-mode session needs is named.
 */
#ifndef TG_CAST_VENC_HAL_H
#define TG_CAST_VENC_HAL_H
#include <stddef.h>
#include <stdint.h>

#define VENC_PIXFMT_NV12 2
#define VENC_CODEC_H264 0
#define VENC_MODE_STORAGE 0
#define VENC_RC_CBR 1
#define VENC_WORK_OFFLINE 0         /* 1 and 2 need the R2T ioctls dji_services may not use */
#define VENC_ERR_QUEUE_FULL (-0x3ef)
#define VENC_STOP_GRACEFUL 2        /* drains, then releases the encoder; 1 drops what is queued */
#define VENC_INFO_SEQ_COPY 1
#define VENC_INFO_SEQ_SIZE 2
#define VENC_INFO_INSTANCE 0xb
#define VENC_INFO_TASKS 0xc
#define VENC_PACKET_LAST 0x8        /* the frame's last slice: its stream buffer may be reused */
#define VENC_ALLOC_FLAGS 0x200
#define VENC_ROW_ALIGN 512
#define VENC_PLANE_ALIGN 0x100

typedef struct venc_frame venc_frame_t;
typedef struct venc_stream venc_stream_t;

typedef struct {
    venc_stream_t *primary;
    venc_stream_t *secondary;
    uint8_t r10[0x10];
    uint32_t flags;
    uint32_t extra;
} venc_packet_t;

typedef int (*venc_stream_cb)(void *ctx, venc_packet_t *pkt);
typedef void (*venc_frame_cb)(void *ctx, venc_frame_t **slot);
typedef void (*venc_stat_cb)(void *ctx, const void *stat);

/* The session's configuration, 0x120 bytes (duss_hal_device_set_cfg and _start). */
typedef struct {
    uint32_t pix_fmt;           /* 0x00 */
    uint32_t width, height;     /* 0x04 */
    uint32_t stride;            /* 0x0c: the logical one; the buffers' is in venc_frame_t */
    uint32_t r10;
    uint32_t fps_num, fps_den;  /* 0x14 */
    uint32_t r1c, r20, r24;
    uint32_t codec;             /* 0x28 */
    uint32_t bitrate;           /* 0x2c: bit/s */
    uint32_t enc_mode;          /* 0x30 */
    uint32_t rc_mode;           /* 0x34 */
    uint32_t fps_ctrl;          /* 0x38: 1 as DJI's own client sets it for a fixed rate */
    uint32_t lp_ctrl;           /* 0x3c */
    uint32_t work_mode;         /* 0x40 */
    uint32_t crop[4];           /* 0x44: left, right, top, bottom */
    uint32_t enc_width, enc_height; /* 0x54 */
    uint8_t sync;               /* 0x5c */
    uint8_t hlg10;              /* 0x5d */
    uint8_t r5e[0x12];
    venc_stream_cb stream_cb;   /* 0x70 */
    void *stream_ctx;
    uint32_t r80[2];
    venc_frame_cb frame_cb;     /* 0x88 */
    void *frame_ctx;
    venc_stat_cb stat_cb;       /* 0x98 */
    void *stat_ctx;
    uint32_t ra8[2];
    uint32_t bit_depth;         /* 0xb0 */
    uint32_t rb4;
    uint32_t clk_div;           /* 0xb8 */
    uint32_t rbc;
    uint32_t idr_interval;      /* 0xc0 */
    uint32_t config_num;        /* 0xc4 */
    uint32_t rc8, rcc;
    uint32_t core_by_user;      /* 0xd0 */
    uint32_t core_id;
    uint32_t core_num;
    uint8_t rdc, double_p, re_encode, rdf;
    void *re_encode_cb, *re_encode_ctx;  /* 0xe0 */
    uint32_t re_encode_mode;    /* 0xf0 */
    uint32_t rf4[4];
    uint32_t slice_num;         /* 0x104 */
    uint32_t bsm_seg_num;
    uint32_t r10c[3];
    uint32_t max_parallel;      /* 0x118 */
    uint8_t batch;              /* 0x11c */
    uint8_t r11d[3];
} venc_cfg_t;

/* One encode request, 0x1b0 bytes (duss_hal_venc_encfrm). */
typedef struct {
    venc_frame_t *frame;        /* 0x000 */
    uint32_t mode2_arg, r00c;
    venc_stream_t *out[4];      /* 0x010 */
    venc_stream_t *out2[4];     /* 0x030 */
    uint32_t r050[7];
    uint32_t gmv_x, gmv_y, gmv_valid, r078;  /* 0x06c */
    uint32_t force_idr;         /* 0x07c */
    uint32_t r080[8];
    uint8_t roi[200];           /* 0x0a0 */
    uint32_t addr_mode;         /* 0x168 */
    uint32_t r16c;
    uint64_t *addr;             /* 0x170 */
    uint32_t force_idr_qp;      /* 0x178 */
    uint32_t r17c;
    uint8_t gdr_on, r181[3];    /* 0x180 */
    uint32_t gdr[6];
    uint8_t gdr_target_on, r19d[3];  /* 0x19c */
    uint32_t gdr_target;
    uint32_t r1a4[3];
} venc_req_t;

/* An input frame's descriptor, 0x330 bytes; DJI's HAL reads the fields named here. */
struct venc_frame {
    uint8_t r000[0x20];
    void *mem;                  /* 0x020: duss_hal_mem_alloc handle */
    uint32_t pix_fmt;           /* 0x028 */
    uint32_t r02c;
    uint64_t pts_us;            /* 0x030 */
    uint32_t width, height;     /* 0x038 */
    uint32_t y_stride, y_offset;    /* 0x040 */
    uint32_t r048;
    uint32_t y_height;          /* 0x04c */
    uint32_t r050[3];
    uint32_t uv_stride, uv_offset;  /* 0x05c */
    uint32_t r064;
    uint32_t uv_height;         /* 0x068 */
    uint32_t r06c[17];
    uint32_t planes;            /* 0x0b0 */
    uint8_t r0b4[0x27c];
};

/* An output buffer's descriptor, 0x1c8 bytes; the HAL fills size, data_offset, ready and pts. */
struct venc_stream {
    uint8_t r000[0x20];
    void *mem;                  /* 0x020 */
    uint8_t r028[0x10];
    uint32_t capacity, offset;  /* 0x038 */
    uint32_t size, data_offset; /* 0x040 */
    uint8_t r048[0x170];
    uint32_t ready;             /* 0x1b8 */
    uint32_t r1bc;
    uint64_t pts_us;            /* 0x1c0 */
};

typedef struct {
    uint32_t id;
    uint32_t pad;
    uint64_t arg;
    void *out;
} venc_info_req_t;

typedef struct { uint32_t bitrate, fps_num, fps_den; } venc_rate_t;

_Static_assert(sizeof(venc_cfg_t) == 0x120, "venc cfg size");
_Static_assert(offsetof(venc_cfg_t, codec) == 0x28 && offsetof(venc_cfg_t, work_mode) == 0x40 &&
               offsetof(venc_cfg_t, enc_width) == 0x54 && offsetof(venc_cfg_t, sync) == 0x5c &&
               offsetof(venc_cfg_t, stream_cb) == 0x70 && offsetof(venc_cfg_t, frame_cb) == 0x88 &&
               offsetof(venc_cfg_t, stat_cb) == 0x98 && offsetof(venc_cfg_t, bit_depth) == 0xb0 &&
               offsetof(venc_cfg_t, idr_interval) == 0xc0 && offsetof(venc_cfg_t, core_by_user) == 0xd0 &&
               offsetof(venc_cfg_t, double_p) == 0xdd && offsetof(venc_cfg_t, re_encode_cb) == 0xe0 &&
               offsetof(venc_cfg_t, re_encode_mode) == 0xf0 && offsetof(venc_cfg_t, slice_num) == 0x104 &&
               offsetof(venc_cfg_t, max_parallel) == 0x118 && offsetof(venc_cfg_t, batch) == 0x11c,
               "venc cfg layout");
_Static_assert(sizeof(venc_req_t) == 0x1b0, "venc request size");
_Static_assert(offsetof(venc_req_t, out) == 0x10 && offsetof(venc_req_t, out2) == 0x30 &&
               offsetof(venc_req_t, gmv_x) == 0x6c && offsetof(venc_req_t, force_idr) == 0x7c &&
               offsetof(venc_req_t, roi) == 0xa0 && offsetof(venc_req_t, addr_mode) == 0x168 &&
               offsetof(venc_req_t, addr) == 0x170 && offsetof(venc_req_t, force_idr_qp) == 0x178 &&
               offsetof(venc_req_t, gdr_on) == 0x180 && offsetof(venc_req_t, gdr) == 0x184 &&
               offsetof(venc_req_t, gdr_target_on) == 0x19c && offsetof(venc_req_t, gdr_target) == 0x1a0,
               "venc request layout");
_Static_assert(sizeof(venc_frame_t) == 0x330 && offsetof(venc_frame_t, mem) == 0x20 &&
               offsetof(venc_frame_t, pts_us) == 0x30 && offsetof(venc_frame_t, y_stride) == 0x40 &&
               offsetof(venc_frame_t, y_height) == 0x4c && offsetof(venc_frame_t, uv_stride) == 0x5c &&
               offsetof(venc_frame_t, uv_height) == 0x68 && offsetof(venc_frame_t, planes) == 0xb0,
               "venc frame layout");
_Static_assert(sizeof(venc_stream_t) == 0x1c8 && offsetof(venc_stream_t, capacity) == 0x38 &&
               offsetof(venc_stream_t, size) == 0x40 && offsetof(venc_stream_t, ready) == 0x1b8 &&
               offsetof(venc_stream_t, pts_us) == 0x1c0, "venc stream layout");
_Static_assert(sizeof(venc_packet_t) == 0x28 && offsetof(venc_packet_t, flags) == 0x20, "venc packet layout");
_Static_assert(sizeof(venc_info_req_t) == 24 && offsetof(venc_info_req_t, out) == 0x10, "venc info layout");

/* The HAL calls the client makes, so that the host tests can give it a fake one (test/venc_test.c). */
typedef struct { const char *name; void *attach, *detach, *rsv; } venc_dev_desc_t;
typedef struct {
    int (*initialize)(venc_dev_desc_t *);
    int (*deinitialize)(void);
    int (*device_open)(const char *, void *, void **);
    int (*device_start)(void *, void *);
    int (*device_stop)(void *, void *);
    int (*device_close)(void *);
    int (*device_set_cfg)(void *, void *);
    int (*mem_alloc)(void *, void **, uint32_t, uint32_t, uint32_t, uint32_t);
    int (*mem_map)(void *, void **);
    int (*mem_sync_ext)(void *, uint32_t, uint32_t, uint32_t);
    int (*mem_free)(void *);
    int (*venc_encfrm)(void *, venc_req_t *);
    int (*venc_get_info)(void *, venc_info_req_t *);
    int (*venc_get_ratectrl)(void *, venc_rate_t *);
    int (*venc_set_ratectrl)(void *, venc_rate_t *);
    venc_dev_desc_t devs[6];    /* the device table for initialize, NULL-terminated */
} venc_hal_t;
#endif
