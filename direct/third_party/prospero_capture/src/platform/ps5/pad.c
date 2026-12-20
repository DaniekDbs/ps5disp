// SPDX-License-Identifier: GPL-3.0-only
// Derived from ps5-mcp/payload/RemoteEye/Program.cs. libScePad's virtual-pad calls each reduce to one
// ioctl on /dev/hid; scePadInit itself hangs inside a payload, so the requests are built directly:
//   add     0xC018482A  { u32 op = 3; u64 desc*; u64 int* handleOut }
//           desc (0xA8 bytes): u8 class @0, u32 userId @0x1C, u8 subtype @0x20
//   insert  0x8018482C  { u32 handle; u64 state*; u8 0 }
//           state (0xA8 bytes): u32 buttons @0xC, u8 lx ly rx ry @0x10, u8 l2 r2 @0x14, u8 1 @0x17, touch from @0x1C,
//           motion from @0x78 (docs/re/pad-input.md)
//   delete  0x80104850  { u8 op = 5; u32 handle @8 }
//   output  0x80684830  { u32 handle; u64 pointers to 12 out-fields } (libScePad 0xdd70, Remote Play's only reader)
#include "pad.h"
#include "legacy4_record.h"
#include <ps5/kernel.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define BLOCK 0xA8
#define IOCTL_ADD 0xC018482AUL
#define IOCTL_INSERT 0x8018482CUL
#define IOCTL_DELETE 0x80104850UL
#define IOCTL_OUTPUT 0x80684830UL
// Public device type 1 (standard controller) maps to class 3, subtype 1.
#define TYPE_CLASS 3
#define TYPE_SUBTYPE 1
#define TOUCH_COUNT 0x1C
#define TOUCH_POINTS 0x20
#define TOUCH_POINT_SIZE 8
#define ORIENTATION 0x78
#define ANGULAR_VELOCITY 0x88
#define ACCELERATION 0x94

struct ps_pad {
    int fd;
    int handle;
    // Each insert replaces the whole state, so what arrives separately has to be kept for the next one.
    uint8_t block[BLOCK];
};

// No fingers, and at rest as Remote Play sets it (SceRemotePlay 0x40790): level, not turning, gravity along y.
static void rest(ps_pad *pad)
{
    const float orientation[4] = {0, 0, 0, 1}, turning[3] = {0, 0, 0}, gravity[3] = {0, 1, 0};
    pad->block[TOUCH_COUNT] = 0;
    memcpy(pad->block + ORIENTATION, orientation, sizeof orientation);
    memcpy(pad->block + ANGULAR_VELOCITY, turning, sizeof turning);
    memcpy(pad->block + ACCELERATION, gravity, sizeof gravity);
}

uint32_t ps_pad_default_user(void)
{
    DIR *dir = opendir("/user/home");
    if (!dir) return 0;
    uint32_t user = 0;
    for (struct dirent *e; !user && (e = readdir(dir));) {
        if (e->d_name[0] == '.') continue;
        char *end = NULL;
        unsigned long value = strtoul(e->d_name, &end, 16);
        if (end && !*end && value) user = (uint32_t)value;
    }
    closedir(dir);
    return user;
}

int ps_pad_open(uint32_t user_id, ps_pad **out)
{
    if (!out) return -EINVAL;
    *out = NULL;
    // RemoteEye opens read-only; the ioctls do not need write access.
    int fd = open("/dev/hid", O_RDONLY);
    if (fd < 0) return -errno;
    uint8_t desc[BLOCK] = {0};
    desc[0] = TYPE_CLASS;
    memcpy(desc + 0x1C, &user_id, 4);
    desc[0x20] = TYPE_SUBTYPE;
    int handle = -1;
    struct { uint32_t op; uint32_t pad; uint64_t desc; uint64_t handle; } request = {
        3, 0, (uint64_t)(uintptr_t)desc, (uint64_t)(uintptr_t)&handle
    };
    if (ioctl(fd, IOCTL_ADD, &request) != 0 || handle < 0) {
        int error = errno ? -errno : -EIO;
        close(fd);
        return error;
    }
    ps_pad *pad = malloc(sizeof *pad);
    if (!pad) {
        struct { uint8_t op; uint8_t pad[7]; uint32_t handle; uint32_t pad2; } del = {5, {0}, (uint32_t)handle, 0};
        ps_device_removed((uint32_t)handle, ioctl(fd, IOCTL_DELETE, &del) == 0);
        close(fd);
        return -ENOMEM;
    }
    pad->fd = fd;
    pad->handle = handle;
    memset(pad->block, 0, sizeof pad->block);
    pad->block[0x17] = 1;
    rest(pad);
    *out = pad;
    return 0;
}

uint32_t ps_pad_device_id(const ps_pad *pad)
{
    return pad ? (uint32_t)pad->handle : 0;
}

// The insert request has two forms. 13.00 and 10.20 take 0x8018482C with a 0x18-byte request ({u32 handle; u64 state*;
// u8 0}). 4.03's libScePad (scePadVirtualDeviceInsertData at 0x9ad0, read from the console) calls 0x8010482C with a 0x10-byte
// request, {u32 handle; u64 state*}, and the block is laid out the same; the other number answers an error there. The
// form that works is found on the first insert and kept (issue 75, docs/firmware-4.md). Only 4.x tries the short form:
// on 13.00 and 10.20 a first insert that fails for another reason must not send a request those firmwares never take.
#define IOCTL_INSERT_SHORT 0x8010482CUL
static int insert_form; // 0: not known yet, 1: 0x18-byte request, 2: 0x10-byte request

static int insert_long(ps_pad *pad)
{
    struct { uint32_t handle; uint32_t pad; uint64_t state; uint8_t zero; uint8_t pad2[7]; } request = {
        (uint32_t)pad->handle, 0, (uint64_t)(uintptr_t)pad->block, 0, {0}
    };
    return ioctl(pad->fd, IOCTL_INSERT, &request) == 0 ? 0 : (errno ? -errno : -EIO);
}

static int insert_short(ps_pad *pad)
{
    struct { uint32_t handle; uint32_t pad; uint64_t state; } request = {
        (uint32_t)pad->handle, 0, (uint64_t)(uintptr_t)pad->block
    };
    return ioctl(pad->fd, IOCTL_INSERT_SHORT, &request) == 0 ? 0 : (errno ? -errno : -EIO);
}

static int insert(ps_pad *pad)
{
    const int form = __atomic_load_n(&insert_form, __ATOMIC_RELAXED);
    if (form == 1) return insert_long(pad);
    if (form == 2) return insert_short(pad);
    const int rc = insert_long(pad);
    if (rc == 0) {
        __atomic_store_n(&insert_form, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (!ps_legacy4_firmware(kernel_get_fw_version())) return rc;
    if (insert_short(pad) == 0) {
        __atomic_store_n(&insert_form, 2, __ATOMIC_RELAXED);
        return 0;
    }
    return rc;
}

int ps_pad_send(ps_pad *pad, const ps_pad_state *state)
{
    if (!pad || !state) return -EINVAL;
    memcpy(pad->block + 0xC, &state->buttons, 4);
    const uint8_t analog[6] = {state->lx, state->ly, state->rx, state->ry, state->l2, state->r2};
    memcpy(pad->block + 0x10, analog, sizeof analog);
    return insert(pad);
}

int ps_pad_set_touch(ps_pad *pad, uint8_t count, const ps_pad_touch points[2])
{
    if (!pad || count > 2 || (count && !points)) return -EINVAL;
    pad->block[TOUCH_COUNT] = count;
    memset(pad->block + TOUCH_POINTS, 0, 2 * TOUCH_POINT_SIZE);
    for (uint8_t i = 0; i < count; i++) {
        uint8_t *point = pad->block + TOUCH_POINTS + i * TOUCH_POINT_SIZE;
        point[0] = points[i].id;
        memcpy(point + 4, &points[i].x, 2);
        memcpy(point + 6, &points[i].y, 2);
    }
    return insert(pad);
}

int ps_pad_set_angular_velocity(ps_pad *pad, const float xyz[3])
{
    if (!pad || !xyz) return -EINVAL;
    memcpy(pad->block + ANGULAR_VELOCITY, xyz, 3 * sizeof(float));
    return insert(pad);
}

int ps_pad_set_acceleration(ps_pad *pad, const float xyz[3])
{
    if (!pad || !xyz) return -EINVAL;
    memcpy(pad->block + ACCELERATION, xyz, 3 * sizeof(float));
    return insert(pad);
}

void ps_pad_set_orientation(ps_pad *pad, const float xyzw[4])
{
    memcpy(pad->block + ORIENTATION, xyzw, 4 * sizeof(float));
}

int ps_pad_read_output(ps_pad *pad, ps_pad_output *output)
{
    if (!pad || !output) return -EINVAL;
    // The kernel writes each field through its own pointer, so the fields need not be contiguous.
    uint8_t flags[4] = {0}, motors[4] = {0}, color[4] = {0}, triggers[24] = {0};
    uint32_t flag_a = 0, flag_b = 0, values[6] = {0};
    struct { uint32_t handle; uint32_t pad; uint64_t fields[12]; } request = {
        (uint32_t)pad->handle, 0,
        {(uint64_t)(uintptr_t)&flag_a, (uint64_t)(uintptr_t)flags, (uint64_t)(uintptr_t)motors,
         (uint64_t)(uintptr_t)color, (uint64_t)(uintptr_t)triggers, (uint64_t)(uintptr_t)&values[0],
         (uint64_t)(uintptr_t)&values[1], (uint64_t)(uintptr_t)&values[2], (uint64_t)(uintptr_t)&values[3],
         (uint64_t)(uintptr_t)&values[4], (uint64_t)(uintptr_t)&values[5], (uint64_t)(uintptr_t)&flag_b}
    };
    if (ioctl(pad->fd, IOCTL_OUTPUT, &request) != 0) return errno ? -errno : -EIO;
    output->flag_a = flag_a;
    memcpy(output->flags, flags, sizeof output->flags);
    memcpy(output->motors, motors, sizeof output->motors);
    memcpy(output->color, color, sizeof output->color);
    memcpy(output->triggers, triggers, sizeof output->triggers);
    memcpy(output->values, values, sizeof output->values);
    output->flag_b = flag_b;
    return 0;
}

int ps_pad_neutral(ps_pad *pad)
{
    const ps_pad_state neutral = {0, 128, 128, 128, 128, 0, 0};
    if (pad) rest(pad);
    return ps_pad_send(pad, &neutral);
}

int ps_pad_rest(ps_pad *pad)
{
    if (!pad) return -EINVAL;
    rest(pad);
    return insert(pad);
}

// The devices removed lately (ps_removed_devices): each its handle in the low half and the monotonic time in ms in the
// high half, the latest 16; and those whose delete failed, kept for the process's life (the latest 16). Without a lock:
// any thread may remove a device, and the probes link no pthread.
#define REMOVED_KEPT 16
static _Atomic uint64_t removed[REMOVED_KEPT];
static _Atomic unsigned removed_next;
static _Atomic uint32_t undeleted[REMOVED_KEPT];
static _Atomic unsigned undeleted_next;

static uint32_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u);
}

void ps_device_removed(uint32_t handle, int deleted)
{
    if (!handle) return;
    if (!deleted) {
        const unsigned slot = atomic_fetch_add(&undeleted_next, 1u) % REMOVED_KEPT;
        atomic_store(&undeleted[slot], handle);
        return;
    }
    const unsigned slot = atomic_fetch_add(&removed_next, 1u) % REMOVED_KEPT;
    atomic_store(&removed[slot], ((uint64_t)now_ms() << 32) | handle);
}

int ps_removed_devices(uint32_t *ids, int max, uint32_t within_ms)
{
    if (!ids || max <= 0) return 0;
    const uint32_t now = now_ms();
    int count = 0;
    for (int i = 0; i < REMOVED_KEPT && count < max; i++) {
        const uint64_t entry = atomic_load(&removed[i]);
        if (!entry || now - (uint32_t)(entry >> 32) > within_ms) continue;
        ids[count++] = (uint32_t)entry;
    }
    for (int i = 0; i < REMOVED_KEPT && count < max; i++) {
        const uint32_t handle = atomic_load(&undeleted[i]);
        if (handle) ids[count++] = handle;
    }
    return count;
}

int ps_pad_remove(ps_pad *pad, int *neutral)
{
    if (neutral) *neutral = 0;
    if (!pad) return 0;
    const int sent = ps_pad_neutral(pad);
    if (neutral) *neutral = sent;
    struct { uint8_t op; uint8_t pad[7]; uint32_t handle; uint32_t pad2; } del = {5, {0}, (uint32_t)pad->handle, 0};
    if (ioctl(pad->fd, IOCTL_DELETE, &del) != 0) return errno ? -errno : -EIO;
    ps_device_removed((uint32_t)pad->handle, 1);
    close(pad->fd);
    free(pad);
    return 0;
}

int ps_pad_close(ps_pad *pad)
{
    if (!pad) return 0;
    int rc = ps_pad_neutral(pad);
    struct { uint8_t op; uint8_t pad[7]; uint32_t handle; uint32_t pad2; } del = {5, {0}, (uint32_t)pad->handle, 0};
    const int deleted = ioctl(pad->fd, IOCTL_DELETE, &del) == 0;
    if (!deleted && !rc) rc = errno ? -errno : -EIO;
    ps_device_removed((uint32_t)pad->handle, deleted);
    close(pad->fd);
    free(pad);
    return rc;
}
