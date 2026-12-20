#ifndef PS5DISP_DIRECT_PROTO_H
#define PS5DISP_DIRECT_PROTO_H

/*
 * Direct Path B wire protocol ("PS5V") for zero-Sunshine, zero-ENet/UDP
 * PS5 Avcap2 -> USB-C FunctionFS -> Android AMediaCodec + AAudio display.
 *
 * Every USB bulk transfer (<= 65536 B) contains one or more packed 28-byte
 * little-endian records:
 *   [0..3]   magic       = 0x50533556 ("PS5V")
 *   [4]      version     = 1
 *   [5]      op          = DIRECT_OP_*
 *   [6..7]   flags       = op-specific bitmask
 *   [8..11]  seq         = frame / audio sequence number
 *   [12..15] aux         = op-specific u32 (total AU len, W<<16|H, SR<<16|ch, tag)
 *   [16..23] pts_us      = sender monotonic microseconds (or fps/rate on CONFIG)
 *   [24..27] payload_len = bytes following header (<= 65508)
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS5DISP_DIRECT_MAGIC 0x50533556u /* "PS5V" */
#define PS5DISP_DIRECT_VERSION 1u
#define PS5DISP_DIRECT_HDR_SIZE 28u
#define PS5DISP_DIRECT_XFER_SIZE 65536u
#define PS5DISP_DIRECT_MAX_PAYLOAD (PS5DISP_DIRECT_XFER_SIZE - PS5DISP_DIRECT_HDR_SIZE)
#define PS5DISP_DIRECT_TCP_PORT 47950u

enum {
  DIRECT_OP_NOP = 0,
  DIRECT_OP_HELLO = 1,
  DIRECT_OP_CONFIG = 2,
  DIRECT_OP_VIDEO_AU = 3,
  DIRECT_OP_AUDIO_PCM = 4,
  DIRECT_OP_PING = 5,
  DIRECT_OP_PONG = 6,
  DIRECT_OP_KEYFRAME_REQ = 7,
  DIRECT_OP_PAD_STATE = 8,
  DIRECT_OP_PAD_MOTION = 9,
  DIRECT_OP_PAD_OUTPUT = 10,
  DIRECT_OP_HOST_INFO = 11,
  DIRECT_OP_STREAM_CTRL = 12,
  DIRECT_OP_DAEMON_CFG = 13,
  DIRECT_OP_DAEMON_STATUS = 14,
};

#define PS5DISP_DIRECT_PAD_STATE_SIZE   24u
#define PS5DISP_DIRECT_PAD_MOTION_SIZE  24u
#define PS5DISP_DIRECT_PAD_OUTPUT_SIZE  32u
#define PS5DISP_DIRECT_STREAM_CTRL_SIZE 16u
#define PS5DISP_DIRECT_DAEMON_CFG_SIZE  8u
#define PS5DISP_DIRECT_HOST_INFO_MAX    1024u
#define PS5DISP_DIRECT_DAEMON_STAT_MAX  512u

/* DIRECT_OP_STREAM_CTRL actions */
enum {
  DIRECT_CTRL_STOP = 0,
  DIRECT_CTRL_START = 1,
  DIRECT_CTRL_QUERY_INFO = 2,
  DIRECT_CTRL_REOPEN_PAD = 3,
  DIRECT_CTRL_PAD_ONLY = 4,
};

/* DIRECT_OP_STREAM_CTRL flags */
#define DIRECT_CTRL_FLAG_PAD    0x0001u
#define DIRECT_CTRL_FLAG_RUMBLE 0x0002u

struct ps5disp_direct_pad_state {
  uint32_t buttons;
  uint8_t lx, ly, rx, ry;
  uint8_t l2, r2;
  uint8_t touch_count;
  uint8_t touch0_id;
  uint16_t touch0_x, touch0_y;
  uint8_t touch1_id;
  uint8_t pad_flags;
  uint16_t touch1_x, touch1_y;
  uint16_t reserved;
};

struct ps5disp_direct_pad_motion {
  float gyro[3];
  float accel[3];
};

struct ps5disp_direct_pad_output {
  uint8_t motor_heavy;
  uint8_t motor_light;
  uint8_t color_r;
  uint8_t color_g;
  uint8_t color_b;
  uint8_t flags;
  uint8_t reserved[2];
  uint8_t triggers[24]; /* PS5 ps_pad_output.triggers: [1..11]=L2, [12..22]=R2 */
};

struct ps5disp_direct_daemon_cfg {
  uint8_t hidraw_forward;
  uint8_t rumble_en;
  uint8_t lightbar_en;
  uint8_t triggers_en;
  uint8_t gyro_en;
  uint8_t grab_evdev;
  uint8_t reserved[2];
};

struct ps5disp_direct_stream_ctrl {
  uint8_t action;
  uint8_t codec;       /* 0 = H.264, 1 = HEVC */
  uint8_t res_mode;    /* 4 = 1080p, 5 = 1440p */
  uint8_t audio_enable;
  uint16_t bitrate_mbps;
  uint16_t flags;      /* DIRECT_CTRL_FLAG_* */
  uint32_t user_id;    /* 0 = auto */
  uint32_t reserved;
};

/* DIRECT_OP_CONFIG flags */
#define DIRECT_CFG_HEVC 0x0001u
#define DIRECT_CFG_HDR  0x0002u

/* DIRECT_OP_VIDEO_AU flags */
#define DIRECT_VFLAG_KEYFRAME    0x0001u
#define DIRECT_VFLAG_FIRST_CHUNK 0x0002u
#define DIRECT_VFLAG_LAST_CHUNK  0x0004u

struct ps5disp_direct_hdr {
  uint32_t magic;
  uint8_t version;
  uint8_t op;
  uint16_t flags;
  uint32_t seq;
  uint32_t aux;
  uint64_t pts_us;
  uint32_t payload_len;
};

static inline void ps5disp_dir_wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void ps5disp_dir_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void ps5disp_dir_wr64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i) p[i] = (uint8_t)((v >> (i * 8)) & 0xffu);
}

static inline uint16_t ps5disp_dir_rd16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t ps5disp_dir_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint64_t ps5disp_dir_rd64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= ((uint64_t)p[i] << (i * 8));
  return v;
}

static inline void ps5disp_direct_encode_hdr(uint8_t out[PS5DISP_DIRECT_HDR_SIZE],
                                             const struct ps5disp_direct_hdr *h) {
  ps5disp_dir_wr32(out + 0, PS5DISP_DIRECT_MAGIC);
  out[4] = PS5DISP_DIRECT_VERSION;
  out[5] = h->op;
  ps5disp_dir_wr16(out + 6, h->flags);
  ps5disp_dir_wr32(out + 8, h->seq);
  ps5disp_dir_wr32(out + 12, h->aux);
  ps5disp_dir_wr64(out + 16, h->pts_us);
  ps5disp_dir_wr32(out + 24, h->payload_len);
}

static inline int ps5disp_direct_decode_hdr(const uint8_t in[PS5DISP_DIRECT_HDR_SIZE],
                                            struct ps5disp_direct_hdr *h) {
  h->magic = ps5disp_dir_rd32(in + 0);
  h->version = in[4];
  h->op = in[5];
  h->flags = ps5disp_dir_rd16(in + 6);
  h->seq = ps5disp_dir_rd32(in + 8);
  h->aux = ps5disp_dir_rd32(in + 12);
  h->pts_us = ps5disp_dir_rd64(in + 16);
  h->payload_len = ps5disp_dir_rd32(in + 24);
  if (h->magic != PS5DISP_DIRECT_MAGIC) return -1;
  if (h->version != PS5DISP_DIRECT_VERSION) return -2;
  if (h->payload_len > PS5DISP_DIRECT_MAX_PAYLOAD) return -3;
  return 0;
}

/*
 * Pack a single record into buf[off..cap). Returns new offset, or 0 if it
 * doesn't fit.
 */
static inline size_t ps5disp_direct_append(uint8_t *buf, size_t off, size_t cap,
                                           uint8_t op, uint16_t flags,
                                           uint32_t seq, uint32_t aux,
                                           uint64_t pts_us,
                                           const void *payload,
                                           uint32_t payload_len) {
  size_t need = PS5DISP_DIRECT_HDR_SIZE + (size_t)payload_len;
  if (payload_len > PS5DISP_DIRECT_MAX_PAYLOAD || off + need > cap) return 0;
  struct ps5disp_direct_hdr h;
  memset(&h, 0, sizeof(h));
  h.op = op;
  h.flags = flags;
  h.seq = seq;
  h.aux = aux;
  h.pts_us = pts_us;
  h.payload_len = payload_len;
  ps5disp_direct_encode_hdr(buf + off, &h);
  if (payload_len > 0 && payload) {
    memcpy(buf + off + PS5DISP_DIRECT_HDR_SIZE, payload, payload_len);
  }
  return off + need;
}

/*
 * ZLP-avoidance for USB 2.0 High-Speed (wMaxPacketSize=512): if a bulk
 * transfer length is an exact multiple of 512 and strictly below 65536,
 * append a 28-byte DIRECT_OP_NOP record so the transfer ends with a short
 * packet (28 % 512 != 0).
 */
static inline size_t ps5disp_direct_zlp_pad(uint8_t *buf, size_t len, size_t cap) {
  if (len > 0 && len < PS5DISP_DIRECT_XFER_SIZE && (len % 512u) == 0) {
    if (len + PS5DISP_DIRECT_HDR_SIZE <= cap) {
      size_t nl = ps5disp_direct_append(buf, len, cap, DIRECT_OP_NOP, 0, 0, 0,
                                        0, NULL, 0);
      if (nl > 0) return nl;
    }
  }
  return len;
}

static inline void ps5disp_direct_encode_pad(
    uint8_t out[PS5DISP_DIRECT_PAD_STATE_SIZE],
    const struct ps5disp_direct_pad_state *p) {
  ps5disp_dir_wr32(out + 0, p->buttons);
  out[4] = p->lx;
  out[5] = p->ly;
  out[6] = p->rx;
  out[7] = p->ry;
  out[8] = p->l2;
  out[9] = p->r2;
  out[10] = p->touch_count;
  out[11] = p->touch0_id;
  ps5disp_dir_wr16(out + 12, p->touch0_x);
  ps5disp_dir_wr16(out + 14, p->touch0_y);
  out[16] = p->touch1_id;
  out[17] = p->pad_flags;
  ps5disp_dir_wr16(out + 18, p->touch1_x);
  ps5disp_dir_wr16(out + 20, p->touch1_y);
  ps5disp_dir_wr16(out + 22, p->reserved);
}

static inline int ps5disp_direct_decode_pad(
    const uint8_t *in, size_t len, struct ps5disp_direct_pad_state *p) {
  if (len < PS5DISP_DIRECT_PAD_STATE_SIZE) return -1;
  p->buttons = ps5disp_dir_rd32(in + 0);
  p->lx = in[4];
  p->ly = in[5];
  p->rx = in[6];
  p->ry = in[7];
  p->l2 = in[8];
  p->r2 = in[9];
  p->touch_count = in[10] > 2u ? 2u : in[10];
  p->touch0_id = in[11];
  p->touch0_x = ps5disp_dir_rd16(in + 12);
  p->touch0_y = ps5disp_dir_rd16(in + 14);
  p->touch1_id = in[16];
  p->pad_flags = in[17];
  p->touch1_x = ps5disp_dir_rd16(in + 18);
  p->touch1_y = ps5disp_dir_rd16(in + 20);
  p->reserved = ps5disp_dir_rd16(in + 22);
  return 0;
}

static inline void ps5disp_direct_encode_motion(
    uint8_t out[PS5DISP_DIRECT_PAD_MOTION_SIZE],
    const struct ps5disp_direct_pad_motion *m) {
  uint32_t tmp;
  for (int i = 0; i < 3; ++i) {
    memcpy(&tmp, &m->gyro[i], 4);
    ps5disp_dir_wr32(out + (size_t)(i * 4), tmp);
  }
  for (int i = 0; i < 3; ++i) {
    memcpy(&tmp, &m->accel[i], 4);
    ps5disp_dir_wr32(out + 12u + (size_t)(i * 4), tmp);
  }
}

static inline int ps5disp_direct_decode_motion(
    const uint8_t *in, size_t len, struct ps5disp_direct_pad_motion *m) {
  if (len < PS5DISP_DIRECT_PAD_MOTION_SIZE) return -1;
  uint32_t tmp;
  for (int i = 0; i < 3; ++i) {
    tmp = ps5disp_dir_rd32(in + (size_t)(i * 4));
    memcpy(&m->gyro[i], &tmp, 4);
  }
  for (int i = 0; i < 3; ++i) {
    tmp = ps5disp_dir_rd32(in + 12u + (size_t)(i * 4));
    memcpy(&m->accel[i], &tmp, 4);
  }
  return 0;
}

static inline void ps5disp_direct_encode_pad_output(
    uint8_t out[PS5DISP_DIRECT_PAD_OUTPUT_SIZE],
    const struct ps5disp_direct_pad_output *o) {
  out[0] = o->motor_heavy;
  out[1] = o->motor_light;
  out[2] = o->color_r;
  out[3] = o->color_g;
  out[4] = o->color_b;
  out[5] = o->flags;
  out[6] = o->reserved[0];
  out[7] = o->reserved[1];
  memcpy(out + 8, o->triggers, 24);
}

static inline int ps5disp_direct_decode_pad_output(
    const uint8_t *in, size_t len, struct ps5disp_direct_pad_output *o) {
  if (len < 8u) return -1;
  o->motor_heavy = in[0];
  o->motor_light = in[1];
  o->color_r = in[2];
  o->color_g = in[3];
  o->color_b = in[4];
  o->flags = in[5];
  o->reserved[0] = in[6];
  o->reserved[1] = in[7];
  if (len >= PS5DISP_DIRECT_PAD_OUTPUT_SIZE) {
    memcpy(o->triggers, in + 8, 24);
  } else {
    memset(o->triggers, 0, 24);
  }
  return 0;
}

static inline void ps5disp_direct_encode_daemon_cfg(
    uint8_t out[PS5DISP_DIRECT_DAEMON_CFG_SIZE],
    const struct ps5disp_direct_daemon_cfg *c) {
  out[0] = c->hidraw_forward;
  out[1] = c->rumble_en;
  out[2] = c->lightbar_en;
  out[3] = c->triggers_en;
  out[4] = c->gyro_en;
  out[5] = c->grab_evdev;
  out[6] = c->reserved[0];
  out[7] = c->reserved[1];
}

static inline int ps5disp_direct_decode_daemon_cfg(
    const uint8_t *in, size_t len, struct ps5disp_direct_daemon_cfg *c) {
  if (len < PS5DISP_DIRECT_DAEMON_CFG_SIZE) return -1;
  c->hidraw_forward = in[0];
  c->rumble_en = in[1];
  c->lightbar_en = in[2];
  c->triggers_en = in[3];
  c->gyro_en = in[4];
  c->grab_evdev = in[5];
  c->reserved[0] = in[6];
  c->reserved[1] = in[7];
  return 0;
}

static inline void ps5disp_direct_encode_stream_ctrl(
    uint8_t out[PS5DISP_DIRECT_STREAM_CTRL_SIZE],
    const struct ps5disp_direct_stream_ctrl *c) {
  out[0] = c->action;
  out[1] = c->codec;
  out[2] = c->res_mode;
  out[3] = c->audio_enable;
  ps5disp_dir_wr16(out + 4, c->bitrate_mbps);
  ps5disp_dir_wr16(out + 6, c->flags);
  ps5disp_dir_wr32(out + 8, c->user_id);
  ps5disp_dir_wr32(out + 12, c->reserved);
}

static inline int ps5disp_direct_decode_stream_ctrl(
    const uint8_t *in, size_t len, struct ps5disp_direct_stream_ctrl *c) {
  if (len < PS5DISP_DIRECT_STREAM_CTRL_SIZE) return -1;
  c->action = in[0];
  c->codec = in[1];
  c->res_mode = in[2];
  c->audio_enable = in[3];
  c->bitrate_mbps = ps5disp_dir_rd16(in + 4);
  c->flags = ps5disp_dir_rd16(in + 6);
  c->user_id = ps5disp_dir_rd32(in + 8);
  c->reserved = ps5disp_dir_rd32(in + 12);
  return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* PS5DISP_DIRECT_PROTO_H */
