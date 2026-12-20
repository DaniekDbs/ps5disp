// SPDX-License-Identifier: GPL-3.0-only
#include "profile_seat.h"
#include "user_service.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>

int sceUserServiceGetLoginUserIdList(int32_t *);
int sceUserServiceGetUserName(int32_t, char *, size_t);
// No public prototypes. Called with the user id and zeros after it, as measured on 10.20.
int sceUserServiceLogin(int32_t, uint64_t, uint64_t, uint64_t);
int sceUserServiceLogout(int32_t, uint64_t, uint64_t, uint64_t);
int sceUserServiceGetForegroundUser(int32_t *);
int sceKernelLoadStartModule(const char *, size_t, const void *, uint32_t, void *, int *);
// The request the payload SDK's hello_world sample hands to the system's notifications: the text starts at byte 45.
typedef struct {
    char reserved[45];
    char message[3075];
} notify_request;
int sceKernelSendNotificationRequest(int, notify_request *, size_t, int);

// libSceMbus (/system/common/lib), by NID. Its client has to be set up before any call: without it, bind reads a null
// pointer.
#define MBUS_INIT "wRPXMGtkOq0"
#define MBUS_BIND "Cpo6sQmnZgU"
#define MBUS_INFO "RsKVKhSWt28"
// sceMbusGetDeviceInfoByCondition_: the controller table (ps_controller_table). Its arguments, its condition and its
// entries as a contributor's probe found them (src/probes/pad_profile_census/README.md, mbus_owner_readonly.c).
#define MBUS_TABLE "KRL-S9qBqXw"
// sceMbusDisconnectDevice: the console's login manager calls it with a controller's 64-bit bus id when another controller
// takes that one's profile at its question ("sceMbusDisconnectDevice(0x0000000000030300) : 0", 13.00). Its prototype isn't
// known: it gets the id and zeros after it, as the sign-in calls do. Called plainly from this process, it turned a
// DualSense off on 13.00 (2026-12-07, the probe of GitHub issue 71 case B); the tools' virtual pad stayed on the bus.
#define MBUS_DISCONNECT "WNxCIjZdcTo"
typedef int (*mbus_init_fn)(uint64_t, uint64_t);
typedef int (*mbus_bind_fn)(uint64_t device, int32_t user);
typedef int (*mbus_info_fn)(uint64_t device, void *info, uint32_t size);
typedef int (*mbus_table_fn)(const void *condition, int32_t flags, void *entries, int32_t capacity, int32_t *aux_a,
                             int32_t *aux_b, uint32_t entry_size);
typedef int (*mbus_disconnect_fn)(uint64_t device, uint64_t, uint64_t, uint64_t);
static pthread_mutex_t setup_lock = PTHREAD_MUTEX_INITIALIZER;
static mbus_bind_fn mbus_bind;    // set once libSceMbus is up; read under setup_lock
static mbus_info_fn mbus_info;    // set with it
static mbus_disconnect_fn mbus_disconnect;  // set with it; NULL where the call didn't resolve
static mbus_table_fn mbus_table;  // set with it once its code matched (check_table); read under setup_lock
// ps_controller_table_ready's answer: -1 not checked yet, 1 ready, 0 unsupported, PS_CONTROLLER_TABLE_RETRYING while its
// code couldn't be copied (tried again by ps_controller_table, TABLE_TRIES in all). Under setup_lock, as the rest.
static int table_state = -1;
static intptr_t table_call;        // its address, once libSceMbus is up
static int table_tries;            // copies of its code tried
static int table_copy_rc;          // the last copy's result
static bool table_mismatch;        // its code was copied and isn't the one checked for
static int64_t table_tried_ms;     // when the last copy was tried
#define TABLE_TRIES 5
static int64_t mbus_tried_ms = -1;  // the last failed try
// Borrowing another authid is the whole process's: one at a time (as_shellcore, and mdbg_copyout, which takes the
// debugger's for its call).
static pthread_mutex_t credentials_lock = PTHREAD_MUTEX_INITIALIZER;
static void check_table(void);

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// libSceMbus, set up until it is up: right after the host restarts in the middle of a stream, its setup can fail for a
// while (2 of 4 restarts, 2026-11-07), and binds must not stay off until the next restart. A failed try is repeated at
// most once a second. Returns the bind, or NULL while libSceMbus isn't up. The user service is user_service.c's.
static mbus_bind_fn setup(void)
{
    pthread_mutex_lock(&setup_lock);
    if (!mbus_bind && (mbus_tried_ms < 0 || now_ms() - mbus_tried_ms >= 1000)) {
        mbus_tried_ms = now_ms();
        uint32_t module = 0;
        bool loaded = kernel_dynlib_handle(-1, "libSceMbus.sprx", &module) == 0;
        if (!loaded) {
            const int rc = sceKernelLoadStartModule("/system/common/lib/libSceMbus.sprx", 0, NULL, 0, NULL, NULL);
            if (rc > 0) {
                module = (uint32_t)rc;
                loaded = true;
            }
        }
        const mbus_init_fn init = loaded ? (mbus_init_fn)kernel_dynlib_resolve(-1, module, MBUS_INIT) : NULL;
        if (init && init(0, 0) == 0) {
            mbus_info = (mbus_info_fn)kernel_dynlib_resolve(-1, module, MBUS_INFO);
            mbus_bind = (mbus_bind_fn)kernel_dynlib_resolve(-1, module, MBUS_BIND);
            mbus_disconnect = (mbus_disconnect_fn)kernel_dynlib_resolve(-1, module, MBUS_DISCONNECT);
            // The table's call is checked when libSceMbus first comes up: a firmware whose call doesn't match keeps it off
            // for the rest of the process. A copy of its code that failed is tried again (ps_controller_table).
            if (mbus_bind && table_state == -1) {
                table_call = mbus_info ? kernel_dynlib_resolve(-1, module, MBUS_TABLE) : 0;
                check_table();
            }
        }
    }
    const mbus_bind_fn bind = mbus_bind;
    pthread_mutex_unlock(&setup_lock);
    return bind;
}

// The system's "no user" in its user id lists and answers.
#define NO_USER 0xffffffffu

int ps_profiles_signed_in(uint32_t *signed_in, int max)
{
    {
        const int rc = ps_user_service_ready();
        if (rc) return rc < 0 ? rc : -1;
    }
    int32_t users[32];
    for (int i = 0; i < 32; i++) users[i] = -1;
    {
        const int rc = sceUserServiceGetLoginUserIdList(users);
        if (rc) return rc < 0 ? rc : -1;
    }
    int count = 0;
    for (int i = 0; i < 32 && count < max; i++)
        if ((uint32_t)users[i] != NO_USER && users[i] != 0) signed_in[count++] = (uint32_t)users[i];
    return count;
}

int ps_profile_signed_in(uint32_t user)
{
    uint32_t users[32];
    const int count = ps_profiles_signed_in(users, 32);
    if (count < 0) return count;
    for (int i = 0; i < count; i++)
        if (users[i] == user) return 1;
    return 0;
}

static int restore_failures;  // under credentials_lock

// SceShellCore's authid and every capability, for one call only: kept for good, a borrowed authid has made the system
// restart in other payloads. One call at a time, as the swap is the whole process's. Nothing is borrowed unless the
// process's own authid and capabilities were read, so that they can be put back.
static int as_shellcore(int (*call)(int32_t, uint64_t, uint64_t, uint64_t), uint32_t user)
{
    pthread_mutex_lock(&credentials_lock);
    const pid_t pid = getpid();
    const uint64_t authid = kernel_get_ucred_authid(pid);
    uint8_t caps[16], all[16];
    if (!authid || kernel_get_ucred_caps(pid, caps) != 0) {
        pthread_mutex_unlock(&credentials_lock);
        return PS_PROFILE_NO_CREDENTIALS;
    }
    memset(all, 0xff, sizeof all);
    int rc = PS_PROFILE_NO_CREDENTIALS;
    if (kernel_set_ucred_caps(pid, all) == 0 && kernel_set_ucred_authid(pid, 0x3800000000000010ULL) == 0)
        rc = call((int32_t)user, 0, 0, 0);
    const int authid_back = kernel_set_ucred_authid(pid, authid);
    const int caps_back = kernel_set_ucred_caps(pid, caps);
    if (authid_back != 0 || caps_back != 0) restore_failures++;
    pthread_mutex_unlock(&credentials_lock);
    return rc;
}

int ps_profile_credential_restore_failures(void)
{
    return restore_failures;
}

int ps_profile_sign_in(uint32_t user)
{
    {
        const int rc = ps_user_service_ready();
        if (rc) return rc;
    }
    return as_shellcore(sceUserServiceLogin, user);
}

int ps_profile_sign_out(uint32_t user)
{
    {
        const int rc = ps_user_service_ready();
        if (rc) return rc;
    }
    return as_shellcore(sceUserServiceLogout, user);
}

int ps_profile_foreground(uint32_t *user)
{
    if (!user) return -1;
    *user = 0;
    {
        const int rc = ps_user_service_ready();
        if (rc) return rc < 0 ? rc : -1;
    }
    int32_t front = -1;
    {
        const int rc = sceUserServiceGetForegroundUser(&front);
        if (rc) return rc < 0 ? rc : -1;
    }
    // Profile ids may be "negative" as int32; only the system's "no user" means nobody is in front.
    *user = (uint32_t)front == NO_USER ? 0 : (uint32_t)front;
    return 0;
}

// The add ioctl can return before the system bus knows the pad: a bind then gets "no such device" (seen on 10.20,
// 2026-11-06, the console's question came up). The login manager only looks at a new pad about 10 ms after the bus
// announces it, so the bind tries again every millisecond for a while.
#define MBUS_NO_DEVICE ((int)0x809b0005)
#define BIND_TRIES 30

int ps_profile_bind_ready(void)
{
    return setup() ? 0 : -1;
}

int ps_profile_bind_counted(uint64_t device, uint32_t user, int *waits)
{
    if (waits) *waits = 0;
    const mbus_bind_fn bind = setup();
    if (!bind) return -1;
    int rc = MBUS_NO_DEVICE;
    for (int i = 0; i < BIND_TRIES && rc == MBUS_NO_DEVICE; i++) {
        if (i) {
            usleep(1000);
            if (waits) *waits = i;
        }
        rc = bind(device, (int32_t)user);
    }
    return rc;
}

int ps_profile_bind(uint64_t device, uint32_t user)
{
    return ps_profile_bind_counted(device, user, NULL);
}

// sceMbusGetDeviceInfo_ takes exactly 0x100 bytes and has the device's owner at +0xC8, 0 for none (10.20, 2026-11-06).
#define MBUS_INFO_SIZE 0x100
#define MBUS_INFO_OWNER 0xC8

int ps_profile_owner(uint64_t device, uint32_t *user)
{
    if (!user || !setup()) return -1;
    pthread_mutex_lock(&setup_lock);
    const mbus_info_fn info_of = mbus_info;
    pthread_mutex_unlock(&setup_lock);
    if (!info_of) return -1;
    uint8_t info[MBUS_INFO_SIZE];
    memset(info, 0, sizeof info);
    const int rc = info_of(device, info, sizeof info);
    if (rc) return rc;
    memcpy(user, info + MBUS_INFO_OWNER, sizeof *user);
    return 0;
}

// The table's call as checked on 10.20 (the contributor's probe) and found the same on 13.00 (standard PS5, 2026-12-03):
// its prologue, and its check that an entry is 0x100 bytes at 0xde. Relative addresses aren't part of it. Read through
// mdbg_copyout of this process's own code, not by reading the code's page, which the firmware can map execute-only.
#define TABLE_CODE_SIZE 0xe5
#define TABLE_ENTRY_SIZE 0x100
#define TABLE_TYPE 0x08
#define TABLE_OWNER 0xC8
#define CONTROLLER_TYPE 1u

// 1: its code matches. 0: it doesn't, or there is no such call. -1: its code couldn't be copied (*copy_rc says why).
static int table_code_matches(intptr_t table, int *copy_rc)
{
    static const unsigned char prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                             0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x18, 0x11, 0x00, 0x00};
    static const unsigned char entry_size[] = {0x81, 0x7d, 0x10, 0x00, 0x01, 0x00, 0x00};
    *copy_rc = 0;
    if (table <= 0x10000 || (uint64_t)table >= 0x0000800000000000ULL) return 0;
    unsigned char code[TABLE_CODE_SIZE];
    memset(code, 0, sizeof code);
    // mdbg_copyout takes the debugger's authid (and capabilities) for its call: not while as_shellcore has SceShellCore's.
    // One of its failures returns without putting them back (the SDK's mdbg_memop), so they are put back here as
    // as_shellcore does, and nothing is copied unless they could be read first.
    pthread_mutex_lock(&credentials_lock);
    const pid_t pid = getpid();
    const uint64_t authid = kernel_get_ucred_authid(pid);
    uint8_t caps[16], caps_after[16];
    int rc = PS_PROFILE_NO_CREDENTIALS;
    if (authid && kernel_get_ucred_caps(pid, caps) == 0) {
        rc = mdbg_copyout(pid, table, code, sizeof code);
        const bool same_caps = kernel_get_ucred_caps(pid, caps_after) == 0 && memcmp(caps, caps_after, sizeof caps) == 0;
        if (kernel_get_ucred_authid(pid) != authid || !same_caps) {
            const int authid_back = kernel_set_ucred_authid(pid, authid);
            const int caps_back = kernel_set_ucred_caps(pid, caps);
            if (authid_back != 0 || caps_back != 0) restore_failures++;
        }
    }
    pthread_mutex_unlock(&credentials_lock);
    if (rc != 0) {
        *copy_rc = rc;
        return -1;
    }
    return memcmp(code, prologue, sizeof prologue) == 0 && memcmp(code + 0xde, entry_size, sizeof entry_size) == 0;
}

// One check of the table's code (caller holds setup_lock): ready, unsupported (no such call, or another code), or, when
// the copy failed, tried again by ps_controller_table at most once a second, TABLE_TRIES in all, then unsupported.
static void check_table(void)
{
    int rc = 0;
    const int match = table_code_matches(table_call, &rc);
    table_tries++;
    table_tried_ms = now_ms();
    table_copy_rc = rc;
    table_mismatch = match == 0;
    if (match > 0) {
        mbus_table = (mbus_table_fn)table_call;
        table_state = 1;
    } else if (match == 0 || table_tries >= TABLE_TRIES) {
        table_state = 0;
    } else {
        table_state = PS_CONTROLLER_TABLE_RETRYING;
    }
}

void ps_controller_table_why(char *text, size_t size)
{
    if (!text || !size) return;
    pthread_mutex_lock(&setup_lock);
    if (table_state == 1 || table_state == -1)
        text[0] = 0;
    else if (table_mismatch)
        snprintf(text, size, "%s", table_call ? "mismatch" : "no such call");
    else
        snprintf(text, size, "copy rc=%d, %d of %d tries", table_copy_rc, table_tries, TABLE_TRIES);
    pthread_mutex_unlock(&setup_lock);
}

int ps_controller_table_ready(void)
{
    if (!setup()) return -1;
    pthread_mutex_lock(&setup_lock);
    const int state = table_state;
    pthread_mutex_unlock(&setup_lock);
    return state;
}

int ps_controller_table(ps_bus_controller *entries, int max, ps_bus_device *all, int all_max, int *all_count)
{
    if (all_count) *all_count = PS_CONTROLLER_TABLE_DOWN;
    if (!entries || max < 0 || !all || all_max < 0 || !all_count) return PS_CONTROLLER_TABLE_DOWN;
    if (!setup()) return PS_CONTROLLER_TABLE_DOWN;
    pthread_mutex_lock(&setup_lock);
    // A copy of its code that failed is tried again here, not in setup(): the caller holds no device between its add and
    // its bind (input_ps5_internal.hpp, seat_mutex). An owner query or rebind of the input thread (keep_owner, under
    // input.mutex only) may still run meanwhile with the borrowed authid; at most 4 retries a process, only after a copy
    // failed, and the credentials are put back as for the first copy.
    if (table_state == PS_CONTROLLER_TABLE_RETRYING && now_ms() - table_tried_ms >= 1000) check_table();
    const mbus_table_fn table = mbus_table;
    const mbus_info_fn info_of = mbus_info;
    const int state = table_state;
    pthread_mutex_unlock(&setup_lock);
    if (state == PS_CONTROLLER_TABLE_RETRYING) {
        *all_count = PS_CONTROLLER_TABLE_RETRYING;
        return PS_CONTROLLER_TABLE_RETRYING;
    }
    if (!table || !info_of) {
        *all_count = PS_CONTROLLER_TABLE_UNSUPPORTED;
        return PS_CONTROLLER_TABLE_UNSUPPORTED;
    }
    // One read at a time: its buffers are big for a thread's stack, and two at once gain nothing.
    static pthread_mutex_t read_lock = PTHREAD_MUTEX_INITIALIZER;
    static _Alignas(16) uint8_t condition[TABLE_ENTRY_SIZE];
    static _Alignas(16) uint8_t found[PS_CONTROLLER_TABLE_SIZE][TABLE_ENTRY_SIZE];
    pthread_mutex_lock(&read_lock);
    // As the module's own condition starts: the first 16 bytes and the owner all ones (any), then type 1 at 0x08, any
    // subtype.
    memset(condition, 0, sizeof condition);
    memset(condition, 0xff, 16);
    const uint32_t any_owner = 0xffffffffu, type = CONTROLLER_TYPE;
    memcpy(condition + TABLE_OWNER, &any_owner, sizeof any_owner);
    memcpy(condition + TABLE_TYPE, &type, sizeof type);
    memset(found, 0, sizeof found);
    int32_t aux_a = -1, aux_b = -1;
    const int count = table(condition, 0, found, PS_CONTROLLER_TABLE_SIZE, &aux_a, &aux_b, TABLE_ENTRY_SIZE);
    int filled = count < 0 ? 0 : count;
    if (filled > max) filled = max;
    if (filled > PS_CONTROLLER_TABLE_SIZE) filled = PS_CONTROLLER_TABLE_SIZE;
    for (int i = 0; i < filled; i++) {
        ps_bus_controller *entry = &entries[i];
        memset(entry, 0, sizeof *entry);
        memcpy(&entry->device, found[i], sizeof entry->device);
        memcpy(&entry->type, found[i] + TABLE_TYPE, sizeof entry->type);
        memcpy(&entry->owner, found[i] + TABLE_OWNER, sizeof entry->owner);
        // The device's own answer, as the probe cross-checks it: an owner that changed in between is no answer.
        uint8_t info[MBUS_INFO_SIZE];
        memset(info, 0, sizeof info);
        entry->owner_rc = info_of(entry->device, info, sizeof info);
        entry->owner_now = 0xffffffffu;
        if (!entry->owner_rc) memcpy(&entry->owner_now, info + MBUS_INFO_OWNER, sizeof entry->owner_now);
    }
    // Then every device, the type left any as the probe's layout query does: another kind of controller may not be type 1,
    // and its profile then isn't known to be free (prospero::controller_table). Only what the table says, no owner query.
    memset(condition, 0, sizeof condition);
    memset(condition, 0xff, 16);
    memcpy(condition + TABLE_OWNER, &any_owner, sizeof any_owner);
    memset(found, 0, sizeof found);
    aux_a = aux_b = -1;
    *all_count = table(condition, 0, found, PS_CONTROLLER_TABLE_SIZE, &aux_a, &aux_b, TABLE_ENTRY_SIZE);
    filled = *all_count < 0 ? 0 : *all_count;
    if (filled > all_max) filled = all_max;
    if (filled > PS_CONTROLLER_TABLE_SIZE) filled = PS_CONTROLLER_TABLE_SIZE;
    for (int i = 0; i < filled; i++) {
        ps_bus_device *device = &all[i];
        memset(device, 0, sizeof *device);
        memcpy(&device->device, found[i], sizeof device->device);
        memcpy(&device->type, found[i] + TABLE_TYPE, sizeof device->type);
        memcpy(&device->owner, found[i] + TABLE_OWNER, sizeof device->owner);
    }
    pthread_mutex_unlock(&read_lock);
    return count;
}

void ps_profile_name(uint32_t user, char *name, size_t size)
{
    if (!name || !size) return;
    memset(name, 0, size);
    if (ps_user_service_ready() != 0 || sceUserServiceGetUserName((int32_t)user, name, size - 1) != 0) name[0] = '\0';
}

void ps_notify(const char *text)
{
    notify_request request;
    memset(&request, 0, sizeof request);
    strncpy(request.message, text ? text : "", sizeof request.message - 1);
    sceKernelSendNotificationRequest(0, &request, sizeof request, 0);
}

int ps_mbus_disconnect_ready(void)
{
    if (!setup()) return -1;
    pthread_mutex_lock(&setup_lock);
    const bool found = mbus_disconnect != NULL;
    pthread_mutex_unlock(&setup_lock);
    return found ? 0 : PS_MBUS_NO_CALL;
}

int ps_mbus_disconnect(uint64_t device)
{
    if (!setup()) return -1;
    pthread_mutex_lock(&setup_lock);
    const mbus_disconnect_fn disconnect = mbus_disconnect;
    pthread_mutex_unlock(&setup_lock);
    if (!disconnect) return PS_MBUS_NO_CALL;
    return disconnect(device, 0, 0, 0);
}
