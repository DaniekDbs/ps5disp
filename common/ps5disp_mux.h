#ifndef PS5DISP_MUX_H
#define PS5DISP_MUX_H

#include "ps5disp_proto.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS5DISP_MUX_MAGIC 0x5053354Du /* "PS5M" */
#define PS5DISP_MUX_VERSION 1u
#define PS5DISP_MUX_XFER_SIZE 65536u
#define PS5DISP_MUX_BATCH_HDR_SIZE 16u
#define PS5DISP_MUX_REC_HDR_SIZE 16u
#define PS5DISP_MUX_MAX_BODY (PS5DISP_MUX_XFER_SIZE - PS5DISP_MUX_BATCH_HDR_SIZE)
#define PS5DISP_MUX_MAX_RECORD_PAYLOAD (PS5DISP_MUX_XFER_SIZE - 32u)
#define PS5DISP_MUX_WMAXPACKET_HS 512u
#define PS5DISP_MUX_BFLAG_ZLP_PAD 1u

#define PS5DISP_MUX_TCP_INIT_WIN 262144u
#define PS5DISP_MUX_TCP_WIN_UPDATE_THRESH 32768u
#define PS5DISP_MUX_DEFAULT_HTTP_PORT 47900u

/* Sunshine / Moonlight ports */
#define PS5DISP_NUM_TCP_PORTS 3
#define PS5DISP_NUM_UDP_PORTS 5
#define PS5DISP_PORT_TCP_HTTPS 47984u
#define PS5DISP_PORT_TCP_HTTP 47989u
#define PS5DISP_PORT_TCP_RTSP 48010u
#define PS5DISP_PORT_UDP_VIDEO 47998u
#define PS5DISP_PORT_UDP_INPUT 47999u
#define PS5DISP_PORT_UDP_AUDIO 48000u
#define PS5DISP_PORT_UDP_AUX 48002u
#define PS5DISP_PORT_UDP_CTRL 48010u

static const uint16_t ps5disp_tcp_ports[PS5DISP_NUM_TCP_PORTS] = {
    PS5DISP_PORT_TCP_HTTPS,
    PS5DISP_PORT_TCP_HTTP,
    PS5DISP_PORT_TCP_RTSP,
};

static const uint16_t ps5disp_udp_ports[PS5DISP_NUM_UDP_PORTS] = {
    PS5DISP_PORT_UDP_VIDEO,
    PS5DISP_PORT_UDP_INPUT,
    PS5DISP_PORT_UDP_AUDIO,
    PS5DISP_PORT_UDP_AUX,
    PS5DISP_PORT_UDP_CTRL,
};

enum ps5disp_mux_op {
  MUX_OP_NOP = 0,
  MUX_OP_HELLO = 1,
  MUX_OP_PING = 2,
  MUX_OP_PONG = 3,
  MUX_OP_TCP_OPEN = 4,
  MUX_OP_TCP_OPEN_OK = 5,
  MUX_OP_TCP_DATA = 6,
  MUX_OP_TCP_FIN = 7,
  MUX_OP_TCP_RST = 8,
  MUX_OP_TCP_WINDOW = 9,
  MUX_OP_UDP_DATA = 10,
  MUX_OP_STATS = 11,
};

enum ps5disp_mux_lane {
  MUX_LANE_CTRL = 0,  /* HELLO, PING, PONG, STATS, TCP ctrl */
  MUX_LANE_RT = 1,    /* ENet input, Opus audio, UDP ctrl */
  MUX_LANE_VIDEO = 2, /* HEVC video datagrams (drop-oldest on saturation) */
  MUX_LANE_TCP = 3,   /* TCP bulk payload data */
  MUX_LANE_COUNT = 4,
};

struct ps5disp_mux_batch_hdr {
  uint32_t magic;
  uint16_t version;
  uint16_t flags;
  uint32_t body_len;
  uint32_t batch_seq;
};

struct ps5disp_mux_rec_hdr {
  uint8_t op;
  uint8_t priority;
  uint16_t port;
  uint32_t flow_id;
  uint32_t payload_len;
  uint32_t aux;
};

_Static_assert(sizeof(struct ps5disp_mux_batch_hdr) == PS5DISP_MUX_BATCH_HDR_SIZE,
               "mux batch header must be 16 bytes");
_Static_assert(sizeof(struct ps5disp_mux_rec_hdr) == PS5DISP_MUX_REC_HDR_SIZE,
               "mux record header must be 16 bytes");

#define PS5DISP_PEER_STATS_SIZE 48u

struct ps5disp_peer_stats {
  uint64_t tx_bytes;
  uint64_t rx_bytes;
  uint32_t usb_errors;
  uint32_t video_drops;
  uint32_t active_tcp;
  uint32_t active_udp;
  uint32_t usb_speed;
  uint32_t flags;
};

enum ps5disp_mux_parse_err {
  PS5DISP_MUX_OK = 0,
  PS5DISP_MUX_ERR_SHORT = -1,
  PS5DISP_MUX_ERR_MAGIC = -2,
  PS5DISP_MUX_ERR_VERSION = -3,
  PS5DISP_MUX_ERR_LENGTH = -4,
  PS5DISP_MUX_ERR_RECORD = -5,
};

static inline uint8_t ps5disp_mux_udp_lane(uint16_t port) {
  return (port == PS5DISP_PORT_UDP_VIDEO) ? (uint8_t)MUX_LANE_VIDEO
                                          : (uint8_t)MUX_LANE_RT;
}

void ps5disp_mux_batch_encode_hdr(uint8_t *out,
                                  const struct ps5disp_mux_batch_hdr *h);
void ps5disp_mux_batch_decode_hdr(const uint8_t *in,
                                  struct ps5disp_mux_batch_hdr *h);
void ps5disp_mux_rec_encode_hdr(uint8_t *out,
                                const struct ps5disp_mux_rec_hdr *r);
void ps5disp_mux_rec_decode_hdr(const uint8_t *in,
                                struct ps5disp_mux_rec_hdr *r);

void ps5disp_peer_stats_encode(uint8_t *out, const struct ps5disp_peer_stats *s);
void ps5disp_peer_stats_decode(const uint8_t *in, struct ps5disp_peer_stats *s);

/*
 * Finalize a TX batch whose body already occupies [16, 16 + body_len) inside
 * buf (capacity >= PS5DISP_MUX_XFER_SIZE). If total < 65536 and is a multiple
 * of 512, appends a 16-byte MUX_OP_NOP record and sets ZLP_PAD so USB HS does
 * not require a zero-length packet.
 * Returns final wire length (>0), or 0 on invalid arguments.
 */
size_t ps5disp_mux_finalize_batch(uint8_t *buf, size_t cap, uint32_t body_len,
                                  uint32_t batch_seq, uint16_t flags,
                                  int *zlp_padded_out);

typedef int (*ps5disp_mux_rec_cb)(const struct ps5disp_mux_rec_hdr *rec,
                                  const uint8_t *payload, void *ctx);

/* Strictly validate a batch buffer and invoke cb for each non-NOP record. */
int ps5disp_mux_batch_parse(const uint8_t *buf, size_t len,
                            struct ps5disp_mux_batch_hdr *hdr_out,
                            ps5disp_mux_rec_cb cb, void *ctx);

/* Priority packet queue (4 strict lanes, drop-oldest on Lane 2 video cap). */
#define PS5DISP_TXQ_CAP_CTRL 256u
#define PS5DISP_TXQ_CAP_RT 256u
#define PS5DISP_TXQ_CAP_VIDEO 1024u
#define PS5DISP_TXQ_CAP_TCP 256u
#define PS5DISP_TXQ_VIDEO_MAX_BYTES (1536u * 1024u)

struct ps5disp_txq_item {
  struct ps5disp_mux_rec_hdr hdr;
  uint8_t *data;
};

struct ps5disp_txq_lane {
  struct ps5disp_txq_item *ring;
  uint32_t cap;
  uint32_t head;
  uint32_t tail;
  uint32_t count;
  size_t bytes;
};

struct ps5disp_mux_txq {
  struct ps5disp_txq_lane lanes[MUX_LANE_COUNT];
  uint32_t next_batch_seq;
  uint64_t video_drops_backpressure;
  uint64_t ctrl_drops;
  uint64_t rt_drops;
  uint64_t tcp_drops;
  uint64_t zlp_pads;
  uint64_t batches_packed;
};

int ps5disp_mux_txq_init(struct ps5disp_mux_txq *q);
void ps5disp_mux_txq_destroy(struct ps5disp_mux_txq *q);
void ps5disp_mux_txq_clear(struct ps5disp_mux_txq *q);
int ps5disp_mux_txq_empty(const struct ps5disp_mux_txq *q);
int ps5disp_mux_txq_lane_space(const struct ps5disp_mux_txq *q, uint8_t lane);
size_t ps5disp_mux_txq_total_bytes(const struct ps5disp_mux_txq *q);

/* Push a record (copies payload into queue-owned buffer). Returns 0 on ok, -1 on drop/error. */
int ps5disp_mux_txq_push(struct ps5disp_mux_txq *q, uint8_t op, uint8_t lane,
                         uint16_t port, uint32_t flow_id, uint32_t aux,
                         const void *payload, uint32_t payload_len);

/*
 * Pack strictly highest-priority records into out (cap >= 65536), applying
 * ZLP-avoidance. Returns wire transfer length, or 0 if queue is empty.
 */
size_t ps5disp_mux_txq_pack_batch(struct ps5disp_mux_txq *q, uint8_t *out,
                                  size_t cap);

/* Portable ring-based latency tracker (last 512 samples in microseconds). */
#define PS5DISP_LAT_SAMPLES 512u

struct ps5disp_lat_tracker {
  uint32_t samples[PS5DISP_LAT_SAMPLES];
  uint32_t head;
  uint32_t count;
  uint64_t total_samples;
  uint32_t global_max_us;
};

struct ps5disp_lat_summary {
  uint32_t p50_us;
  uint32_t p95_us;
  uint32_t p99_us;
  uint32_t max_us;
  uint32_t window_count;
  uint64_t total_samples;
};

void ps5disp_lat_reset(struct ps5disp_lat_tracker *t);
void ps5disp_lat_add(struct ps5disp_lat_tracker *t, uint32_t us);
void ps5disp_lat_summary(const struct ps5disp_lat_tracker *t,
                         struct ps5disp_lat_summary *out);

#ifdef __cplusplus
}
#endif

#endif /* PS5DISP_MUX_H */
