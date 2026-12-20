#include "ps5disp_direct_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__);                  \
      return 1;                                                                \
    }                                                                          \
  } while (0)

int main(void) {
  uint8_t buf[PS5DISP_DIRECT_XFER_SIZE];

  /* 1. Header roundtrip */
  const uint8_t payload[] = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01};
  size_t off = ps5disp_direct_append(
      buf, 0, sizeof(buf), DIRECT_OP_VIDEO_AU,
      DIRECT_VFLAG_KEYFRAME | DIRECT_VFLAG_FIRST_CHUNK | DIRECT_VFLAG_LAST_CHUNK,
      42u, 123456u, 9876543210123ull, payload, (uint32_t)sizeof(payload));
  CHECK(off == PS5DISP_DIRECT_HDR_SIZE + sizeof(payload), "append len");

  struct ps5disp_direct_hdr h;
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == 0, "decode ok");
  CHECK(h.magic == PS5DISP_DIRECT_MAGIC, "magic");
  CHECK(h.version == PS5DISP_DIRECT_VERSION, "version");
  CHECK(h.op == DIRECT_OP_VIDEO_AU, "op");
  CHECK(h.flags == (DIRECT_VFLAG_KEYFRAME | DIRECT_VFLAG_FIRST_CHUNK |
                    DIRECT_VFLAG_LAST_CHUNK),
        "flags");
  CHECK(h.seq == 42u, "seq");
  CHECK(h.aux == 123456u, "aux");
  CHECK(h.pts_us == 9876543210123ull, "pts_us");
  CHECK(h.payload_len == sizeof(payload), "payload_len");
  CHECK(memcmp(buf + PS5DISP_DIRECT_HDR_SIZE, payload, sizeof(payload)) == 0,
        "payload bytes");

  /* 2. Bad magic / version / oversize rejected */
  buf[0] ^= 0xff;
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == -1, "bad magic");
  buf[0] ^= 0xff;
  buf[4] = 99;
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == -2, "bad version");
  buf[4] = PS5DISP_DIRECT_VERSION;
  ps5disp_dir_wr32(buf + 24, PS5DISP_DIRECT_MAX_PAYLOAD + 1u);
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == -3, "oversize payload");

  /* 3. ZLP sweep across all 512-byte boundaries 0..65536 */
  for (size_t n = 0; n <= PS5DISP_DIRECT_XFER_SIZE; ++n) {
    memset(buf, 0xaa, sizeof(buf));
    size_t out = ps5disp_direct_zlp_pad(buf, n, sizeof(buf));
    CHECK(out <= PS5DISP_DIRECT_XFER_SIZE, "zlp bound");
    if (n > 0 && n < PS5DISP_DIRECT_XFER_SIZE && (n % 512u) == 0) {
      CHECK(out == n + PS5DISP_DIRECT_HDR_SIZE, "zlp padded");
      CHECK((out % 512u) != 0, "zlp no longer 512-multiple");
      CHECK(ps5disp_direct_decode_hdr(buf + n, &h) == 0, "zlp nop valid");
      CHECK(h.op == DIRECT_OP_NOP && h.payload_len == 0, "zlp nop fields");
    } else {
      CHECK(out == n, "zlp untouched");
    }
  }

  /* 4. PAD_STATE roundtrip */
  struct ps5disp_direct_pad_state ps_in, ps_out;
  memset(&ps_in, 0, sizeof(ps_in));
  ps_in.buttons = 0x114401u;
  ps_in.lx = 12; ps_in.ly = 240; ps_in.rx = 128; ps_in.ry = 64;
  ps_in.l2 = 200; ps_in.r2 = 255;
  ps_in.touch_count = 2;
  ps_in.touch0_id = 3; ps_in.touch0_x = 960; ps_in.touch0_y = 540;
  ps_in.touch1_id = 7; ps_in.touch1_x = 1919; ps_in.touch1_y = 1079;
  ps_in.pad_flags = 1;
  uint8_t pbuf[PS5DISP_DIRECT_PAD_STATE_SIZE];
  ps5disp_direct_encode_pad(pbuf, &ps_in);
  CHECK(ps5disp_direct_decode_pad(pbuf, sizeof(pbuf) - 1, &ps_out) == -1, "pad short");
  CHECK(ps5disp_direct_decode_pad(pbuf, sizeof(pbuf), &ps_out) == 0, "pad decode");
  CHECK(ps_out.buttons == ps_in.buttons && ps_out.lx == 12 && ps_out.ly == 240 &&
        ps_out.rx == 128 && ps_out.ry == 64 && ps_out.l2 == 200 && ps_out.r2 == 255 &&
        ps_out.touch_count == 2 && ps_out.touch0_id == 3 && ps_out.touch0_x == 960 &&
        ps_out.touch0_y == 540 && ps_out.touch1_id == 7 && ps_out.touch1_x == 1919 &&
        ps_out.touch1_y == 1079 && ps_out.pad_flags == 1, "pad fields");

  /* 5. PAD_MOTION roundtrip */
  struct ps5disp_direct_pad_motion pm_in = {{0.25f, -1.5f, 3.0f}, {0.1f, 0.98f, -0.05f}}, pm_out;
  uint8_t mbuf[PS5DISP_DIRECT_PAD_MOTION_SIZE];
  ps5disp_direct_encode_motion(mbuf, &pm_in);
  CHECK(ps5disp_direct_decode_motion(mbuf, sizeof(mbuf), &pm_out) == 0, "motion decode");
  CHECK(memcmp(&pm_in, &pm_out, sizeof(pm_in)) == 0, "motion fields");

  /* 6. PAD_OUTPUT roundtrip (32 B w/ triggers + 8 B legacy backwards compat) */
  struct ps5disp_direct_pad_output po_in, po_out;
  memset(&po_in, 0, sizeof(po_in));
  po_in.motor_heavy = 180; po_in.motor_light = 90;
  po_in.color_r = 0x55; po_in.color_g = 0x90; po_in.color_b = 0xf5;
  po_in.flags = 1;
  po_in.triggers[1] = 0x21; po_in.triggers[2] = 0x05;
  po_in.triggers[12] = 0x26; po_in.triggers[13] = 0xff;
  uint8_t obuf[PS5DISP_DIRECT_PAD_OUTPUT_SIZE];
  ps5disp_direct_encode_pad_output(obuf, &po_in);
  CHECK(ps5disp_direct_decode_pad_output(obuf, 7, &po_out) == -1, "output short");
  CHECK(ps5disp_direct_decode_pad_output(obuf, 8, &po_out) == 0 &&
        po_out.triggers[1] == 0 && po_out.motor_heavy == 180, "output legacy 8B");
  CHECK(ps5disp_direct_decode_pad_output(obuf, sizeof(obuf), &po_out) == 0, "output decode");
  CHECK(po_out.motor_heavy == 180 && po_out.motor_light == 90 &&
        po_out.color_r == 0x55 && po_out.color_g == 0x90 && po_out.color_b == 0xf5 &&
        po_out.triggers[1] == 0x21 && po_out.triggers[2] == 0x05 &&
        po_out.triggers[12] == 0x26 && po_out.triggers[13] == 0xff,
        "output fields+triggers");

  /* 6b. DAEMON_CFG roundtrip */
  struct ps5disp_direct_daemon_cfg dc_in = {1, 1, 1, 1, 0, 1, {0, 0}}, dc_out;
  uint8_t dbuf[PS5DISP_DIRECT_DAEMON_CFG_SIZE];
  ps5disp_direct_encode_daemon_cfg(dbuf, &dc_in);
  CHECK(ps5disp_direct_decode_daemon_cfg(dbuf, sizeof(dbuf) - 1, &dc_out) == -1, "dcfg short");
  CHECK(ps5disp_direct_decode_daemon_cfg(dbuf, sizeof(dbuf), &dc_out) == 0 &&
        dc_out.hidraw_forward == 1 && dc_out.triggers_en == 1 &&
        dc_out.gyro_en == 0 && dc_out.grab_evdev == 1, "dcfg fields");

  /* 7. STREAM_CTRL roundtrip */
  struct ps5disp_direct_stream_ctrl sc_in = {DIRECT_CTRL_START, 1, 4, 1, 80,
      DIRECT_CTRL_FLAG_PAD | DIRECT_CTRL_FLAG_RUMBLE, 0x10001234u, 0}, sc_out;
  uint8_t sbuf[PS5DISP_DIRECT_STREAM_CTRL_SIZE];
  ps5disp_direct_encode_stream_ctrl(sbuf, &sc_in);
  CHECK(ps5disp_direct_decode_stream_ctrl(sbuf, sizeof(sbuf), &sc_out) == 0, "ctrl decode");
  CHECK(sc_out.action == DIRECT_CTRL_START && sc_out.codec == 1 && sc_out.res_mode == 4 &&
        sc_out.audio_enable == 1 && sc_out.bitrate_mbps == 80 &&
        sc_out.flags == (DIRECT_CTRL_FLAG_PAD | DIRECT_CTRL_FLAG_RUMBLE) &&
        sc_out.user_id == 0x10001234u, "ctrl fields");

  /* 8. HOST_INFO framing */
  const char *j = "{\"fw\":\"11.60\",\"streaming\":0}";
  size_t jo = ps5disp_direct_append(buf, 0, sizeof(buf), DIRECT_OP_HOST_INFO, 0, 1, 0, 0,
                                    j, (uint32_t)strlen(j));
  CHECK(jo == PS5DISP_DIRECT_HDR_SIZE + strlen(j), "host info len");
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == 0 && h.op == DIRECT_OP_HOST_INFO, "host info hdr");

  printf("all ps5disp_direct_proto tests passed (incl. pad/ctrl/host_info + 0..65536 ZLP sweep)\n");
  return 0;
}
