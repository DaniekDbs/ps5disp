/*
 * ps5_direct_disp.elf — Path B zero-Sunshine direct PS5 Avcap2 + DualSense bridge.
 *
 * Standby-first by default (use --autostart for legacy immediate streaming):
 * on USB attach it reports PS5 firmware/profiles/state via DIRECT_OP_HOST_INFO
 * and responds to PING -> PONG in <1 ms. On DIRECT_OP_STREAM_CTRL(START) it
 * opens Avcap2 (Annex-B HEVC/H.264 + raw 48 kHz stereo PCM) and binds a native
 * virtual DualSense controller directly to the chosen PS5 user profile via
 * libSceMbus (zero "Who's using this controller?" prompt), forwarding touchpad,
 * gyro/accel, dual-motor rumble, and RGB lightbar sync over raw ugen bulk.
 */

#include "ps5disp_direct_proto.h"
#include "ps5_usb.h"
#include "capture.h"
#include "pad.h"
#include "profile_seat.h"
#include "console_users.h"
#include "user_service.h"

#include <ps5/kernel.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5-direct: " fmt "\n", ##__VA_ARGS__)
#define PS5_DIRECT_PIDFILE "/data/ps5disp_direct.pid"

#define OUT_SLOTS 4
#define IN_SLOTS 2
#define USB_TIMEOUT_MS 2000u
#define MAX_AU_BYTES (2u * 1024u * 1024u)
#define MAX_CSD_BYTES 4096u
#define AUDIO_BUF_BYTES 8192u

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void pidfile_takeover(void) {
  pid_t me = getpid();
  FILE *rf = fopen(PS5_DIRECT_PIDFILE, "r");
  if (rf) {
    long old_l = 0;
    if (fscanf(rf, "%ld", &old_l) == 1 && old_l > 1 && (pid_t)old_l != me) {
      pid_t old_pid = (pid_t)old_l;
      if (kill(old_pid, 0) == 0) {
        LOG("replacing previous ps5_direct_disp pid=%ld", old_l);
        kill(old_pid, SIGTERM);
        int alive = 1;
        for (int i = 0; i < 30; ++i) {
          usleep(50 * 1000);
          if (kill(old_pid, 0) != 0) {
            alive = 0;
            break;
          }
        }
        if (alive) {
          kill(old_pid, SIGKILL);
          usleep(100 * 1000);
        }
      }
    }
    fclose(rf);
  }
  FILE *wf = fopen(PS5_DIRECT_PIDFILE, "w");
  if (wf) {
    fprintf(wf, "%ld\n", (long)me);
    fclose(wf);
  }
}

static void pidfile_release(void) {
  pid_t me = getpid();
  FILE *rf = fopen(PS5_DIRECT_PIDFILE, "r");
  if (!rf) return;
  long cur = 0;
  int ours = (fscanf(rf, "%ld", &cur) == 1 && (pid_t)cur == me);
  fclose(rf);
  if (ours) unlink(PS5_DIRECT_PIDFILE);
}

static void scan_annexb_flags(const uint8_t *buf, size_t len, int is_hevc,
                              int *has_idr, int *has_sps) {
  *has_idr = 0;
  *has_sps = 0;
  size_t i = 0;
  while (i + 4 < len) {
    if (buf[i] == 0 && buf[i + 1] == 0) {
      size_t start = 0;
      if (buf[i + 2] == 1) {
        start = i + 3;
      } else if (i + 4 < len && buf[i + 2] == 0 && buf[i + 3] == 1) {
        start = i + 4;
      }
      if (start > 0 && start < len) {
        uint8_t b = buf[start];
        if (is_hevc) {
          uint8_t nt = (uint8_t)((b >> 1) & 0x3fu);
          if (nt == 19 || nt == 20 || nt == 21) *has_idr = 1;
          if (nt == 32 || nt == 33 || nt == 34) *has_sps = 1;
        } else {
          uint8_t nt = (uint8_t)(b & 0x1fu);
          if (nt == 5) *has_idr = 1;
          if (nt == 7 || nt == 8) *has_sps = 1;
        }
        i = start + 1;
        continue;
      }
    }
    i++;
  }
}

static uint32_t res_to_w(uint32_t r) {
  switch (r) {
    case 1: return 640;
    case 2: return 960;
    case 3: return 1280;
    case 4: return 1920;
    case 5: return 2560;
    case 6: return 3840;
    default: return 1920;
  }
}

static uint32_t res_to_h(uint32_t r) {
  switch (r) {
    case 1: return 360;
    case 2: return 540;
    case 3: return 720;
    case 4: return 1080;
    case 5: return 1440;
    case 6: return 2160;
    default: return 1080;
  }
}

static void json_escape(char *dst, size_t cap, const char *src) {
  size_t o = 0;
  for (size_t i = 0; src && src[i] && o + 2 < cap; ++i) {
    unsigned char ch = (unsigned char)src[i];
    if (ch == '"' || ch == '\\') {
      if (o + 3 >= cap) break;
      dst[o++] = '\\';
      dst[o++] = (char)ch;
    } else if (ch >= 0x20) {
      dst[o++] = (char)ch;
    }
  }
  dst[o] = '\0';
}

static uint64_t g_tsc_dummy = 0;
static double g_tsc_ticks_per_ms = 0.0;

static uint64_t rdtsc_now(void) {
  uint32_t lo = 0, hi = 0;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  g_tsc_dummy = ((uint64_t)hi << 32) | (uint64_t)lo;
  return g_tsc_dummy;
}

static double measure_tsc_ticks_per_ms(void) {
  uint64_t t0 = mono_ns();
  uint64_t c0 = rdtsc_now();
  usleep(20000);
  uint64_t t1 = mono_ns();
  uint64_t c1 = rdtsc_now();
  double dt_ms = (double)(t1 - t0) * 1e-6;
  if (dt_ms < 5.0 || c1 <= c0) return 0.0;
  return (double)(c1 - c0) / dt_ms;
}

static int find_free_out(const struct ps5_usb_session *s, int is_video) {
  /* Reserve the last Bulk OUT slot exclusively for RT traffic (audio, PONG, pad output). */
  int limit = (is_video && s->n_out > 1) ? (s->n_out - 1) : s->n_out;
  for (int i = 0; i < limit; ++i) {
    if (s->slots[i].opened && !s->slots[i].in_flight) return i;
  }
  return -1;
}

struct direct_ctx {
  struct ps5_usb_session *sess;
  ps_capture *cap;
  ps_pad *pad;
  int streaming;
  int audio_ok;
  int want_audio;
  int want_pad;
  int want_rumble;
  int is_hevc;
  int is_hdr;
  uint32_t bitrate_mbps;
  uint32_t width;
  uint32_t height;
  uint32_t fps;
  uint32_t user_id;
  uint32_t session_epoch;
  uint8_t csd[MAX_CSD_BYTES];
  size_t csd_len;
  int need_config;
  int need_keyframe;
  int need_host_info;
  int pending_ctrl_valid;
  struct ps5disp_direct_stream_ctrl pending_ctrl;
  uint8_t last_touch_count;
  uint8_t last_out_valid;
  uint8_t last_heavy;
  uint8_t last_light;
  uint8_t last_r, last_g, last_b;
  uint8_t last_triggers[24];
  uint64_t last_out_poll_ns;
  uint64_t last_out_send_ns;
  uint64_t usb_errors;
  uint64_t tx_bytes;
  uint64_t pong_sent;
  uint64_t pad_rx;
  uint64_t pad_err;
  uint32_t host_info_seq;
  int detached;
};

static int send_pkt_blocking(struct direct_ctx *c, uint8_t op, uint16_t flags,
                             uint32_t seq, uint32_t aux, uint64_t pts_us,
                             const void *payload, uint32_t payload_len,
                             int allow_wait);

static uint32_t resolve_user_id(uint32_t requested) {
  if (requested != 0 && requested != PS_PAD_NO_USER) return requested;
  uint32_t fg = 0;
  if (ps_profile_foreground(&fg) == 0 && fg != 0) return fg;
  ps_console_user users[8];
  int n = ps_console_users(users, 8);
  if (n > 0 && users[0].id != 0) return users[0].id;
  return ps_pad_default_user();
}

static void send_host_info(struct direct_ctx *c) {
  uint32_t fw = kernel_get_fw_version();
  unsigned fw_maj = (unsigned)((fw >> 24) & 0xffu);
  unsigned fw_min = (unsigned)((fw >> 16) & 0xffu);
  char fw_str[24];
  snprintf(fw_str, sizeof(fw_str), "%x.%02x", fw_maj, fw_min);

  ps_console_user users[8];
  int nusers = ps_console_users(users, 8);
  if (nusers < 0) nusers = 0;

  uint32_t active_uid = c->user_id ? c->user_id : resolve_user_id(0);
  char raw_name[64];
  raw_name[0] = '\0';
  for (int i = 0; i < nusers; ++i) {
    if (users[i].id == active_uid) {
      snprintf(raw_name, sizeof(raw_name), "%s", users[i].name);
      break;
    }
  }
  if (!raw_name[0] && active_uid) {
    ps_profile_name(active_uid, raw_name, sizeof(raw_name));
  }
  char esc_active[128];
  json_escape(esc_active, sizeof(esc_active), raw_name);

  char json[PS5DISP_DIRECT_HOST_INFO_MAX];
  int pos = snprintf(
      json, sizeof(json),
      "{\"fw\":\"%s\",\"streaming\":%d,\"codec\":\"%s\",\"width\":%u,"
      "\"height\":%u,\"fps\":%u,\"mbps\":%u,\"audio\":%d,"
      "\"pad_open\":%d,\"pad_dev\":%u,\"user_id\":%u,\"user_name\":\"%s\","
      "\"profiles\":[",
      fw_str, c->streaming ? 1 : 0, c->is_hevc ? "hevc" : "h264",
      c->width ? c->width : 1920u, c->height ? c->height : 1080u,
      c->fps ? c->fps : 60u, c->bitrate_mbps ? c->bitrate_mbps : 80u,
      c->audio_ok ? 1 : 0, c->pad ? 1 : 0,
      c->pad ? ps_pad_device_id(c->pad) : 0u, active_uid, esc_active);

  if (pos > 0 && (size_t)pos < sizeof(json) - 16) {
    for (int i = 0; i < nusers; ++i) {
      char ename[128];
      json_escape(ename, sizeof(ename), users[i].name);
      int need = snprintf(json + pos, sizeof(json) - (size_t)pos,
                          "%s{\"id\":%u,\"name\":\"%s\"}",
                          i > 0 ? "," : "", users[i].id, ename);
      if (need <= 0 || (size_t)(pos + need) >= sizeof(json) - 8) break;
      pos += need;
    }
    int tail = snprintf(json + pos, sizeof(json) - (size_t)pos, "]}");
    if (tail > 0 && (size_t)(pos + tail) < sizeof(json)) pos += tail;
  }

  if (pos > 0 && (size_t)pos < sizeof(json)) {
    send_pkt_blocking(c, DIRECT_OP_HOST_INFO, 0, ++c->host_info_seq,
                      c->session_epoch, mono_ns() / 1000ull, json,
                      (uint32_t)pos, 1);
  }
}

static void close_pad(struct direct_ctx *c) {
  if (c->pad) {
    if (!c->detached) {
      struct ps5disp_direct_pad_output po;
      memset(&po, 0, sizeof(po));
      po.flags = 1;
      po.triggers[1] = 0x05;  /* L2 off */
      po.triggers[12] = 0x05; /* R2 off */
      uint8_t obuf[PS5DISP_DIRECT_PAD_OUTPUT_SIZE];
      ps5disp_direct_encode_pad_output(obuf, &po);
      send_pkt_blocking(c, DIRECT_OP_PAD_OUTPUT, 0, 0, 0, mono_ns() / 1000ull,
                        obuf, sizeof(obuf), 0);
    }
    ps_pad_close(c->pad);
    c->pad = NULL;
    c->last_touch_count = 0;
    c->last_out_valid = 0;
    memset(c->last_triggers, 0, sizeof(c->last_triggers));
    LOG("pad closed");
  }
}

static void open_pad_for_user(struct direct_ctx *c, uint32_t req_uid) {
  close_pad(c);
  uint32_t uid = resolve_user_id(req_uid);
  c->user_id = uid;
  ps_profile_bind_ready();
  if (uid != 0) {
    int signed_in = ps_profile_signed_in(uid);
    if (signed_in == 0) {
      int lrc = ps_profile_sign_in(uid);
      LOG("profile sign_in user=0x%x rc=%d", uid, lrc);
    }
  }
  ps_pad *pad = NULL;
  int rc = ps_pad_open(uid ? uid : PS_PAD_NO_USER, &pad);
  if (rc != 0 || !pad) {
    LOG("ps_pad_open(user=0x%x) failed rc=%d", uid, rc);
    return;
  }
  int waits = 0;
  int bind_rc = -1;
  if (uid != 0) {
    bind_rc = ps_profile_bind_counted(ps_pad_device_id(pad), uid, &waits);
  }
  c->pad = pad;
  c->last_touch_count = 0;
  c->last_out_valid = 0;
  LOG("pad LIVE: handle=0x%x user=0x%x bind_rc=%d waits=%d",
      ps_pad_device_id(pad), uid, bind_rc, waits);
}

static void close_capture(struct direct_ctx *c) {
  if (c->cap) {
    if (c->audio_ok) {
      ps_capture_audio_close(c->cap);
      c->audio_ok = 0;
    }
    ps_capture_close(c->cap);
    c->cap = NULL;
  }
  c->streaming = 0;
  c->csd_len = 0;
}

static ps_capture *open_avcap(int want_hevc, int want_1440p, uint32_t avg_bps,
                              uint32_t peak_bps, int *out_is_hevc,
                              uint32_t *out_res) {
  int switches[5] = {1, 1, 1, 1, 0}; /* HEVC, HDR, LARGE, BITRATE, SMALL */
  ps_capture_set_experimental(switches, "/data/ps5disp_direct_exp");
  ps_capture_set_start_phase(1);
  ps_capture_set_ticks_per_ms(g_tsc_ticks_per_ms);

  uint32_t res = want_1440p ? 5u : 4u;
  ps_capture_set_video_mode(res, 1u /*60fps*/);
  ps_capture_set_codec(want_hevc ? 1u : 0u);
  ps_capture_set_ten_bit(0u);
  ps_capture_set_opening_bitrate(avg_bps, peak_bps);

  ps_capture *cap = NULL;
  if (ps_capture_open_or_fall_back(&cap) == 0 && cap) {
    *out_is_hevc = want_hevc ? 1 : 0;
    *out_res = ps_capture_video_resolution();
    return cap;
  }
  if (want_hevc) {
    LOG("HEVC open failed, falling back to H.264 1080p60");
    ps_capture_set_video_mode(4u, 1u);
    ps_capture_set_codec(0u);
    ps_capture_set_ten_bit(0u);
    ps_capture_set_opening_bitrate(avg_bps > 50000000u ? 50000000u : avg_bps,
                                   peak_bps > 75000000u ? 75000000u : peak_bps);
    if (ps_capture_open_or_fall_back(&cap) == 0 && cap) {
      *out_is_hevc = 0;
      *out_res = ps_capture_video_resolution();
      return cap;
    }
  }
  return NULL;
}

static void apply_start_stream(struct direct_ctx *c,
                               const struct ps5disp_direct_stream_ctrl *sc) {
  int want_hevc = sc->codec ? 1 : 0;
  int want_1440p = (sc->res_mode == 5) ? 1 : 0;
  uint32_t mbps = sc->bitrate_mbps;
  if (mbps < 10) mbps = 10;
  if (mbps > 150) mbps = 150;
  int want_audio = sc->audio_enable ? 1 : 0;
  int want_pad = (sc->flags & DIRECT_CTRL_FLAG_PAD) ? 1 : 0;
  int want_rumble = (sc->flags & DIRECT_CTRL_FLAG_RUMBLE) ? 1 : 0;

  close_capture(c);

  c->want_audio = want_audio;
  c->want_pad = want_pad;
  c->want_rumble = want_rumble;
  c->bitrate_mbps = mbps;

  uint32_t avg_bps = mbps * 1000000u;
  uint32_t peak_bps = avg_bps + avg_bps / 2u;
  if (peak_bps > 150000000u) peak_bps = 150000000u;

  int is_hevc = want_hevc;
  uint32_t actual_res = 4;
  ps_capture *cap = open_avcap(want_hevc, want_1440p, avg_bps, peak_bps,
                               &is_hevc, &actual_res);
  if (!cap) {
    const char *step = "unknown";
    int rc = ps_capture_last_failure(&step);
    LOG("Avcap2 open failed at step=%s rc=0x%x", step, (unsigned)rc);
    c->need_host_info = 1;
    return;
  }

  c->cap = cap;
  c->is_hevc = is_hevc;
  c->width = res_to_w(actual_res);
  c->height = res_to_h(actual_res);
  c->fps = 60;
  c->audio_ok = want_audio ? (ps_capture_audio_open(cap, 0u, 0u, 1u) == 0) : 0;

  int csd_n = ps_capture_headers(cap, c->csd, sizeof(c->csd));
  c->csd_len = (csd_n > 0) ? (size_t)csd_n : 0;

  if (want_pad) {
    if (!c->pad || (sc->user_id != 0 && sc->user_id != c->user_id)) {
      open_pad_for_user(c, sc->user_id);
    }
  } else {
    close_pad(c);
  }

  c->streaming = 1;
  c->need_config = 1;
  c->need_keyframe = 1;
  c->need_host_info = 1;
  LOG("Avcap2 LIVE: %s %ux%u@60 %u Mbps audio_pcm=%d csd=%zuB pad=%d",
      c->is_hevc ? "HEVC" : "H.264", c->width, c->height, c->bitrate_mbps,
      c->audio_ok, c->csd_len, c->pad ? 1 : 0);
}

static void handle_pad_state(struct direct_ctx *c, const uint8_t *payload,
                             uint32_t payload_len) {
  if (!c->pad) return;
  struct ps5disp_direct_pad_state p;
  if (ps5disp_direct_decode_pad(payload, payload_len, &p) != 0) return;

  ps_pad_state st;
  st.buttons = p.buttons;
  st.lx = p.lx;
  st.ly = p.ly;
  st.rx = p.rx;
  st.ry = p.ry;
  st.l2 = p.l2;
  st.r2 = p.r2;
  if (ps_pad_send(c->pad, &st) == 0) {
    c->pad_rx++;
  } else {
    c->pad_err++;
  }

  if (p.touch_count > 0 || c->last_touch_count > 0) {
    ps_pad_touch pts[2];
    memset(pts, 0, sizeof(pts));
    pts[0].id = p.touch0_id & 0x7fu;
    pts[0].x = p.touch0_x > 1919u ? 1919u : p.touch0_x;
    pts[0].y = p.touch0_y > 1079u ? 1079u : p.touch0_y;
    pts[1].id = p.touch1_id & 0x7fu;
    pts[1].x = p.touch1_x > 1919u ? 1919u : p.touch1_x;
    pts[1].y = p.touch1_y > 1079u ? 1079u : p.touch1_y;
    if (ps_pad_set_touch(c->pad, p.touch_count, pts) != 0) {
      c->pad_err++;
    }
    c->last_touch_count = p.touch_count;
  }
}

static void handle_pad_motion(struct direct_ctx *c, const uint8_t *payload,
                              uint32_t payload_len) {
  if (!c->pad) return;
  struct ps5disp_direct_pad_motion m;
  if (ps5disp_direct_decode_motion(payload, payload_len, &m) != 0) return;
  if (ps_pad_set_angular_velocity(c->pad, m.gyro) != 0) c->pad_err++;
  if (ps_pad_set_acceleration(c->pad, m.accel) != 0) c->pad_err++;
}

static void handle_in_bytes(struct direct_ctx *c, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off + PS5DISP_DIRECT_HDR_SIZE <= len) {
    struct ps5disp_direct_hdr h;
    if (ps5disp_direct_decode_hdr(buf + off, &h) != 0) break;
    size_t rec_len = PS5DISP_DIRECT_HDR_SIZE + (size_t)h.payload_len;
    if (off + rec_len > len) break;
    const uint8_t *pl = buf + off + PS5DISP_DIRECT_HDR_SIZE;

    if (h.op == DIRECT_OP_HELLO) {
      c->need_host_info = 1;
      if (c->streaming) {
        c->need_config = 1;
        c->need_keyframe = 1;
      }
    } else if (h.op == DIRECT_OP_KEYFRAME_REQ) {
      if (c->streaming) {
        c->need_config = 1;
        c->need_keyframe = 1;
      }
    } else if (h.op == DIRECT_OP_PING) {
      send_pkt_blocking(c, DIRECT_OP_PONG, 0, h.seq, h.aux, h.pts_us, NULL, 0, 0);
      c->pong_sent++;
    } else if (h.op == DIRECT_OP_PAD_STATE) {
      handle_pad_state(c, pl, h.payload_len);
    } else if (h.op == DIRECT_OP_PAD_MOTION) {
      handle_pad_motion(c, pl, h.payload_len);
    } else if (h.op == DIRECT_OP_STREAM_CTRL) {
      struct ps5disp_direct_stream_ctrl sc;
      if (ps5disp_direct_decode_stream_ctrl(pl, h.payload_len, &sc) == 0) {
        c->pending_ctrl = sc;
        c->pending_ctrl_valid = 1;
      }
    }
    off += rec_len;
  }
}

static int drain_completions(struct direct_ctx *c) {
  int did = 0;
  for (;;) {
    int is_in = 0, idx = 0, st = 0;
    uint32_t actual = 0;
    const uint8_t *rx = NULL;
    int rc = ps5_usb_complete(c->sess, &is_in, &idx, &actual, &st, &rx);
    if (rc == 0) break;
    if (rc < 0) {
      c->usb_errors++;
      c->detached = 1;
      return -1;
    }
    did++;
    if (st != USB_ERR_NORMAL_COMPLETION) {
      if (st == USB_ERR_TIMEOUT && is_in) {
        if (ps5_usb_submit_in(c->sess, idx, PS5DISP_DIRECT_XFER_SIZE, 0) != 0) {
          c->detached = 1;
          return -1;
        }
        continue;
      }
      if (st == USB_ERR_STALLED) {
        ps5_usb_clear_stall(c->sess, is_in ? (c->sess->n_out + idx) : idx);
      }
      c->usb_errors++;
      c->detached = 1;
      LOG("USB %s[%d] status=%s", is_in ? "IN" : "OUT", idx, ps5_usb_err_str(st));
      return -1;
    }
    if (is_in) {
      if (actual > 0 && rx) handle_in_bytes(c, rx, actual);
      if (ps5_usb_submit_in(c->sess, idx, PS5DISP_DIRECT_XFER_SIZE, 0) != 0) {
        c->usb_errors++;
        c->detached = 1;
        return -1;
      }
    }
  }
  return did;
}

static int wait_free_out(struct direct_ctx *c, int is_video) {
  uint64_t t0 = mono_ns();
  while (!g_stop && !c->detached) {
    int slot = find_free_out(c->sess, is_video);
    if (slot >= 0) return slot;
    if (drain_completions(c) < 0) return -1;
    if (mono_ns() - t0 > 2000000000ull) {
      c->detached = 1;
      return -1;
    }
    usleep(50);
  }
  return -1;
}

static int send_pkt_blocking(struct direct_ctx *c, uint8_t op, uint16_t flags,
                             uint32_t seq, uint32_t aux, uint64_t pts_us,
                             const void *payload, uint32_t payload_len,
                             int allow_wait) {
  if (c->detached) return -1;
  int is_video = (op == DIRECT_OP_VIDEO_AU);
  int slot = find_free_out(c->sess, is_video);
  if (slot < 0) {
    if (!allow_wait) return -1;
    slot = wait_free_out(c, is_video);
    if (slot < 0) return -1;
  }
  uint8_t *dst = c->sess->slots[slot].buf;
  size_t len = ps5disp_direct_append(dst, 0, PS5DISP_DIRECT_XFER_SIZE, op, flags,
                                     seq, aux, pts_us, payload, payload_len);
  if (!len) return -1;
  len = ps5disp_direct_zlp_pad(dst, len, PS5DISP_DIRECT_XFER_SIZE);
  if (ps5_usb_submit_out(c->sess, slot, NULL, (uint32_t)len,
                         (uint16_t)USB_TIMEOUT_MS) != 0) {
    c->usb_errors++;
    c->detached = 1;
    return -1;
  }
  c->tx_bytes += len;
  return 0;
}

static int send_video_au(struct direct_ctx *c, const uint8_t *au, size_t au_len,
                         uint32_t seq, uint64_t pts_us, int is_key) {
  size_t pos = 0;
  int first = 1;
  while (pos < au_len && !g_stop && !c->detached) {
    /* Drain DualSense IN transfers mid-burst so input stays <1 ms even during large IDRs. */
    if (drain_completions(c) < 0) return -1;
    size_t chunk = au_len - pos;
    if (chunk > PS5DISP_DIRECT_MAX_PAYLOAD) chunk = PS5DISP_DIRECT_MAX_PAYLOAD;
    int last = (pos + chunk == au_len);
    uint16_t flags = 0;
    if (is_key) flags |= DIRECT_VFLAG_KEYFRAME;
    if (first) flags |= DIRECT_VFLAG_FIRST_CHUNK;
    if (last) flags |= DIRECT_VFLAG_LAST_CHUNK;
    if (send_pkt_blocking(c, DIRECT_OP_VIDEO_AU, flags, seq, (uint32_t)au_len,
                          pts_us, au + pos, (uint32_t)chunk, 1) != 0) {
      return -1;
    }
    pos += chunk;
    first = 0;
  }
  return 0;
}

static void poll_pad_output(struct direct_ctx *c, uint64_t now_ns) {
  if (!c->pad || !c->want_rumble) return;
  if (now_ns - c->last_out_poll_ns < 16000000ull) return;
  c->last_out_poll_ns = now_ns;
  ps_pad_output out;
  memset(&out, 0, sizeof(out));
  if (ps_pad_read_output(c->pad, &out) != 0) return;
  int changed = !c->last_out_valid ||
                out.motors[0] != c->last_heavy ||
                out.motors[1] != c->last_light ||
                out.color[0] != c->last_r ||
                out.color[1] != c->last_g ||
                out.color[2] != c->last_b ||
                memcmp(out.triggers, c->last_triggers, 24) != 0;
  if (changed || (now_ns - c->last_out_send_ns >= 2000000000ull)) {
    struct ps5disp_direct_pad_output po;
    memset(&po, 0, sizeof(po));
    po.motor_heavy = out.motors[0];
    po.motor_light = out.motors[1];
    po.color_r = out.color[0];
    po.color_g = out.color[1];
    po.color_b = out.color[2];
    po.flags = 1;
    memcpy(po.triggers, out.triggers, 24);
    uint8_t obuf[PS5DISP_DIRECT_PAD_OUTPUT_SIZE];
    ps5disp_direct_encode_pad_output(obuf, &po);
    if (send_pkt_blocking(c, DIRECT_OP_PAD_OUTPUT, 0, 0, 0, now_ns / 1000ull,
                          obuf, sizeof(obuf), 0) == 0) {
      c->last_out_valid = 1;
      c->last_heavy = out.motors[0];
      c->last_light = out.motors[1];
      c->last_r = out.color[0];
      c->last_g = out.color[1];
      c->last_b = out.color[2];
      memcpy(c->last_triggers, out.triggers, 24);
      c->last_out_send_ns = now_ns;
    }
  }
}

int main(int argc, char **argv) {
  int autostart = 0;
  int want_hevc = 1;
  int want_1440p = 0;
  uint32_t bitrate_mbps = 80;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--autostart")) autostart = 1;
    else if (!strcmp(argv[i], "--h264")) want_hevc = 0;
    else if (!strcmp(argv[i], "--hevc")) want_hevc = 1;
    else if (!strcmp(argv[i], "--1440p")) want_1440p = 1;
    else if (!strcmp(argv[i], "--mbps") && i + 1 < argc) {
      long v = strtol(argv[++i], NULL, 10);
      if (v >= 10 && v <= 150) bitrate_mbps = (uint32_t)v;
    }
  }

  signal(SIGPIPE, SIG_IGN);
  setvbuf(stderr, NULL, _IONBF, 0);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  pidfile_takeover();

  g_tsc_ticks_per_ms = measure_tsc_ticks_per_ms();
  int us_rc = ps_user_service_ready();
  int mb_rc = ps_profile_bind_ready();
  LOG("startup: tsc=%.1f ticks/ms user_service_rc=%d mbus_ready_rc=%d mode=%s",
      g_tsc_ticks_per_ms, us_rc, mb_rc, autostart ? "autostart" : "standby");

  uint8_t *raw_buf = malloc(MAX_AU_BYTES);
  uint8_t *au_buf = malloc(MAX_AU_BYTES + MAX_CSD_BYTES);
  uint8_t *audio_buf = malloc(AUDIO_BUF_BYTES);
  if (!raw_buf || !au_buf || !audio_buf) {
    LOG("OOM");
    free(raw_buf);
    free(au_buf);
    free(audio_buf);
    pidfile_release();
    return 1;
  }

  uint32_t session_epoch = 0;
  while (!g_stop) {
    struct ps5_usb_dev dev;
    memset(&dev, 0, sizeof(dev));
    if (ps5_usb_discover(&dev, NULL, 1.0, (volatile int *)&g_stop, 0) != 0) {
      usleep(200 * 1000);
      continue;
    }

    struct ps5_usb_session sess;
    if (ps5_usb_session_open(&sess, &dev, OUT_SLOTS, IN_SLOTS,
                             PS5DISP_DIRECT_XFER_SIZE, USB_TIMEOUT_MS) != 0) {
      usleep(250 * 1000);
      continue;
    }

    struct direct_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sess = &sess;
    ctx.is_hevc = want_hevc;
    ctx.bitrate_mbps = bitrate_mbps;
    ctx.width = want_1440p ? 2560u : 1920u;
    ctx.height = want_1440p ? 1440u : 1080u;
    ctx.fps = 60;
    ctx.want_audio = 1;
    ctx.want_pad = 1;
    ctx.want_rumble = 1;
    ctx.user_id = resolve_user_id(0);
    ctx.session_epoch = ++session_epoch;
    ctx.need_host_info = 1;

    for (int i = 0; i < sess.n_in; ++i) {
      ps5_usb_submit_in(&sess, i, PS5DISP_DIRECT_XFER_SIZE, 0);
    }
    send_pkt_blocking(&ctx, DIRECT_OP_HELLO, 0, 0, ctx.session_epoch,
                      mono_ns() / 1000ull, NULL, 0, 1);
    LOG("USB connected epoch=%u (%s)", ctx.session_epoch,
        autostart ? "autostart" : "standby");

    if (autostart) {
      struct ps5disp_direct_stream_ctrl sc;
      memset(&sc, 0, sizeof(sc));
      sc.action = DIRECT_CTRL_START;
      sc.codec = want_hevc ? 1 : 0;
      sc.res_mode = want_1440p ? 5 : 4;
      sc.audio_enable = 1;
      sc.bitrate_mbps = (uint16_t)bitrate_mbps;
      sc.flags = DIRECT_CTRL_FLAG_PAD | DIRECT_CTRL_FLAG_RUMBLE;
      sc.user_id = 0;
      apply_start_stream(&ctx, &sc);
    }

    uint32_t video_seq = 0, audio_seq = 0;
    uint64_t stat_t0 = mono_ns();
    uint64_t stat_frames = 0, stat_audio = 0, stat_bytes0 = ctx.tx_bytes;

    while (!g_stop && !ctx.detached) {
      if (drain_completions(&ctx) < 0) break;

      if (ctx.pending_ctrl_valid) {
        struct ps5disp_direct_stream_ctrl sc = ctx.pending_ctrl;
        ctx.pending_ctrl_valid = 0;
        if (sc.action == DIRECT_CTRL_QUERY_INFO) {
          ctx.need_host_info = 1;
        } else if (sc.action == DIRECT_CTRL_STOP) {
          close_capture(&ctx);
          close_pad(&ctx);
          ctx.need_host_info = 1;
          LOG("stream stopped -> standby");
        } else if (sc.action == DIRECT_CTRL_START) {
          apply_start_stream(&ctx, &sc);
        } else if (sc.action == DIRECT_CTRL_REOPEN_PAD) {
          open_pad_for_user(&ctx, sc.user_id);
          ctx.need_host_info = 1;
        } else if (sc.action == DIRECT_CTRL_PAD_ONLY) {
          close_capture(&ctx);
          ctx.want_pad = 1;
          ctx.want_rumble = (sc.flags & DIRECT_CTRL_FLAG_RUMBLE) ? 1 : 0;
          open_pad_for_user(&ctx, sc.user_id);
          ctx.need_host_info = 1;
          LOG("mode=PAD_ONLY pad=%d user=0x%x", ctx.pad ? 1 : 0, ctx.user_id);
        }
      }

      if (ctx.need_host_info) {
        ctx.need_host_info = 0;
        send_host_info(&ctx);
      }

      int did_work = 0;
      if (ctx.streaming && ctx.cap) {
        if (ctx.need_config) {
          ctx.need_config = 0;
          uint16_t cf = ctx.is_hevc ? DIRECT_CFG_HEVC : 0;
          if (ctx.is_hdr) cf |= DIRECT_CFG_HDR;
          uint32_t wh = (ctx.width << 16) | (ctx.height & 0xffffu);
          uint64_t fr = ((uint64_t)ctx.fps << 32) | 48000ull;
          send_pkt_blocking(&ctx, DIRECT_OP_CONFIG, cf, 0, wh, fr, ctx.csd,
                            (uint32_t)ctx.csd_len, 1);
        }
        if (ctx.need_keyframe) {
          ctx.need_keyframe = 0;
          ps_capture_request_keyframe(ctx.cap);
        }

        if (ctx.audio_ok) {
          uint8_t ahdr[0x10];
          for (int a = 0; a < 4 && !ctx.detached; ++a) {
            int an = ps_capture_audio_read(ctx.cap, audio_buf, AUDIO_BUF_BYTES, ahdr);
            if (an <= 0) break;
            did_work = 1;
            stat_audio++;
            uint32_t sr_ch = (48000u << 16) | 2u;
            send_pkt_blocking(&ctx, DIRECT_OP_AUDIO_PCM, 0, ++audio_seq, sr_ch,
                              mono_ns() / 1000ull, audio_buf, (uint32_t)an, 0);
          }
        }

        int vn = 0;
        if (ctx.is_hevc) {
          uint8_t desc2[0x88];
          vn = ps_capture_read2(ctx.cap, raw_buf, MAX_AU_BYTES, desc2);
        } else {
          uint8_t desc1[0x70];
          vn = ps_capture_read(ctx.cap, raw_buf, MAX_AU_BYTES, desc1);
        }
        if (vn < 0) {
          LOG("Avcap2 read error rc=%d; dropping to standby", vn);
          close_capture(&ctx);
          ctx.need_host_info = 1;
        } else if (vn > 0) {
          did_work = 1;
          uint64_t pts_us = mono_ns() / 1000ull;
          int has_idr = 0, has_sps = 0;
          scan_annexb_flags(raw_buf, (size_t)vn, ctx.is_hevc, &has_idr, &has_sps);
          const uint8_t *send_ptr = raw_buf;
          size_t send_len = (size_t)vn;
          if (has_idr && !has_sps && ctx.csd_len > 0) {
            memcpy(au_buf, ctx.csd, ctx.csd_len);
            memcpy(au_buf + ctx.csd_len, raw_buf, (size_t)vn);
            send_ptr = au_buf;
            send_len = ctx.csd_len + (size_t)vn;
          }
          send_video_au(&ctx, send_ptr, send_len, ++video_seq, pts_us, has_idr);
          stat_frames++;
        }
      }

      uint64_t now = mono_ns();
      poll_pad_output(&ctx, now);

      if (now - stat_t0 >= 1000000000ull) {
        double dt = (double)(now - stat_t0) * 1e-9;
        double mbps = (double)(ctx.tx_bytes - stat_bytes0) * 8.0 / dt / 1e6;
        if (ctx.streaming || ctx.pad_rx > 0) {
          LOG("t=%.1fs mode=%s fps=%.1f mbps=%.2f audio=%llu pongs=%llu pad_rx=%llu pad_err=%llu usb_errs=%llu",
              dt, ctx.streaming ? "LIVE" : "STBY", (double)stat_frames / dt, mbps,
              (unsigned long long)stat_audio,
              (unsigned long long)ctx.pong_sent,
              (unsigned long long)ctx.pad_rx,
              (unsigned long long)ctx.pad_err,
              (unsigned long long)ctx.usb_errors);
        }
        stat_t0 = now;
        stat_frames = 0;
        stat_audio = 0;
        stat_bytes0 = ctx.tx_bytes;
      }

      if (!did_work) usleep(ctx.streaming ? 100 : 500);
    }

    close_capture(&ctx);
    close_pad(&ctx);
    ps5_usb_session_close(&sess);
    if (!g_stop) usleep(200 * 1000);
  }

  free(audio_buf);
  free(au_buf);
  free(raw_buf);
  pidfile_release();
  return 0;
}
