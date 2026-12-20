#ifndef PS5DISP_PS5_USB_H
#define PS5DISP_PS5_USB_H

#include <stddef.h>
#include <stdint.h>

#define PS5_USB_MAX_SLOTS 8

struct ps5_usb_dev {
  char path[256];
  uint8_t config_index;
  uint8_t config_value;
  uint8_t interface_num;
  uint8_t ep_out_addr; /* e.g. 0x01 (direction bit 0) */
  uint8_t ep_in_addr;  /* e.g. 0x82 (direction bit 0x80 preserved!) */
  uint16_t ep_out_mps;
  uint16_t ep_in_mps;
  uint16_t vendor;
  uint16_t product;
  uint8_t speed; /* USB_SPEED_* (3=HS, 5=SS) */
  char vendor_str[128];
  char product_str[128];
};

/* Pure descriptor parser (compiles on both PS5 and host unit tests). */
int ps5_usb_parse_config(const uint8_t *buf, size_t len, uint8_t *cfg_value,
                         uint8_t *iface_out, uint8_t *ep_out_addr,
                         uint16_t *ep_out_mps, uint8_t *ep_in_addr,
                         uint16_t *ep_in_mps);

const char *ps5_usb_err_str(int status);
const char *ps5_usb_speed_str(uint8_t speed);

#if !defined(PS5DISP_HOST_SIM)
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#include <dev/usb/usbdi.h>

struct ps5_usb_slot {
  uint8_t *buf;
  void *frame_ptrs[1];
  uint32_t frame_lens[1];
  uint32_t max_bufsize;
  int opened;
  int in_flight;
  int is_in;
  int ep_index;
};

struct ps5_usb_session {
  int ctrl_fd;
  int data_fd;
  int n_out;
  int n_in;
  int total_slots;
  int single_slot_fallback;
  int iface_claimed;
  uint8_t iface_num;
  uint32_t timeout_ms;
  struct usb_fs_endpoint eps[PS5_USB_MAX_SLOTS];
  struct ps5_usb_slot slots[PS5_USB_MAX_SLOTS];
};

int ps5_usb_discover(struct ps5_usb_dev *found, const char *dev_path,
                     double wait_seconds, volatile int *stop_flag, int quiet);

int ps5_usb_session_open(struct ps5_usb_session *s, const struct ps5_usb_dev *d,
                         int want_out, int want_in, uint32_t bufsize,
                         uint32_t timeout_ms);
void ps5_usb_session_close(struct ps5_usb_session *s);

int ps5_usb_submit_out(struct ps5_usb_session *s, int out_idx, const void *data,
                       uint32_t len, uint16_t timeout_ms);
int ps5_usb_submit_in(struct ps5_usb_session *s, int in_idx, uint32_t max_len,
                      uint16_t timeout_ms);

/* Poll/drain one completion. Returns 1 if completed, 0 if EBUSY, -1 on fatal error. */
int ps5_usb_complete(struct ps5_usb_session *s, int *is_in_out, int *dir_idx_out,
                     uint32_t *actual_len_out, int *usb_status_out,
                     const uint8_t **rx_buf_out);

void ps5_usb_clear_stall(struct ps5_usb_session *s, int slot_idx);
#endif /* !PS5DISP_HOST_SIM */

#endif /* PS5DISP_PS5_USB_H */
