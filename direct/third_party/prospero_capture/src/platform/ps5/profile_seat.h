// SPDX-License-Identifier: GPL-3.0-only
// Seats a virtual pad in a chosen console profile, without "Who's using this controller?". Measured on 10.20 (PS5 Pro,
// 2026-11-06): the user id in the pad's add descriptor (pad.c) is not what the system goes by; SceShellCore's login
// manager asks for every new controller unless exactly one profile is signed in and has none. What it calls once a
// profile is picked is sceMbusBindDeviceWithUserId(device, user), and a pad's handle from the add ioctl is that device
// id. Bound within a millisecond of the add, before the login manager looks at the new pad, the system logs
// "[onDeviceAdded] Assigned device userId:..." and shows no question. A profile that isn't signed in is signed in first
// with sceUserServiceLogin, which only SceShellCore's credentials may call: this process takes them for that one call.
#ifndef PROSPERO_PROFILE_SEAT_H
#define PROSPERO_PROFILE_SEAT_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Signing in or out didn't start: this process's own authid or capabilities couldn't be read, so nothing was borrowed.
#define PS_PROFILE_NO_CREDENTIALS (-2)

// Whether the profile is signed in now: 1, 0, or <0 when the system didn't say (then nothing may be signed in or out).
int ps_profile_signed_in(uint32_t user);
// The profiles signed in now, at most max of them: their number, or <0 when the system didn't say. One question to the
// system for all of them.
int ps_profiles_signed_in(uint32_t *signed_in, int max);
// Signs the profile in (0, or the system's error). It doesn't ask for the profile's passcode.
int ps_profile_sign_in(uint32_t user);
// Signs the profile out (0, or the system's error), with the same borrowed credentials as signing in.
int ps_profile_sign_out(uint32_t user);
// How many times this process's own authid or capabilities couldn't be put back after signing in or out.
int ps_profile_credential_restore_failures(void);
// The profile in front on the console (whoever the TV shows) in *user, 0 if none. 0, or <0 when the system didn't say.
int ps_profile_foreground(uint32_t *user);
// Sets libSceMbus up for ps_profile_bind if it isn't yet: 0 once it is, -1 while it isn't (a failed try is repeated at
// most once a second). To be called before a device to be bound is added, not left to its bind: loading the library takes
// about 5 ms the first time (10.20), and the login manager looks at a new device about 10 ms after the bus announces
// it. With the bind 5 ms late it had already found no owner and asked who uses the controller (10.20, 2026-12-02: the
// first pad after the host's start; the later ones, bound within a millisecond, were "Assigned" without a question).
int ps_profile_bind_ready(void);
// Gives the device with this bus id to the profile: a pad by ps_pad_device_id, a keyboard or mouse by its handle with a
// device type above it (input_kbm_ps5.cpp, seat_kbm_device). 0, or the system's error; -1 while libSceMbus is not up.
int ps_profile_bind(uint64_t device, uint32_t user);
// The same, and in *waits how many times it waited a millisecond because the bus didn't know the device yet
// (MBUS_NO_DEVICE): a firmware whose bus announces a new device later shows up in the log by it.
int ps_profile_bind_counted(uint64_t device, uint32_t user, int *waits);
// The profile the bus gives the device with this bus id to, 0 for none (sceMbusGetDeviceInfo_). 0, or <0 while libSceMbus
// is not up or the system's error.
int ps_profile_owner(uint64_t device, uint32_t *user);
// The console's controller table: every controller on the system bus (type 1) and the profile it is given to, read only.
// Found by a contributor's probe (src/probes/pad_profile_census/README.md): on 10.20 (PS5 Pro) and 13.00 it listed each
// DualSense, each of the host's pads (their ids are ps_pad_device_id) and the tools' RemoteEye pad, each with its profile,
// and dropped a controller that turned off or was removed while its profile stayed signed in.
#define PS_CONTROLLER_TABLE_SIZE 16
// The table is off: libSceMbus isn't up (yet), or its call isn't the one checked for (its code didn't match at setup, or
// couldn't be copied for the check 5 times; ps_controller_table_why says which).
#define PS_CONTROLLER_TABLE_DOWN (-1)
#define PS_CONTROLLER_TABLE_UNSUPPORTED (-2)
// Its code couldn't be copied for the check (mdbg_copyout failed): tried again at most once a second, 5 times in all.
#define PS_CONTROLLER_TABLE_RETRYING (-3)
typedef struct {
    uint64_t device;     // the bus id
    uint32_t type;       // 1 for the controllers asked for
    uint32_t owner;      // the profile the table gives it to; 0, 0xff or 0xffffffff for none
    uint32_t owner_now;  // the same, asked of the device right after (ps_profile_owner)
    int owner_rc;        // that question's result, 0 for an answer
} ps_bus_controller;
// A device of any type as the table lists it (the system's own have owner 0xff, 13.00).
typedef struct {
    uint64_t device;
    uint32_t type;
    uint32_t owner;
} ps_bus_device;
// 1: the table can be read. 0: it can't (unsupported: its code didn't match, or 5 copies of it failed), for the rest of
// the process.
// PS_CONTROLLER_TABLE_RETRYING: its code couldn't be copied yet (ps_controller_table_why). -1: libSceMbus isn't up yet
// (down), tried again as for ps_profile_bind_ready.
int ps_controller_table_ready(void);
// Why the table is unsupported or retrying, for the log: "mismatch", "no such call" or "copy rc=<n>, <k> of 5 tries";
// "" while it is ready or not checked yet.
void ps_controller_table_why(char *text, size_t size);
// Reads the table into entries (at most max): the number of controllers it gave, which may be more than max (only max are
// filled), or PS_CONTROLLER_TABLE_DOWN, PS_CONTROLLER_TABLE_UNSUPPORTED, PS_CONTROLLER_TABLE_RETRYING or the system's
// error (<0). Then every device on the bus, of any type, into all (at most all_max), their number (or the same errors) in
// *all_count. Never binds or changes anything. prospero::controller_table says whether the answer can be gone by. The
// caller holds no device between its add and its bind (a failed copy of the call's code is tried again here).
int ps_controller_table(ps_bus_controller *entries, int max, ps_bus_device *all, int all_max, int *all_count);
// The profile's name as the console shows it, "" if unknown.
void ps_profile_name(uint32_t user, char *name, size_t size);
// A notification on the console's screen, for everyone in the room and in the stream.
void ps_notify(const char *text);

// Takes a controller off the console by its bus id from the controller table (sceMbusDisconnectDevice), plainly, with
// this process's own credentials: a DualSense turns off (13.00); a virtual pad such as the tools' stays on the bus all the
// same, so whether it went is for the table to say. Returns the call's result, -1 while libSceMbus isn't up,
// PS_MBUS_NO_CALL where the call didn't resolve. The host calls it only on a controller at the console whose profile a
// stream takes over (input/take_over.hpp), never on its own devices.
#define PS_MBUS_NO_CALL (-4)
int ps_mbus_disconnect(uint64_t device);
// Whether ps_mbus_disconnect can be called: 0, -1 while libSceMbus isn't up, PS_MBUS_NO_CALL where the call didn't
// resolve. Asked before a stream's pad is bound beside the controller to take off, so that a failure leaves nothing there.
int ps_mbus_disconnect_ready(void);

#ifdef __cplusplus
}
#endif
#endif
