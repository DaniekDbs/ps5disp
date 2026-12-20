// SPDX-License-Identifier: GPL-3.0-only
// Derived from ps5-mcp/payload/avcap_probe/avcap_probe.c, FW 13.00 research.
#include "capture.h"
#include "capture/output_mode.h"
#include "capture/start_phase.h"
#include "diag.h"
#include "encoder_qp.h"
#include "experimental.h"
#include "legacy4_record.h"
#include "ra_resolve.h"
#include "video/nal_slices.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>
#include <ps5/kernel.h>

// Two channels can run at once (dual_open_probe, STATUS.md): slot 0 on profile 180, 182 above 1080p, and slot 1 on 175, up
// to 1080p; the arbitrator refuses 185 next to 180. Each slot has its own settings for the next open, its own session and
// its own answers from the arbitrator; slot 0 does what the single channel did before.
// The resource the next open asks for, and the one of the session opened last, which events and the config refer to.
static _Atomic int resource_id[PS_CAPTURE_SLOTS] = {180, 175}, session_resource[PS_CAPTURE_SLOTS] = {180, 175};
#define AGAIN ((int)0x81950002)
#define RESOURCE_NOT_ACTIVE ((int)0x81950008)
// What OpenVideo returned on 10.20 once the console's own capture path was stuck (issue 56): every open after it got the
// same, the console's own recording and Remote Play failed too, and only a console restart freed it. All the calls before
// it returned 0, as in the opens that worked. Repeating the open, in this mode or another, never got past it.
#define CAPTURE_STUCK ((int)0xffffffff)
// What ReadVideo2 returned on 10.20 shortly after each open while the encoder's QP was too fine for the picture (issue 50).
#define READ_QP_TOO_FINE ((int)0x8195000d)
// Slices per H.264 frame asked of 10.x (cfg+0x44), well below what the decoders take.
#define PS_H264_SLICES 4
#define LOG(...) ps_diag_log("ProsperoSunshine: capture " __VA_ARGS__)
// Slot 1's lines say "capture2": the app's report reads slot 0's "capture" lines as the outcome of the host's capture.
#define SLOG(slot, format, ...) ps_diag_log("ProsperoSunshine: capture%s " format, (slot) ? "2" : "", ##__VA_ARGS__)
static int valid_slot(int slot) { return slot >= 0 && slot < PS_CAPTURE_SLOTS; }
typedef int (*load_fn)(const char *, size_t, const void *, uint32_t, void *, int *);
typedef int (*handle_fn)(intptr_t);

struct ps_capture {
    int slot;
    intptr_t handle;
    int registered, requested, initialized, opened, started;
    int resource;  // close and audio must use what this session registered, whatever is set for the next open
    int (*unregister)(int);
    int (*request)(int, const char *, void *, int);
    int (*terminate)(void);
    handle_fn stop, close;
    int (*headers)(intptr_t, void *);
    int (*read)(intptr_t, void *, size_t, void *, uint32_t);
    int (*read2)(intptr_t, void *, size_t, void *, uint32_t);
    // Optional calls (docs/re/avcap2-exports.md), resolved once at open: kernel_dynlib_dlsym is not
    // safe to call from several threads at once, and the video, audio and control threads all use these.
    handle_fn request_keyframe, start;
    int (*set_invalid_frame)(intptr_t, uint32_t);
    int (*set_bitrate)(intptr_t, void *);
    int (*open_audio)(intptr_t *, const void *, uint8_t);
    int (*read_audio)(intptr_t, void *, size_t, void *, uint32_t);
    // Audio channel (docs/re/avcap2-exports.md, R2); shares the video session's resource grant.
    intptr_t audio;
    int audio_opened, audio_started;
    // Controller haptics, the channel Remote Play reads (docs/re/haptics.md).
    int (*open_haptic)(intptr_t *, const void *, uint8_t);
    int (*read_haptic)(intptr_t, void *, void *, uint32_t);
    intptr_t haptic;
    int haptic_opened, haptic_started;
    // HEVC only: encoder memory reserved like Remote Play does.
    int (*free_memory)(void *, void *);
    uint8_t memory[0x40];
    int has_memory;
    uint32_t mode[7];  // what mode_snapshot() returned at open
    uint32_t frames;   // read since the open
    uint32_t output;   // the video out mode OpenVideo took
    _Atomic int read2_missing_logged;  // ps_capture_read2 said that this firmware has no ReadVideo2
};

// Callback ABI currently has no verified instance context, so resource ownership
// is explicitly exclusive per slot. The callback touches only process-lifetime atomics and tells the slots apart by the
// resource, as dual_open_probe does: each slot registers its own.
static atomic_flag owned[PS_CAPTURE_SLOTS] = {ATOMIC_FLAG_INIT, ATOMIC_FLAG_INIT};
static atomic_int granted[PS_CAPTURE_SLOTS];
static atomic_int revoked[PS_CAPTURE_SLOTS];
static atomic_int refused[PS_CAPTURE_SLOTS];
static atomic_int refused_value[PS_CAPTURE_SLOTS];  // data[0] of the answer that refused
// The last open was refused while the output had no mode or changed it; the next opens reopen a running stream's capture;
// the last reopen was refused by a settled output, so the stream can't go on at its size.
static atomic_int unsettled[PS_CAPTURE_SLOTS], reopening[PS_CAPTURE_SLOTS], size_refused[PS_CAPTURE_SLOTS];
// The device of the stream that reads the slot follows the output's size: a reopen the output refuses at 1440p or 4K goes on
// at 1080p (video_ps5.cpp ends the joined streams whose devices don't).
static atomic_int follow_size[PS_CAPTURE_SLOTS];
// The last open fell back to 1080p because the output refused the size for now (ps_capture_slot_fell_back_for_output).
static atomic_int output_fell_back[PS_CAPTURE_SLOTS];
// The video out mode the last open read, after its repeats (capture/output_mode.h).
static atomic_uint open_output[PS_CAPTURE_SLOTS];
// How long after a capture loss a settled output's 0x81950008 at OpenVideo still keeps a running stream's mode for the
// next reopen (open_or_fall_back, issue 62).
#define REOPEN_GRACE_MS 3000u
// When the slot's reopens began (PS_CAPTURE_NOW_MS), and whether they logged a refusal inside the grace yet.
static _Atomic uint64_t reopen_since[PS_CAPTURE_SLOTS];
static atomic_int grace_logged[PS_CAPTURE_SLOTS];
// A new stream's open, with its fallbacks, may wait for an output without a mode until this moment (PS_CAPTURE_NOW_MS);
// 0 for a reopen and an open by itself. Moonlight gives the first video packet 10 s (FIRST_FRAME_TIMEOUT_SEC in
// moonlight-common-c), counted from its video stream's start, and the host opens only after that stream's first ping.
// A stream whose /launch starts a game opens while the game takes the output: on 13.00 the demo it started left the
// output without a mode for about 3 s, the open gave up after 2 s, and the stream ended at its start, 4 times of 4.
#define FIRST_OPEN_BUDGET_MS 8000u
#define FIRST_OPEN_MODE_WAIT_MS 5000u
#define MODE_WAIT_STEP_MS 20u
// A new stream's open whose Start was refused because the service didn't list our resource as active is tried again: this
// often at most, this far apart, and only while this much of FIRST_OPEN_BUDGET_MS is left for the open that follows.
#define FIRST_OPEN_START_RETRIES 8
#define FIRST_OPEN_START_RETRY_MS 250u
#define FIRST_OPEN_START_MARGIN_MS 1500u
#define MODE_WAIT_MS 1000u
static _Atomic uint64_t first_open_until[PS_CAPTURE_SLOTS];
// Milliseconds on the monotonic clock. tests/capture_open_test.c brings its own clock, to step through the grace.
#ifndef PS_CAPTURE_NOW_MS
static uint64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}
#define PS_CAPTURE_NOW_MS() monotonic_ms()
#endif
static atomic_int stuck;  // the last OpenVideo, on either slot, returned CAPTURE_STUCK
static int resource_event(int id, int event, const uint8_t *data)
{
    for (int slot = 0; slot < PS_CAPTURE_SLOTS; slot++) {
        if (id != atomic_load(&session_resource[slot])) continue;
        if (event == 1 && data) {
            atomic_store(&granted[slot], data[0] == 1);
            if (data[0] != 1) {
                atomic_store(&refused_value[slot], data[0]);
                atomic_store(&refused[slot], 1);
            }
        }
        if (event == 2) {
            atomic_store(&revoked[slot], 1);
            atomic_store(&granted[slot], 0);
        }
    }
    return 0;
}

// Opens one at a time: kernel_dynlib_dlsym is not safe from several threads at once, and the ResourceArbitrator calls are
// resolved on the first open. Avcap2 is initialized once for both channels and terminated when the last one closes, as
// dual_open_probe ran them.
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER, init_lock = PTHREAD_MUTEX_INITIALIZER;
static int initialized_sessions;  // under init_lock

static uint32_t module(load_fn load, const char *name)
{
    uint32_t handle = 0;
    if (kernel_dynlib_handle(-1, name, &handle) == 0 && handle) return handle;
    char path[128];
    int result = -1;
    snprintf(path, sizeof path, "/system/common/lib/%s", name);
    int rc = load(path, 0, NULL, 0, NULL, &result);
    LOG("load %s rc=%#x result=%#x\n", name, rc, result);
    if (kernel_dynlib_handle(-1, name, &handle)) return 0;
    return handle;
}

static void u32(uint8_t *p, size_t at, uint32_t value) { memcpy(p + at, &value, 4); }
static void u64(uint8_t *p, size_t at, uint64_t value) { memcpy(p + at, &value, 8); }

static _Atomic uint32_t video_resolution[PS_CAPTURE_SLOTS] = {4, 4}, video_timing[PS_CAPTURE_SLOTS] = {1, 1},
                        video_codec[PS_CAPTURE_SLOTS], video_ten_bit[PS_CAPTURE_SLOTS];
static _Atomic int last_open_rc = 0;

static _Atomic uint32_t opening_average[PS_CAPTURE_SLOTS] = {6000000, 6000000}, opening_peak[PS_CAPTURE_SLOTS];
// 10.x: how many QP steps coarser a stream's opens go (ps_qp_coarser), and how many of its opens in a row lost the read with
// READ_QP_TOO_FINE before QUICK_LOSS_FRAMES frames. A new stream starts at its bitrate's QP again.
static ptrdiff_t record_shift(void);
static int legacy_record(void);
static _Atomic uint32_t qp_coarser[PS_CAPTURE_SLOTS];
static _Atomic int quick_losses[PS_CAPTURE_SLOTS];
#define QUICK_LOSS_FRAMES 120u

void ps_capture_slot_set_opening_bitrate(int slot, uint32_t average, uint32_t peak)
{
    if (!valid_slot(slot)) return;
    atomic_store(&opening_average[slot], average);
    atomic_store(&opening_peak[slot], peak);
    atomic_store(&qp_coarser[slot], 0);
    atomic_store(&quick_losses[slot], 0);
}

uint32_t ps_capture_slot_qp_coarser(int slot) { return valid_slot(slot) ? atomic_load(&qp_coarser[slot]) : 0; }

// A read that failed with READ_QP_TOO_FINE before QUICK_LOSS_FRAMES frames, twice in a row on firmware without rate fields:
// the next opens of this stream take the next coarser QP step.
static void count_quick_loss(ps_capture *s, int rc)
{
    if (rc != READ_QP_TOO_FINE || record_shift() >= 0 || legacy_record() || s->frames >= QUICK_LOSS_FRAMES) {
        atomic_store(&quick_losses[s->slot], 0);
        return;
    }
    if (atomic_fetch_add(&quick_losses[s->slot], 1) + 1 < 2) return;
    atomic_store(&quick_losses[s->slot], 0);
    const uint32_t steps = atomic_load(&qp_coarser[s->slot]);
    if (steps >= 3) return;
    atomic_store(&qp_coarser[s->slot], steps + 1);
    SLOG(s->slot, "ReadVideo2 rc=%#x twice in a row within %u frames of an open: QP %u step%s coarser from the next open\n",
         (unsigned)rc, QUICK_LOSS_FRAMES, steps + 1, steps ? "s" : "");
}

void ps_capture_set_opening_bitrate(uint32_t average, uint32_t peak) { ps_capture_slot_set_opening_bitrate(0, average, peak); }

uint32_t ps_capture_slot_opening_average(int slot) { return valid_slot(slot) ? atomic_load(&opening_average[slot]) : 0; }

uint32_t ps_capture_opening_average(void) { return ps_capture_slot_opening_average(0); }

int ps_capture_slot_set_codec(int slot, uint32_t codec)
{
    if (!valid_slot(slot) || codec > 1) return PS_CAPTURE_ERROR;
    atomic_store(&video_codec[slot], codec);
    return 0;
}

int ps_capture_set_codec(uint32_t codec) { return ps_capture_slot_set_codec(0, codec); }

void ps_capture_slot_set_ten_bit(int slot, uint32_t ten_bit)
{
    if (valid_slot(slot)) atomic_store(&video_ten_bit[slot], ten_bit != 0);
}

void ps_capture_set_ten_bit(uint32_t ten_bit) { ps_capture_slot_set_ten_bit(0, ten_bit); }

int ps_capture_last_open_rc(void) { return atomic_load(&last_open_rc); }

int ps_capture_hevc_verified(void) { return ps_exp_hevc_verified(kernel_get_fw_version()); }

int ps_capture_large_modes_verified(void) { return ps_exp_large_verified(kernel_get_fw_version()); }

int ps_capture_high_bitrate_verified(void) { return ps_exp_bitrate_verified(kernel_get_fw_version()); }

int ps_capture_small_modes_verified(void) { return ps_exp_small_verified(kernel_get_fw_version()); }

// The Experimental switches (experimental.h). The lock also covers what the failure handling below changes.
static pthread_mutex_t experiment_lock = PTHREAD_MUTEX_INITIALIZER;
static ps_experiment experiment;

static ps_experiment experiment_now(void)
{
    pthread_mutex_lock(&experiment_lock);
    const ps_experiment now = experiment;
    pthread_mutex_unlock(&experiment_lock);
    return now;
}

int ps_capture_hevc_allowed(void)
{
    const ps_experiment now = experiment_now();
    return ps_capture_hevc_verified() || ps_exp_hevc_offered(&now);
}

int ps_capture_hdr_allowed(void)
{
    const ps_experiment now = experiment_now();
    return ps_capture_hevc_verified() || ps_exp_hdr_offered(&now);
}

int ps_capture_large_modes_allowed(void)
{
    const ps_experiment now = experiment_now();
    return ps_capture_large_modes_verified() || ps_exp_large_offered(&now);
}

int ps_capture_high_bitrate_allowed(void)
{
    const ps_experiment now = experiment_now();
    return ps_capture_high_bitrate_verified() || ps_exp_bitrate_offered(&now);
}

int ps_capture_small_modes_allowed(void)
{
    const ps_experiment now = experiment_now();
    return ps_capture_small_modes_verified() || ps_exp_small_offered(&now);
}

static void mode_snapshot(int slot, uint32_t mode[7])
{
    mode[5] = atomic_load(&video_ten_bit[slot]);
    mode[0] = atomic_load(&video_resolution[slot]);
    mode[1] = atomic_load(&video_timing[slot]);
    mode[2] = atomic_load(&video_codec[slot]);
    mode[3] = atomic_load(&opening_average[slot]);
    mode[4] = atomic_load(&opening_peak[slot]);
    const ps_experiment now = experiment_now();
    mode[6] = (uint32_t)ps_exp_variant_for(&now, mode[2], mode[5]);
}

int ps_capture_mode_current(const ps_capture *s)
{
    if (!s) return 0;
    uint32_t mode[7];
    mode_snapshot(s->slot, mode);
    return !memcmp(mode, s->mode, sizeof mode);
}

int ps_capture_slot_set_video_mode(int slot, uint32_t resolution, uint32_t timing)
{
    // Slot 1 has profile 175, which grants scanin[2K] only.
    if (!valid_slot(slot) || resolution < 1 || resolution > (slot ? 4u : 6u) || timing > 1) return PS_CAPTURE_ERROR;
    atomic_store(&video_resolution[slot], resolution);
    atomic_store(&video_timing[slot], timing);
    // Profile 180 grants scanin[2K], 182 scanin[4K] and more of the encoder (docs/re/avcap2-exports.md).
    atomic_store(&resource_id[slot], slot ? 175 : resolution >= 5 ? 182 : 180);
    return 0;
}

int ps_capture_set_video_mode(uint32_t resolution, uint32_t timing) { return ps_capture_slot_set_video_mode(0, resolution, timing); }

uint32_t ps_capture_slot_video_resolution(int slot) { return valid_slot(slot) ? atomic_load(&video_resolution[slot]) : 0; }

uint32_t ps_capture_video_resolution(void) { return ps_capture_slot_video_resolution(0); }

int ps_capture_slot_fall_back_mode(int slot)
{
    if (!valid_slot(slot) || !atomic_load(&refused[slot]) || !ps_exp_mode_may_fall_back(atomic_load(&video_resolution[slot]))) return 0;
    ps_capture_slot_set_video_mode(slot, 4, atomic_load(&video_timing[slot]));
    return 1;
}

int ps_capture_fall_back_mode(void) { return ps_capture_slot_fall_back_mode(0); }

static _Atomic size_t override_field;
static _Atomic uint32_t override_value;

void ps_capture_set_resource(int id) { atomic_store(&resource_id[0], id); }

void ps_capture_override_config(size_t field, uint32_t value)
{
    atomic_store(&override_value, value);
    atomic_store(&override_field, field);
}

static _Atomic size_t extra_field[3];
static _Atomic uint32_t extra_value[3];

void ps_capture_override_extra(int slot, size_t field, uint32_t value)
{
    if (slot < 0 || slot > 2) return;
    atomic_store(&extra_value[slot], value);
    atomic_store(&extra_field[slot], field);
}

// Research hooks (capture.h). Set from the probe's one thread before it opens, so plain statics will do.
static ps_capture_record_hook record_hook;
static void *record_context;
static _Atomic int open_only, open_attempts;

void ps_capture_set_record_hook(ps_capture_record_hook hook, void *context)
{
    record_hook = hook;
    record_context = context;
}

void ps_capture_set_open_only(int value) { atomic_store(&open_only, value != 0); }

void ps_capture_set_open_attempts(int attempts) { atomic_store(&open_attempts, attempts > 0 ? attempts : 0); }

// Firmware 13.60: the block at 0xb8 is 8 bytes larger, and what 13.00 keeps from 0x198 on sits 8 higher. Not measured
// here, taken from two public projects that run on it (docs/firmware-porting.md). 13.40 refused 13.00's record at OpenVideo
// with 0x80c70010, as 13.60 did before it got this one (GitHub issues 14 and 1), so it gets 13.60's, and so does
// anything between them. 12.70 streams with 13.00's (issue 17); where between 13.00 and 13.40 the block grew is unknown.
// Firmware 10.x (measured on 10.20): the block is 0x18 bytes smaller, and what 13.00 keeps from 0x198 on sits 0x18 lower.
// 13.00's rate fields land on other encoder fields there (Start returns 0x80c78000). The measured record also leaves out
// 13.00's inner sub-block headers, so 10.x writes neither, and the encoder sets no rate. Its QP follows the client's
// bitrate there instead (encoder_qp.h).
// Firmware 9.60 (firmware probe): the block is 0x20 bytes smaller, and only that size opens from -0x40 to +0x20. Like 10.x
// it takes neither inner headers nor rate fields, and its QP sits 0x18 lower (encoder_qp.h). Anything else below 10 gets
// 9.60's record too: 8.40 refused 13.00's at OpenVideo with 0x81950008 (GitHub issue 23). Not measured there.
// Firmware 4.x is none of these: its record has another size and layout (legacy4_record.h), and this function is not used there.
// HEVC is offered on 13.00 and 10.20 (ps_capture_hevc_verified). On 10.20 cfg+0x24 alone starts it, 8 and 10 bit, so
// Remote Play's fields and the encoder memory are left out on 10.x. On 13.60 its fields would stay at 13.00's offsets;
// PS_EXP_FULL moves those from 0x198 on with the rest. Where the inner ones sit there is unknown.
static ptrdiff_t record_shift(void)
{
    const uint32_t firmware = kernel_get_fw_version();
    if (firmware < 0x10000000u) return -0x20;
    if (ps_exp_short_record(firmware)) return -0x18;
    return firmware >= 0x13400000u && firmware < 0x14000000u ? 8 : 0;
}

// On 4.x the shift is not one: the record there is another one (legacy_record below), and this says -0x20 as for anything below
// 10. Whoever builds or reads a record by 13.00's offsets asks ps_capture_legacy_record first.
ptrdiff_t ps_capture_record_shift(void) { return record_shift(); }

// Firmware 4.x has another record (legacy4_record.h: 0x230 bytes, the video out mode at 0x218), not a shifted copy of 13.00's.
// Written from PBS-Payload's profile of 4.03 and measured on one 4.03 console: H.264 1080p60 and audio stream (issue 75).
// H.264 only: there is no ReadVideo2 there, and the host offers no HEVC, HDR or mode above 1080p (experimental_list.h).
static int legacy_record(void) { return ps_legacy4_firmware(kernel_get_fw_version()); }

int ps_capture_legacy_record(void) { return legacy_record(); }

size_t ps_capture_record_size(void) { return legacy_record() ? (size_t)PS_LEGACY4_RECORD_SIZE : (size_t)(0x2e0 + record_shift()); }

// Where the output's video mode sits in the record.
static size_t mode_offset(void) { return legacy_record() ? (size_t)PS_LEGACY4_MODE_OFFSET : (size_t)(0x2a0 + record_shift()); }

size_t ps_capture_mode_offset(void) { return mode_offset(); }

void ps_capture_build_config(uint8_t *p, const ps_capture_video_config *c, uint32_t mode, int variant)
{
    if (legacy_record()) {
        const ps_qp qp = ps_qp_for_bitrate(c->average, 0);
        const ps_legacy4_config l = {
            .resolution = c->resolution, .timing = c->timing, .resource = (uint32_t)c->resource, .video_out_mode = mode,
            .average = c->average, .peak = c->peak, .qp_min = qp.idr,
        };
        ps_legacy4_build(p, &l);
        LOG("firmware %#x: record of 4.x (%#x bytes), %u kbit/s, QP min %u, mode %#x\n", kernel_get_fw_version(),
            PS_LEGACY4_RECORD_SIZE, c->average / 1000, l.qp_min, mode);
        (void)variant;
        return;
    }
    static const struct { size_t at; uint64_t size; } headers[] = {
        {0, 0x2e0}, {8, 0x28}, {0x30, 0x58}, {0x38, 0x18},
        {0x50, 0x10}, {0x88, 0x30}, {0xb8, 0xe0}, {0xc0, 0x20},
        {0xe0, 0x20}, {0x100, 0x20}, {0x120, 0x18}, {0x1e8, 0xf8},
        {0x1f0, 0x28}, {0x218, 0x88}, {0x2a8, 0x10}
    };
    const ptrdiff_t shift = record_shift();
    memset(p, 0, (size_t)(0x2e0 + shift));
    for (size_t i = 0; i < sizeof headers / sizeof headers[0]; i++) {
        const size_t at = headers[i].at;
        if (shift < 0 && at > 0xb8 && at < 0x198) continue;
        u64(p, at >= 0x198 ? at + shift : at, at == 0 || at == 0xb8 ? headers[i].size + shift : headers[i].size);
    }
    u32(p, 0x10, 0);
    // Purpose: Remote Play. HEVC above 1080p with it needs the service's memory pools, which are missing (docs/re/hevc.md);
    // video chat has the same encoder preset and allocates per request.
    u32(p, 0x14, c->codec == 1 && c->resolution >= 5 ? 6 : 2);
    u32(p, 0x18, c->resolution);
    u32(p, 0x1c, c->timing);
    u32(p, 0x20, c->ten_bit);
    u32(p, 0x24, c->codec);
    u32(p, 0x28, (uint32_t)c->resource);
    const uint64_t peak = c->peak, fps = c->timing ? 60 : 30;
    // Frames between periodic IDRs. Clients ask for one after a loss, so these are only a safety net, and each one
    // costs bits and, with HEVC, skipped frames (docs/re/hevc.md).
    u32(p, 0x94, (uint32_t)(fps * 10));
    if (shift >= 0) {
        // Rate fields as SceRemotePlay 0x70130 computes them: average, peak, bits per frame.
        u32(p, 0xc8, c->average);
        u32(p, 0xcc, (uint32_t)peak);
        u32(p, 0xd0, (uint32_t)(peak * 1001 / (fps * 1000)));
    } else {
        // No rate fields below 11: the encoder's QP follows the client's bitrate instead (encoder_qp.h).
        const uint32_t average = c->average;
        const ps_qp qp = ps_qp_coarser(ps_qp_for_bitrate(average, c->codec == 1 && !c->ten_bit), c->qp_coarser);
        u32(p, ps_qp_offset(shift), qp.idr);
        u32(p, ps_qp_offset(shift) + 4, qp.other);
        const uint32_t firmware = kernel_get_fw_version();
        LOG("firmware %#x: no rate fields, QP %u/%u at %#zx for %u kbit/s%s%s\n", firmware, qp.idr, qp.other, ps_qp_offset(shift),
            average / 1000, c->qp_coarser ? " (coarser after failed reads)" : "",
            firmware < 0x9000000u ? " (record of 9.60, guessed below 9)" : "");
    }
    if (shift < 0 && c->codec == 0 && !c->no_slices) {
        // 10.x cuts H.264 into one slice per macroblock row, 34 at 1080p, and the hardware decoders on Windows take at most
        // 32. Remote Play sets these three for H.264 (SceRemotePlay 0x6f9df..0x6fa32): on, slices per frame, on. 13.00
        // sends one slice per frame anyway (STATUS.md), so they are left out there. 10.20 accepts them and still cuts 34
        // (measured by a contributor on 0.3.1), so on 10.x the count must sit elsewhere; these offsets are 13.00's.
        u32(p, 0x40, 1);
        u32(p, 0x44, PS_H264_SLICES);
        u32(p, 0x48, 1);
    }
    u32(p, 0x2a0 + shift, mode);
    u32(p, 0x2a4 + shift, 2); // composited screen, including home menu
    u32(p, 0x2b0 + shift, 1);
    p[0x2b4 + shift] = 1;
    if (shift >= 0 && c->codec == 1 && variant != PS_EXP_MINIMAL) {
        const ptrdiff_t high = variant == PS_EXP_FULL ? shift : 0;
        // Remote Play's values (SceRemotePlay 0x6f7f0). With only the fields it sets for HEVC alone,
        // sceAvcap2Start returns 0x80c78000. The set is not minimised.
        u32(p, 0x44, 1);
        u32(p, 0x48, 1);
        p[0x58] = 1;
        u32(p, 0x5c, 9);
        u64(p, 0x60, 0x18);
        p[0x68] = 1;
        u32(p, 0x98, 1);
        u32(p, 0xd4, 35);
        u32(p, 0xd8, 0x33);
        p[0x108] = 1;
        // Bytes a frame may cost before the encoder skips frames to catch up. Remote Play's one frame's share of the peak
        // lost a frame per IDR. These are the largest values measured to start; above them, Start returns 0x80c78000
        // (docs/re/hevc.md).
        static const uint32_t budgets[] = {0, 0x20000, 0x20000, 0x40000, 0x60000, 0xc0000, 0x100000};
        u32(p, 0x10c, budgets[c->resolution < 7 ? c->resolution : 0]);
        p[0x128] = 1;
        u32(p, 0x12c, 0x19);
        u64(p, 0x188, 0x10);
        p[0x190] = 1;
        u32(p, 0x194, 1);
        memset(p + 0x220 + high, 0xff, 0x80);
        u64(p, 0x2b8 + high, 0x10);
        u32(p, 0x2c0 + high, 1);
        u32(p, 0x2c4 + high, 0x6e);
    }
}

// Set when the firmware refused an open with the slice fields; the host then opens without them until it restarts.
static _Atomic int slices_refused;

static _Atomic int retry_without_slices[PS_CAPTURE_SLOTS];

static int uses_slice_fields(int slot)
{
    return !legacy_record() && record_shift() < 0 && atomic_load(&video_codec[slot]) == 0 && !atomic_load(&slices_refused);
}

static void configure(int slot, uint8_t *p, uint32_t mode, int variant)
{
    const ps_capture_video_config c = {
        .resolution = atomic_load(&video_resolution[slot]),
        .timing = atomic_load(&video_timing[slot]),
        .codec = atomic_load(&video_codec[slot]),
        .ten_bit = atomic_load(&video_ten_bit[slot]),
        .average = atomic_load(&opening_average[slot]),
        .peak = atomic_load(&opening_peak[slot]),
        .resource = atomic_load(&session_resource[slot]),
        .no_slices = atomic_load(&slices_refused),
        .qp_coarser = atomic_load(&qp_coarser[slot]),
    };
    ps_capture_build_config(p, &c, mode, variant);
    if (atomic_load(&override_field)) u32(p, atomic_load(&override_field), atomic_load(&override_value));
    for (int i = 0; i < 3; i++)
        if (atomic_load(&extra_field[i])) u32(p, atomic_load(&extra_field[i]), atomic_load(&extra_value[i]));
    if (record_hook) record_hook(p, PS_CAPTURE_RECORD_CAPACITY, record_shift(), record_context);
}

int ps_capture_close(ps_capture *s)
{
    if (!s) return 0;
    const int slot = s->slot;
    int failed = 0, rc;
#define CLEANUP(flag, expression, name) do { \
    if (flag) { rc = (expression); SLOG(slot, name " rc=%#x\n", rc); if (rc < 0) failed = 1; } \
} while (0)
    if (ps_capture_audio_close(s)) failed = 1;
    if (ps_capture_haptic_close(s)) failed = 1;
    if (s->started || s->opened) ps_diag_trace("capture%s Stop and Close\n", slot ? "2" : "");
    CLEANUP(s->started, s->stop(s->handle), "Stop");
    CLEANUP(s->opened, s->close(s->handle), "Close");
    CLEANUP(s->has_memory, s->free_memory(s->memory, s->memory + 0x20), "free encoder memory");
    if (s->initialized) {
        pthread_mutex_lock(&init_lock);
        if (initialized_sessions == 1) ps_diag_trace("capture%s Terminate\n", slot ? "2" : "");
        if (--initialized_sessions == 0) CLEANUP(1, s->terminate(), "Terminate");
        else SLOG(slot, "Terminate left to the other channel\n");
        pthread_mutex_unlock(&init_lock);
    }
    if (s->requested) ps_diag_trace("capture%s ResourceArbitrator STOP\n", slot ? "2" : "");
    CLEANUP(s->requested, s->request(s->resource, "STOP", NULL, getpid()), "STOP");
    int unregistered = 1;
    if (s->registered) {
        ps_diag_trace("capture%s ResourceArbitrator unregister\n", slot ? "2" : "");
        rc = s->unregister(s->resource);
        SLOG(slot, "unregister rc=%#x\n", rc);
        if (rc) { failed = 1; unregistered = 0; }
    }
#undef CLEANUP
    free(s);
    // If unregister failed, keep the slot's guard closed: do not start a new
    // session while an old callback registration might still exist.
    if (unregistered && !failed) atomic_flag_clear(&owned[slot]);
    return failed ? PS_CAPTURE_ERROR : 0;
}

// For the attempt's outcome line: where the slot's last open stopped, its raw code, and whether it got as far as the encoder.
static const char *_Atomic failure_step[PS_CAPTURE_SLOTS] = {"", ""};
static _Atomic int failure_rc[PS_CAPTURE_SLOTS], reached_encoder[PS_CAPTURE_SLOTS];
static _Atomic int check_first_frame[PS_CAPTURE_SLOTS];
// The last open of the slot that worked read the encoder's first frame itself (first_frame()): the stream doesn't get
// that IDR and has to ask for one.
static _Atomic int opening_frame_read[PS_CAPTURE_SLOTS];

// Slot 0, where ps_capture_open opens.
int ps_capture_last_failure(const char **step)
{
    if (step) *step = atomic_load(&failure_step[0]);
    return atomic_load(&failure_rc[0]);
}

// How long a first frame may take before an unproven open counts as failed. A frame takes 17 ms at 60 fps.
#ifndef PS_FIRST_FRAME_MS
#define PS_FIRST_FRAME_MS 3000
#endif

// Headers and a frame, as the stream will read them. The frame, the opening IDR, is lost, which costs little: the open
// says so (ps_capture_slot_opening_frame_read), and the stream asks for an IDR at once. Returns 0 or the reader's error.
static int first_frame(ps_capture *s, const char **step)
{
    enum { capacity = 4 * 1024 * 1024 };
    uint8_t *buffer = malloc(capacity);
    if (!buffer) return 0;
    uint8_t descriptor[0x88];
    *step = "headers";
    int rc = ps_capture_headers(s, buffer, capacity);
    if (rc > 0) {
        rc = 0;
        *step = "first frame";
        int waited = 0;
        while (!rc && waited < PS_FIRST_FRAME_MS) {
            rc = s->mode[2] == 1 ? ps_capture_read2(s, buffer, capacity, descriptor) : ps_capture_read(s, buffer, capacity, descriptor);
            if (!rc) {
                usleep(2000);
                waited += 2;
            }
        }
        SLOG(s->slot, "first frame rc=%#x after %d ms\n", rc, waited);
        if (rc > 0) {
            const int slices = ps_nal_slices(buffer, (size_t)rc, s->mode[2] == 1);
            SLOG(s->slot, "first frame has %d slices%s\n", slices,
                 s->mode[2] != 1 && slices > PS_DECODER_MAX_SLICES ? ", more than hardware decoders on Windows take" : "");
        }
        rc = rc > 0 ? 0 : rc ? rc : PS_CAPTURE_ERROR;
    } else if (!rc) {
        rc = PS_CAPTURE_ERROR;
    }
    free(buffer);
    return rc;
}

// The resources the arbitrator lists as active, for the log. Returns list()'s result.
static int active_resources(int (*list)(int32_t *), char *out, size_t size, char separator)
{
    int32_t now[32] = {0};
    const int rc = list(now);
    const char between[2] = {separator, 0};
    size_t used = 0;
    out[0] = 0;
    for (size_t i = 0; i < 32; i++)
        if (now[i]) used += (size_t)snprintf(out + used, size - used, "%s%d", used ? between : "", now[i]);
    return rc;
}

// The output's vsync grid from the frames' capture stamps, for when to call Start (capture/start_phase.h). One for the
// process: both slots capture the same output, and a slot may open on another thread than the ones that read. The host
// gives the TSC's rate; without it (the probes, the tests) nothing is fitted and no open waits.
static pthread_mutex_t phase_lock = PTHREAD_MUTEX_INITIALIZER;
static ps_phase_grid phase_grid;   // under phase_lock
static double phase_ticks_per_ms;  // under phase_lock
static _Atomic int start_phase_on = 1;

void ps_capture_set_start_phase(int on) { atomic_store(&start_phase_on, on != 0); }

void ps_capture_set_ticks_per_ms(double ticks_per_ms)
{
    pthread_mutex_lock(&phase_lock);
    phase_ticks_per_ms = ticks_per_ms > 0 ? ticks_per_ms : 0;
    pthread_mutex_unlock(&phase_lock);
}

// A frame read on s: the capture stamp at `at` in its descriptor goes into the grid, with the output mode s opened with.
// A stamp ahead of now is no capture stamp (capture_time in video_ps5.cpp drops those too): it would hold the grid's last
// stamp past every real one.
static void phase_feed(const ps_capture *s, const uint8_t *descriptor, size_t at)
{
    uint64_t stamp;
    memcpy(&stamp, descriptor + at, sizeof stamp);
    if (!stamp || stamp > __rdtsc()) return;
    pthread_mutex_lock(&phase_lock);
    ps_phase_update(&phase_grid, stamp, s->output, phase_ticks_per_ms);
    pthread_mutex_unlock(&phase_lock);
}

// Right before Start: waits as long as the grid says (ps_phase_wait), asleep for the most of it and on the TSC for the last
// millisecond, as a sleep may end late. One that ended later still is caught by asking the grid once more. Returns the
// ticks waited, 0 for none.
static uint64_t phase_wait(const ps_capture *s)
{
    if (!atomic_load(&start_phase_on)) return 0;
    uint64_t begin = 0, waited = 0;
    for (int round = 0; round < 2; round++) {
        pthread_mutex_lock(&phase_lock);
        const double ticks_per_ms = phase_ticks_per_ms;
        const uint64_t now = __rdtsc();
        const uint64_t wait = ps_phase_wait(&phase_grid, now, s->output, ticks_per_ms);
        pthread_mutex_unlock(&phase_lock);
        if (!round) begin = now;
        if (!wait) break;
        const uint64_t until = now + wait, spin = (uint64_t)ticks_per_ms;
        if (wait > spin) usleep((unsigned)((double)(wait - spin) * 1000 / ticks_per_ms));
        while (__rdtsc() < until) _mm_pause();
        waited = __rdtsc() - begin;
    }
    return waited;
}

// The open's "start phase" line, as the grid saw the moment Start returned. Taken right then: by the time the line is
// written, the other slot's frames may have moved the grid past that moment.
typedef struct {
    enum ps_phase_state state;
    double to_next_ms;  // before the grid's next vsync; unknown without a grid (none, other mode, not 60 Hz)
    double waited_ms;
} phase_note;

static phase_note phase_at(const ps_capture *s, uint64_t returned, uint64_t waited)
{
    pthread_mutex_lock(&phase_lock);
    const double ticks_per_ms = phase_ticks_per_ms;
    const enum ps_phase_state state = ps_phase_check(&phase_grid, returned, s->output, ticks_per_ms);
    const int known = state == PS_PHASE_ALIGNED || state == PS_PHASE_OLD;
    const phase_note note = {state, known ? ps_phase_to_next(&phase_grid, returned) / ticks_per_ms : -1,
                             waited ? (double)waited / ticks_per_ms : 0};
    pthread_mutex_unlock(&phase_lock);
    return note;
}

static void phase_log(const ps_capture *s, phase_note note)
{
    const char *const grid = atomic_load(&start_phase_on) ? ps_phase_state_name(note.state) : "off";
    if (note.to_next_ms >= 0)
        SLOG(s->slot, "start phase to_next_vsync=%.2f ms waited=%.2f ms grid=%s\n", note.to_next_ms, note.waited_ms, grid);
    else SLOG(s->slot, "start phase to_next_vsync=unknown waited=%.2f ms grid=%s\n", note.waited_ms, grid);
}

// Caller holds open_lock.
static int open_slot(int slot, ps_capture **out)
{
    int slice_fields = 0;
    atomic_store(&failure_rc[slot], 0);
    atomic_store(&reached_encoder[slot], 0);
    atomic_store(&unsettled[slot], 0);
    atomic_store(&failure_step[slot], "in use");
    if (atomic_flag_test_and_set(&owned[slot])) return PS_CAPTURE_BUSY;
    ps_capture *s = calloc(1, sizeof *s);
    if (!s) { atomic_flag_clear(&owned[slot]); return PS_CAPTURE_ERROR; }
    s->slot = slot;
    // The app's report tells from "open start", "open ok" and "open failed" how this attempt ended, also
    // when a step takes the process down (no outcome line then).
    SLOG(slot, "open start codec=%u resource=%d\n", atomic_load(&video_codec[slot]), atomic_load(&resource_id[slot]));
    s->resource = atomic_load(&resource_id[slot]);
    atomic_store(&session_resource[slot], s->resource);
    const char *step = "system modules";
    atomic_store(&granted[slot], 0);
    atomic_store(&revoked[slot], 0);
    atomic_store(&refused[slot], 0);
    atomic_store(&refused_value[slot], -1);
    int error = PS_CAPTURE_ERROR;
    load_fn load = NULL;
    const char *kernels[] = {"libkernel_web.sprx", "libkernel_sys.sprx", "libkernel.sprx"};
    for (size_t i = 0; i < sizeof kernels / sizeof kernels[0] && !load; i++) {
        uint32_t h = 0;
        if (!kernel_dynlib_handle(-1, kernels[i], &h) && h)
            load = (load_fn)kernel_dynlib_dlsym(-1, h, "sceKernelLoadStartModule");
    }
    if (!load) SLOG(slot, "no sceKernelLoadStartModule in libkernel_web, libkernel_sys or libkernel\n");
    if (!load || !module(load, "libSceIpmi.sprx")) goto fail;
    uint32_t av = module(load, "libSceAvcap2.sprx");
    uint32_t ra = module(load, "libSceResourceArbitrator.sprx");
    if (!av || !ra) goto fail;
    // Firmware gate: the four ResourceArbitrator calls are exported only under NIDs whose names are
    // unknown, so they are resolved by NID and checked against the offsets verified per firmware
    // (ra_resolve.c, docs/firmware-porting.md). Resolved once per process (opens are serialised by
    // open_lock); a refusal is final.
    static ps_ra_functions ra_calls;
    static int ra_state; // 0 not yet resolved, 1 resolved, -1 refused
    if (!ra_state) {
        ps_diag_trace("capture ResourceArbitrator lookup\n");
        ra_state = ps_ra_resolve(ra, &ra_calls) ? -1 : 1;
    }
    step = "ResourceArbitrator";
    if (ra_state < 0) { error = PS_CAPTURE_FIRMWARE; goto fail; }
    intptr_t base = kernel_dynlib_mapbase_addr(-1, ra);
    if (!base) {
        SLOG(slot, "no map base for libSceResourceArbitrator.sprx\n");
        goto fail;
    }
    int (*reg)(int, void *, void *) = (void *)(base + ra_calls.offset[PS_RA_REGISTER]);
    s->unregister = (void *)(base + ra_calls.offset[PS_RA_UNREGISTER]);
    s->request = (void *)(base + ra_calls.offset[PS_RA_REQUEST]);
    int (*list)(int32_t *) = (void *)(base + ra_calls.offset[PS_RA_LIST]);
    int32_t active[32] = {0};
    step = "resource list";
    // Right after our own close the arbitrator can list the resource for a moment longer: a reopen failed on that.
    // Kept short: the waits for RUNNING and for the output's mode come after it.
    for (int attempt = 0;; attempt++) {
        if (!attempt) ps_diag_trace("capture%s ResourceArbitrator list\n", slot ? "2" : "");
        const int list_rc = list(active);
        if (list_rc) {
            SLOG(slot, "ResourceArbitrator list rc=%#x\n", list_rc);
            goto fail;
        }
        int listed = 0;
        for (size_t i = 0; i < 32; i++) if (active[i] == s->resource) listed = 1;
        if (!listed) {
            if (attempt) SLOG(slot, "resource free after %d ms\n", attempt * 20);
            break;
        }
        if (attempt == 40) { error = PS_CAPTURE_BUSY; goto fail; }
        usleep(20000);
    }

    step = "Avcap2 functions";
#define SYM(name) kernel_dynlib_dlsym(-1, av, name)
    int (*init)(void) = (void *)SYM("sceAvcap2Initialize");
    int (*mode)(int *) = (void *)SYM("sceAvcap2GetVideoOutMode");
    int (*open_video)(intptr_t *, const void *, uint8_t) = (void *)SYM("sceAvcap2OpenVideo");
    handle_fn start = s->start = (void *)SYM("sceAvcap2Start");
    s->terminate = (void *)SYM("sceAvcap2Terminate");
    s->stop = (void *)SYM("sceAvcap2Stop");
    s->close = (void *)SYM("sceAvcap2Close");
    s->headers = (void *)SYM("sceAvcap2GetNonVclNalUnitStream");
    s->read = (void *)SYM("sceAvcap2ReadVideo");
    s->read2 = (void *)SYM("sceAvcap2ReadVideo2");
    s->request_keyframe = (void *)SYM("sceAvcap2RequestKeyFrame");
    s->set_invalid_frame = (void *)SYM("sceAvcap2SetInvalidFrame");
    s->set_bitrate = (void *)SYM("sceAvcap2SetVideoBitrate");
    s->open_audio = (void *)SYM("sceAvcap2OpenAudio");
    s->read_audio = (void *)SYM("sceAvcap2ReadAudio");
    s->open_haptic = (void *)SYM("sceAvcap2OpenHaptic");
    s->read_haptic = (void *)SYM("sceAvcap2ReadHaptic");
#undef SYM
    if (!init || !mode || !open_video || !start || !s->terminate || !s->stop || !s->close || !s->headers || !s->read) {
        // Which ones: the export list differs between firmwares (9.60 has five fewer than 13.00), and a port starts there.
        const struct { const char *name; int found; } needed[] = {
            {"Initialize", init != NULL}, {"GetVideoOutMode", mode != NULL}, {"OpenVideo", open_video != NULL},
            {"Start", start != NULL}, {"Terminate", s->terminate != NULL}, {"Stop", s->stop != NULL},
            {"Close", s->close != NULL}, {"GetNonVclNalUnitStream", s->headers != NULL}, {"ReadVideo", s->read != NULL},
        };
        char missing[320] = "";
        size_t used = 0;
        for (size_t i = 0; i < sizeof needed / sizeof needed[0]; i++)
            if (!needed[i].found && used < sizeof missing)
                used += (size_t)snprintf(missing + used, sizeof missing - used, " sceAvcap2%s", needed[i].name);
        SLOG(slot, "Avcap2 exports missing on firmware %#x:%s\n", kernel_get_fw_version(), missing);
        goto fail;
    }
    step = "register";
    ps_diag_trace("capture%s ResourceArbitrator register resource=%d\n", slot ? "2" : "", s->resource);
    int rc = reg(s->resource, (void *)resource_event, NULL);
    SLOG(slot, "register rc=%#x\n", rc);
    if (rc) goto fail;
    s->registered = 1;
    s->requested = 1; // STOP is attempted even if the RUNNING request reports failure.
    step = "RUNNING";
    ps_diag_trace("capture%s ResourceArbitrator RUNNING\n", slot ? "2" : "");
    rc = s->request(s->resource, "RUNNING", NULL, getpid());
    SLOG(slot, "RUNNING rc=%#x\n", rc);
    if (rc < 0) goto fail;
    // The open runs once the client's first ping came, and Moonlight waits 10 s for the first video packet
    // (FIRST_FRAME_TIMEOUT_SEC, moonlight-common-c). On 13.60 the grant once took longer than 2 s twice in a row, and the
    // same request went through right away ten seconds later (GitHub issue 1).
    int waited_ms = 0;
    for (; waited_ms < 6000 && !atomic_load(&granted[slot]) && !atomic_load(&revoked[slot]) && !atomic_load(&refused[slot]); waited_ms += 10)
        usleep(10000);
    if (waited_ms >= 500 && atomic_load(&granted[slot]) && !atomic_load(&revoked[slot])) SLOG(slot, "RUNNING granted after %d ms\n", waited_ms);
    if (!atomic_load(&granted[slot]) || atomic_load(&revoked[slot])) {
        // The app's report reads this line (parse_host_log): no answer, refused or taken away are different problems.
        char ids[32 * 12];
        const int list_rc = active_resources(list, ids, sizeof ids, ',');
        SLOG(slot, "RUNNING outcome=%s value=%d waited_ms=%d list_rc=%#x active=%s\n",
             atomic_load(&revoked[slot]) ? "revoked" : atomic_load(&refused[slot]) ? "refused" : "timeout", atomic_load(&refused_value[slot]),
             waited_ms, list_rc, ids[0] ? ids : "none");
        goto fail;
    }
    step = "Initialize";
    pthread_mutex_lock(&init_lock);
    if (initialized_sessions) {
        rc = 0;
        SLOG(slot, "Initialize done by the other channel\n");
    } else {
        ps_diag_trace("capture%s Initialize\n", slot ? "2" : "");
        rc = init();
        SLOG(slot, "Initialize rc=%#x\n", rc);
    }
    if (!rc) {
        initialized_sessions++;
        s->initialized = 1;
    }
    pthread_mutex_unlock(&init_lock);
    if (rc) goto fail;
    step = "video out mode";
    int output = 0;
    // While a title comes up the output has no mode (0), and the service refuses a config whose mode isn't the current
    // one. A reopen waits a second for it: its loop in video_ps5.cpp tries again. A new stream has no second try, so its
    // open waits up to FIRST_OPEN_MODE_WAIT_MS, as far as what the wait for RUNNING and earlier attempts left of
    // FIRST_OPEN_BUDGET_MS allows, and never less than a reopen. The self-check and the firmware probe keep the second.
    // mode_waits: what is left of that wait, in steps of 20 ms, for an output that loses its mode only after it was read
    // (below).
    int mode_budget = MODE_WAIT_MS / MODE_WAIT_STEP_MS;
    const uint64_t until = atomic_load(&first_open_until[slot]);
    if (until && !atomic_load(&open_only) && !atomic_load(&open_attempts)) {
        const uint64_t now = PS_CAPTURE_NOW_MS();
        const uint64_t left = until > now ? until - now : 0;
        const uint64_t wait = left < FIRST_OPEN_MODE_WAIT_MS ? left : FIRST_OPEN_MODE_WAIT_MS;
        if (wait > MODE_WAIT_MS) mode_budget = (int)(wait / MODE_WAIT_STEP_MS);
    }
    int mode_waits = mode_budget;
    for (; mode_waits > 0; mode_waits--) {
        const int mode_rc = mode(&output);
        if (mode_rc) {
            SLOG(slot, "GetVideoOutMode rc=%#x\n", mode_rc);
            goto fail;
        }
        if (output) {
            if (mode_waits < mode_budget)
                SLOG(slot, "video out mode appeared after %d ms\n", (mode_budget - mode_waits) * (int)MODE_WAIT_STEP_MS);
            break;
        }
        usleep(MODE_WAIT_STEP_MS * 1000);
    }
    SLOG(slot, "video out mode %#x\n", output);
    if (output & 3) { error = PS_CAPTURE_VR; goto fail; }
    atomic_store(&reached_encoder[slot], 1);
    uint8_t config[PS_CAPTURE_RECORD_CAPACITY] = {0};
    mode_snapshot(slot, s->mode);
    slice_fields = uses_slice_fields(slot);
    configure(slot, config, (uint32_t)output, (int)s->mode[6]);
    if (atomic_load(&video_codec[slot]) == 1 && record_shift() >= 0 && !legacy_record() && s->mode[6] != PS_EXP_MINIMAL) {
        // Memory Mode 1 as Remote Play sets it up (SceRemotePlay 0x6fb83..0x6fc65).
        step = "encoder memory";
        const ptrdiff_t high = s->mode[6] == PS_EXP_FULL ? record_shift() : 0;
        int (*reserve)(const void *, void *, void *) = (void *)kernel_dynlib_resolve(-1, av, "yN0w4tWivqs");
        s->free_memory = (void *)kernel_dynlib_resolve(-1, av, "96UQhNnBlxc");
        if (!reserve || !s->free_memory) goto fail;
        uint8_t request[0x90] = {0};
        u64(request, 0, sizeof request);
        memcpy(request + 8, config + 8, 0x28);
        memcpy(request + 0x30, config + 0x30, 0x58);
        u64(config, 0x198 + high, 0x50);
        u32(config, 0x1a0 + high, 1);
        ps_diag_trace("capture%s encoder memory\n", slot ? "2" : "");
        rc = reserve(request, config + 0x1a8 + high, config + 0x1c8 + high);
        SLOG(slot, "encoder memory rc=%#x\n", rc);
        if (rc) { atomic_store(&last_open_rc, rc); atomic_store(&failure_rc[slot], rc); goto fail; }
        memcpy(s->memory, config + 0x1a8 + high, sizeof s->memory);
        s->has_memory = 1;
    }
    step = "OpenVideo";
    // The service refuses while it doesn't list our resource as active. Seen on firmware 10.40, which may just need a
    // moment; the repeats stay short, because a larger mode gets the same code when the console's output is too small for
    // it and still needs time for the open at 1080p, as does a smaller one, all inside the 10 s the client gives the first
    // video packet. It also answers this when the output's mode changed since it was read, as while a title comes up, so
    // that is read anew. A reopen of a running stream has no 1080p to fall back to, but it keeps these repeats: its loop
    // in video_ps5.cpp tries again, and a refusal in the first REOPEN_GRACE_MS after the loss keeps the mode for that
    // (open_or_fall_back).
    const int repeats = atomic_load(&open_attempts) ? atomic_load(&open_attempts) - 1
                        : atomic_load(&video_resolution[slot]) != 4 ? 5 : 25;
    int changed = 0;
    for (int attempt = 0;; attempt++) {
        // Once: the repeats keep their 40 ms rhythm, and "OpenVideo repeated" below tells how many there were.
        if (!attempt) ps_diag_trace("capture%s OpenVideo codec=%u mode=%#x\n", slot ? "2" : "", atomic_load(&video_codec[slot]), (unsigned)output);
        rc = open_video(&s->handle, config, 0);
        if (rc != RESOURCE_NOT_ACTIVE || attempt == repeats || atomic_load(&revoked[slot])) {
            if (attempt) SLOG(slot, "OpenVideo repeated %d times\n", attempt);
            break;
        }
        usleep(40000);
        const int before = output;
        if (mode(&output) == 0 && output != before) {
            SLOG(slot, "video out mode now %#x\n", output);
            changed = 1;
            u32(config, mode_offset(), (uint32_t)output);
        }
        // The output lost its mode after it was read above: a title is coming up, and no open can succeed until its mode
        // is there. That wait gets the time the wait above didn't use, and doesn't count as repeats. Seen on 13.00 with a
        // game started behind the console's welcome screen: the welcome screen's mode was read, then the output had none
        // for about 1.2 s, the 25 repeats (1 s) were over 0.15 s before the game's mode appeared, and the stream ended at
        // its start, two times of three. A stream whose /launch started the game found the output without a mode for
        // about 3 s (0x138, none, then 0x140), longer than a second of waiting and the repeats together.
        if (!output && mode_waits > 0) {
            const int had = mode_waits;
            while (!output && mode_waits > 0 && !atomic_load(&revoked[slot])) {
                usleep(MODE_WAIT_STEP_MS * 1000);
                mode_waits--;
                int current = 0;
                if (mode(&current) == 0) output = current;
            }
            if (output) {
                SLOG(slot, "video out mode back after %d ms: %#x\n", (had - mode_waits) * (int)MODE_WAIT_STEP_MS, output);
                changed = 1;
                u32(config, mode_offset(), (uint32_t)output);
            }
        }
    }
    atomic_store(&unsettled[slot], rc && (changed || !output));
    atomic_store(&open_output[slot], (unsigned)output);
    atomic_store(&last_open_rc, rc);
    atomic_store(&failure_rc[slot], rc);
    SLOG(slot, "OpenVideo rc=%#x\n", rc);
    atomic_store(&stuck, rc == CAPTURE_STUCK);
    if (rc) atomic_store(&refused[slot], 1);
    if (rc == RESOURCE_NOT_ACTIVE) {
        // For the app's report: is our resource listed, and which others are?
        char ids[32 * 12];
        const int list_rc = active_resources(list, ids, sizeof ids, ' ');
        SLOG(slot, "active resources rc=%#x:%s%s\n", list_rc, ids[0] ? " " : "", ids);
    }
    if (rc) goto fail;
    s->opened = 1;
    s->output = (uint32_t)output;
    if (atomic_load(&open_only)) {
        step = "open only";
        goto fail;
    }
    step = "Start";
    // The debug build's line goes to disk before the wait: after it, the write would delay Start past the moment aimed at.
    ps_diag_trace("capture%s Start\n", slot ? "2" : "");
    const uint64_t waited = phase_wait(s);
    // The wait may let a title take the resource: Start is not called on a revoked one. Like the check after Start, the
    // fail path closes only, and the reopen loop tries again.
    if (waited && (!atomic_load(&granted[slot]) || atomic_load(&revoked[slot]))) { error = PS_CAPTURE_REVOKED; goto fail; }
    rc = start(s->handle);
    const phase_note note = phase_at(s, __rdtsc(), waited);
    SLOG(slot, "Start rc=%#x\n", rc);
    atomic_store(&failure_rc[slot], rc);
    if (rc) { atomic_store(&refused[slot], 1); goto fail; }
    s->started = 1;
    phase_log(s, note);
    if (!atomic_load(&granted[slot]) || atomic_load(&revoked[slot])) { error = PS_CAPTURE_REVOKED; goto fail; }
    // With the slice fields, a frame must come before the stream counts on them.
    const int read_first = atomic_load(&check_first_frame[slot]) || slice_fields;
    if (read_first) {
        rc = first_frame(s, &step);
        if (rc == PS_CAPTURE_REVOKED) { error = PS_CAPTURE_REVOKED; goto fail; }
        if (rc) { atomic_store(&refused[slot], 1); goto fail; }
    }
    atomic_store(&opening_frame_read[slot], read_first);
    *out = s;
    SLOG(slot, "open ok\n");
    return 0;
fail:
    if (slice_fields && error != PS_CAPTURE_REVOKED && atomic_load(&reached_encoder[slot]) && !atomic_load(&open_only) &&
        !(strcmp(step, "OpenVideo") == 0 &&
          (atomic_load(&failure_rc[slot]) == RESOURCE_NOT_ACTIVE || atomic_load(&failure_rc[slot]) == CAPTURE_STUCK)) &&
        !(strcmp(step, "Start") == 0 && atomic_load(&failure_rc[slot]) == RESOURCE_NOT_ACTIVE)) {
        // The firmware may not know the fields: ps_capture_slot_open tries once more without them. Not after the probe's
        // open only, which stops on purpose.
        atomic_store(&retry_without_slices[slot], 1);
    }
    atomic_store(&failure_step[slot], step);
    // The self-check's open only stops here on purpose, after a good open: not a failure to whoever reads the log.
    if (strcmp(step, "open only") == 0) SLOG(slot, "open only ok, closed again\n");
    else SLOG(slot, "open failed step=%s error=%d rc=%#x\n", step, error, atomic_load(&last_open_rc));
    ps_capture_close(s);
    return error;
}

int ps_capture_check_ra(ps_ra_functions *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&open_lock);
    load_fn load = NULL;
    const char *kernels[] = {"libkernel_web.sprx", "libkernel_sys.sprx", "libkernel.sprx"};
    for (size_t i = 0; i < sizeof kernels / sizeof kernels[0] && !load; i++) {
        uint32_t h = 0;
        if (!kernel_dynlib_handle(-1, kernels[i], &h) && h)
            load = (load_fn)kernel_dynlib_dlsym(-1, h, "sceKernelLoadStartModule");
    }
    int rc = -1;
    if (load && module(load, "libSceIpmi.sprx")) {
        const uint32_t ra = module(load, "libSceResourceArbitrator.sprx");
        if (ra) {
            ps_diag_trace("selfcheck ResourceArbitrator lookup\n");
            rc = ps_ra_resolve(ra, out);
        }
    }
    pthread_mutex_unlock(&open_lock);
    return rc;
}

int ps_capture_slot_open(int slot, ps_capture **out)
{
    if (!out) return PS_CAPTURE_ERROR;
    *out = NULL;
    if (!valid_slot(slot)) return PS_CAPTURE_ERROR;
    pthread_mutex_lock(&open_lock);
    int rc = open_slot(slot, out);
    if (rc && atomic_exchange(&retry_without_slices[slot], 0)) {
        // Without the fields the stream works as before, only with more slices. They stay off only if they were at fault.
        atomic_store(&slices_refused, 1);
        rc = open_slot(slot, out);
        if (rc) atomic_store(&slices_refused, 0);
        SLOG(slot, "H.264 slice fields: %s\n", rc ? "the open failed without them too, kept" : "refused, left out from now on");
    }
    pthread_mutex_unlock(&open_lock);
    return rc;
}

int ps_capture_open(ps_capture **out) { return ps_capture_slot_open(0, out); }

// host_diag.log gets a line for each attempt while a switch counts, and the app's parser reads them
// (parse_host_log in app/src/psapp/diag.cpp), so its field names and this have to agree.
static void names(char *out, size_t size, const uint8_t flags[PS_EXP_SWITCH_COUNT])
{
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < PS_EXP_SWITCH_COUNT; i++)
        if (flags[i]) used += (size_t)snprintf(out + used, size - used, "%s%s", used ? "," : "", ps_exp_switch_at(i)->name);
    if (!used) snprintf(out, size, "none");
}

static void describe_attempt(char *out, size_t size, const ps_experiment *e, uint32_t codec, uint32_t ten_bit, uint32_t resolution,
                             uint32_t timing, uint32_t average)
{
    static const char *const variants[] = {"standard", "minimal", "full"};
    // By ps_capture_set_video_mode's resolution, which it keeps within 1..6.
    static const char *const modes[] = {"", "640x360", "960x540", "1280x720", "1920x1080", "2560x1440", "3840x2160"};
    char on[64], trial[64];
    names(on, sizeof on, e->on);
    const int unproven = ps_exp_unproven_codec(e, codec, ten_bit);
    uint8_t proving[PS_EXP_SWITCH_COUNT] = {0};
    proving[PS_EXP_HEVC] = unproven && !ten_bit;
    proving[PS_EXP_HDR] = unproven && ten_bit;
    const int mode = ps_exp_mode_switch(resolution);
    if (mode >= 0) proving[mode] = (uint8_t)ps_exp_unproven_mode(e, resolution);
    proving[PS_EXP_BITRATE] = (uint8_t)ps_exp_unproven_rate(e, average);
    names(trial, sizeof trial, proving);
    snprintf(out, size, "switches=%s firmware=%#x trial=%s codec=%s bits=%d mode=%s fps=%d kbit=%u variant=%s", on, kernel_get_fw_version(), trial,
             codec == 1 ? "hevc" : "h264", ten_bit ? 10 : 8, modes[resolution], timing ? 60 : 30, average / 1000,
             variants[ps_exp_variant_for(e, codec, ten_bit)]);
}

// A file names the attempt under way: a step that takes the host down leaves no outcome, and without this the next host
// would take the same way. The next start reads it and keeps that function off for its run.
static char marker_path[256];

static void marker_write(const char *fields)
{
    if (!marker_path[0]) return;
    const int fd = open(marker_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    if (write(fd, fields, strlen(fields)) < 0) LOG("experimental attempt not noted\n");
    fsync(fd);
    close(fd);
}

static void marker_clear(void)
{
    if (marker_path[0]) unlink(marker_path);
}

static void log_disabled(const ps_experiment *before, const ps_experiment *after)
{
    for (int i = 0; i < PS_EXP_SWITCH_COUNT; i++)
        if (after->failed[i] && !before->failed[i]) ps_diag_log("ProsperoSunshine: experimental disabled feature=%s\n", ps_exp_switch_at(i)->name);
}

void ps_capture_set_experimental(const int switches[PS_EXP_SWITCH_COUNT], const char *marker)
{
    const uint32_t firmware = kernel_get_fw_version();
    ps_experiment now;
    ps_exp_init(&now, firmware, switches);
    uint8_t asked[PS_EXP_SWITCH_COUNT];
    int any = 0;
    for (int i = 0; i < PS_EXP_SWITCH_COUNT; i++) any |= asked[i] = switches[i] != 0;
    if (any) {
        char set[64], on[64];
        names(set, sizeof set, asked);
        names(on, sizeof on, now.on);
        ps_diag_log("ProsperoSunshine: experimental switches=%s set=%s firmware=%#x\n", on, set, firmware);
    }
    snprintf(marker_path, sizeof marker_path, "%s", marker ? marker : "");
    char left[256] = "";
    const int fd = marker_path[0] ? open(marker_path, O_RDONLY) : -1;
    if (fd >= 0) {
        const ssize_t got = read(fd, left, sizeof left - 1);
        left[got > 0 ? got : 0] = 0;
        close(fd);
    }
    const ps_experiment before = now;
    if (left[0]) {
        ps_diag_log("ProsperoSunshine: experimental result=failed %s error=0 rc=0 step=host went down\n", left);
        const char *trial = strstr(left, " trial=");
        if (trial) {
            const char *const end = strchr(trial + 1, ' ');
            const size_t length = end ? (size_t)(end - trial) : strlen(trial);
            char words[80];
            snprintf(words, sizeof words, "%.*s", (int)length, trial);
            for (int i = 0; i < PS_EXP_SWITCH_COUNT; i++) {
                // The HDR switch alone also offers HEVC.
                const int counts = now.on[i] || (i == PS_EXP_HEVC && now.on[PS_EXP_HDR]);
                if (counts && strstr(words, ps_exp_switch_at(i)->name)) now.failed[i] = 1;
            }
        }
    }
    marker_clear();
    log_disabled(&before, &now);
    pthread_mutex_lock(&experiment_lock);
    experiment = now;
    pthread_mutex_unlock(&experiment_lock);
}

// One attempt at a time, for the marker file. Caller holds attempt_lock.
static int open_or_fall_back(int slot, ps_capture **out)
{
    atomic_store(&size_refused[slot], 0);
    atomic_store(&output_fell_back[slot], 0);
    // One budget for all attempts of a new stream's open: a fallback after a long wait gets what is left of it.
    atomic_store(&first_open_until[slot], atomic_load(&reopening[slot]) ? 0 : PS_CAPTURE_NOW_MS() + FIRST_OPEN_BUDGET_MS);
    // The size a fallback to 1080p left because the output refused it, 0 for none or another cause.
    uint32_t output_refused = 0;
    int start_retries = 0;
    for (;;) {
        const uint32_t codec = atomic_load(&video_codec[slot]), ten_bit = atomic_load(&video_ten_bit[slot]);
        const uint32_t resolution = atomic_load(&video_resolution[slot]), timing = atomic_load(&video_timing[slot]);
        const uint32_t average = atomic_load(&opening_average[slot]);
        const ps_experiment before = experiment_now();
        const int logged = ps_exp_any(&before);
        const int unproven = ps_exp_unproven_codec(&before, codec, ten_bit) || ps_exp_unproven_mode(&before, resolution) ||
                             ps_exp_unproven_rate(&before, average);
        char fields[192] = "";
        if (logged) {
            describe_attempt(fields, sizeof fields, &before, codec, ten_bit, resolution, timing, average);
            ps_diag_log("ProsperoSunshine: experimental attempt %s\n", fields);
            if (unproven) marker_write(fields);
        }
        atomic_store(&check_first_frame[slot], unproven);
        const int rc = ps_capture_slot_open(slot, out);
        atomic_store(&check_first_frame[slot], 0);
        if (logged) {
            if (rc)
                ps_diag_log("ProsperoSunshine: experimental result=failed %s error=%d rc=%#x step=%s\n", fields, rc,
                            (unsigned)atomic_load(&failure_rc[slot]), atomic_load(&failure_step[slot]));
            else
                ps_diag_log("ProsperoSunshine: experimental result=ok %s error=0 rc=0 step=none\n", fields);
            if (unproven) marker_clear();
        }
        if (rc && atomic_load(&stuck)) {
            // No other mode, variant or rate gets past it, and it says nothing about the switches (issue 56).
            SLOG(slot, "stuck: OpenVideo returned -1, only a console restart frees the capture (issue 56)\n");
            return rc;
        }
        // A new stream whose Start the service refused because it didn't list our resource as active: a title coming up
        // had it for a moment. Seen on 13.00 with a stream whose /launch started a game: OpenVideo was refused once and
        // taken 40 ms later at an unchanged mode, Start was refused 8 ms after that, and the stream ended at its start,
        // one launch of six. It says nothing about a switch, a variant or the rate, so it counts against none, and a new
        // stream has no loop that tries again, as a reopen has (video_ps5.cpp): the same open is tried again here, a few
        // times and inside the budget the client's wait for the first video packet leaves.
        {
            const char *const at = atomic_load(&failure_step[slot]);
            const uint64_t until = atomic_load(&first_open_until[slot]), now = PS_CAPTURE_NOW_MS();
            if (rc == PS_CAPTURE_ERROR && !atomic_load(&reopening[slot]) && at && strcmp(at, "Start") == 0 &&
                atomic_load(&failure_rc[slot]) == RESOURCE_NOT_ACTIVE && start_retries < FIRST_OPEN_START_RETRIES &&
                now + FIRST_OPEN_START_MARGIN_MS < until) {
                start_retries++;
                SLOG(slot, "Start refused, resource not active: a new stream's open is tried again (%d of %d)\n", start_retries,
                     FIRST_OPEN_START_RETRIES);
                usleep(FIRST_OPEN_START_RETRY_MS * 1000);
                continue;
            }
        }
        // A reopen of a running stream that OpenVideo refused while the output had no mode or changed it, or refused with
        // RESOURCE_NOT_ACTIVE at a settled output in the first REOPEN_GRACE_MS after the loss: a title starting or closing,
        // which says nothing about a switch or the rate. Counted against them, it lowered a running 4K stream from 63 to
        // 50 Mbit/s for the rest of the stream (issue 62), and with a switch still on trial it could step the variant or
        // turn the switch off. A new stream still counts it, as before: there the lower rate or the next variant is one more
        // open at the stream's size, which a title started together with the stream may need for its mode; without it the
        // stream would fall back to 1080p or, at 1080p, fail to start.
        const char *const failed_step = atomic_load(&failure_step[slot]);
        const int refused_at_open = rc == PS_CAPTURE_ERROR && failed_step && strcmp(failed_step, "OpenVideo") == 0 &&
                                    atomic_load(&failure_rc[slot]) == RESOURCE_NOT_ACTIVE;
        const int reopen = atomic_load(&reopening[slot]);
        const uint64_t since_loss = reopen ? PS_CAPTURE_NOW_MS() - atomic_load(&reopen_since[slot]) : 0;
        // A refusal at a mode that can't hold the size (a game set the output to 120 Hz) is the output's, for sure: it
        // gets no grace and counts against nothing, in a new stream as well.
        const uint32_t output = atomic_load(&open_output[slot]);
        const int output_too_small = refused_at_open && !ps_output_holds(output, resolution);
        if (output_too_small)
            SLOG(slot, "video out mode %#x can't hold resolution %u%s\n", output, resolution,
                 ps_output_at_120hz(output) ? " (120 Hz)" : "");
        const int refused_in_grace = refused_at_open && reopen && since_loss < REOPEN_GRACE_MS && !output_too_small;
        // The arbitrator answered RUNNING with no, before the mode was read: at 120 Hz it refuses 1440p's and 4K's resource
        // there (13.00, "4K NG(4K120)" in its log). A timeout or a revoked grant is not that.
        const int resource_refused = rc == PS_CAPTURE_ERROR && failed_step && strcmp(failed_step, "RUNNING") == 0 &&
                                     atomic_load(&refused[slot]) && !atomic_load(&revoked[slot]);
        const int settling = (rc && reopen && atomic_load(&unsettled[slot])) || refused_in_grace;
        // Streams that follow the output's size go on at 1080p where the others end: at a settled output after the grace,
        // or at once at a mode that can't hold the size (120 Hz). While the output has no mode, or within the grace, the
        // next reopen may still get their size, as for the others. Their refusal at OpenVideo is the output's: it lowers
        // no rate and steps no variant before the 1080p.
        const int follows = rc && reopen && ps_reopen_may_follow(atomic_load(&follow_size[slot]), resolution) &&
                            !atomic_load(&unsettled[slot]) && !refused_in_grace;
        pthread_mutex_lock(&experiment_lock);
        enum ps_exp_next next = PS_EXP_GIVE_UP;
        if (rc) {
            const int attributable =
                rc == PS_CAPTURE_ERROR && atomic_load(&reached_encoder[slot]) && !settling && !output_too_small &&
                !(follows && refused_at_open);
            next = ps_exp_failed(&experiment, codec, ten_bit, resolution, average, attributable,
                                 atomic_load(&refused[slot]) && ps_exp_mode_may_fall_back(resolution));
            if (next == PS_EXP_FALL_BACK && refused_at_open) ps_exp_output_refused(&experiment, resolution);
        } else {
            ps_exp_succeeded(&experiment, codec, ten_bit, resolution, average);
        }
        const ps_experiment after = experiment;
        pthread_mutex_unlock(&experiment_lock);
        log_disabled(&before, &after);
        if (!rc) {
            // Only an output that may take the size later: one that holds it, or runs at 120 Hz, which a title sets for as
            // long as it is in front. One that never takes it (a 1080p TV, 0x10) doesn't count.
            const uint32_t now_output = atomic_load(&open_output[slot]);
            atomic_store(&output_fell_back[slot],
                         output_refused && (ps_output_at_120hz(now_output) || ps_output_holds(now_output, output_refused)));
            return 0;
        }
        if (next == PS_EXP_NEXT_VARIANT) continue;
        if (next == PS_EXP_LOWER_RATE) {
            // The peak keeps its share of the average. The client needs no word of this: it gets fewer bits, nothing else.
            const uint64_t peak = atomic_load(&opening_peak[slot]);
            atomic_store(&opening_peak[slot], (uint32_t)(peak * PS_EXP_SAFE_AVERAGE / average));
            atomic_store(&opening_average[slot], PS_EXP_SAFE_AVERAGE);
            continue;
        }
        // A running stream keeps its size: the client set up its decoder for it, and Moonlight for Windows doesn't set it
        // up anew when the size changes, so the picture breaks (issue 39). A title starting or closing leaves the output
        // without a mode for up to about 2 s (10.20), longer than the opens above wait, so a refusal then says nothing:
        // the reopen fails and its loop tries the same mode again. Right after a title switch a settled output may refuse
        // the mode for a moment too: on 12.40 (issue 62) OpenVideo refused 4K at an unchanged 0x13c for the 200 ms of its
        // repeats and the stream ended, seconds after two 4K reopens had worked, and in an older run the same refusal of
        // 1440p cleared on the last repeat. So in the first REOPEN_GRACE_MS after the loss that is tried again as well; that
        // it clears within them is inferred from that report, not measured. A settled output that still refuses the mode
        // after them ends the stream, and the client's next one starts at what the output takes. So does one whose mode
        // can't hold the size, at once: on 13.00 a game set the output to 120 Hz (0x140), and 4K was refused for as long as
        // it stayed in front, in that stream's reopens and at the next stream's start.
        if (next == PS_EXP_FALL_BACK && reopen && !follows) {
            if (atomic_load(&unsettled[slot])) {
                SLOG(slot, "output not settled: resolution %u kept for the next reopen\n", resolution);
            } else if (refused_in_grace) {
                if (!atomic_exchange(&grace_logged[slot], 1))
                    SLOG(slot, "resolution %u refused at a settled output %u ms after the loss: kept for the reopens within %u ms\n",
                         resolution, (unsigned)since_loss, REOPEN_GRACE_MS);
            } else {
                SLOG(slot, "output refuses resolution %u now; a running stream keeps its size\n", resolution);
                atomic_store(&size_refused[slot], 1);
            }
            return rc;
        }
        if (next == PS_EXP_FALL_BACK && follows) {
            // The device of the stream reading this channel chose to follow the output's size (off by default): it goes on
            // at 1080p, as a new stream would, and gets its size back at a later reopen whose output takes it (video_ps5.cpp,
            // which also ends the joined streams that don't follow). Such a refusal counts against no switch: the
            // 1440p/4K one stays as it was.
            SLOG(slot, "output refuses resolution %u now; the streams follow the output's size: 1080p\n", resolution);
            pthread_mutex_lock(&experiment_lock);
            ps_exp_output_refused(&experiment, resolution);
            pthread_mutex_unlock(&experiment_lock);
        }
        if (next == PS_EXP_FALL_BACK && ps_capture_slot_fall_back_mode(slot)) {
            // Whether the output refused the size, not a switch or the encoder: for video_ps5.cpp, which may take a new
            // stream back up to it once the output does (ps_capture_slot_fell_back_for_output).
            output_refused = (resource_refused || output_too_small) && ps_reopen_may_follow(1, resolution) ? resolution : 0;
            // A rate chosen for a larger picture, scaled to 1080p's; the reopens of this stream keep it.
            const uint32_t scaled = ps_exp_fall_back_rate(average, resolution);
            if (scaled != average && average) {
                const uint64_t peak = atomic_load(&opening_peak[slot]);
                atomic_store(&opening_peak[slot], (uint32_t)(peak * scaled / average));
                atomic_store(&opening_average[slot], scaled);
                SLOG(slot, "fallback to 1080p at %u kbit/s, %u asked for the larger mode\n", scaled / 1000, average / 1000);
            }
            continue;
        }
        // Audio may open next, for the stream that is about to end: not with what just failed.
        if (after.failed[PS_EXP_HEVC] != before.failed[PS_EXP_HEVC] || after.failed[PS_EXP_HDR] != before.failed[PS_EXP_HDR]) {
            atomic_store(&video_ten_bit[slot], 0);
            if (!ps_capture_hevc_allowed()) atomic_store(&video_codec[slot], 0);
        }
        return rc;
    }
}

static pthread_mutex_t attempt_lock = PTHREAD_MUTEX_INITIALIZER;

int ps_capture_slot_open_or_fall_back(int slot, ps_capture **out)
{
    if (!out) return PS_CAPTURE_ERROR;
    *out = NULL;
    if (!valid_slot(slot)) return PS_CAPTURE_ERROR;
    pthread_mutex_lock(&attempt_lock);
    const int rc = open_or_fall_back(slot, out);
    atomic_store(&first_open_until[slot], 0);
    pthread_mutex_unlock(&attempt_lock);
    return rc;
}

int ps_capture_open_or_fall_back(ps_capture **out) { return ps_capture_slot_open_or_fall_back(0, out); }

void ps_capture_slot_set_reopening(int slot, int on)
{
    if (!valid_slot(slot)) return;
    if (on) {
        // Before the flag: an open that sees it reopening counts the grace from this loss, not from the one before.
        atomic_store(&reopen_since[slot], PS_CAPTURE_NOW_MS());
        atomic_store(&grace_logged[slot], 0);
    }
    atomic_store(&reopening[slot], on != 0);
}

void ps_capture_set_reopening(int on) { ps_capture_slot_set_reopening(0, on); }

int ps_capture_slot_size_refused(int slot) { return valid_slot(slot) && atomic_load(&size_refused[slot]); }

void ps_capture_slot_set_follow_size(int slot, int on)
{
    if (valid_slot(slot)) atomic_store(&follow_size[slot], on != 0);
}

int ps_capture_slot_fell_back_for_output(int slot) { return valid_slot(slot) && atomic_load(&output_fell_back[slot]); }

uint32_t ps_capture_slot_open_output(int slot) { return valid_slot(slot) ? atomic_load(&open_output[slot]) : 0; }
int ps_capture_slot_opening_frame_read(int slot) { return valid_slot(slot) && atomic_load(&opening_frame_read[slot]); }

int ps_capture_size_refused(void) { return ps_capture_slot_size_refused(0); }

int ps_capture_stuck(void) { return atomic_load(&stuck); }

int ps_capture_change_scan_in(ps_capture *s, uint32_t resolution)
{
    if (!s || !s->started) return PS_CAPTURE_ERROR;
    uint32_t h = 0;
    if (kernel_dynlib_handle(-1, "libSceAvcap2.sprx", &h) || !h) return PS_CAPTURE_ERROR;
    int (*change)(intptr_t, uint32_t) = (void *)kernel_dynlib_dlsym(-1, h, "sceAvcap2ChangeScanInResolution");
    return change ? change(s->handle, resolution) : PS_CAPTURE_ERROR;
}

int ps_capture_headers(ps_capture *s, void *destination, size_t capacity)
{
    if (!s || !destination || !s->started) return PS_CAPTURE_ERROR;
    if (!atomic_load(&granted[s->slot]) || atomic_load(&revoked[s->slot])) return PS_CAPTURE_REVOKED;
    uint8_t nal[0x1a8] = {0};
    u64(nal, 0, sizeof nal);
    int rc = s->headers(s->handle, nal);
    if (rc) { atomic_store(&failure_rc[s->slot], rc); SLOG(s->slot, "headers rc=%#x\n", rc); return PS_CAPTURE_ERROR; }
    size_t used = 0;
    // The console lists HEVC's as SPS, PPS, VPS; decoders and moonlight-common-c want the VPS first.
    static const size_t order[][3] = {{0x10, 0x98, 0x120}, {0x120, 0x10, 0x98}};
    for (size_t i = 0; i < 3; i++) {
        const size_t off = order[s->mode[2] == 1][i];
        uint64_t n;
        memcpy(&n, nal + off, sizeof n);
        if (n > 0x80 || (n && (capacity < used || capacity - used < n + 4))) return PS_CAPTURE_ERROR;
        if (!n) continue;
        memcpy((uint8_t *)destination + used, "\0\0\0\1", 4);
        memcpy((uint8_t *)destination + used + 4, nal + off + 8, (size_t)n);
        used += (size_t)n + 4;
    }
    return (int)used;
}

int ps_capture_read(ps_capture *s, void *destination, size_t capacity, uint8_t descriptor[0x70])
{
    if (!s || !destination || !capacity || !descriptor || !s->started) return PS_CAPTURE_ERROR;
    if (!atomic_load(&granted[s->slot]) || atomic_load(&revoked[s->slot])) return PS_CAPTURE_REVOKED;
    memset(descriptor, 0, 0x70);
    u64(descriptor, 0, 0x70);
    int rc = s->read(s->handle, destination, capacity, descriptor, 1);
    if (rc == AGAIN || rc == 0) return 0;
    if (rc < 0 || (size_t)rc > capacity) { atomic_store(&failure_rc[s->slot], rc); SLOG(s->slot, "ReadVideo rc=%#x\n", rc); return PS_CAPTURE_ERROR; }
    phase_feed(s, descriptor, 0x48);  // ReadVideo's capture stamp, as video_ps5.cpp's capture_time reads it
    return rc;
}

int ps_capture_read2(ps_capture *s, void *destination, size_t capacity, uint8_t descriptor[0x88])
{
    if (!s || !destination || !capacity || !descriptor || !s->started) return PS_CAPTURE_ERROR;
    if (!s->read2) {
        // A firmware without it opens HEVC all the same, and nothing else in the log would say why no frame comes
        // (issue 57). Once per open; the failure stays where it was, at the first frame, so an HEVC trial still counts it.
        if (!atomic_exchange(&s->read2_missing_logged, 1))
            SLOG(s->slot, "no sceAvcap2ReadVideo2 on firmware %#x: HEVC frames can't be read here\n", kernel_get_fw_version());
        return PS_CAPTURE_ERROR;
    }
    if (!atomic_load(&granted[s->slot]) || atomic_load(&revoked[s->slot])) return PS_CAPTURE_REVOKED;
    memset(descriptor, 0, 0x88);
    u64(descriptor, 0, 0x88);
    int rc = s->read2(s->handle, destination, capacity, descriptor, 1);
    if (rc == AGAIN || rc == 0) return 0;
    if (rc < 0 || (size_t)rc > capacity) {
        atomic_store(&failure_rc[s->slot], rc);
        SLOG(s->slot, "ReadVideo2 rc=%#x\n", rc);
        count_quick_loss(s, rc);
        return rc < 0 ? rc : PS_CAPTURE_ERROR;
    }
    if (s->frames < QUICK_LOSS_FRAMES && ++s->frames == QUICK_LOSS_FRAMES) atomic_store(&quick_losses[s->slot], 0);
    phase_feed(s, descriptor, 0x58);  // ReadVideo2's capture stamp
    return rc;
}

int ps_capture_request_keyframe(ps_capture *s)
{
    if (!s || !s->started || !s->request_keyframe) return PS_CAPTURE_ERROR;
    int rc = s->request_keyframe(s->handle);
    if (rc < 0) { SLOG(s->slot, "RequestKeyFrame rc=%#x\n", rc); return PS_CAPTURE_ERROR; }
    return 0;
}

int ps_capture_invalidate_frame(ps_capture *s, uint32_t frame)
{
    if (!s || !s->started || !s->set_invalid_frame) return PS_CAPTURE_ERROR;
    int rc = s->set_invalid_frame(s->handle, frame);
    if (rc < 0) SLOG(s->slot, "SetInvalidFrame(%u) rc=%#x\n", frame, rc);
    return rc;
}

int ps_capture_set_bitrate(ps_capture *s, uint32_t average, uint32_t peak)
{
    if (!s || !s->started || !s->set_bitrate) return PS_CAPTURE_ERROR;
    uint8_t request[0x10] = {0};
    u64(request, 0, sizeof request);
    u32(request, 8, average);
    u32(request, 0xc, peak);
    ps_diag_trace("capture%s SetVideoBitrate average=%u peak=%u\n", s->slot ? "2" : "", average, peak);
    int rc = s->set_bitrate(s->handle, request);
    if (rc < 0) { SLOG(s->slot, "SetVideoBitrate rc=%#x\n", rc); return PS_CAPTURE_ERROR; }
    return 0;
}

int ps_capture_audio_open(ps_capture *s, uint32_t encoder, uint32_t bitrate, uint32_t frame_index)
{
    // cfg+0x1C is the ResourceArbitrator id the server checks against the active list, like
    // OpenVideo's cfg+0x28 (docs/re/avcap2-exports.md, R2-Nachtrag).
    return ps_capture_audio_open_ex(s, encoder, bitrate, frame_index, 2, s ? (uint32_t)s->resource : 0, 0);
}

int ps_capture_audio_open_ex(ps_capture *s, uint32_t encoder, uint32_t bitrate, uint32_t frame_index,
                             uint32_t purpose, uint32_t field_1c, uint8_t flag)
{
    if (!s || !s->started || s->audio_opened || !s->open_audio) return PS_CAPTURE_ERROR;
    uint8_t config[0x38] = {0};
    u64(config, 0, sizeof config);
    u64(config, 8, 0x18);
    u32(config, 0x10, 0);
    u32(config, 0x14, purpose);  // 2 Remoteplay: the full game-audio mix
    u32(config, 0x18, encoder);
    u32(config, 0x1c, field_1c);
    u64(config, 0x20, encoder == 2 ? 0x18 : 0x10);
    u32(config, 0x28, bitrate);
    u32(config, 0x30, frame_index);
    ps_diag_trace("capture%s OpenAudio encoder=%u\n", s->slot ? "2" : "", encoder);
    int rc = s->open_audio(&s->audio, config, flag);
    SLOG(s->slot, "OpenAudio encoder=%u purpose=%u 1c=%#x flag=%u rc=%#x\n", encoder, purpose, field_1c, flag, rc);
    if (rc) return rc < 0 ? rc : PS_CAPTURE_ERROR;
    s->audio_opened = 1;
    ps_diag_trace("capture%s audio Start\n", s->slot ? "2" : "");
    rc = s->start(s->audio);
    SLOG(s->slot, "audio Start rc=%#x\n", rc);
    if (rc) { ps_capture_audio_close(s); return PS_CAPTURE_ERROR; }
    s->audio_started = 1;
    return 0;
}

int ps_capture_audio_read(ps_capture *s, void *destination, size_t capacity, uint8_t header[0x10])
{
    if (!s || !s->audio_started || !s->read_audio || !destination || !header) return PS_CAPTURE_ERROR;
    if (!atomic_load(&granted[s->slot]) || atomic_load(&revoked[s->slot])) return PS_CAPTURE_REVOKED;
    memset(header, 0, 0x10);
    u64(header, 0, 0x10);
    int rc = s->read_audio(s->audio, destination, capacity, header, 1);
    if (rc == AGAIN || rc == 0) return 0;
    if (rc < 0 || (size_t)rc > capacity) { SLOG(s->slot, "ReadAudio rc=%#x\n", rc); return PS_CAPTURE_ERROR; }
    return rc;
}

int ps_capture_haptic_open(ps_capture *s, const uint32_t words[4], uint8_t flag)
{
    if (!s || !s->started || s->haptic_opened || !s->open_haptic || !s->read_haptic) return PS_CAPTURE_ERROR;
    uint8_t config[0x18] = {0};
    u64(config, 0, sizeof config);
    for (int i = 0; i < 4; i++)
        u32(config, 8 + 4 * (size_t)i, words[i] == PS_CAPTURE_HAPTIC_RESOURCE ? (uint32_t)s->resource : words[i]);
    int rc = s->open_haptic(&s->haptic, config, flag);
    SLOG(s->slot, "OpenHaptic %#x %#x %#x %#x flag=%u rc=%#x\n", words[0], words[1], words[2], words[3], flag, rc);
    if (rc) return rc < 0 ? rc : PS_CAPTURE_ERROR;
    s->haptic_opened = 1;
    rc = s->start(s->haptic);
    SLOG(s->slot, "haptic Start rc=%#x\n", rc);
    if (rc) {
        ps_capture_haptic_close(s);
        return rc < 0 ? rc : PS_CAPTURE_ERROR;
    }
    s->haptic_started = 1;
    return 0;
}

int ps_capture_haptic_read(ps_capture *s, void *destination, size_t capacity, uint8_t header[0x18])
{
    // Unlike ReadAudio it has no size: the packet goes 8 bytes into a buffer of 0x808 (docs/re/haptics.md).
    if (!s || !s->haptic_started || !destination || !header || capacity < 0x808) return PS_CAPTURE_ERROR;
    if (!atomic_load(&granted[s->slot]) || atomic_load(&revoked[s->slot])) return PS_CAPTURE_REVOKED;
    memset(header, 0, 0x18);
    u64(header, 0, 0x18);
    int rc = s->read_haptic(s->haptic, destination, header, 1);
    if (rc == AGAIN || rc == 0) return 0;
    if (rc < 0 || rc > 0x800) { SLOG(s->slot, "ReadHaptic rc=%#x\n", rc); return PS_CAPTURE_ERROR; }
    memmove(destination, (uint8_t *)destination + 8, (size_t)rc);
    return rc;
}

void ps_capture_haptic_abandon(ps_capture *s)
{
    if (!s) return;
    s->haptic_started = s->haptic_opened = 0;
    s->haptic = 0;
}

int ps_capture_haptic_close(ps_capture *s)
{
    if (!s) return 0;
    int failed = 0, rc;
    if (s->haptic_started) {
        rc = s->stop(s->haptic);
        SLOG(s->slot, "haptic Stop rc=%#x\n", rc);
        failed |= rc < 0;
    }
    if (s->haptic_opened) {
        rc = s->close(s->haptic);
        SLOG(s->slot, "haptic Close rc=%#x\n", rc);
        failed |= rc < 0;
    }
    s->haptic_started = s->haptic_opened = 0;
    s->haptic = 0;
    return failed ? PS_CAPTURE_ERROR : 0;
}

int ps_capture_audio_close(ps_capture *s)
{
    if (!s) return 0;
    int failed = 0, rc;
    if (s->audio_started || s->audio_opened) ps_diag_trace("capture%s audio Stop and Close\n", s->slot ? "2" : "");
    if (s->audio_started) {
        rc = s->stop(s->audio);
        SLOG(s->slot, "audio Stop rc=%#x\n", rc);
        failed |= rc < 0;
    }
    if (s->audio_opened) {
        rc = s->close(s->audio);
        SLOG(s->slot, "audio Close rc=%#x\n", rc);
        failed |= rc < 0;
    }
    s->audio_started = s->audio_opened = 0;
    s->audio = 0;
    return failed ? PS_CAPTURE_ERROR : 0;
}
