#include "dualsense_hidraw.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ds-hidraw: " fmt "\n", ##__VA_ARGS__)

/* ScePadButton bits matching ps5/pad.h */
#define DS_PS_CREATE   0x00001u
#define DS_PS_L3       0x00002u
#define DS_PS_R3       0x00004u
#define DS_PS_OPTIONS  0x00008u
#define DS_PS_UP       0x00010u
#define DS_PS_RIGHT    0x00020u
#define DS_PS_DOWN     0x00040u
#define DS_PS_LEFT     0x00080u
#define DS_PS_L2       0x00100u
#define DS_PS_R2       0x00200u
#define DS_PS_L1       0x00400u
#define DS_PS_R1       0x00800u
#define DS_PS_TRIANGLE 0x01000u
#define DS_PS_CIRCLE   0x02000u
#define DS_PS_CROSS    0x04000u
#define DS_PS_SQUARE   0x08000u
#define DS_PS_PS       0x10000u
#define DS_PS_TOUCHPAD 0x100000u

extern uint32_t ps5disp_crc32_nibble(const void *data, size_t len);

static int16_t rd_le_i16(const uint8_t *p) {
  return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int read_small_file(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, cap - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = '\0';
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
  return (int)n;
}

void ds_hidraw_init(struct ds_hidraw *ds) {
  memset(ds, 0, sizeof(*ds));
  ds->hid_fd = -1;
  for (int i = 0; i < 4; ++i) ds->ev_fds[i] = -1;
  ds->batt_pct = -1;
}

static void release_grab(struct ds_hidraw *ds) {
  if (!ds->grabbed && ds->n_ev == 0) return;
  for (int i = 0; i < ds->n_ev; ++i) {
    if (ds->ev_fds[i] >= 0) {
      ioctl(ds->ev_fds[i], EVIOCGRAB, 0);
      close(ds->ev_fds[i]);
      ds->ev_fds[i] = -1;
    }
  }
  ds->n_ev = 0;
  if (ds->grabbed) {
    ds->grabbed = 0;
    LOG("EVIOCGRAB released");
  }
}

void ds_hidraw_close(struct ds_hidraw *ds) {
  release_grab(ds);
  if (ds->hid_fd >= 0) {
    close(ds->hid_fd);
    ds->hid_fd = -1;
    LOG("closed %s", ds->dev_path);
  }
  ds->vid = 0;
  ds->pid = 0;
  ds->batt_pct = -1;
  ds->name[0] = '\0';
  ds->dev_path[0] = '\0';
}

void ds_hidraw_set_grab(struct ds_hidraw *ds, int want_grab) {
  if (!want_grab || ds->hid_fd < 0) {
    release_grab(ds);
    return;
  }
  if (ds->grabbed) return;

  DIR *dir = opendir("/sys/class/input");
  if (!dir) return;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL && ds->n_ev < 4) {
    if (strncmp(de->d_name, "event", 5) != 0) continue;
    char p[160], vbuf[32], pbuf[32], nbuf[128];
    snprintf(p, sizeof(p), "/sys/class/input/%s/device/id/vendor", de->d_name);
    if (read_small_file(p, vbuf, sizeof(vbuf)) <= 0) continue;
    unsigned long vid = strtoul(vbuf, NULL, 16);
    if (vid != 0x054c) continue;
    snprintf(p, sizeof(p), "/sys/class/input/%s/device/id/product", de->d_name);
    if (read_small_file(p, pbuf, sizeof(pbuf)) <= 0) continue;
    unsigned long pid = strtoul(pbuf, NULL, 16);
    if (pid != 0x0ce6 && pid != 0x0df2) continue;

    /* Skip motion-sensors-only evdev node if named; grab main gamepad + touchpad */
    snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", de->d_name);
    nbuf[0] = '\0';
    read_small_file(p, nbuf, sizeof(nbuf));
    if (strstr(nbuf, "Motion Sensors") != NULL) continue;

    char evp[64];
    snprintf(evp, sizeof(evp), "/dev/input/%s", de->d_name);
    int fd = open(evp, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
      LOG("open %s failed: %s", evp, strerror(errno));
      continue;
    }
    if (ioctl(fd, EVIOCGRAB, 1) != 0) {
      LOG("EVIOCGRAB %s failed: %s", evp, strerror(errno));
      close(fd);
      continue;
    }
    ds->ev_fds[ds->n_ev++] = fd;
    LOG("EVIOCGRAB locked %s (%s)", evp, nbuf[0] ? nbuf : "DualSense");
  }
  closedir(dir);
  if (ds->n_ev > 0) {
    ds->grabbed = 1;
    LOG("EVIOCGRAB active on %d DualSense evdev node(s)", ds->n_ev);
  }
}

int ds_hidraw_scan(struct ds_hidraw *ds, uint64_t now_ns) {
  if (ds->hid_fd >= 0) return 0;
  if (ds->last_scan_ns != 0 && now_ns - ds->last_scan_ns < 1500000000ull) {
    return 0;
  }
  ds->last_scan_ns = now_ns;

  DIR *dir = opendir("/sys/class/hidraw");
  if (!dir) return 0;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    if (strncmp(de->d_name, "hidraw", 6) != 0) continue;
    char up[160], ubuf[512];
    snprintf(up, sizeof(up), "/sys/class/hidraw/%s/device/uevent", de->d_name);
    if (read_small_file(up, ubuf, sizeof(ubuf)) <= 0) continue;

    unsigned bus = 0, vid = 0, pid = 0;
    const char *id_line = strstr(ubuf, "HID_ID=");
    if (!id_line) continue;
    if (sscanf(id_line, "HID_ID=%x:%x:%x", &bus, &vid, &pid) != 3) continue;
    if (vid != 0x054c || (pid != 0x0ce6 && pid != 0x0df2)) continue;

    char dpath[64];
    snprintf(dpath, sizeof(dpath), "/dev/%s", de->d_name);
    int fd = open(dpath, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
      LOG("open %s failed: %s", dpath, strerror(errno));
      continue;
    }

    ds->hid_fd = fd;
    ds->vid = (uint16_t)vid;
    ds->pid = (uint16_t)pid;
    ds->is_bt = (bus == 0x0005u) ? 1 : 0;
    snprintf(ds->dev_path, sizeof(ds->dev_path), "%s", dpath);

    const char *nl = strstr(ubuf, "HID_NAME=");
    if (nl) {
      nl += 9;
      size_t i = 0;
      while (nl[i] && nl[i] != '\n' && nl[i] != '\r' && i + 1 < sizeof(ds->name)) {
        ds->name[i] = nl[i];
        i++;
      }
      ds->name[i] = '\0';
    } else {
      snprintf(ds->name, sizeof(ds->name), "DualSense Wireless Controller");
    }

    LOG("hidraw opened: %s (%s %04X:%04X bus=%s)", ds->dev_path, ds->name,
        ds->vid, ds->pid, ds->is_bt ? "BT" : "USB");
    closedir(dir);
    return 1;
  }
  closedir(dir);
  return 0;
}

int ds_hidraw_read_report(struct ds_hidraw *ds,
                          struct ps5disp_direct_pad_state *pad_out,
                          struct ps5disp_direct_pad_motion *mot_out,
                          int *has_motion,
                          uint64_t now_ns) {
  if (ds->hid_fd < 0) return 0;
  *has_motion = 0;
  uint8_t buf[128];
  int got = 0;

  /* Drain pending reports, keeping the freshest state for minimum latency */
  for (int iter = 0; iter < 16; ++iter) {
    ssize_t n = read(ds->hid_fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
      LOG("read %s error: %s", ds->dev_path, strerror(errno));
      ds_hidraw_close(ds);
      return -1;
    }
    if (n == 0) break;

    const uint8_t *p = NULL;
    if (buf[0] == 0x31 && n >= 78) {
      ds->is_bt = 1;
      p = buf + 2;
    } else if (buf[0] == 0x01 && n >= 64) {
      ds->is_bt = 0;
      p = buf + 1;
    } else {
      continue;
    }

    memset(pad_out, 0, sizeof(*pad_out));
    pad_out->lx = p[0];
    pad_out->ly = p[1];
    pad_out->rx = p[2];
    pad_out->ry = p[3];
    pad_out->l2 = p[4];
    pad_out->r2 = p[5];

    uint32_t btns = 0;
    uint8_t dpad = p[7] & 0x0fu;
    switch (dpad) {
      case 0: btns |= DS_PS_UP; break;
      case 1: btns |= DS_PS_UP | DS_PS_RIGHT; break;
      case 2: btns |= DS_PS_RIGHT; break;
      case 3: btns |= DS_PS_DOWN | DS_PS_RIGHT; break;
      case 4: btns |= DS_PS_DOWN; break;
      case 5: btns |= DS_PS_DOWN | DS_PS_LEFT; break;
      case 6: btns |= DS_PS_LEFT; break;
      case 7: btns |= DS_PS_UP | DS_PS_LEFT; break;
      default: break;
    }
    if (p[7] & 0x10u) btns |= DS_PS_SQUARE;
    if (p[7] & 0x20u) btns |= DS_PS_CROSS;
    if (p[7] & 0x40u) btns |= DS_PS_CIRCLE;
    if (p[7] & 0x80u) btns |= DS_PS_TRIANGLE;

    if (p[8] & 0x01u) btns |= DS_PS_L1;
    if (p[8] & 0x02u) btns |= DS_PS_R1;
    if (p[8] & 0x04u) btns |= DS_PS_L2;
    if (p[8] & 0x08u) btns |= DS_PS_R2;
    if (p[8] & 0x10u) btns |= DS_PS_CREATE;
    if (p[8] & 0x20u) btns |= DS_PS_OPTIONS;
    if (p[8] & 0x40u) btns |= DS_PS_L3;
    if (p[8] & 0x80u) btns |= DS_PS_R3;

    if (p[9] & 0x01u) btns |= DS_PS_PS;
    if (p[9] & 0x02u) btns |= DS_PS_TOUCHPAD;
    if (pad_out->l2 > 12u) btns |= DS_PS_L2;
    if (pad_out->r2 > 12u) btns |= DS_PS_R2;
    pad_out->buttons = btns;

    /* 2-finger capacitive touchpad (0..1919 x 0..1079) */
    uint8_t tc = 0;
    const uint8_t *t0 = p + 32;
    const uint8_t *t1 = p + 36;
    if ((t0[0] & 0x80u) == 0) {
      pad_out->touch0_id = t0[0] & 0x7fu;
      pad_out->touch0_x = (uint16_t)(t0[1] | (((uint16_t)t0[2] & 0x0fu) << 8));
      pad_out->touch0_y = (uint16_t)((t0[2] >> 4) | ((uint16_t)t0[3] << 4));
      tc++;
    }
    if ((t1[0] & 0x80u) == 0) {
      uint8_t id = t1[0] & 0x7fu;
      uint16_t x = (uint16_t)(t1[1] | (((uint16_t)t1[2] & 0x0fu) << 8));
      uint16_t y = (uint16_t)((t1[2] >> 4) | ((uint16_t)t1[3] << 4));
      if (tc == 0) {
        pad_out->touch0_id = id;
        pad_out->touch0_x = x;
        pad_out->touch0_y = y;
      } else {
        pad_out->touch1_id = id;
        pad_out->touch1_x = x;
        pad_out->touch1_y = y;
      }
      tc++;
    }
    pad_out->touch_count = tc;

    int blevel = (int)(p[52] & 0x0fu);
    int bpct = blevel * 10 + 5;
    if (bpct > 100) bpct = 100;
    ds->batt_pct = bpct;

    if (mot_out && now_ns - ds->last_motion_ns >= 8000000ull) {
      const float g_scale = (2000.0f / 32768.0f) * (3.14159265f / 180.0f);
      const float a_scale = 1.0f / 8192.0f;
      mot_out->gyro[0] = (float)rd_le_i16(p + 15) * g_scale;
      mot_out->gyro[1] = (float)rd_le_i16(p + 17) * g_scale;
      mot_out->gyro[2] = (float)rd_le_i16(p + 19) * g_scale;
      mot_out->accel[0] = (float)rd_le_i16(p + 21) * a_scale;
      mot_out->accel[1] = (float)rd_le_i16(p + 23) * a_scale;
      mot_out->accel[2] = (float)rd_le_i16(p + 25) * a_scale;
      *has_motion = 1;
      ds->last_motion_ns = now_ns;
    }
    got = 1;
  }

  if (got) ds->tx_reports++;
  return got;
}

int ds_hidraw_send_output(struct ds_hidraw *ds,
                          const struct ps5disp_direct_pad_output *po,
                          int rumble_en,
                          int lightbar_en,
                          int triggers_en) {
  if (ds->hid_fd < 0 || !po) return -1;
  uint8_t valid0 = 0;
  uint8_t valid1 = 0;
  if (rumble_en) valid0 |= 0x03u; /* compatible rumble + haptics select */
  if (triggers_en) valid0 |= 0x0cu; /* R2 (0x04) + L2 (0x08) */
  if (lightbar_en) valid1 |= 0x04u; /* lightbar RGB */
  if (valid0 == 0 && valid1 == 0) return 0;

  if (ds->is_bt) {
    uint8_t buf[78];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x31;
    buf[1] = (uint8_t)(((ds->out_seq++ & 0x0fu) << 4) | 0x02u);
    buf[2] = valid0;
    buf[3] = valid1;
    if (rumble_en) {
      buf[4] = po->motor_light;
      buf[5] = po->motor_heavy;
    }
    if (triggers_en) {
      memcpy(buf + 12, po->triggers + 12, 11); /* R2 */
      memcpy(buf + 23, po->triggers + 1, 11);  /* L2 */
    }
    if (lightbar_en) {
      buf[46] = po->color_r;
      buf[47] = po->color_g;
      buf[48] = po->color_b;
    }
    uint8_t crc_in[75];
    crc_in[0] = 0xa2;
    memcpy(crc_in + 1, buf, 74);
    uint32_t crc = ps5disp_crc32_nibble(crc_in, sizeof(crc_in));
    buf[74] = (uint8_t)(crc & 0xffu);
    buf[75] = (uint8_t)((crc >> 8) & 0xffu);
    buf[76] = (uint8_t)((crc >> 16) & 0xffu);
    buf[77] = (uint8_t)((crc >> 24) & 0xffu);
    ssize_t w = write(ds->hid_fd, buf, sizeof(buf));
    if (w < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        LOG("write BT output failed: %s", strerror(errno));
      }
      return -1;
    }
    ds->out_reports++;
    return 0;
  } else {
    uint8_t buf[48];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x02;
    buf[1] = valid0;
    buf[2] = valid1;
    if (rumble_en) {
      buf[3] = po->motor_light;
      buf[4] = po->motor_heavy;
    }
    if (triggers_en) {
      memcpy(buf + 11, po->triggers + 12, 11);
      memcpy(buf + 22, po->triggers + 1, 11);
    }
    if (lightbar_en) {
      buf[45] = po->color_r;
      buf[46] = po->color_g;
      buf[47] = po->color_b;
    }
    ssize_t w = write(ds->hid_fd, buf, sizeof(buf));
    if (w < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        LOG("write USB output failed: %s", strerror(errno));
      }
      return -1;
    }
    ds->out_reports++;
    return 0;
  }
}
