#ifndef PS5DISP_DUALSENSE_HIDRAW_H
#define PS5DISP_DUALSENSE_HIDRAW_H

#include "ps5disp_direct_proto.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ds_hidraw {
  int hid_fd;
  int ev_fds[4];
  int n_ev;
  int grabbed;
  int is_bt;
  uint8_t out_seq;
  uint16_t vid;
  uint16_t pid;
  int batt_pct;
  char name[96];
  char dev_path[64];
  uint64_t tx_reports;
  uint64_t out_reports;
  uint64_t last_scan_ns;
  uint64_t last_motion_ns;
};

void ds_hidraw_init(struct ds_hidraw *ds);
void ds_hidraw_close(struct ds_hidraw *ds);
/* Returns 1 if newly opened, 0 otherwise. Safe to call repeatedly. */
int ds_hidraw_scan(struct ds_hidraw *ds, uint64_t now_ns);
/* Grab or release DualSense evdev nodes (blocks Android PS button & mouse cursor). */
void ds_hidraw_set_grab(struct ds_hidraw *ds, int want_grab);
/* Returns >0 if a pad state was decoded, 0 on EAGAIN/unsupported report, -1 on detach/error. */
int ds_hidraw_read_report(struct ds_hidraw *ds,
                          struct ps5disp_direct_pad_state *pad_out,
                          struct ps5disp_direct_pad_motion *mot_out,
                          int *has_motion,
                          uint64_t now_ns);
/* Sends rumble + lightbar + adaptive triggers back to DualSense over BT Report 0x31 / USB 0x02. */
int ds_hidraw_send_output(struct ds_hidraw *ds,
                          const struct ps5disp_direct_pad_output *po,
                          int rumble_en,
                          int lightbar_en,
                          int triggers_en);

#ifdef __cplusplus
}
#endif

#endif /* PS5DISP_DUALSENSE_HIDRAW_H */
