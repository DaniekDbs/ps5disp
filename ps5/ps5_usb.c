#include "ps5_usb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16_le(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* USB standard descriptor types/constants (portable for host unit tests). */
#ifndef UDESC_CONFIG
#define UDESC_CONFIG 0x02
#endif
#ifndef UDESC_INTERFACE
#define UDESC_INTERFACE 0x04
#endif
#ifndef UDESC_ENDPOINT
#define UDESC_ENDPOINT 0x05
#endif
#ifndef UE_BULK
#define UE_BULK 0x02
#endif

int ps5_usb_parse_config(const uint8_t *buf, size_t len, uint8_t *cfg_value,
                         uint8_t *iface_out, uint8_t *ep_out_addr,
                         uint16_t *ep_out_mps, uint8_t *ep_in_addr,
                         uint16_t *ep_in_mps) {
  if (!buf || len < 9) return 0;
  size_t off = 0;
  int in_target = 0;
  int have_out = 0, have_in = 0, have_cfg = 0, have_iface = 0;
  uint8_t out_addr = 0, in_addr = 0;
  uint16_t out_mps = 0, in_mps = 0;
  uint8_t cfg = 0, iface = 0;

  while (off + 2 <= len) {
    uint8_t blen = buf[off];
    uint8_t btype = buf[off + 1];
    if (blen < 2 || off + blen > len) break;
    if (btype == UDESC_CONFIG && blen >= 9) {
      /* Stop if we already found a complete target interface in an earlier config. */
      if (have_cfg && have_iface && have_out && have_in) break;
      cfg = buf[off + 5];
      have_cfg = 1;
      in_target = 0;
    } else if (btype == UDESC_INTERFACE && blen >= 9) {
      if (have_cfg && have_iface && have_out && have_in) break;
      uint8_t num = buf[off + 2];
      uint8_t alt = buf[off + 3];
      uint8_t cls = buf[off + 5];
      uint8_t sub = buf[off + 6];
      uint8_t proto = buf[off + 7];
      if (alt == 0 && cls == 0xff && sub == 0x55 && proto == 0x01) {
        in_target = 1;
        iface = num;
        have_iface = 1;
        have_out = 0;
        have_in = 0;
      } else {
        in_target = 0;
      }
    } else if (btype == UDESC_ENDPOINT && blen >= 7 && in_target) {
      uint8_t addr = buf[off + 2];
      uint8_t attr = buf[off + 3];
      uint16_t mps = rd16_le(buf + off + 4);
      if ((attr & 0x03) == UE_BULK) {
        if ((addr & 0x80) == 0) {
          out_addr = addr;
          out_mps = mps;
          have_out = 1;
        } else {
          in_addr = addr; /* keep direction bit 0x80! */
          in_mps = mps;
          have_in = 1;
        }
      }
    }
    off += blen;
  }

  if (!have_cfg || !have_iface || !have_out || !have_in) return 0;
  *cfg_value = cfg;
  *iface_out = iface;
  *ep_out_addr = out_addr;
  *ep_out_mps = out_mps;
  *ep_in_addr = in_addr;
  *ep_in_mps = in_mps;
  return 1;
}

const char *ps5_usb_speed_str(uint8_t speed) {
  switch (speed) {
    case 1: return "low";
    case 2: return "full";
    case 3: return "high";
    case 4: return "variable";
    case 5: return "super";
    default: return "unknown";
  }
}

#if defined(PS5DISP_HOST_SIM)
const char *ps5_usb_err_str(int status) {
  return status == 0 ? "NORMAL" : "ERR";
}
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

const char *ps5_usb_err_str(int status) {
  switch (status) {
    case USB_ERR_NORMAL_COMPLETION: return "NORMAL";
    case USB_ERR_PENDING_REQUESTS: return "PENDING_REQUESTS";
    case USB_ERR_NOT_STARTED: return "NOT_STARTED";
    case USB_ERR_INVAL: return "INVAL";
    case USB_ERR_NOMEM: return "NOMEM";
    case USB_ERR_CANCELLED: return "CANCELLED";
    case USB_ERR_BAD_ADDRESS: return "BAD_ADDRESS";
    case USB_ERR_BAD_BUFSIZE: return "BAD_BUFSIZE";
    case USB_ERR_BAD_FLAG: return "BAD_FLAG";
    case USB_ERR_IN_USE: return "IN_USE";
    case USB_ERR_NO_PIPE: return "NO_PIPE";
    case USB_ERR_IOERROR: return "IOERROR";
    case USB_ERR_NOT_CONFIGURED: return "NOT_CONFIGURED";
    case USB_ERR_TIMEOUT: return "TIMEOUT";
    case USB_ERR_SHORT_XFER: return "SHORT_XFER";
    case USB_ERR_STALLED: return "STALLED";
    case USB_ERR_INTERRUPTED: return "INTERRUPTED";
    case USB_ERR_DMA_LOAD_FAILED: return "DMA_LOAD_FAILED";
    default: return "UNKNOWN";
  }
}

static uint64_t ps5_usb_mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int try_node(const char *path, struct ps5_usb_dev *found, int verbose) {
  int fd = open(path, O_RDWR);
  if (fd < 0) return 0;

  struct usb_device_descriptor dd;
  memset(&dd, 0, sizeof(dd));
  if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) != 0) {
    close(fd);
    return 0;
  }

  int ncfg = dd.bNumConfigurations ? (int)dd.bNumConfigurations : 1;
  if (verbose) {
    fprintf(stderr, "ps5-usb: candidate %s vid=%04x pid=%04x configs=%d\n",
            path, (unsigned)rd16_le(dd.idVendor),
            (unsigned)rd16_le(dd.idProduct), ncfg);
  }

  for (int ci = 0; ci < ncfg && ci < 8; ++ci) {
    uint8_t head[9];
    memset(head, 0, sizeof(head));
    struct usb_gen_descriptor gd;
    memset(&gd, 0, sizeof(gd));
    gd.ugd_data = head;
    gd.ugd_maxlen = sizeof(head);
    gd.ugd_config_index = (uint8_t)ci;
    if (ioctl(fd, USB_GET_FULL_DESC, &gd) != 0) continue;
    uint16_t total = rd16_le(head + 2);
    if (total < sizeof(head) || total > 4096) continue;

    uint8_t *desc = malloc(total);
    if (!desc) continue;
    memset(desc, 0, total);
    memset(&gd, 0, sizeof(gd));
    gd.ugd_data = desc;
    gd.ugd_maxlen = total;
    gd.ugd_config_index = (uint8_t)ci;
    if (ioctl(fd, USB_GET_FULL_DESC, &gd) != 0) {
      free(desc);
      continue;
    }

    uint8_t cfg = 0, iface = 0, out_addr = 0, in_addr = 0;
    uint16_t out_mps = 0, in_mps = 0;
    int ok = ps5_usb_parse_config(desc, total, &cfg, &iface, &out_addr,
                                  &out_mps, &in_addr, &in_mps);
    free(desc);
    if (!ok) continue;

    memset(found, 0, sizeof(*found));
    snprintf(found->path, sizeof(found->path), "%s", path);
    found->config_index = (uint8_t)ci;
    found->config_value = cfg;
    found->interface_num = iface;
    found->ep_out_addr = out_addr;
    found->ep_in_addr = in_addr;
    found->ep_out_mps = out_mps;
    found->ep_in_mps = in_mps;
    found->vendor = rd16_le(dd.idVendor);
    found->product = rd16_le(dd.idProduct);

    struct usb_device_info info;
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, USB_GET_DEVICEINFO, &info) == 0) {
      found->speed = info.udi_speed;
      snprintf(found->vendor_str, sizeof(found->vendor_str), "%.127s",
               info.udi_vendor);
      snprintf(found->product_str, sizeof(found->product_str), "%.127s",
               info.udi_product);
      fprintf(stderr,
              "ps5-usb: matched %s vendor=\"%s\" product=\"%s\" speed=%s(%u)\n",
              path, info.udi_vendor, info.udi_product,
              ps5_usb_speed_str(info.udi_speed), (unsigned)info.udi_speed);
    } else {
      fprintf(stderr, "ps5-usb: matched %s\n", path);
    }
    fprintf(stderr,
            "ps5-usb: config_idx=%u(val=%u) iface=%u bulk_out=0x%02x(mps=%u) "
            "bulk_in=0x%02x(mps=%u)\n",
            (unsigned)ci, (unsigned)cfg, (unsigned)iface, (unsigned)out_addr,
            (unsigned)out_mps, (unsigned)in_addr, (unsigned)in_mps);
    close(fd);
    return 1;
  }
  close(fd);
  return 0;
}

static void add_node(char nodes[][256], int *count, int max, const char *path) {
  for (int i = 0; i < *count; ++i) {
    if (!strcmp(nodes[i], path)) return;
  }
  if (*count >= max) return;
  snprintf(nodes[*count], 256, "%s", path);
  (*count)++;
}

static void scan_directory(char nodes[][256], int *count, int max,
                           const char *dirpath, int usb_dir) {
  DIR *dir = opendir(dirpath);
  if (!dir) return;
  struct dirent *de;
  while ((de = readdir(dir))) {
    const char *name = de->d_name;
    if (name[0] == '.') continue;
    int match = 0;
    if (usb_dir) {
      if (!strncmp(name, "ugen", 4) && strchr(name, '.')) match = 1;
      size_t nl = strlen(name);
      if (nl >= 5 && !strcmp(name + nl - 2, ".0")) {
        const char *d1 = strchr(name, '.');
        if (d1 && strchr(d1 + 1, '.')) match = 1;
      }
    } else {
      if (!strncmp(name, "ugen", 4) && strchr(name, '.')) match = 1;
    }
    if (!match) continue;
    char full[256];
    int n = snprintf(full, sizeof(full), "%s/%s", dirpath, name);
    if (n < 0 || (size_t)n >= sizeof(full)) continue;
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISCHR(st.st_mode)) continue;
    add_node(nodes, count, max, full);
  }
  closedir(dir);
}

static void scan_usbctl(char nodes[][256], int *count, int max) {
  int fd = open("/dev/usbctl", O_RDONLY);
  if (fd < 0) return;
  uint32_t start = 0;
  for (int page = 0; page < 8; ++page) {
    uint8_t buf[1024];
    memset(buf, 0, sizeof(buf));
    struct usb_read_dir rd;
    memset(&rd, 0, sizeof(rd));
    rd.urd_data = buf;
    rd.urd_startentry = start;
    rd.urd_maxlen = sizeof(buf);
    if (ioctl(fd, USB_READ_DIR, &rd) != 0) break;
    uint8_t *p = buf;
    int entries = 0;
    while (p + 2 <= buf + sizeof(buf) && p[0]) {
      uint8_t rec = p[0];
      if (rec < 2 || p + rec > buf + sizeof(buf)) break;
      const char *src = (const char *)(p + 1);
      if (!strncmp(src, "ugen", 4)) {
        char full[256];
        int n = snprintf(full, sizeof(full), "/dev/%s", src);
        if (n > 0 && (size_t)n < sizeof(full)) {
          struct stat st;
          if (stat(full, &st) == 0 && S_ISCHR(st.st_mode))
            add_node(nodes, count, max, full);
        }
      }
      p += rec;
      entries++;
    }
    if (!entries) break;
    start += (uint32_t)entries;
  }
  close(fd);
}

int ps5_usb_discover(struct ps5_usb_dev *found, const char *dev_path,
                     double wait_seconds, volatile int *stop_flag, int quiet) {
  char nodes[128][256];
  if (dev_path) {
    if (try_node(dev_path, found, !quiet)) return 0;
    return -1;
  }
  uint64_t start = ps5_usb_mono_ns();
  uint64_t limit = (uint64_t)(wait_seconds * 1e9);
  int announced = 0;
  while (!(stop_flag && *stop_flag)) {
    int cnt = 0;
    memset(nodes, 0, sizeof(nodes));
    scan_directory(nodes, &cnt, 128, "/dev/usb", 1);
    scan_directory(nodes, &cnt, 128, "/dev", 0);
    scan_usbctl(nodes, &cnt, 128);
    if (!announced && !quiet) {
      fprintf(stderr, "ps5-usb: scanning %d candidate node(s)\n", cnt);
      announced = 1;
    }
    for (int i = 0; i < cnt; ++i) {
      if (try_node(nodes[i], found, 0)) return 0;
    }
    if (wait_seconds <= 0.0 || ps5_usb_mono_ns() - start >= limit) break;
    usleep(200 * 1000);
  }
  return -1;
}

static void uninit_slots(struct ps5_usb_session *s) {
  if (s->data_fd < 0) return;
  for (int i = 0; i < s->total_slots; ++i) {
    if (s->slots[i].opened && s->slots[i].in_flight) {
      struct usb_fs_stop stop;
      memset(&stop, 0, sizeof(stop));
      stop.ep_index = (uint8_t)i;
      ioctl(s->data_fd, USB_FS_STOP, &stop);
      s->slots[i].in_flight = 0;
    }
  }
  for (int i = 0; i < s->total_slots; ++i) {
    if (s->slots[i].opened) {
      struct usb_fs_close cl;
      memset(&cl, 0, sizeof(cl));
      cl.ep_index = (uint8_t)i;
      ioctl(s->data_fd, USB_FS_CLOSE, &cl);
      s->slots[i].opened = 0;
    }
  }
  if (s->total_slots > 0) {
    struct usb_fs_uninit uninit;
    memset(&uninit, 0, sizeof(uninit));
    ioctl(s->data_fd, USB_FS_UNINIT, &uninit);
  }
  for (int i = 0; i < PS5_USB_MAX_SLOTS; ++i) {
    free(s->slots[i].buf);
    s->slots[i].buf = NULL;
  }
  s->total_slots = 0;
  s->n_out = 0;
  s->n_in = 0;
}

static int open_slot_group(struct ps5_usb_session *s, int n_out, int n_in,
                           uint32_t bufsize, uint8_t ep_out_addr,
                           uint8_t ep_in_addr, uint32_t max_frames_req) {
  int total = n_out + n_in;
  if (total <= 0 || total > PS5_USB_MAX_SLOTS) return -1;

  memset(s->eps, 0, sizeof(s->eps));
  memset(s->slots, 0, sizeof(s->slots));

  struct usb_fs_init init;
  memset(&init, 0, sizeof(init));
  init.pEndpoints = s->eps;
  init.ep_index_max = (uint8_t)total;
  if (ioctl(s->data_fd, USB_FS_INIT, &init) != 0) {
    fprintf(stderr, "ps5-usb: USB_FS_INIT(%d): %s\n", total, strerror(errno));
    return -1;
  }
  s->total_slots = total;

  for (int i = 0; i < total; ++i) {
    int is_in = (i >= n_out);
    uint8_t addr = is_in ? ep_in_addr : ep_out_addr;
    void *mem = NULL;
    if (posix_memalign(&mem, 4096, bufsize) != 0 || !mem) {
      uninit_slots(s);
      return -1;
    }
    s->slots[i].buf = mem;
    s->slots[i].frame_ptrs[0] = mem;
    s->slots[i].frame_lens[0] = bufsize;
    s->slots[i].max_bufsize = bufsize;
    s->slots[i].is_in = is_in;
    s->slots[i].ep_index = i;

    struct usb_fs_open op;
    memset(&op, 0, sizeof(op));
    op.max_bufsize = bufsize;
    op.max_frames = max_frames_req;
    op.ep_index = (uint8_t)i;
    op.ep_no = addr; /* FULL bEndpointAddress (direction bit 0x80 preserved for IN!) */
    if (ioctl(s->data_fd, USB_FS_OPEN, &op) != 0) {
      int err = errno;
      fprintf(stderr, "ps5-usb: USB_FS_OPEN slot=%d ep=0x%02x failed: %s\n", i,
              (unsigned)addr, strerror(err));
      uninit_slots(s);
      errno = err;
      return -1;
    }
    s->slots[i].opened = 1;
    if (op.max_bufsize < bufsize) {
      fprintf(stderr, "ps5-usb: slot=%d max_bufsize=%u < %u\n", i,
              (unsigned)op.max_bufsize, (unsigned)bufsize);
      uninit_slots(s);
      return -1;
    }
    s->eps[i].ppBuffer = s->slots[i].frame_ptrs;
    s->eps[i].pLength = s->slots[i].frame_lens;
  }

  s->n_out = n_out;
  s->n_in = n_in;
  return 0;
}

int ps5_usb_session_open(struct ps5_usb_session *s, const struct ps5_usb_dev *d,
                         int want_out, int want_in, uint32_t bufsize,
                         uint32_t timeout_ms) {
  memset(s, 0, sizeof(*s));
  s->ctrl_fd = -1;
  s->data_fd = -1;
  s->timeout_ms = timeout_ms;
  s->iface_num = d->interface_num;

  s->ctrl_fd = open(d->path, O_RDWR);
  if (s->ctrl_fd < 0) {
    fprintf(stderr, "ps5-usb: open ctrl %s: %s\n", d->path, strerror(errno));
    return -1;
  }

  /* FreeBSD/Orbis USB_GET_CONFIG and USB_SET_CONFIG use 0-based config index,
   * not bConfigurationValue, and require ctrl_fd to be the sole open fd when
   * switching configurations. */
  int active_cfg = 0;
  if (ioctl(s->ctrl_fd, USB_GET_CONFIG, &active_cfg) != 0) {
    fprintf(stderr, "ps5-usb: USB_GET_CONFIG: %s\n", strerror(errno));
    ps5_usb_session_close(s);
    return -1;
  }
  if (active_cfg != (int)d->config_index) {
    int want = (int)d->config_index;
    if (ioctl(s->ctrl_fd, USB_SET_CONFIG, &want) != 0) {
      fprintf(stderr, "ps5-usb: USB_SET_CONFIG(%d): %s\n", want,
              strerror(errno));
      ps5_usb_session_close(s);
      return -1;
    }
    fprintf(stderr, "ps5-usb: set configuration index %d (val=%u)\n", want,
            (unsigned)d->config_value);
  } else {
    fprintf(stderr, "ps5-usb: configuration index %d already active\n",
            active_cfg);
  }

  s->data_fd = open(d->path, O_RDWR);
  if (s->data_fd < 0) {
    fprintf(stderr, "ps5-usb: open data %s: %s\n", d->path, strerror(errno));
    close(s->ctrl_fd);
    s->ctrl_fd = -1;
    return -1;
  }

  /* Detach kernel driver if active and claim interface (non-fatal if Orbis rejects). */
  int iface = (int)d->interface_num;
  if (ioctl(s->ctrl_fd, USB_IFACE_DRIVER_ACTIVE, &iface) == 0) {
    int det = (int)d->interface_num;
    if (ioctl(s->ctrl_fd, USB_IFACE_DRIVER_DETACH, &det) != 0) {
      fprintf(stderr, "ps5-usb: warn: USB_IFACE_DRIVER_DETACH(%d): %s\n", det,
              strerror(errno));
    }
  }
  iface = (int)d->interface_num;
  if (ioctl(s->ctrl_fd, USB_CLAIM_INTERFACE, &iface) == 0) {
    s->iface_claimed = 1;
  } else {
    fprintf(stderr, "ps5-usb: warn: USB_CLAIM_INTERFACE(%d): %s\n", iface,
            strerror(errno));
  }

  /* Disable USB autosuspend (non-fatal if Orbis rejects). */
  int pwr = USB_POWER_MODE_ON;
  if (ioctl(s->ctrl_fd, USB_SET_POWER_MODE, &pwr) != 0) {
    fprintf(stderr, "ps5-usb: warn: USB_SET_POWER_MODE(ON): %s\n",
            strerror(errno));
  }

  if (want_out + want_in > PS5_USB_MAX_SLOTS) {
    ps5_usb_session_close(s);
    return -1;
  }

  /* Primary: multi-slot pipelining (1 frame per slot). */
  if (open_slot_group(s, want_out, want_in, bufsize, d->ep_out_addr,
                      d->ep_in_addr, 1u) == 0) {
    fprintf(stderr, "ps5-usb: opened %d OUT + %d IN async slots (buf=%u)\n",
            want_out, want_in, (unsigned)bufsize);
    return 0;
  }

  /* Fallback: Orbis ugen may allow only 1 slot per endpoint direction. */
  int fb_out = want_out > 0 ? 1 : 0;
  int fb_in = want_in > 0 ? 1 : 0;
  fprintf(stderr, "ps5-usb: retrying with single-slot fallback (%d OUT + %d IN)\n",
          fb_out, fb_in);
  if (open_slot_group(s, fb_out, fb_in, bufsize, d->ep_out_addr, d->ep_in_addr,
                      4u) == 0 ||
      open_slot_group(s, fb_out, fb_in, bufsize, d->ep_out_addr, d->ep_in_addr,
                      1u) == 0) {
    s->single_slot_fallback = 1;
    fprintf(stderr, "ps5-usb: fallback active (%d OUT + %d IN)\n", fb_out,
            fb_in);
    return 0;
  }

  ps5_usb_session_close(s);
  return -1;
}

void ps5_usb_session_close(struct ps5_usb_session *s) {
  if (!s) return;
  uninit_slots(s);
  if (s->ctrl_fd >= 0 && s->iface_claimed) {
    int iface = (int)s->iface_num;
    ioctl(s->ctrl_fd, USB_RELEASE_INTERFACE, &iface);
    s->iface_claimed = 0;
  }
  if (s->data_fd >= 0) {
    close(s->data_fd);
    s->data_fd = -1;
  }
  if (s->ctrl_fd >= 0) {
    close(s->ctrl_fd);
    s->ctrl_fd = -1;
  }
}

int ps5_usb_submit_out(struct ps5_usb_session *s, int out_idx, const void *data,
                       uint32_t len, uint16_t timeout_ms) {
  if (out_idx < 0 || out_idx >= s->n_out) return -1;
  struct ps5_usb_slot *sl = &s->slots[out_idx];
  if (!sl->opened || sl->in_flight || len == 0 || len > sl->max_bufsize)
    return -1;
  if (data && data != sl->buf) memcpy(sl->buf, data, len);
  sl->frame_lens[0] = len;
  struct usb_fs_endpoint *ep = &s->eps[out_idx];
  ep->nFrames = 1;
  ep->aFrames = 0;
  ep->flags = USB_FS_FLAG_SINGLE_SHORT_OK;
  ep->timeout = timeout_ms;
  ep->status = 0;
  struct usb_fs_start st;
  memset(&st, 0, sizeof(st));
  st.ep_index = (uint8_t)out_idx;
  if (ioctl(s->data_fd, USB_FS_START, &st) != 0) return -1;
  sl->in_flight = 1;
  return 0;
}

int ps5_usb_submit_in(struct ps5_usb_session *s, int in_idx, uint32_t max_len,
                      uint16_t timeout_ms) {
  if (in_idx < 0 || in_idx >= s->n_in) return -1;
  int idx = s->n_out + in_idx;
  struct ps5_usb_slot *sl = &s->slots[idx];
  if (!sl->opened || sl->in_flight || max_len == 0 || max_len > sl->max_bufsize)
    return -1;
  sl->frame_lens[0] = max_len;
  struct usb_fs_endpoint *ep = &s->eps[idx];
  ep->nFrames = 1;
  ep->aFrames = 0;
  ep->flags = USB_FS_FLAG_SINGLE_SHORT_OK;
  ep->timeout = timeout_ms;
  ep->status = 0;
  struct usb_fs_start st;
  memset(&st, 0, sizeof(st));
  st.ep_index = (uint8_t)idx;
  if (ioctl(s->data_fd, USB_FS_START, &st) != 0) return -1;
  sl->in_flight = 1;
  return 0;
}

int ps5_usb_complete(struct ps5_usb_session *s, int *is_in_out,
                     int *dir_idx_out, uint32_t *actual_len_out,
                     int *usb_status_out, const uint8_t **rx_buf_out) {
  struct usb_fs_complete c;
  memset(&c, 0, sizeof(c));
  if (ioctl(s->data_fd, USB_FS_COMPLETE, &c) != 0) {
    if (errno == EBUSY) return 0;
    if (errno == EINTR) return 0;
    return -1;
  }
  if (c.ep_index >= s->total_slots) return -1;
  int idx = c.ep_index;
  struct ps5_usb_slot *sl = &s->slots[idx];
  sl->in_flight = 0;
  *is_in_out = sl->is_in;
  *dir_idx_out = sl->is_in ? (idx - s->n_out) : idx;
  *actual_len_out = sl->frame_lens[0];
  *usb_status_out = s->eps[idx].status;
  *rx_buf_out = sl->is_in ? sl->buf : NULL;
  return 1;
}

void ps5_usb_clear_stall(struct ps5_usb_session *s, int slot_idx) {
  if (slot_idx < 0 || slot_idx >= s->total_slots) return;
  struct usb_fs_clear_stall_sync cs;
  memset(&cs, 0, sizeof(cs));
  cs.ep_index = (uint8_t)slot_idx;
  ioctl(s->data_fd, USB_FS_CLEAR_STALL_SYNC, &cs);
}
#endif /* !PS5DISP_HOST_SIM */
