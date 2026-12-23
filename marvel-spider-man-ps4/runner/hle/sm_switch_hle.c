// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1 HLE additions for PS4 Marvel's Spider-Man (CUSA11995) on Switch 2.
// Port made by CATLANTERN with Grok Bot
#include "sm_switch_hle.h"
#include "bb_nid.h"

#include <cpu/bbcpu.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static SmHleLogFn g_log;
static int32_t *(*g_errno_slot)(void);

void sm_switch_hle_init(SmHleLogFn log_fn, int32_t *(*errno_slot)(void))
{
    g_log = log_fn;
    g_errno_slot = errno_slot;
}

// Stage 1 v15: the guest is PS4/FreeBSD libc, whose errno numbers differ from newlib's for
// several errors. Pass only PS4 values through the guest errno slot (same table as
// runner/file/bb_switch_file.c guest_errno()). Bink Snd compares errno with 0x3c (60) after
// sem_timedwait (+0x26a8707); newlib's ETIMEDOUT is 116, so it retried in a tight loop.
enum {
    PS4_ENOMEM = 12,
    PS4_EFAULT = 14,
    PS4_EINVAL = 22,
    PS4_ENOSPC = 28,
    PS4_EAGAIN = 35,    // newlib 11
    PS4_ENETDOWN = 50,  // newlib 115
    PS4_ETIMEDOUT = 60, // newlib 116
};

static void set_guest_errno(int err)
{
    if (g_errno_slot) {
        int32_t *slot = g_errno_slot();
        if (slot) *slot = err;
    }
}

#define LOG_ONCE(tag, fmt, ...) do {     static int _logged_##tag = 0;     if (!_logged_##tag) {         _logged_##tag = 1;         if (g_log) g_log("SM-HLE: " fmt "\n", ##__VA_ARGS__);     } } while (0)

// ============================================================================
// 1. Missing libkernel functions (8)
// ============================================================================

static int32_t sm_pthread_condattr_init(void **attr)
{
    if (!attr) return 22; // EINVAL
    *attr = (void *)(uintptr_t)0x1;
    return 0;
}

static int32_t sm_pthread_condattr_destroy(void **attr)
{
    if (attr) *attr = NULL;
    return 0;
}

static int32_t sm_pthread_getname(void *thread, char *name)
{
    (void)thread;
    if (!name) return 22;
    const char *label = bbcpu_get_thread_label();
    snprintf(name, 32, "%s", (label && *label) ? label : "main");
    return 0;
}

typedef struct {
    int32_t sched_priority;
} SmSchedParam;

static int32_t sm_pthread_getschedparam(void *thread, int32_t *policy, SmSchedParam *param)
{
    (void)thread;
    if (policy) *policy = 1; // SCHED_FIFO
    if (param) param->sched_priority = 700;
    return 0;
}

static int32_t sm_pthread_setschedparam(void *thread, int32_t policy, const SmSchedParam *param)
{
    (void)thread; (void)policy; (void)param;
    return 0;
}

static int32_t sm_internal_mem_get_module_segment_info(const void *addr, void *info)
{
    (void)addr;
    LOG_ONCE(modseg, "sceKernelInternalMemoryGetModuleSegmentInfo(%p) -> ESRCH", addr);
    if (info) memset(info, 0, 64);
    return (int32_t)UINT32_C(0x80020003); // SCE_KERNEL_ERROR_ESRCH
}

static void *sm_get_sanitizer_malloc_replace_ext(void) { return NULL; }
static void *sm_get_sanitizer_new_replace_ext(void) { return NULL; }

// ============================================================================
// 2. libkernel Event Flags (real pthread_mutex + pthread_cond implementation)
// ============================================================================

enum {
    SCE_KERNEL_EVF_WAITMODE_AND       = 0x01,
    SCE_KERNEL_EVF_WAITMODE_OR        = 0x02,
    SCE_KERNEL_EVF_WAITMODE_CLEAR_ALL = 0x10,
    SCE_KERNEL_EVF_WAITMODE_CLEAR_PAT = 0x20,
    SCE_KERNEL_ERROR_EINVAL_EF        = (int32_t)0x80020016,
    SCE_KERNEL_ERROR_ETIMEDOUT_EF     = (int32_t)0x8002003c,
    SCE_KERNEL_ERROR_ENOMEM_EF        = (int32_t)0x8002000c,
};

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint64_t pattern;
    uint32_t attr;
    char name[32];
} SmEventFlag;

static int32_t sm_create_event_flag(SmEventFlag **ef_out, const char *name,
                                    uint32_t attr, uint64_t init_pattern, const void *opt)
{
    (void)opt;
    if (!ef_out) return SCE_KERNEL_ERROR_EINVAL_EF;
    SmEventFlag *ef = (SmEventFlag *)calloc(1, sizeof(*ef));
    if (!ef) return SCE_KERNEL_ERROR_ENOMEM_EF;
    pthread_mutex_init(&ef->mu, NULL);
    pthread_cond_init(&ef->cv, NULL);
    ef->pattern = init_pattern;
    ef->attr = attr;
    if (name) snprintf(ef->name, sizeof(ef->name), "%s", name);
    *ef_out = ef;
    return 0;
}

static int32_t sm_delete_event_flag(SmEventFlag *ef)
{
    if (!ef) return SCE_KERNEL_ERROR_EINVAL_EF;
    pthread_cond_destroy(&ef->cv);
    pthread_mutex_destroy(&ef->mu);
    free(ef);
    return 0;
}

static int32_t sm_set_event_flag(SmEventFlag *ef, uint64_t bit_pattern)
{
    if (!ef) return SCE_KERNEL_ERROR_EINVAL_EF;
    pthread_mutex_lock(&ef->mu);
    ef->pattern |= bit_pattern;
    pthread_cond_broadcast(&ef->cv);
    pthread_mutex_unlock(&ef->mu);
    return 0;
}

static bool evf_matches(uint64_t cur, uint64_t want, uint32_t mode)
{
    if (mode & SCE_KERNEL_EVF_WAITMODE_OR)
        return (cur & want) != 0;
    return (cur & want) == want;
}

static int32_t sm_wait_event_flag(SmEventFlag *ef, uint64_t bit_pattern, uint32_t wait_mode,
                                  uint64_t *result_pat, uint32_t *timeout_us)
{
    if (!ef || bit_pattern == 0) return SCE_KERNEL_ERROR_EINVAL_EF;
    pthread_mutex_lock(&ef->mu);
    struct timespec ts;
    bool has_timeout = (timeout_us != NULL);
    if (has_timeout) {
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t add_ns = (uint64_t)(*timeout_us) * 1000ull;
        ts.tv_sec += (time_t)(add_ns / 1000000000ull);
        ts.tv_nsec += (long)(add_ns % 1000000000ull);
        if (ts.tv_nsec >= 1000000000l) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000l;
        }
    }
    int timed_out = 0;
    while (!evf_matches(ef->pattern, bit_pattern, wait_mode)) {
        if (has_timeout) {
            if (*timeout_us == 0) { timed_out = 1; break; }
            int rc = pthread_cond_timedwait(&ef->cv, &ef->mu, &ts);
            if (rc == ETIMEDOUT) { timed_out = 1; break; }
        } else {
            pthread_cond_wait(&ef->cv, &ef->mu);
        }
    }
    uint64_t cur = ef->pattern;
    if (!timed_out) {
        if (wait_mode & SCE_KERNEL_EVF_WAITMODE_CLEAR_ALL) ef->pattern = 0;
        else if (wait_mode & SCE_KERNEL_EVF_WAITMODE_CLEAR_PAT) ef->pattern &= ~bit_pattern;
    }
    pthread_mutex_unlock(&ef->mu);
    if (result_pat) *result_pat = cur;
    if (timeout_us) *timeout_us = timed_out ? 0 : 1;
    return timed_out ? SCE_KERNEL_ERROR_ETIMEDOUT_EF : 0;
}

// ============================================================================
// 3. Remaining libkernel functions (shadPS4 list)
// ============================================================================

static int32_t g_next_dyn_handle = 0x100;

static int32_t sm_load_start_module(const char *path, size_t args, const void *argp,
                                    uint32_t flags, const void *opt, int32_t *res)
{
    (void)args; (void)argp; (void)flags; (void)opt;
    int32_t h = g_next_dyn_handle++;
    if (res) *res = 0;
    if (g_log) g_log("SM-HLE: sceKernelLoadStartModule('%s') -> handle 0x%x (stub)\n",
                     path ? path : "<null>", (unsigned)h);
    return h;
}

static int32_t sm_dlsym(int32_t handle, const char *symbol, void **addr_out)
{
    if (g_log) g_log("SM-HLE: sceKernelDlsym(0x%x, '%s') -> ENOENT\n",
                     (unsigned)handle, symbol ? symbol : "<null>");
    if (addr_out) *addr_out = NULL;
    return (int32_t)UINT32_C(0x80020002); // SCE_KERNEL_ERROR_ENOENT
}

static uint64_t sm_get_tsc_frequency(void)
{
#ifdef __SWITCH__
    return armGetSystemTickFreq();
#else
    return 19200000ull;
#endif
}

static int32_t sm_is_neo_mode(void) { return 0; }
static int32_t sm_is_asan_enabled(void) { return 0; }
static int32_t sm_is_stack(void *addr, void **start, void **end)
{
    (void)addr;
    if (start) *start = NULL;
    if (end) *end = NULL;
    return 0;
}

static int32_t sm_mtypeprotect(const void *addr, size_t len, int32_t mtype, int32_t prot)
{
    (void)addr; (void)len; (void)mtype; (void)prot;
    LOG_ONCE(mtypeprot, "sceKernelMtypeprotect(%p, 0x%zx, mtype=%d, prot=%d) -> 0", addr, len, mtype, prot);
    return 0;
}

static int32_t sm_set_prt_aperture(int32_t id, void *addr, size_t len)
{
    // v6: every call, synced to SD (g_log is report()).
    if (g_log) g_log("SM-HLE: v6 sceKernelSetPrtAperture(id=%d, addr=%p, len=0x%zx) -> 0\n", id, addr, len);
    return 0;
}

static int32_t sm_get_module_info_for_unwind(uint64_t addr, int32_t flags, void *info)
{
    (void)addr; (void)flags;
    if (info) memset(info, 0, 0x160);
    return (int32_t)UINT32_C(0x80020002);
}

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} SmTimespec;

static int32_t sm_nanosleep(const SmTimespec *req, SmTimespec *rem)
{
    if (!req) { set_guest_errno(PS4_EINVAL); return -1; }
    int64_t ns = req->tv_sec * 1000000000ll + req->tv_nsec;
    if (ns < 0) { set_guest_errno(PS4_EINVAL); return -1; }
#ifdef __SWITCH__
    svcSleepThread(ns);
#else
    struct timespec ts = { (time_t)req->tv_sec, (long)req->tv_nsec };
    nanosleep(&ts, NULL);
#endif
    if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
    return 0;
}

typedef struct {
    int32_t tz_minuteswest;
    int32_t tz_dsttime;
} SmTimezone;

static int32_t sm_convert_utc_to_localtime(int64_t time_in, int64_t *local_out,
                                           SmTimezone *tz_out, int32_t *dst_out)
{
    if (local_out) *local_out = time_in;
    if (tz_out) { tz_out->tz_minuteswest = 0; tz_out->tz_dsttime = 0; }
    if (dst_out) *dst_out = 0;
    return 0;
}

static int32_t sm_convert_localtime_to_utc(int64_t time_in, int64_t *utc_out,
                                           int64_t *dst_out, SmTimezone *tz_out)
{
    if (utc_out) *utc_out = time_in;
    if (dst_out) *dst_out = 0;
    if (tz_out) { tz_out->tz_minuteswest = 0; tz_out->tz_dsttime = 0; }
    return 0;
}

static void sm_rtld_atexit_inc(void *p) { (void)p; }
static void sm_rtld_atexit_dec(void *p) { (void)p; }
static void sm_set_thread_atexit_count(void *fn) { (void)fn; }
static void sm_set_thread_atexit_report(void *fn) { (void)fn; }
static void sm_set_thread_dtors(void *fn) { (void)fn; }

// ============================================================================
// 4. libScePosix: Semaphores, pthread helpers, inet_*, offline sockets
// ============================================================================

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t value;
} SmPosixSem;

static int32_t sm_sem_init(SmPosixSem **sem_out, int32_t pshared, uint32_t value)
{
    (void)pshared;
    if (!sem_out) { set_guest_errno(PS4_EINVAL); return -1; }
    SmPosixSem *s = (SmPosixSem *)calloc(1, sizeof(*s));
    if (!s) { set_guest_errno(PS4_ENOMEM); return -1; }
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->value = value;
    *sem_out = s;
    return 0;
}

static int32_t sm_sem_destroy(SmPosixSem **sem_ptr)
{
    if (!sem_ptr || !*sem_ptr) { set_guest_errno(PS4_EINVAL); return -1; }
    SmPosixSem *s = *sem_ptr;
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
    free(s);
    *sem_ptr = NULL;
    return 0;
}

static int32_t sm_sem_post(SmPosixSem **sem_ptr)
{
    if (!sem_ptr || !*sem_ptr) { set_guest_errno(PS4_EINVAL); return -1; }
    SmPosixSem *s = *sem_ptr;
    pthread_mutex_lock(&s->mu);
    s->value++;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return 0;
}

static int32_t sm_sem_wait(SmPosixSem **sem_ptr)
{
    if (!sem_ptr || !*sem_ptr) { set_guest_errno(PS4_EINVAL); return -1; }
    SmPosixSem *s = *sem_ptr;
    pthread_mutex_lock(&s->mu);
    while (s->value == 0) pthread_cond_wait(&s->cv, &s->mu);
    s->value--;
    pthread_mutex_unlock(&s->mu);
    return 0;
}

static int32_t sm_sem_timedwait(SmPosixSem **sem_ptr, const SmTimespec *abstime)
{
    if (!sem_ptr || !*sem_ptr || !abstime) { set_guest_errno(PS4_EINVAL); return -1; }
    SmPosixSem *s = *sem_ptr;
    struct timespec ts = { (time_t)abstime->tv_sec, (long)abstime->tv_nsec };
    pthread_mutex_lock(&s->mu);
    while (s->value == 0) {
        int rc = pthread_cond_timedwait(&s->cv, &s->mu, &ts);
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&s->mu);
            set_guest_errno(PS4_ETIMEDOUT);
            return -1;
        }
    }
    s->value--;
    pthread_mutex_unlock(&s->mu);
    return 0;
}

static int32_t sm_posix_attr_setinheritsched(void *attr, int32_t inherit) { (void)attr; (void)inherit; return 0; }
static int32_t sm_posix_pthread_setprio(void *t, int32_t prio) { (void)t; (void)prio; return 0; }
static _Thread_local uint32_t g_sm_yield_streak;
static _Thread_local uint64_t g_sm_yield_last_tick;
static void sm_posix_pthread_yield(void)
{
#ifdef __SWITCH__
    const uint64_t now = armGetSystemTick();
    const uint64_t reset_ticks = armGetSystemTickFreq() / 500u; // 2 ms
    if (now - g_sm_yield_last_tick > reset_ticks) g_sm_yield_streak = 0;
    g_sm_yield_last_tick = now;
    const uint32_t streak = ++g_sm_yield_streak;
    if (streak >= 32u) {
        const int64_t sleep_ns = streak >= 128u ? 1000000 : streak >= 64u ? 500000 : 250000;
        if (g_sm_yield_streak > 256u) g_sm_yield_streak = 256u;
        svcSleepThread(sleep_ns); // v33: progressive backoff (250 us -> 500 us -> 1 ms)
        return;
    }
#endif
    sched_yield();
}

// Pure-C IPv4 inet_ntop / inet_pton
static const char *sm_inet_ntop(int32_t af, const void *src, char *dst, uint32_t size)
{
    if (af != 2 || !src || !dst || size < 16) { set_guest_errno(PS4_ENOSPC); return NULL; }
    const uint8_t *b = (const uint8_t *)src;
    snprintf(dst, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return dst;
}

static int32_t sm_inet_pton(int32_t af, const char *src, void *dst)
{
    if (af != 2 || !src || !dst) return 0;
    unsigned a, b, c, d;
    if (sscanf(src, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return 0;
    uint8_t *out = (uint8_t *)dst;
    out[0] = (uint8_t)a; out[1] = (uint8_t)b; out[2] = (uint8_t)c; out[3] = (uint8_t)d;
    return 1;
}

static int32_t sm_offline_sock_fail(void)
{
    LOG_ONCE(sock, "Offline POSIX socket call -> -1 (ENETDOWN)");
    set_guest_errno(PS4_ENETDOWN);
    return -1;
}

// ============================================================================
// 5. Real small subsystem implementations (RTC, SystemService, AppContent, etc.)
// ============================================================================

typedef struct {
    uint16_t year;
    uint16_t month;
    uint16_t day;
    uint16_t hour;
    uint16_t minute;
    uint16_t second;
    uint32_t microsecond;
} SmRtcDateTime;

static int32_t sm_rtc_get_current_clock(SmRtcDateTime *dt, int32_t tz_minutes)
{
    if (!dt) return (int32_t)UINT32_C(0x80b50002);
    time_t now = time(NULL) + (time_t)tz_minutes * 60;
    struct tm t;
    gmtime_r(&now, &t);
    dt->year = (uint16_t)(t.tm_year + 1900);
    dt->month = (uint16_t)(t.tm_mon + 1);
    dt->day = (uint16_t)t.tm_mday;
    dt->hour = (uint16_t)t.tm_hour;
    dt->minute = (uint16_t)t.tm_min;
    dt->second = (uint16_t)t.tm_sec;
    dt->microsecond = 0;
    return 0;
}

static int32_t sm_sysservice_get_safe_area(float *ratio_out)
{
    if (ratio_out) *ratio_out = 1.0f;
    return 0;
}

static int32_t sm_appcontent_addcont_mount(int32_t user_id, const void *label, char *mount_point)
{
    (void)user_id; (void)label;
    LOG_ONCE(addcont, "sceAppContentAddcontMount -> /addcont0 (stub)");
    if (mount_point) snprintf(mount_point, 16, "/addcont0");
    return 0;
}

static int32_t sm_appcontent_addcont_unmount(const char *mount_point)
{
    (void)mount_point;
    return 0;
}

// PS4 HeapInfoInfo is 32 bytes (NOT 64!) and libc.prx dereferences both output pointers
// immediately after sceLibcHeapGetTraceInfo returns.
static uint64_t g_sm_mspace_atomic_id_mask = 0;
static uint64_t g_sm_mstate_table[64] = {0};

typedef struct {
    uint64_t size;
    uint32_t flag;
    uint32_t getSegmentInfo;
    uint64_t *mspace_atomic_id_mask;
    uint64_t *mstate_table;
} SmHeapInfoInfo;
_Static_assert(sizeof(SmHeapInfoInfo) == 32, "PS4 HeapInfoInfo must be 32 bytes");

static void sm_libc_heap_get_trace_info(SmHeapInfoInfo *info)
{
    if (!info) return;
    info->getSegmentInfo = 0;
    info->mspace_atomic_id_mask = &g_sm_mspace_atomic_id_mask;
    info->mstate_table = g_sm_mstate_table;
}

static int32_t sm_sysmodule_load_internal_with_arg(uint32_t id, size_t args, const void *argp,
                                                   uint32_t flags, int32_t *res)
{
    (void)args; (void)argp; (void)flags;
    if (res) *res = 0;
    if (g_log) g_log("SM-HLE: sceSysmoduleLoadModuleInternalWithArg(0x%x) -> 0\n", (unsigned)id);
    return 0;
}

// ============================================================================
// 6. Clean offline stubs (NpTus, NpManager, NpTrophy, PlayGo, Dialogs, Http, Move)
// ============================================================================

static int32_t sm_stub_ok_nptus(void) { LOG_ONCE(nptus, "libSceNpTus offline stub -> 0"); return 0; }
static int32_t sm_np_get_account_id_a(int32_t user_id, uint64_t *account_id)
{
    (void)user_id;
    LOG_ONCE(npacct, "sceNpGetAccountIdA -> offline dummy account");
    if (account_id) *account_id = 0x1000000000000001ull;
    return 0;
}
static int32_t sm_np_has_signed_up(int32_t user_id, int32_t *signed_up)
{
    (void)user_id;
    if (signed_up) *signed_up = 0;
    return 0;
}
static int32_t sm_trophy_capture_screenshot(void) { return 0; }
static int32_t sm_trophy_get_unlock_state(int32_t ctx, int32_t h, void *flags, uint32_t *count)
{
    (void)ctx; (void)h;
    if (flags) memset(flags, 0, 16);
    if (count) *count = 0;
    return 0;
}

static int32_t sm_playgo_ok(void) { LOG_ONCE(playgo, "libScePlayGo offline stub -> 0"); return 0; }
static int32_t sm_playgo_get_lang_mask(int32_t h, uint64_t *mask)
{
    (void)h;
    if (mask) *mask = 0xFFFFFFFFFFFFFFFFull; // all languages available
    return 0;
}
static int32_t sm_playgo_get_todo_list(int32_t h, void *list, uint32_t max_entries, uint32_t *out_entries)
{
    (void)h; (void)list; (void)max_entries;
    if (out_entries) *out_entries = 0; // 100% installed
    return 0;
}

static int32_t sm_playgo_dialog_ok(void) { LOG_ONCE(pgdlg, "libScePlayGoDialog stub -> 0"); return 0; }
static int32_t sm_playgo_dialog_status(void) { return 3; } // SCE_COMMON_DIALOG_STATUS_FINISHED

static int32_t sm_savedata_dialog_ok(void) { LOG_ONCE(sddlg, "libSceSaveDataDialog stub -> 0"); return 0; }
static int32_t sm_savedata_dialog_ready(void) { return 1; }

static int32_t sm_http_offline(void)
{
    LOG_ONCE(http, "libSceHttp offline stub -> SCE_HTTP_ERROR_NETWORK");
    return (int32_t)UINT32_C(0x80550068);
}

static int32_t sm_move_not_connected(void) { return (int32_t)UINT32_C(0x80ef0004); }

// ============================================================================
// 7. v4 additions: Pthread TLS & Once (6), Kernel/POSIX (12), Offline Dialog/NP/Net/HTTP (32)
// ============================================================================

#define SM_SCE_KERNEL_ERROR_ESRCH  ((int32_t)UINT32_C(0x80020003))
#define SM_SCE_KERNEL_ERROR_EFAULT ((int32_t)UINT32_C(0x8002000e))
#define SM_SCE_KERNEL_ERROR_EINVAL ((int32_t)UINT32_C(0x80020016))
#define SM_SCE_KERNEL_ERROR_EAGAIN ((int32_t)UINT32_C(0x80020023))

// --- Pthread TLS keys (256 slots, guest destructor stored safely, never passed to host pthread) ---
#define SM_PTHREAD_KEYS_MAX 256

typedef struct {
    int allocated;
    uint32_t seqno;
    void *guest_destructor;
} SmPthreadKeyEntry;

typedef struct {
    void *value;
    uint32_t seqno;
} SmTlsSlot;

static pthread_mutex_t g_sm_key_lock = PTHREAD_MUTEX_INITIALIZER;
static SmPthreadKeyEntry g_sm_keys[SM_PTHREAD_KEYS_MAX];
static _Thread_local SmTlsSlot g_sm_tls_slots[SM_PTHREAD_KEYS_MAX];

static int32_t sm_pthread_key_create(int32_t *key_out, void *guest_destructor)
{
    if (!key_out) return SM_SCE_KERNEL_ERROR_EINVAL;
    pthread_mutex_lock(&g_sm_key_lock);
    for (int32_t i = 0; i < SM_PTHREAD_KEYS_MAX; ++i) {
        if (!g_sm_keys[i].allocated) {
            g_sm_keys[i].allocated = 1;
            g_sm_keys[i].seqno++;
            if (g_sm_keys[i].seqno == 0) g_sm_keys[i].seqno = 1;
            g_sm_keys[i].guest_destructor = guest_destructor;
            *key_out = i;
            pthread_mutex_unlock(&g_sm_key_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_sm_key_lock);
    return SM_SCE_KERNEL_ERROR_EAGAIN;
}

static int32_t sm_pthread_key_delete(int32_t key)
{
    if (key < 0 || key >= SM_PTHREAD_KEYS_MAX) return SM_SCE_KERNEL_ERROR_EINVAL;
    pthread_mutex_lock(&g_sm_key_lock);
    if (!g_sm_keys[key].allocated) {
        pthread_mutex_unlock(&g_sm_key_lock);
        return SM_SCE_KERNEL_ERROR_EINVAL;
    }
    g_sm_keys[key].allocated = 0;
    g_sm_keys[key].guest_destructor = NULL;
    pthread_mutex_unlock(&g_sm_key_lock);
    return 0;
}

static void *sm_pthread_getspecific(int32_t key)
{
    if (key < 0 || key >= SM_PTHREAD_KEYS_MAX) return NULL;
    uint32_t seq = __atomic_load_n(&g_sm_keys[key].seqno, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&g_sm_keys[key].allocated, __ATOMIC_ACQUIRE)) return NULL;
    if (g_sm_tls_slots[key].seqno != seq) return NULL;
    return g_sm_tls_slots[key].value;
}

static int32_t sm_pthread_setspecific(int32_t key, const void *value)
{
    if (key < 0 || key >= SM_PTHREAD_KEYS_MAX) return SM_SCE_KERNEL_ERROR_EINVAL;
    uint32_t seq = __atomic_load_n(&g_sm_keys[key].seqno, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&g_sm_keys[key].allocated, __ATOMIC_ACQUIRE))
        return SM_SCE_KERNEL_ERROR_EINVAL;
    g_sm_tls_slots[key].seqno = seq;
    g_sm_tls_slots[key].value = (void *)(uintptr_t)value;
    return 0;
}

// --- scePthreadOnce: PS4 PthreadOnce { atomic_uint state; void *mutex; } ---
// state: 0 = NeverDone, 1 = Done, 2 = InProgress
typedef struct {
    atomic_uint state;
    void *mutex;
} SmPthreadOnce;

static int32_t sm_pthread_once(SmPthreadOnce *once_control, void *guest_init_routine)
{
    if (!once_control || !guest_init_routine) return SM_SCE_KERNEL_ERROR_EINVAL;
    for (;;) {
        unsigned st = atomic_load_explicit(&once_control->state, memory_order_acquire);
        if (st == 1u) return 0; // Done
        if (st == 0u) {
            unsigned expected = 0u;
            if (atomic_compare_exchange_strong_explicit(
                    &once_control->state, &expected, 2u,
                    memory_order_acq_rel, memory_order_acquire)) {
                (void)bb_guest_call0(guest_init_routine);
                atomic_store_explicit(&once_control->state, 1u, memory_order_release);
                return 0;
            }
        } else {
            sched_yield();
        }
    }
}

static int32_t sm_pthread_cxa_finalize(void *dso_handle)
{
    (void)dso_handle;
    return 0;
}

// --- Kernel & POSIX ---
static int32_t sm_kernel_mlock(const void *addr, size_t len)
{
    (void)addr; (void)len;
    return 0;
}

static int32_t sm_kernel_get_module_info_from_addr(uintptr_t addr, int32_t flags, void *info)
{
    (void)addr; (void)flags;
    if (!info) return SM_SCE_KERNEL_ERROR_EFAULT;
    // Zero up to st_size (first uint64_t) if valid, else 0x160 bytes max
    uint64_t sz = 0;
    memcpy(&sz, info, sizeof(sz));
    if (sz >= sizeof(uint64_t) && sz <= 0x400) {
        memset(info, 0, (size_t)sz);
        memcpy(info, &sz, sizeof(sz));
    }
    return SM_SCE_KERNEL_ERROR_ESRCH;
}

static int32_t sm_kernel_print_backtrace(int32_t flags)
{
    (void)flags;
    if (g_log) g_log("SM-HLE: sceKernelPrintBacktraceWithModuleInfo called\n");
    return 0;
}

static int32_t sm_kernel_debug_raise_exception(uint32_t error, uint64_t id)
{
    if (g_log) g_log("SM-HLE: sceKernelDebugRaiseException(error=0x%x, id=0x%llx)\n",
                     (unsigned)error, (unsigned long long)id);
    // v6: explicit synced marker (g_log is report(), which fsyncs the SD log).
    if (g_log) g_log("SM-HLE: v6 sceKernelDebugRaiseException/OnReleaseMode(error=0x%x, id=0x%llx) from %p; returning 0\n",
                     (unsigned)error, (unsigned long long)id, __builtin_return_address(0));
    return 0;
}

static int32_t sm_posix_usleep(uint32_t usec)
{
#ifdef __SWITCH__
    svcSleepThread((uint64_t)usec * 1000ull);
#else
    struct timespec ts = { (time_t)(usec / 1000000u), (long)((usec % 1000000u) * 1000u) };
    nanosleep(&ts, NULL);
#endif
    return 0;
}

static int32_t sm_posix_nanosleep(const SmTimespec *req, SmTimespec *rem)
{
    int32_t rc = sm_nanosleep(req, rem);
    if (rc != 0) { set_guest_errno(PS4_EINVAL); return -1; }
    return 0;
}

static __attribute__((noreturn)) void sm_posix_exit(int32_t status)
{
    if (g_log) g_log("STOP guest called _exit(%d)\n", (int)status);
    fflush(stdout);
    fflush(stderr);
    (void)fsync(STDERR_FILENO);
    exit(status);
}

static void *sm_posix_signal(int32_t sig, void *handler)
{
    (void)sig; (void)handler;
    return NULL; // SIG_DFL
}

static int32_t sm_posix_getrusage(int32_t who, void *usage)
{
    (void)who;
    if (!usage) { set_guest_errno(PS4_EFAULT); return -1; }
    memset(usage, 0, 144); // sizeof(struct rusage) on x86-64 FreeBSD/PS4
    return 0;
}

static int32_t sm_elf_phdr_match_addr(const void *info, uintptr_t addr)
{
    (void)info; (void)addr;
    return 0;
}

static int32_t sm_is_signal_return(void)
{
    return 0;
}

// --- Offline Dialogs (SaveDataDialog & NpCommerceDialog) ---
// v30: a real sceSaveDataDialog state machine. In v29 Open() jumped straight to FINISHED.
// Spider-Man's save dialog state machine (eboot 0x1345800) waits for RUNNING after opening a
// progress bar / "Saving..." dialog and, while the status is INITIALIZED or FINISHED, opens the
// dialog again: after the autosave at 551.9 s it called Open + UpdateStatus ~20 million times
// per 5 s, pinning Save Thread at 99% of a core until the end of the run.
// Rules (as shadPS4 / the reference libSceSaveDataDialog):
//   Initialize: NONE -> INITIALIZED. Open: INITIALIZED|FINISHED -> RUNNING.
//   Dialogs that wait for the game to close them (progress bar, "Saving..." system message,
//   user message without buttons) stay RUNNING until sceSaveDataDialogClose.
//   Other dialogs (lists, messages with buttons) finish on the next UpdateStatus with OK.
//   GetResult needs FINISHED. Terminate -> NONE.
static atomic_int g_sm_savedata_dlg_status = 0; // 0=NONE, 1=INITIALIZED, 2=RUNNING, 3=FINISHED
static atomic_int g_sm_npcommerce_dlg_status = 0;
static pthread_mutex_t g_sm_sdd_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_sm_sdd_until_close;   // running dialog stays up until sceSaveDataDialogClose
static int32_t g_sm_sdd_mode;      // mode of the last opened dialog
static int32_t g_sm_sdd_result;    // SceSaveDataDialogResult.result
static int32_t g_sm_sdd_button;    // SceSaveDataDialogResult.buttonId
static unsigned g_sm_sdd_logs;
static uint64_t g_sm_sdd_opens, g_sm_sdd_updates, g_sm_sdd_rapid_opens;
static struct timespec g_sm_sdd_last_open;

#define SM_CDLG_ERROR_NOT_INITIALIZED ((int32_t)UINT32_C(0x80b80003))
#define SM_CDLG_ERROR_ALREADY_INITIALIZED ((int32_t)UINT32_C(0x80b80004))
#define SM_CDLG_ERROR_NOT_FINISHED ((int32_t)UINT32_C(0x80b80005))
#define SM_CDLG_ERROR_INVALID_STATE ((int32_t)UINT32_C(0x80b80006))
// ARG_NULL is 0x80b8000d (0x80b80008 is BUSY)
#define SM_CDLG_ERROR_ARG_NULL ((int32_t)UINT32_C(0x80b8000d))
#define SM_CDLG_ERROR_NOT_RUNNING ((int32_t)UINT32_C(0x80b8000b))

static void sm_sdd_log(const char *what, int32_t rc)
{
    if (g_sm_sdd_logs >= 48) return;
    ++g_sm_sdd_logs;
    if (g_log) g_log("v30: sceSaveDataDialog %s -> 0x%x (status %d, mode %d, opens %llu, updates %llu)%s\n",
                     what, (unsigned)rc, atomic_load(&g_sm_savedata_dlg_status), (int)g_sm_sdd_mode,
                     (unsigned long long)g_sm_sdd_opens, (unsigned long long)g_sm_sdd_updates,
                     g_sm_sdd_logs == 48 ? " (further dialog calls not logged)" : "");
}

// Reads a 32-bit field of a guest structure (plain load: the game owns the memory).
static int32_t sm_sdd_read32(const void *base, size_t offset, int32_t fallback)
{
    int32_t v;
    if (!base) return fallback;
    memcpy(&v, (const uint8_t *)base + offset, sizeof(v));
    return v;
}

static int32_t sm_savedata_dialog_init(void)
{
    pthread_mutex_lock(&g_sm_sdd_lock);
    int32_t rc = 0;
    if (atomic_load(&g_sm_savedata_dlg_status) != 0) {
        rc = SM_CDLG_ERROR_ALREADY_INITIALIZED;
    } else {
        atomic_store(&g_sm_savedata_dlg_status, 1);
        g_sm_sdd_until_close = 0;
    }
    sm_sdd_log("Initialize", rc);
    pthread_mutex_unlock(&g_sm_sdd_lock);
    return rc;
}

static int32_t sm_savedata_dialog_open(const void *param)
{
    // Safety net: an Open repeated within 2 ms of the previous one sleeps 1 ms, so a game loop
    // that re-opens the dialog in a tight loop can never pin a core.
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t gap_us = (int64_t)(now.tv_sec - g_sm_sdd_last_open.tv_sec) * 1000000 +
                     (now.tv_nsec - g_sm_sdd_last_open.tv_nsec) / 1000;
    if (g_sm_sdd_opens && gap_us >= 0 && gap_us < 2000) {
        if (g_sm_sdd_rapid_opens++ == 1000 && g_log)
            g_log("v30: sceSaveDataDialog Open repeated rapidly %llu times: sleeping 1 ms per call\n",
                  (unsigned long long)g_sm_sdd_rapid_opens);
        sm_posix_usleep(1000);
        clock_gettime(CLOCK_MONOTONIC, &now);
    }
    g_sm_sdd_last_open = now;

    pthread_mutex_lock(&g_sm_sdd_lock);
    ++g_sm_sdd_opens;
    const int st = atomic_load(&g_sm_savedata_dlg_status);
    int32_t rc = 0;
    if (st != 1 && st != 3) {
        rc = st == 0 ? SM_CDLG_ERROR_NOT_INITIALIZED : SM_CDLG_ERROR_INVALID_STATE;
    } else if (!param) {
        rc = SM_CDLG_ERROR_ARG_NULL;
    } else {
        // SceSaveDataDialogParam: baseParam (0x30), size @0x30, mode @0x34, dispType @0x38,
        // items @0x48, userMsgParam @0x50, sysMsgParam @0x58.
        const int32_t mode = sm_sdd_read32(param, 0x34, 0);
        int until_close = 0;
        if (mode == 5) {
            until_close = 1; // progress bar
        } else if (mode == 3) {
            const uint64_t sys = *(const uint64_t *)(const void *)((const uint8_t *)param + 0x58);
            until_close = sys && sm_sdd_read32((const void *)(uintptr_t)sys, 0, 0) == 5; // SAVING
        } else if (mode == 2) {
            const uint64_t user = *(const uint64_t *)(const void *)((const uint8_t *)param + 0x50);
            until_close = user && sm_sdd_read32((const void *)(uintptr_t)user, 0, 0) == 2; // no buttons
        }
        g_sm_sdd_mode = mode;
        g_sm_sdd_until_close = until_close;
        g_sm_sdd_result = 0;
        g_sm_sdd_button = 0;
        atomic_store(&g_sm_savedata_dlg_status, 2);
    }
    sm_sdd_log(g_sm_sdd_until_close && rc == 0 ? "Open (RUNNING, until Close)" : "Open (RUNNING)", rc);
    pthread_mutex_unlock(&g_sm_sdd_lock);
    return rc;
}

static int32_t sm_savedata_dialog_terminate(void)
{
    pthread_mutex_lock(&g_sm_sdd_lock);
    int32_t rc = 0;
    if (atomic_load(&g_sm_savedata_dlg_status) == 0) {
        rc = SM_CDLG_ERROR_NOT_INITIALIZED;
    } else {
        atomic_store(&g_sm_savedata_dlg_status, 0);
        g_sm_sdd_until_close = 0;
    }
    sm_sdd_log("Terminate", rc);
    pthread_mutex_unlock(&g_sm_sdd_lock);
    return rc;
}

static int32_t sm_savedata_dialog_update_status(void)
{
    pthread_mutex_lock(&g_sm_sdd_lock);
    ++g_sm_sdd_updates;
    if (atomic_load(&g_sm_savedata_dlg_status) == 2 && !g_sm_sdd_until_close) {
        // Automatic answer: OK on the affirmative button.
        g_sm_sdd_result = 0;
        // Spider-Man accepts a finished dialog only when buttonId == 1 (OK), lists included
        // (eboot 0x134614a, 0x13486df), so lists report OK too.
        g_sm_sdd_button = 1;
        atomic_store(&g_sm_savedata_dlg_status, 3);
        sm_sdd_log("UpdateStatus -> FINISHED (auto OK)", 3);
    }
    const int32_t st = atomic_load(&g_sm_savedata_dlg_status);
    pthread_mutex_unlock(&g_sm_sdd_lock);
    return st;
}

static __attribute__((unused)) int32_t sm_savedata_dialog_get_status(void)
{
    return atomic_load(&g_sm_savedata_dlg_status);
}

// sceSaveDataDialogClose: the game dismisses a progress bar / "Saving..." dialog.
static int32_t sm_savedata_dialog_close(const void *param)
{
    (void)param;
    pthread_mutex_lock(&g_sm_sdd_lock);
    int32_t rc = 0;
    if (atomic_load(&g_sm_savedata_dlg_status) != 2) {
        rc = SM_CDLG_ERROR_NOT_RUNNING;
    } else {
        g_sm_sdd_result = 0;
        g_sm_sdd_button = 0; // closed by the application: no button
        g_sm_sdd_until_close = 0;
        atomic_store(&g_sm_savedata_dlg_status, 3);
    }
    sm_sdd_log("Close -> FINISHED", rc);
    pthread_mutex_unlock(&g_sm_sdd_lock);
    return rc;
}

static int32_t sm_savedata_dialog_get_result(void *res)
{
    pthread_mutex_lock(&g_sm_sdd_lock);
    int32_t rc = 0;
    if (!res) {
        rc = SM_CDLG_ERROR_ARG_NULL;
    } else if (atomic_load(&g_sm_savedata_dlg_status) != 3) {
        rc = SM_CDLG_ERROR_NOT_FINISHED;
    } else {
        // SceSaveDataDialogResult: mode @0, result @4, buttonId @8. dirName/param are caller
        // buffers and are left as they are.
        const int32_t mode = g_sm_sdd_mode;
        memcpy((uint8_t *)res + 0, &mode, 4);
        memcpy((uint8_t *)res + 4, &g_sm_sdd_result, 4);
        memcpy((uint8_t *)res + 8, &g_sm_sdd_button, 4);
    }
    sm_sdd_log("GetResult", rc);
    pthread_mutex_unlock(&g_sm_sdd_lock);
    return rc;
}

static int32_t sm_npcommerce_dialog_init(void)
{
    LOG_ONCE(npcdlg_init, "sceNpCommerceDialogInitialize -> 0 (offline stub)");
    atomic_store(&g_sm_npcommerce_dlg_status, 1);
    return 0;
}
static int32_t sm_npcommerce_dialog_open(const void *param)
{
    (void)param;
    LOG_ONCE(npcdlg_open, "sceNpCommerceDialogOpen -> FINISHED (offline stub)");
    atomic_store(&g_sm_npcommerce_dlg_status, 3);
    return 0;
}
static int32_t sm_npcommerce_dialog_terminate(void)
{
    atomic_store(&g_sm_npcommerce_dlg_status, 0);
    return 0;
}
static int32_t sm_npcommerce_dialog_update_status(void)
{
    return atomic_load(&g_sm_npcommerce_dlg_status);
}

// --- Offline NP / NetCtl / Net / HTTP ---
static int32_t sm_np_get_np_id(int32_t user_id, void *np_id)
{
    (void)user_id; (void)np_id;
    LOG_ONCE(npid, "sceNpGetNpId -> SCE_NP_ERROR_SIGNED_OUT (offline)");
    return (int32_t)UINT32_C(0x80550006); // ORBIS_NP_ERROR_SIGNED_OUT
}

static int32_t sm_netctl_get_info(int32_t code, void *info)
{
    (void)code; (void)info;
    LOG_ONCE(netctl_info, "sceNetCtlGetInfo -> SCE_NET_CTL_ERROR_NOT_CONNECTED (offline)");
    return (int32_t)UINT32_C(0x80412108); // SCE_NET_CTL_ERROR_NOT_CONNECTED
}

static uint16_t sm_net_htons(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

static int32_t sm_net_socket_close(int32_t s)
{
    (void)s;
    return 0;
}

static int32_t sm_net_offline_fail(void)
{
    LOG_ONCE(scenet, "libSceNet offline stub -> SCE_NET_ERROR_ENETDOWN");
    return (int32_t)UINT32_C(0x80410132); // SCE_NET_ERROR_ENETDOWN
}

static int32_t sm_http_delete_ok(int32_t id)
{
    (void)id;
    return 0;
}

// ============================================================================
// Resolver table
// ============================================================================

#define SM_EXP(id, fn) if (bb_nid_eq(nid, id)) return (uintptr_t)(fn)

uintptr_t sm_switch_hle_resolve(const char *nid, int is_data)
{
    if (!nid || is_data) return 0;

    // 8 MISSING libkernel
    SM_EXP("m5-2bsNfv7s", sm_pthread_condattr_init);
    SM_EXP("waPcxYiR3WA", sm_pthread_condattr_destroy);
    SM_EXP("How7B8Oet6k", sm_pthread_getname);
    SM_EXP("P41kTWUS3EI", sm_pthread_getschedparam);
    SM_EXP("oIRFTjoILbg", sm_pthread_setschedparam);
    SM_EXP("-YTW+qXc3CQ", sm_internal_mem_get_module_segment_info);
    SM_EXP("py6L8jiVAN8", sm_get_sanitizer_malloc_replace_ext);
    SM_EXP("bnZxYgAFeA0", sm_get_sanitizer_new_replace_ext);

    // libkernel event flags & system
    SM_EXP("BpFoboUJoZU", sm_create_event_flag);
    SM_EXP("8mql9OcQnd4", sm_delete_event_flag);
    SM_EXP("IOnSvHzqu6A", sm_set_event_flag);
    SM_EXP("JTvBflhYazQ", sm_wait_event_flag);
    SM_EXP("wzvqT4UqKX8", sm_load_start_module);
    SM_EXP("LwG8g3niqwA", sm_dlsym);
    SM_EXP("1j3S3n-tTW4", sm_get_tsc_frequency);
    SM_EXP("WslcK1FQcGI", sm_is_neo_mode);
    SM_EXP("jh+8XiK4LeE", sm_is_asan_enabled);
    SM_EXP("yDBwVAolDgg", sm_is_stack);
    SM_EXP("9bfdLIyuwCY", sm_mtypeprotect);
    SM_EXP("BohYr-F7-is", sm_set_prt_aperture);
    SM_EXP("RpQJJVKTiFM", sm_get_module_info_for_unwind);
    SM_EXP("NhpspxdjEKU", sm_nanosleep);
    SM_EXP("-o5uEDpN+oY", sm_convert_utc_to_localtime);
    SM_EXP("0NTHN1NKONI", sm_convert_localtime_to_utc);
    SM_EXP("Tz4RNUCBbGI", sm_rtld_atexit_inc);
    SM_EXP("8OnWXlgQlvo", sm_rtld_atexit_dec);
    SM_EXP("pB-yGZ2nQ9o", sm_set_thread_atexit_count);
    SM_EXP("WhCc1w3EhSI", sm_set_thread_atexit_report);
    SM_EXP("rNhWz+lvOMU", sm_set_thread_dtors);

    // libScePosix: semaphores, pthread, inet, offline sockets
    SM_EXP("pDuPEf3m4fI", sm_sem_init);
    SM_EXP("cDW233RAwWo", sm_sem_destroy);
    SM_EXP("IKP8typ0QUk", sm_sem_post);
    SM_EXP("YCV5dGGBcCo", sm_sem_wait);
    SM_EXP("w5IHyvahg-o", sm_sem_timedwait);
    SM_EXP("7ZlAakEf0Qg", sm_posix_attr_setinheritsched);
    SM_EXP("a2P9wYGeZvc", sm_posix_pthread_setprio);
    SM_EXP("Xs9hdiD7sAA", sm_pthread_setschedparam);
    SM_EXP("B5GmVDKwpn0", sm_posix_pthread_yield);
    SM_EXP("5jRCs2axtr4", sm_inet_ntop);
    SM_EXP("4n51s0zEf0c", sm_inet_pton);
    SM_EXP("3e+4Iv7IJ8U", sm_offline_sock_fail); // accept
    SM_EXP("KuOmgKoqCdY", sm_offline_sock_fail); // bind
    SM_EXP("RenI1lL1WFk", sm_offline_sock_fail); // getsockname
    SM_EXP("pxnCmagrtao", sm_offline_sock_fail); // listen
    SM_EXP("Ez8xjo9UF4E", sm_offline_sock_fail); // recv
    SM_EXP("lUk6wrGXyMw", sm_offline_sock_fail); // recvfrom
    SM_EXP("T8fER+tIGgk", sm_offline_sock_fail); // select
    SM_EXP("fZOeZIOEmLw", sm_offline_sock_fail); // send
    SM_EXP("oBr313PppNE", sm_offline_sock_fail); // sendto
    SM_EXP("fFxGkxF2bVo", sm_offline_sock_fail); // setsockopt
    SM_EXP("TUuiYS2kE8s", sm_offline_sock_fail); // shutdown
    SM_EXP("TU-d9PfIHPM", sm_offline_sock_fail); // socket

    // RTC, SystemService, AppContent, LibcInternalExt, Sysmodule
    SM_EXP("8lfvnRMqwEM", sm_rtc_get_current_clock);
    SM_EXP("1n37q1Bvc5Y", sm_sysservice_get_safe_area);
    SM_EXP("VANhIWcqYak", sm_appcontent_addcont_mount);
    SM_EXP("3rHWaV-1KC4", sm_appcontent_addcont_unmount);
    SM_EXP("NWtTN10cJzE", sm_libc_heap_get_trace_info);
    SM_EXP("hHrGoGoNf+s", sm_sysmodule_load_internal_with_arg);

    // Offline stubs: NpTus (9), NpManager (2), NpTrophy (2)
    SM_EXP("1n-dGukBgnY", sm_stub_ok_nptus);
    SM_EXP("3bh2aBvvmvM", sm_stub_ok_nptus);
    SM_EXP("6-+Yqc-NppQ", sm_stub_ok_nptus);
    SM_EXP("H3uq7x0sZOI", sm_stub_ok_nptus);
    SM_EXP("CcIH40dYS88", sm_stub_ok_nptus);
    SM_EXP("xzG8mG9YlKY", sm_stub_ok_nptus);
    SM_EXP("wrImtTqUSGM", sm_stub_ok_nptus);
    SM_EXP("t7b6dmpQNiI", sm_stub_ok_nptus);
    SM_EXP("4u58d6g6uwU", sm_stub_ok_nptus);
    SM_EXP("rbknaUjpqWo", sm_np_get_account_id_a);
    SM_EXP("Oad3rvY-NJQ", sm_np_has_signed_up);
    SM_EXP("cqGkYAN-gRw", sm_trophy_capture_screenshot);
    SM_EXP("LHuSmO3SLd8", sm_trophy_get_unlock_state);

    // PlayGo (6) + PlayGoDialog (5)
    SM_EXP("Uco1I0dlDi8", sm_playgo_ok);
    SM_EXP("3OMbYZBaa50", sm_playgo_get_lang_mask);
    SM_EXP("Nn7zKwnA5q0", sm_playgo_get_todo_list);
    SM_EXP("-Q1-u1a7p0g", sm_playgo_ok);
    SM_EXP("LosLlHOpNqQ", sm_playgo_ok);
    SM_EXP("MPe0EeBGM-E", sm_playgo_ok);
    SM_EXP("fbigNQiZpm0", sm_playgo_dialog_ok);
    SM_EXP("fECamTJKpsM", sm_playgo_dialog_ok);
    SM_EXP("kHd72ukqbxw", sm_playgo_dialog_ok);
    SM_EXP("okgIGdr5Iz0", sm_playgo_dialog_ok);
    SM_EXP("Yb60K7BST48", sm_playgo_dialog_status);

    // SaveDataDialog (4), Http (3), Move (2)
    SM_EXP("fH46Lag88XY", sm_savedata_dialog_close);
    SM_EXP("yEiJ-qqr6Cg", sm_savedata_dialog_get_result);
    SM_EXP("en7gNVnh878", sm_savedata_dialog_ready);
    SM_EXP("hay1CfTmLyA", sm_savedata_dialog_ok);
    SM_EXP("Kiwv9r4IZCc", sm_http_offline);
    SM_EXP("tsGVru3hCe8", sm_http_offline);
    SM_EXP("aCYPMSUIaP8", sm_http_offline);
    SM_EXP("GWXTyxs4QbE", sm_move_not_connected);
    SM_EXP("IFQwtT2CeY0", sm_move_not_connected);

    // v4: Pthread TLS & Once (6)
    SM_EXP("geDaqgH9lTg", sm_pthread_key_create);
    SM_EXP("PrdHuuDekhY", sm_pthread_key_delete);
    SM_EXP("eoht7mQOCmo", sm_pthread_getspecific);
    SM_EXP("+BzXYkqYeLE", sm_pthread_setspecific);
    SM_EXP("14bOACANTBo", sm_pthread_once);
    SM_EXP("kbw4UHHSYy0", sm_pthread_cxa_finalize);

    // v4: Kernel & POSIX (12; mkdir/rename/_read in bb_switch_file.c, sceKernelBatchMap in bb_switch_ps4mem.c)
    SM_EXP("3k6kx-zOOSQ", sm_kernel_mlock);
    SM_EXP("f7KBOafysXo", sm_kernel_get_module_info_from_addr);
    SM_EXP("Wl2o5hOVZdw", sm_kernel_print_backtrace);
    SM_EXP("OMDRKKAZ8I4", sm_kernel_debug_raise_exception);
    SM_EXP("zE-wXIZjLoM", sm_kernel_debug_raise_exception);
    SM_EXP("QcteRwbsnV0", sm_posix_usleep);
    SM_EXP("yS8U2TGCe1A", sm_posix_nanosleep);
    SM_EXP("6Z83sYWFlA8", sm_posix_exit);
    SM_EXP("VADc3MNQ3cM", sm_posix_signal);
    SM_EXP("hHlZQUnlxSM", sm_posix_getrusage);
    SM_EXP("Fjc4-n1+y2g", sm_elf_phdr_match_addr);
    SM_EXP("crb5j7mkk1c", sm_is_signal_return);

    // v4: Offline Dialog / NP / NetCtl / Net / HTTP (32)
    SM_EXP("s9e3+YpRnzw", sm_savedata_dialog_init);
    SM_EXP("4tPhsP6FpDI", sm_savedata_dialog_open);
    SM_EXP("YuH2FA7azqQ", sm_savedata_dialog_terminate);
    SM_EXP("KK3Bdg1RWK0", sm_savedata_dialog_update_status);
    SM_EXP("0aR2aWmQal4", sm_npcommerce_dialog_init);
    SM_EXP("DfSCDRA3EjY", sm_npcommerce_dialog_open);
    SM_EXP("m-I92Ab50W8", sm_npcommerce_dialog_terminate);
    SM_EXP("LR5cwFMMCVE", sm_npcommerce_dialog_update_status);
    SM_EXP("p-o74CnoNzY", sm_np_get_np_id);
    SM_EXP("obuxdTiwkF8", sm_netctl_get_info);
    SM_EXP("iWQWrwiSt8A", sm_net_htons);
    SM_EXP("Rbvt+5Y2iEw", sm_net_htons); // sceNetNtohs (identical 16-bit swap)
    SM_EXP("8Kcp5d-q1Uo", sm_inet_pton); // sceNetInetPton
    SM_EXP("45ggEzakPJQ", sm_net_socket_close);
    SM_EXP("OXXX4mUk3uk", sm_net_offline_fail); // sceNetConnect
    SM_EXP("9wO9XrMsNhc", sm_net_offline_fail); // sceNetRecv
    SM_EXP("Q4qBuN-c0ZM", sm_net_offline_fail); // sceNetSocket
    SM_EXP("PIWqhn9oSxc", sm_net_offline_fail); // sceNetAccept
    SM_EXP("bErx49PgxyY", sm_net_offline_fail); // sceNetBind
    SM_EXP("ZVw46bsasAk", sm_net_offline_fail); // sceNetEpollControl
    SM_EXP("hoOAofhhRvE", sm_net_offline_fail); // sceNetGetsockname
    SM_EXP("kOj1HiAGE54", sm_net_offline_fail); // sceNetListen
    SM_EXP("304ooNZxWDY", sm_net_offline_fail); // sceNetRecvfrom
    SM_EXP("beRjXBn-z+o", sm_net_offline_fail); // sceNetSend
    SM_EXP("gvD1greCu0A", sm_net_offline_fail); // sceNetSendto
    SM_EXP("2mKX2Spso7I", sm_net_offline_fail); // sceNetSetsockopt
    SM_EXP("P6A3ytpsiYc", sm_http_delete_ok);   // sceHttpDeleteConnection
    SM_EXP("qe7oZ+v4PWA", sm_http_delete_ok);   // sceHttpDeleteRequest
    SM_EXP("0a2TBNfE3BU", sm_http_offline);     // sceHttpGetStatusCode
    SM_EXP("P5pdoykPYTk", sm_http_offline);     // sceHttpReadData
    SM_EXP("1e2BNwI-XzE", sm_http_offline);     // sceHttpSendRequest
    SM_EXP("PTiFIUxCpJc", sm_http_offline);     // sceHttpSetRequestContentLength

    return 0;
}
#undef SM_EXP
