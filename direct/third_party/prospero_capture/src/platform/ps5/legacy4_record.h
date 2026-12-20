// SPDX-License-Identifier: GPL-3.0-only
// The Avcap2 video record of firmware 4.00 to 4.51, as the PBS-Payload project describes it (payload/src/platform/ps5/offset/403.c:
// request 0x230, rate block 0x90/0x68, image block 0x148/0xe8, width/height 0x168/0x16c, paste 0x190, video out mode 0x218,
// mask mode 0x21c; tools/data/ps5_firmware_offsets.json). Found on 4.03 and contributed, with the pad change that goes with
// it, by the contributor of PR 85 (issue 75). Only facts are taken, no code. Their "synthetic" request is built here:
// constructor constants are left out, the mode group (0xf8 up to 0x148, with the request kind at 0x100) stays zero.
// Measured on one console, 4.03, by that contributor with Moonlight for Windows: OpenVideo and Start return 0, and H.264
// 1080p60 with game audio streamed for 320 s and 389 s; the rate fields work (39717 kbit/s sent for 38988 asked). Not tried:
// HEVC (4.03 has no ReadVideo2), 1440p, 4K, modes below 1080p and the other 4.x versions. The firmware probe fits the layout:
// the words the validator guards on 4.03 are 0x80, 0x100, 0x21c and 0x228 (9.60 and 13.00: 0x80, 0x168, 0x1d8, 0x2a8), and
// 0x100, 0x21c and 0x228 are this layout's kind, mask mode and mask mode + 0xc. libSceAvcap2's OpenVideo sits at 0x340 on
// 4.03, as that profile says. docs/firmware-4.md has the rest.
// Open: PBS reports that the service rejected even a byte-identical copy of the constructor's own request on 4.03 (0x81950001,
// their issue 42), so 4.x may be picky about what else is in the record; this layout is the one that worked. Portable.
#ifndef PROSPERO_LEGACY4_RECORD_H
#define PROSPERO_LEGACY4_RECORD_H
#include "../../../app/src/psapp/experimental_list.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PS_LEGACY4_RECORD_SIZE 0x230
#define PS_LEGACY4_MODE_OFFSET 0x218
#define PS_LEGACY4_RATE_OFFSET 0x90
#define PS_LEGACY4_IMAGE_OFFSET 0x148

// 4.00 to 4.51 (4.03: 0x4030000), the rule the app's switches use (ps_exp_legacy4). 5.x has another size (0x298), not covered.
static inline int ps_legacy4_firmware(uint32_t firmware) { return ps_exp_legacy4(firmware); }

// The host's resolution (1 = 640x360, 2 = 960x540, 3 = 1280x720, 4 = 1920x1080, 5 = 2560x1440, 6 = 3840x2160) as the
// capture service of 4.x numbers it: 480, 640, 960, 1280, 1920, 3840 wide, so 360p to 1080p keep their numbers, 2160p is 5,
// and there is no 1440p (it becomes 1080p). The host asks for nothing above 1080p there (the switch for it does nothing, and
// capture_mode.hpp caps a client's request), so 5 and 6 only come from the firmware probe, from the profile and untested.
static inline uint32_t ps_legacy4_resolution(uint32_t resolution)
{
    if (resolution >= 6) return 5;
    return resolution == 5 ? 4 : resolution;
}

typedef struct {
    uint32_t resolution, timing, resource, video_out_mode;  // resolution as the host numbers it (see above)
    uint32_t average, peak;                                 // bit/s
    uint32_t qp_min;                                        // 0 = 35, PBS's own start value
} ps_legacy4_config;

static inline void ps_legacy4_put32(uint8_t *p, size_t at, uint32_t value) { memcpy(p + at, &value, 4); }
static inline void ps_legacy4_put64(uint8_t *p, size_t at, uint64_t value) { memcpy(p + at, &value, 8); }

// Fills p (at least PS_LEGACY4_RECORD_SIZE bytes) and returns the record's size.
static inline size_t ps_legacy4_build(uint8_t *p, const ps_legacy4_config *c)
{
    const uint32_t fps = c->timing ? 60 : 30;
    memset(p, 0, PS_LEGACY4_RECORD_SIZE);
    ps_legacy4_put64(p, 0, PS_LEGACY4_RECORD_SIZE);
    ps_legacy4_put64(p, 8, 0x28);
    ps_legacy4_put32(p, 0x14, 2);  // purpose: Remote Play
    ps_legacy4_put32(p, 0x18, ps_legacy4_resolution(c->resolution));
    ps_legacy4_put32(p, 0x1c, c->timing);
    ps_legacy4_put32(p, 0x28, c->resource);
    // Rate block: size, descriptor size, then average, peak, bits per frame, smallest and largest QP.
    ps_legacy4_put64(p, PS_LEGACY4_RATE_OFFSET, 0x68);
    ps_legacy4_put64(p, PS_LEGACY4_RATE_OFFSET + 8, 0x20);
    ps_legacy4_put32(p, PS_LEGACY4_RATE_OFFSET + 0x10, c->average);
    ps_legacy4_put32(p, PS_LEGACY4_RATE_OFFSET + 0x14, c->peak);
    ps_legacy4_put32(p, PS_LEGACY4_RATE_OFFSET + 0x18, (uint32_t)((uint64_t)c->peak * 1001 / ((uint64_t)fps * 1000)));
    ps_legacy4_put32(p, PS_LEGACY4_RATE_OFFSET + 0x1c, c->qp_min ? c->qp_min : 35);
    ps_legacy4_put32(p, PS_LEGACY4_RATE_OFFSET + 0x20, 51);
    // Image block, picture size and the paste block (0x88 bytes: its size, then 0x80 bytes of 0xff).
    ps_legacy4_put64(p, PS_LEGACY4_IMAGE_OFFSET, 0xe8);
    ps_legacy4_put64(p, PS_LEGACY4_IMAGE_OFFSET + 8, 0x40);
    {
        static const uint32_t widths[] = {480, 640, 960, 1280, 1920, 3840}, heights[] = {270, 360, 540, 720, 1080, 2160};
        const uint32_t r = ps_legacy4_resolution(c->resolution);
        ps_legacy4_put32(p, 0x168, widths[r < 6 ? r : 4]);
        ps_legacy4_put32(p, 0x16c, heights[r < 6 ? r : 4]);
    }
    ps_legacy4_put64(p, 0x190, 0x88);
    memset(p + 0x198, 0xff, 0x80);
    ps_legacy4_put32(p, PS_LEGACY4_MODE_OFFSET, c->video_out_mode);
    // Mask mode and its tail (0x14 bytes): 2, then 0x10 at +4, 1 at +0xc and a byte 1 at +0x10.
    ps_legacy4_put32(p, 0x21c, 2);
    ps_legacy4_put64(p, 0x220, 0x10);
    ps_legacy4_put32(p, 0x228, 1);
    p[0x22c] = 1;
    return PS_LEGACY4_RECORD_SIZE;
}
#endif
