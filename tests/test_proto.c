#include "ps5_usb.h"
#include "ps5disp_mux.h"
#include "ps5disp_proto.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);          \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void test_crc_and_bench(void) {
  const char *v = "123456789";
  CHECK(ps5disp_crc32(v, 9) == 0xCBF43926u, "fast crc32 check vector");
  CHECK(ps5disp_crc32_nibble(v, 9) == 0xCBF43926u, "nibble crc32 check vector");
  CHECK(ps5disp_crc32("", 0) == 0u, "empty crc32 is 0");

  uint8_t *buf = malloc(PS5DISP_XFER_SIZE + 16);
  CHECK(buf != NULL, "alloc crc test buffer");
  if (!buf) return;
  for (size_t i = 0; i < PS5DISP_XFER_SIZE + 16; ++i)
    buf[i] = (uint8_t)((i * 73u + 19u) & 0xffu);

  const size_t lens[] = {0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 31, 63, 511, 512, 513,
                         1024, 4095, 65504, 65536};
  for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); ++li) {
    for (size_t align = 0; align < 8; ++align) {
      uint32_t a = ps5disp_crc32(buf + align, lens[li]);
      uint32_t b = ps5disp_crc32_nibble(buf + align, lens[li]);
      if (a != b) {
        fprintf(stderr, "FAIL: crc mismatch len=%zu align=%zu (%08x != %08x)\n",
                lens[li], align, a, b);
        failures++;
        break;
      }
    }
  }

  /* Measure fast CRC-32 throughput over 64 MiB (1024 x 64 KiB). */
  uint64_t t0 = mono_ns();
  volatile uint32_t sink = 0;
  for (int i = 0; i < 1024; ++i)
    sink ^= ps5disp_crc32(buf, PS5DISP_XFER_SIZE);
  uint64_t dt = mono_ns() - t0;
  double mb_s = dt > 0 ? (64.0 * 1e9) / (double)dt : 0.0;
  printf("INFO: crc32_fast throughput = %.1f MB/s (checksum=0x%08x)\n", mb_s,
         (unsigned)sink);
  CHECK(mb_s > 50.0, "crc32 throughput well above USB 2.0 HS ceiling");
  free(buf);
}

static void test_frame_roundtrip(void) {
  uint8_t buf[PS5DISP_XFER_SIZE];
  for (size_t i = PS5DISP_HDR_SIZE; i < sizeof(buf); ++i)
    buf[i] = (uint8_t)(i * 37u + 11u);
  size_t flen = ps5disp_frame_encode(
      buf, sizeof(buf), PS5DISP_FLAG_NONE, 0x1122334455667788ull,
      0x9988776655443322ull, buf + PS5DISP_HDR_SIZE, PS5DISP_MAX_PAYLOAD);
  CHECK(flen == PS5DISP_XFER_SIZE, "frame_encode full size");

  struct ps5disp_hdr out;
  CHECK(ps5disp_frame_check(buf, flen, &out) == PS5DISP_PARSE_OK,
        "valid frame accepted");
  CHECK(out.seq == 0x1122334455667788ull &&
            out.timestamp_ns == 0x9988776655443322ull &&
            out.payload_len == PS5DISP_MAX_PAYLOAD,
        "header fields survive encode/decode");

  /* Echo probe frame (1056 bytes = 32 + 1024, non-multiple of 512). */
  size_t plen = ps5disp_frame_encode(
      buf, sizeof(buf), PS5DISP_FLAG_ECHO_REQ, 42, 123456, "hello-echo", 10);
  CHECK(plen == 42u, "echo frame encode length");
  CHECK(ps5disp_frame_check(buf, plen, &out) == PS5DISP_PARSE_OK &&
            (out.flags & PS5DISP_FLAG_ECHO_REQ) && out.seq == 42,
        "echo frame roundtrip");

  /* Zero-payload END_STREAM frame. */
  size_t elen = ps5disp_frame_encode(buf, sizeof(buf), PS5DISP_FLAG_END_STREAM,
                                     99, 777, NULL, 0);
  CHECK(elen == PS5DISP_HDR_SIZE, "eos frame encode length");
  CHECK(ps5disp_frame_check(buf, elen, &out) == PS5DISP_PARSE_OK &&
            (out.flags & PS5DISP_FLAG_END_STREAM),
        "eos frame accepted");

  /* Corruptions. */
  buf[0] ^= 0xff;
  CHECK(ps5disp_frame_check(buf, elen, NULL) == PS5DISP_PARSE_MAGIC,
        "bad magic rejected");
  buf[0] ^= 0xff;
  buf[4] = 0x02;
  CHECK(ps5disp_frame_check(buf, elen, NULL) == PS5DISP_PARSE_VERSION,
        "bad version rejected");
  buf[4] = 0x01;
  CHECK(ps5disp_frame_check(buf, PS5DISP_HDR_SIZE - 1, NULL) ==
            PS5DISP_PARSE_SHORT,
        "short frame rejected");

  flen = ps5disp_frame_encode(buf, sizeof(buf), 0, 1, 2, "abcd", 4);
  buf[PS5DISP_HDR_SIZE] ^= 0x01;
  CHECK(ps5disp_frame_check(buf, flen, NULL) == PS5DISP_PARSE_CRC,
        "bad payload crc rejected");
  CHECK(ps5disp_frame_check(buf, flen - 1, NULL) == PS5DISP_PARSE_LENGTH,
        "length mismatch rejected");
}

static void test_sequence(void) {
  struct ps5disp_seq_stats s;
  ps5disp_seq_reset(&s);
  ps5disp_seq_update(&s, 0);
  ps5disp_seq_update(&s, 1);
  ps5disp_seq_update(&s, 2);
  CHECK(s.dropped == 0 && s.received == 3 && s.expected == 3,
        "ordered sequence has no drops");
  ps5disp_seq_update(&s, 4);
  CHECK(s.dropped == 1 && s.received == 4 && s.expected == 5,
        "gap counted as dropped");
  ps5disp_seq_update(&s, 2);
  CHECK(s.duplicate_or_reordered == 1, "old sequence counted as duplicate");
  ps5disp_seq_update(&s, 5);
  CHECK(s.received == 5 && s.expected == 6 && s.dropped == 1,
        "stream resumes after gap");
}

struct parse_collect {
  int count;
  uint8_t ops[16];
  uint8_t lanes[16];
  uint32_t flows[16];
};

static int collect_cb(const struct ps5disp_mux_rec_hdr *rec,
                      const uint8_t *payload, void *ctx) {
  (void)payload;
  struct parse_collect *c = (struct parse_collect *)ctx;
  if (c->count < 16) {
    c->ops[c->count] = rec->op;
    c->lanes[c->count] = rec->priority;
    c->flows[c->count] = rec->flow_id;
  }
  c->count++;
  return 0;
}

static void test_mux_zlp_and_parser(void) {
  uint8_t buf[PS5DISP_MUX_XFER_SIZE];
  memset(buf, 0xaa, sizeof(buf));

  /* Sweep every single 512-byte boundary from 0..65520. */
  int zlp_bad = 0;
  for (uint32_t body = 0; body <= PS5DISP_MUX_MAX_BODY; ++body) {
    if (body % 512u != 496u && body != 0 && body != 16 && body != 495 &&
        body != 497 && body != 1008 && body != 65504 && body != 65520)
      continue;
    int padded = 0;
    size_t wire = ps5disp_mux_finalize_batch(buf, sizeof(buf), body, 7, 0, &padded);
    if (wire == 0 || wire > PS5DISP_MUX_XFER_SIZE) {
      zlp_bad++;
      continue;
    }
    if (wire < PS5DISP_MUX_XFER_SIZE && (wire % 512u) == 0u) zlp_bad++;
    if ((16u + body) < PS5DISP_MUX_XFER_SIZE && ((16u + body) % 512u) == 0u) {
      CHECK(padded == 1 && wire == 16u + body + 16u,
            "512-multiple batch padded with 16B NOP");
    }
  }
  CHECK(zlp_bad == 0, "no ZLP-vulnerable batch lengths across 0..65536");

  /* Strict rejection of corrupt batches. */
  struct ps5disp_mux_rec_hdr rh = {
      .op = MUX_OP_UDP_DATA, .priority = MUX_LANE_RT, .port = 47999,
      .flow_id = 5, .payload_len = 10, .aux = 0};
  ps5disp_mux_rec_encode_hdr(buf + 16, &rh);
  memset(buf + 32, 0x42, 10);
  size_t wlen = ps5disp_mux_finalize_batch(buf, sizeof(buf), 26, 1, 0, NULL);
  struct parse_collect col;
  memset(&col, 0, sizeof(col));
  CHECK(ps5disp_mux_batch_parse(buf, wlen, NULL, collect_cb, &col) ==
            PS5DISP_MUX_OK && col.count == 1,
        "valid mux batch parses");
  CHECK(ps5disp_mux_batch_parse(buf, wlen - 1, NULL, NULL, NULL) ==
            PS5DISP_MUX_ERR_LENGTH,
        "truncated mux batch rejected");
  buf[0] ^= 0xff;
  CHECK(ps5disp_mux_batch_parse(buf, wlen, NULL, NULL, NULL) ==
            PS5DISP_MUX_ERR_MAGIC,
        "bad mux magic rejected");
  buf[0] ^= 0xff;
  /* Corrupt record payload_len to overflow batch body. */
  ps5disp_putle32(buf + 16 + 8, 9999);
  CHECK(ps5disp_mux_batch_parse(buf, wlen, NULL, NULL, NULL) ==
            PS5DISP_MUX_ERR_RECORD,
        "overflowing mux record payload rejected");
}

static void test_mux_scheduler(void) {
  struct ps5disp_mux_txq q;
  CHECK(ps5disp_mux_txq_init(&q) == 0, "txq init");
  ps5disp_mux_txq_push(&q, MUX_OP_TCP_DATA, MUX_LANE_TCP, 47989, 1, 0, "tcp", 3);
  ps5disp_mux_txq_push(&q, MUX_OP_UDP_DATA, MUX_LANE_VIDEO, 47998, 2, 0, "vid", 3);
  ps5disp_mux_txq_push(&q, MUX_OP_UDP_DATA, MUX_LANE_RT, 47999, 3, 0, "inp", 3);
  ps5disp_mux_txq_push(&q, MUX_OP_PING, MUX_LANE_CTRL, 0, 0, 99, "png", 3);

  uint8_t out[PS5DISP_MUX_XFER_SIZE];
  size_t wlen = ps5disp_mux_txq_pack_batch(&q, out, sizeof(out));
  struct parse_collect col;
  memset(&col, 0, sizeof(col));
  CHECK(ps5disp_mux_batch_parse(out, wlen, NULL, collect_cb, &col) ==
            PS5DISP_MUX_OK && col.count == 4,
        "packed 4-lane batch parsed");
  CHECK(col.lanes[0] == MUX_LANE_CTRL && col.lanes[1] == MUX_LANE_RT &&
            col.lanes[2] == MUX_LANE_VIDEO && col.lanes[3] == MUX_LANE_TCP,
        "strict lane priority order L0 > L1 > L2 > L3");

  /* Video backpressure drop-oldest cap test. */
  uint8_t vpkt[1400];
  for (uint32_t i = 0; i < PS5DISP_TXQ_CAP_VIDEO + 64u; ++i) {
    memset(vpkt, (int)(i & 0xff), sizeof(vpkt));
    ps5disp_mux_txq_push(&q, MUX_OP_UDP_DATA, MUX_LANE_VIDEO, 47998, 1, i, vpkt,
                         sizeof(vpkt));
  }
  CHECK(q.video_drops_backpressure > 0, "video queue enforces drop-oldest cap");
  CHECK(ps5disp_mux_txq_total_bytes(&q) <= PS5DISP_TXQ_VIDEO_MAX_BYTES,
        "video queue stays bounded under backpressure");
  ps5disp_mux_txq_destroy(&q);
}

static void test_usb_descriptor_parser(void) {
  /* Synthetic composite USB config: iface 0 = ADB (FF:42:01), iface 1 alt 0 = ps5disp (FF:55:01), iface 1 alt 1 = other */
  const uint8_t desc[] = {
      /* Config descriptor (9B) */
      9, 0x02, 55, 0, 2, 1, 0, 0x80, 250,
      /* Interface 0: ADB FF:42:01 */
      9, 0x04, 0, 0, 2, 0xff, 0x42, 0x01, 0,
      7, 0x05, 0x03, 0x02, 0x00, 0x02, 0,
      7, 0x05, 0x84, 0x02, 0x00, 0x02, 0,
      /* Interface 1: ps5disp FF:55:01 (bulk OUT 0x01, bulk IN 0x82) */
      9, 0x04, 1, 0, 2, 0xff, 0x55, 0x01, 1,
      7, 0x05, 0x01, 0x02, 0x00, 0x02, 0,
      7, 0x05, 0x82, 0x02, 0x00, 0x02, 0,
  };
  uint8_t cfg = 0, iface = 0, out_a = 0, in_a = 0;
  uint16_t out_m = 0, in_m = 0;
  int ok = ps5_usb_parse_config(desc, sizeof(desc), &cfg, &iface, &out_a,
                                &out_m, &in_a, &in_m);
  CHECK(ok == 1, "composite descriptor matched FF:55:01");
  CHECK(cfg == 1 && iface == 1, "parsed config=1 iface=1");
  CHECK(out_a == 0x01 && out_m == 512, "parsed bulk OUT 0x01 mps=512");
  CHECK(in_a == 0x82 && in_m == 512, "parsed bulk IN 0x82 (0x80 bit preserved!) mps=512");

  /* Also ensure an all-ADB descriptor returns 0. */
  const uint8_t adb_only[] = {
      9, 0x02, 32, 0, 1, 1, 0, 0x80, 250,
      9, 0x04, 0, 0, 2, 0xff, 0x42, 0x01, 0,
      7, 0x05, 0x01, 0x02, 0x00, 0x02, 0,
      7, 0x05, 0x82, 0x02, 0x00, 0x02, 0,
  };
  CHECK(ps5_usb_parse_config(adb_only, sizeof(adb_only), &cfg, &iface, &out_a,
                             &out_m, &in_a, &in_m) == 0,
        "ADB-only config does not falsely match FF:55:01");
}

int main(void) {
  test_crc_and_bench();
  test_frame_roundtrip();
  test_sequence();
  test_mux_zlp_and_parser();
  test_mux_scheduler();
  test_usb_descriptor_parser();
  if (failures) {
    fprintf(stderr, "%d test(s) failed\n", failures);
    return 1;
  }
  puts("all ps5disp protocol, mux, scheduler, and USB parser tests passed");
  return 0;
}
