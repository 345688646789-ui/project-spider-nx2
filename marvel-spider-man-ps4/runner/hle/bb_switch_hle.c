#include "bb_nid.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Switch adaptation of the narrow libc contracts in
// bloodborne-runtime/src/runtime.c (bloodborne-native, GPL-2.0-or-later).
// Only imports with implemented behavior are exported. Unrecognized NIDs
// remain unresolved so the boot runner reports the first missing service.
#include "bb_switch_hle.h"
#include "../thread/bb_leave.h"
#include <cpu/bbcpu.h>

uintptr_t bb_switch_hle_rtc_resolve(const char *nid);

#include <math.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#define GUEST_PROGNAME "eboot.bin" /* basename of the runner's /app0/eboot.bin */
typedef struct {
    uint64_t stack_canary;
    int32_t need_libc_internal;
    char *progname;
    char progname_storage[sizeof(GUEST_PROGNAME)];
} ImportedData;

typedef struct {
    uintptr_t callback;
    void *argument, *dso;
    int with_arg, active;
} ExitHandler;

static BbSwitchHle *active;
static ExitHandler *handlers;
static size_t handler_count, handler_capacity;
static pthread_mutex_t handler_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t np_policy_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t net_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t next_guard_owner = 1;
static _Thread_local uint32_t guard_owner;
static _Thread_local void *tls_blocks[8];
static const void *ctype_tables[3];
static void note_write(void *destination, size_t bytes);

static void diagnostic(const char *message)
{
    if (active && active->log) active->log(message, active->opaque);
    else fputs(message, stderr);
}

static __attribute__((noreturn)) void stop(const char *message, int status)
{
    diagnostic(message);
    exit(status);
}

static int entropy(void *out, size_t bytes)
{
#ifdef __SWITCH__
    randomGet(out, bytes);
    return 0;
#else
    FILE *file = fopen("/dev/urandom", "rb");
    if (!file) return -1;
    int result = fread(out, 1, bytes, file) == bytes ? 0 : -1;
    fclose(file);
    return result;
#endif
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        stop("STOP host monotonic clock failed\n", 21);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void wake_net_waits(void);
static void mark_fast_math(void);

int bb_switch_hle_init(BbSwitchHle *hle, BbSwitchHleAlloc alloc,
                       BbSwitchHleGuestCall guest_call, BbSwitchHleLog log,
                       BbSwitchHleWritten written, void *opaque,
                       int init_env_is_ret)
{
    static int waker_added;
    if (!waker_added) {
        waker_added = 1;
        bb_leave_add_waker(wake_net_waits);
        mark_fast_math();
    }
    if (!hle || !alloc || !guest_call || active) return -1;
    memset(hle, 0, sizeof(*hle));
    hle->alloc = alloc;
    hle->guest_call = guest_call;
    hle->log = log;
    hle->written = written;
    hle->opaque = opaque;
    hle->init_env_is_ret = !!init_env_is_ret;
    hle->imported_data = alloc(sizeof(ImportedData), opaque);
    if (!hle->imported_data) return -1;
    uint64_t canary;
    if (entropy(&canary, sizeof(canary))) return -1;
    ImportedData *data = hle->imported_data;
    *data = (ImportedData){.stack_canary = canary & ~UINT64_C(255),
                           .need_libc_internal = 1,
                           .progname = data->progname_storage,
                           .progname_storage = GUEST_PROGNAME};
    active = hle;
    hle->process_start_ns = monotonic_ns();
    return 0;
}

int bb_switch_hle_set_module_tls(BbSwitchHle *hle, unsigned module,
                                 const void *data, uint64_t filesz,
                                 uint64_t memsz)
{
    if (!hle || hle != active || module < 2 || module >= 8 ||
        !data || filesz > memsz || memsz > (256u << 20) ||
        hle->tls[module].data) return -1;
    hle->tls[module] = (BbSwitchHleTlsModule){data, filesz, memsz};
    return 0;
}

void bb_switch_hle_set_procparam(BbSwitchHle *hle, void *procparam)
{
    if (hle == active) hle->procparam = procparam;
}

int bb_switch_hle_set_content_profile(BbSwitchHle *hle,
                                      const uint32_t values[5])
{
    if (hle != active || !values || hle->content_configured ||
        (values[0] != 1 && values[0] != 3)) return -1;
    memcpy(hle->content_profile, values, sizeof(hle->content_profile));
    hle->content_configured = 1;
    return 0;
}

int bb_switch_hle_set_addon(BbSwitchHle *hle, const char *label)
{
    if (hle != active || !label || strlen(label) >= sizeof(hle->addon_label)) return -1;
    strcpy(hle->addon_label, label);
    return 0;
}

// Offline single-user contracts from bloodborne-runtime/src/runtime_services.c.
// User 1 stays logged in for the process lifetime, including across service
// terminate/initialize calls. There is one login notification for the process.
enum { LOCAL_USER_ID = 1 };
#define USER_INVALID_ARGUMENT ((int32_t)0x80960005)
#define USER_NO_EVENT ((int32_t)0x80960007)
#define USER_BUFFER_TOO_SHORT ((int32_t)0x8096000a)
static _Atomic int user_login_event_pending = 1;

static int32_t user_initialize(const void *params)
{
    (void)params;
    return 0;
}

static int32_t user_terminate(void)
{
    return 0;
}

static int32_t user_initial(int32_t *id)
{
    if (!id) return USER_INVALID_ARGUMENT;
    *id = LOCAL_USER_ID;
    note_write(id, sizeof(*id));
    return 0;
}

static int32_t user_list(int32_t *ids)
{
    if (!ids) return USER_INVALID_ARGUMENT;
    const int32_t users[4] = {LOCAL_USER_ID, -1, -1, -1};
    memcpy(ids, users, sizeof(users));
    note_write(ids, sizeof(users));
    return 0;
}

static int32_t user_name(int32_t id, char *name, uint64_t capacity)
{
    if (id != LOCAL_USER_ID || !name) return USER_INVALID_ARGUMENT;
    const char *value = getenv("BB_USER_NAME");
    if (!value) value = "Hunter";
    size_t size = strlen(value) + 1;
    if (size > capacity) return USER_BUFFER_TOO_SHORT;
    memcpy(name, value, size);
    note_write(name, size);
    return 0;
}

static int32_t user_event(int32_t *event)
{
    if (!event) return USER_INVALID_ARGUMENT;
    if (!atomic_exchange(&user_login_event_pending, 0)) return USER_NO_EVENT;
    event[0] = 0; // LOGIN
    event[1] = LOCAL_USER_ID;
    pthread_mutex_lock(&np_policy_lock);
    active->np_login_notification = 1; // The local user remains signed out of PSN.
    pthread_mutex_unlock(&np_policy_lock);
    note_write(event, 2 * sizeof(*event));
    return 0;
}

// The shared dialog service's initialization is idempotent in the pinned
// runtime. No window or dialog result is produced by this entry point.
static int32_t common_dialog_initialize(void)
{
    __atomic_store_n(&active->common_dialog_initialized, 1, __ATOMIC_RELAXED);
    return 0;
}

// Process-local libSceNet lifecycle. The offline backend needs no host sockets.
#define NET_ERROR(number) ((int32_t)(UINT32_C(0x80410100) + (number)))

static void net_release_epolls(void);

static int32_t net_init(void)
{
    pthread_mutex_lock(&net_lock);
    active->net_initialized = 1;
    pthread_mutex_unlock(&net_lock);
    return 0;
}

static int32_t net_term(void)
{
    pthread_mutex_lock(&net_lock);
    for (size_t i = 0; i < sizeof(active->net_pool_users) / sizeof(unsigned); ++i) {
        if (active->net_pool_users[i]) {
            pthread_mutex_unlock(&net_lock);
            return NET_ERROR(16); // EBUSY: an offline context still owns a pool.
        }
    }
    active->net_initialized = 0;
    net_release_epolls();
    memset(active->net_pool_sizes, 0, sizeof(active->net_pool_sizes));
    pthread_mutex_unlock(&net_lock);
    return 0;
}

// libSceNpManager's 64-bit OrbisNpContentRestriction and age-table ABI.
typedef struct {
    uint64_t size;
    int8_t default_age;
    uint8_t reserved[3];
    int32_t region_count;
    uint64_t regions;
} NpContentRestriction;
_Static_assert(sizeof(NpContentRestriction) == 24, "NP restriction ABI");
_Static_assert(offsetof(NpContentRestriction, regions) == 16, "NP age table pointer");
_Static_assert(sizeof(BbSwitchNpAgeRestriction) == 8, "NP age table entry ABI");
_Static_assert(offsetof(BbSwitchNpAgeRestriction, age) == 4, "NP regional age offset");

static int guest_readable(uintptr_t address, size_t bytes)
{
    return address && address >= active->guest_base && bytes <= active->guest_size &&
           address - active->guest_base <= active->guest_size - bytes;
}

// libSceNet manages a table of offline pool budgets and dependent contexts.
enum { NET_FIRST_POOL_ID = 3000, NET_DEBUG_NAME_MAX = 31 };

static int32_t net_pool_create(const char *name, int32_t size, int32_t flags)
{
    if (name) {
        for (size_t i = 0; ; ++i) {
            if (!guest_readable((uintptr_t)name, i + 1)) return NET_ERROR(14); // EFAULT
            if (!name[i]) break;
            if (i == NET_DEBUG_NAME_MAX) return NET_ERROR(63); // ENAMETOOLONG
        }
    }
    if (flags || size < 4096) return NET_ERROR(22); // EINVAL
    pthread_mutex_lock(&net_lock);
    int32_t result = NET_ERROR(200); // ENOTINIT
    if (active->net_initialized) {
        result = NET_ERROR(23); // ENFILE
        for (size_t i = 0; i < sizeof(active->net_pool_sizes) / sizeof(int32_t); ++i) {
            if (active->net_pool_sizes[i]) continue;
            active->net_pool_sizes[i] = size;
            result = NET_FIRST_POOL_ID + (int32_t)i;
            break;
        }
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

static int32_t netctl_nat_info(void *out)
{
    uint32_t size;
    if (!guest_readable((uintptr_t)out, sizeof(size))) return (int32_t)0x80412107;
    memcpy(&size, out, sizeof(size));
    const uint32_t info[4] = {sizeof(info), 0, 3, 0}; // STUN failed, NAT type 3, no mapped address.
    if (size != sizeof(info)) return (int32_t)0x80412111;
    if (!guest_readable((uintptr_t)out, sizeof(info))) return (int32_t)0x80412107;
    memcpy(out, info, sizeof(info));
    note_write(out, sizeof(info));
    return 0;
}

static int32_t net_pool_destroy(int32_t id)
{
    uint32_t slot = (uint32_t)id - NET_FIRST_POOL_ID;
    pthread_mutex_lock(&net_lock);
    int32_t result = NET_ERROR(200); // ENOTINIT
    if (active->net_initialized) {
        result = NET_ERROR(9); // EBADF
        if (slot < sizeof(active->net_pool_sizes) / sizeof(int32_t) && active->net_pool_sizes[slot]) {
            if (active->net_pool_users[slot]) {
                result = NET_ERROR(66); // ENOTEMPTY
            } else {
                active->net_pool_sizes[slot] = 0;
                result = 0;
            }
        }
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

// SSL and HTTP own separate local workspaces. Context records and their
// network-pool references share net_lock with libSceNet's lifetime operations.
typedef struct BbSwitchWebContext {
    struct BbSwitchWebContext *next, *ssl;
    struct HttpTemplate *templates;
    struct HttpEpoll *epolls;
    union HttpBlock *blocks;
    size_t bytes;
    int32_t id;
    unsigned net_slot, users;
    _Alignas(max_align_t) uint8_t workspace[];
} WebContext;

static WebContext **find_web_context(int32_t id)
{
    WebContext **p = &active->web_contexts;
    while (*p && (*p)->id != id) p = &(*p)->next;
    return p;
}

static WebContext *new_web_context(uint64_t bytes)
{
    if (bytes > SIZE_MAX - sizeof(WebContext) || active->last_web_context_id == INT32_MAX ||
        bytes > active->guest_size - active->web_pool_bytes) return NULL;
    WebContext *ctx = malloc(sizeof(*ctx) + (size_t)bytes);
    if (!ctx) return NULL;
    *ctx = (WebContext){.next = active->web_contexts, .id = ++active->last_web_context_id,
                        .bytes = (size_t)bytes};
    active->web_contexts = ctx;
    active->web_pool_bytes += ctx->bytes;
    return ctx;
}

static void free_web_context(WebContext **link)
{
    WebContext *ctx = *link;
    active->web_pool_bytes -= ctx->bytes;
    *link = ctx->next;
    free(ctx);
}

static int32_t ssl_init(uint64_t bytes)
{
    if (!bytes) return (int32_t)0x8095f007; // SSL invalid argument
    pthread_mutex_lock(&net_lock);
    WebContext *ctx = new_web_context(bytes);
    int32_t id = ctx ? ctx->id : (int32_t)0x8002000c; // kernel ENOMEM
    pthread_mutex_unlock(&net_lock);
    return id;
}

static int32_t ssl_term(int32_t id)
{
    pthread_mutex_lock(&net_lock);
    WebContext **link = find_web_context(id);
    int32_t result = (int32_t)0x8095f007;
    if (*link && !(*link)->ssl) {
        result = (int32_t)0x80020010; // kernel EBUSY
        if (!(*link)->users) {
            free_web_context(link);
            result = 0;
        }
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

static int32_t http_init(int32_t pool_id, int32_t ssl_id, uint64_t bytes)
{
    if (!bytes) return (int32_t)0x80020016; // kernel EINVAL
    uint32_t slot = (uint32_t)pool_id - NET_FIRST_POOL_ID;
    pthread_mutex_lock(&net_lock);
    WebContext *ssl = *find_web_context(ssl_id);
    int32_t result = (int32_t)0x80431100; // HTTP invalid ID
    if (active->net_initialized && slot < sizeof(active->net_pool_sizes) / sizeof(int32_t) &&
        active->net_pool_sizes[slot] && ssl && !ssl->ssl) {
        WebContext *ctx = new_web_context(bytes);
        result = (int32_t)0x80431022; // HTTP out of memory
        if (ctx) {
            ctx->net_slot = slot;
            ctx->ssl = ssl;
            ++ssl->users;
            ++active->net_pool_users[slot];
            ++active->http_context_count;
            result = ctx->id;
        }
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

static void wake_http_waiters(int32_t context, uintptr_t handle, int32_t result);

static int32_t http_term(int32_t id)
{
    pthread_mutex_lock(&net_lock);
    WebContext **link = find_web_context(id);
    int32_t result = active->http_context_count ? (int32_t)0x80431100 : (int32_t)0x80431001;
    if (*link && (*link)->ssl) {
        WebContext *ctx = *link;
        wake_http_waiters(ctx->id, 0, 0);
        --ctx->ssl->users;
        --active->net_pool_users[ctx->net_slot];
        --active->http_context_count;
        free_web_context(link);
        result = 0;
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

#include "bb_switch_http_template.inc"
#include "bb_switch_ajm.inc"
#include "bb_switch_np_offline.inc"
#include "bb_switch_trophy.inc"
#include "bb_switch_net_epoll.inc"
#include "bb_switch_http_epoll.inc"
// Leaving for the launcher: the network waits wake to find the leave (bb_leave.h).
static void wake_net_waits(void)
{
    pthread_mutex_lock(&net_lock);
    pthread_cond_broadcast(&net_epoll_changed);
    pthread_cond_broadcast(&http_wait_changed);
    pthread_mutex_unlock(&net_lock);
}
#include "bb_switch_playgo.inc"
#include "bb_switch_ime.inc"

static int32_t np_set_content_restriction(const void *arg)
{
    const int32_t invalid = (int32_t)0x80550003; // SCE_NP_ERROR_INVALID_ARGUMENT
    if (!guest_readable((uintptr_t)arg, sizeof(uint64_t))) return invalid;
    uint64_t size;
    memcpy(&size, arg, sizeof(size));
    if (size != sizeof(NpContentRestriction)) return (int32_t)0x80550011;
    if (!guest_readable((uintptr_t)arg, sizeof(NpContentRestriction))) return invalid;
    NpContentRestriction input;
    memcpy(&input, arg, sizeof(input));
    if (input.default_age < 0 || input.region_count < 0 ||
        input.region_count > BB_NP_MAX_REGIONS) return invalid;
    size_t bytes = (size_t)input.region_count * sizeof(BbSwitchNpAgeRestriction);
    if (bytes && !guest_readable(input.regions, bytes)) return invalid;

    // The application owns the input and can release it as soon as we return.
    pthread_mutex_lock(&np_policy_lock);
    active->np_content_policy = (BbSwitchNpContentPolicy){
        .default_age = input.default_age, .region_count = input.region_count};
    if (bytes) memcpy(active->np_content_policy.regions, (const void *)input.regions, bytes);
    active->np_content_policy_set = 1;
    pthread_mutex_unlock(&np_policy_lock);
    if (active->log) {
        char message[96];
        snprintf(message, sizeof(message), "NP content policy registered: default age %d, %d regional entries\n",
                 (int)input.default_age, (int)input.region_count);
        active->log(message, active->opaque);
    }
    return 0;
}

int bb_switch_hle_get_np_content_policy(const BbSwitchHle *hle, BbSwitchNpContentPolicy *out)
{
    if (!hle || hle != active || !out) return 0;
    pthread_mutex_lock(&np_policy_lock);
    int registered = hle->np_content_policy_set;
    if (registered) *out = hle->np_content_policy;
    pthread_mutex_unlock(&np_policy_lock);
    return registered;
}

// Language and the confirm-button assignment used by the offline menu.
static int32_t system_param_int(int32_t id, int32_t *out)
{
    if (!out) return (int32_t)0x80a10003;
    int32_t value;
    if (id == 1) {
        const char *language = getenv("BB_LANGUAGE");
        value = language ? atoi(language) : 1;
    } else if (id == 1000) {
        value = 1; // Cross confirms in this runner's controller mapping.
    } else if (id == 2) {
        value = 0; // v30: DATE_FORMAT YYYYMMDD
    } else if (id == 3) {
        value = 1; // v30: TIME_FORMAT 24HOUR
    } else if (id == 4) {
        value = 0; // v30: TIME_ZONE, UTC offset in minutes
    } else if (id == 5) {
        value = 0; // v30: SUMMERTIME off
    } else {
        // v30: never stop the game for a system parameter we do not know (v29 stopped with
        // exit(21) on DATE_FORMAT=2 from the Continue/Load screen, fault-034).
        value = 0;
        fprintf(stderr, "HLE: v30 unknown system parameter %d -> 0\n", (int)id);
    }
    memcpy(out, &value, sizeof(value));
    note_write(out, sizeof(value));
    return 0;
}

static int32_t system_get_status(void *out)
{
    // The pinned PS4 runtime writes the 12-byte status prefix. The local
    // game stays in the foreground with no PS4 shell, VR or broadcast UI.
    const uint8_t status[12] = {0};
    if (!guest_readable((uintptr_t)out, sizeof(status))) return (int32_t)0x80a10003;
    memcpy(out, status, sizeof(status));
    note_write(out, sizeof(status));
    return 0;
}

static int32_t system_receive_event(void *event)
{
    (void)event;
    return (int32_t)0x80a10004; // The offline session has no pending PS4 shell events.
}

static int32_t system_hide_splash(void)
{
    if (!__atomic_exchange_n(&active->system_splash_hidden, 1, __ATOMIC_ACQ_REL))
        diagnostic("SystemService: guest dismissed the PS4 startup splash\n");
    return 0;
}

// Offline AppContent behavior follows bloodborne-runtime/src/runtime_content.c.
// Sysmodule load succeeds only for this implemented module (0xb4) and the IME dialog.
#define CONTENT_INVALID_ID ((int32_t)0x805a1000)
#define CONTENT_NOT_LOADED ((int32_t)0x805a1001)
#define CONTENT_PARAMETER ((int32_t)0x80d90002)
#define CONTENT_BUSY ((int32_t)0x80d90003)
#define CONTENT_UNSUPPORTED ((int32_t)0x8002004e) // FreeBSD ENOSYS

// The on-screen keyboard dialog's module (libSceImeDialog, 0x96) loads too: it is implemented on
// the Switch keyboard (bb_switch_ime.inc), and refusing it makes "Enter Name" ignore the confirm
// button. Other modules stay refused: a module the port lacks would send the game into unported
// imports.
#define SYSMODULE_IME_DIALOG 0x96
static uint32_t ime_module_refs;

// v11: every sceSysmoduleLoadModule ID that Spider-Man's eboot passes (audited: 10 direct call
// sites, IDs are immediates) succeeds offline. Names from shadPS4 sysmodule_table.h.
// 0x17 is libSceXml (NOT HTTP: libSceHttp is the internal ID 0x8000000a).
static const struct { uint16_t id; const char *name; } offline_modules[] = {
    {0x17, "libSceXml"},
    {0x2c, "libSceNpTus"},
    {0x83, "libScePlayGo"},
    {0xa0, "libSceSaveDataDialog"},
    {0xa8, "libSceNpCommerce"},
    {0xad, "libSceNpTrophy"},
    {0xf1, "libScePlayGoDialog"},
};
static uint32_t offline_module_refs[sizeof(offline_modules) / sizeof(offline_modules[0])];

static int offline_module_index(uint16_t id)
{
    for (size_t i = 0; i < sizeof(offline_modules) / sizeof(offline_modules[0]); ++i)
        if (offline_modules[i].id == id) return (int)i;
    return -1;
}

static int32_t module_load(uint16_t id)
{
    if (!id) return CONTENT_INVALID_ID;
    if (id == SYSMODULE_IME_DIALOG) {
        __atomic_add_fetch(&ime_module_refs, 1, __ATOMIC_RELAXED);
        printf("HLE: Sysmodule: load %#x (IME dialog) -> ok\n", (unsigned)id);
        return 0;
    }
    int k = offline_module_index(id);
    if (k >= 0) { // v6 enabled 0xa8; v11 enables every offline-safe module the game loads
        __atomic_add_fetch(&offline_module_refs[k], 1, __ATOMIC_RELAXED);
        printf("HLE: Sysmodule: load %#x (%s, v11 offline ok) -> ok\n", (unsigned)id,
               offline_modules[k].name);
        fflush(stdout);
        return 0;
    }
    if (id != 0xb4 || !active->content_configured) {
        printf("HLE: Sysmodule: load %#x -> unsupported\n", (unsigned)id);
        return CONTENT_UNSUPPORTED;
    }
    if (active->content_refs == UINT32_MAX)
        stop("STOP AppContent reference overflow\n", 21);
    ++active->content_refs;
    printf("HLE: Sysmodule: load %#x (libSceAppContent) -> ok\n", (unsigned)id);
    fflush(stdout);
    return 0;
}

static int32_t module_loaded(uint16_t id)
{
    if (!id) return CONTENT_INVALID_ID;
    if (id == SYSMODULE_IME_DIALOG)
        return __atomic_load_n(&ime_module_refs, __ATOMIC_RELAXED) ? 0 : CONTENT_NOT_LOADED;
    int k = offline_module_index(id);
    if (k >= 0) // v11: report what was really loaded (e.g. 0xa8 before the commerce dialog)
        return __atomic_load_n(&offline_module_refs[k], __ATOMIC_RELAXED) ? 0 : CONTENT_NOT_LOADED;
    return id == 0xb4 && active->content_refs ? 0 : CONTENT_NOT_LOADED;
}

static int32_t module_unload(uint16_t id)
{
    int32_t status = module_loaded(id);
    if (status) return status;
    if (id == SYSMODULE_IME_DIALOG) {
        __atomic_sub_fetch(&ime_module_refs, 1, __ATOMIC_RELAXED);
        return 0;
    }
    int k = offline_module_index(id);
    if (k >= 0) {
        __atomic_sub_fetch(&offline_module_refs[k], 1, __ATOMIC_RELAXED);
        printf("HLE: Sysmodule: unload %#x (%s, v11) -> ok\n", (unsigned)id, offline_modules[k].name);
        fflush(stdout);
        return 0;
    }
    --active->content_refs;
    if (!active->content_refs) active->content_initialized = 0;
    return 0;
}

static int32_t content_init(const unsigned char *init, unsigned char *boot)
{
    if (!active->content_configured || !active->content_refs)
        return CONTENT_NOT_LOADED;
    if (!init || !boot) return CONTENT_PARAMETER;
    if (active->content_initialized) return CONTENT_BUSY;
    for (unsigned i = 0; i < 32; ++i)
        if (init[i]) return CONTENT_PARAMETER;
    memset(boot, 0, 40);
    note_write(boot, 40);
    active->content_initialized = 1;
    return 0;
}

static int32_t content_param_int(uint32_t id, int32_t *out)
{
    if (!active->content_initialized) return CONTENT_NOT_LOADED;
    if (id >= 5 || !out) return CONTENT_PARAMETER;
    memcpy(out, &active->content_profile[id], sizeof(*out));
    note_write(out, sizeof(*out));
    return 0;
}

static int32_t content_addon_list(uint32_t service, void *list,
                                  uint32_t capacity, uint32_t *hits)
{
    if (!active->content_initialized) return CONTENT_NOT_LOADED;
    if (service || ((!capacity || !list) && !hits)) return CONTENT_PARAMETER;
    // The add-on main.c names (The Old Hunters when config.ini old_hunters = on), as a PS4
    // with that DLC bought reports it; none otherwise. An entry is SceAppContentAddcontInfo: the
    // entitlement label (17 bytes and 3 of padding), then the download status. The Old Hunters is
    // an unlock key with no data of its own, so its status is NO_EXTRA_DATA (0); the game reads
    // only the label (its last two digits number the DLC).
    const uint32_t owned = active->addon_label[0] ? 1 : 0;
    uint32_t count = owned;
    if (list && capacity) {
        count = owned < capacity ? owned : capacity;
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t *entry = (uint8_t *)list + (size_t)i * 24;
            memset(entry, 0, 24);
            memcpy(entry, active->addon_label, strlen(active->addon_label));
            note_write(entry, 24);
        }
    }
    if (hits) { *hits = count; note_write(hits, sizeof(*hits)); }
    return 0;
}

typedef struct { int64_t seconds, nanoseconds; } GuestTimespec;
typedef struct { int64_t seconds, microseconds; } GuestTimeval;
typedef struct { int32_t minuteswest, dsttime; } GuestTimezone;

static int clock_id(uint32_t guest_id, clockid_t *host_id)
{
    switch (guest_id) {
    case 0: case 9: case 10: case 13:
        *host_id = CLOCK_REALTIME; return 0;
    case 4: case 5: case 7: case 8: case 11: case 12:
    case 16: case 17: case 18: case 19:
        *host_id = CLOCK_MONOTONIC; return 0;
#ifdef CLOCK_THREAD_CPUTIME_ID
    case 14: *host_id = CLOCK_THREAD_CPUTIME_ID; return 0;
#endif
#ifdef CLOCK_PROCESS_CPUTIME_ID
    case 2: case 15: *host_id = CLOCK_PROCESS_CPUTIME_ID; return 0;
#endif
    default: return -1;
    }
}

static int32_t kernel_clock_gettime(uint32_t id, GuestTimespec *out)
{
    clockid_t host_id;
    if (!out || clock_id(id, &host_id)) return (int32_t)0x80020016;
    struct timespec ts;
    if (clock_gettime(host_id, &ts))
        return (int32_t)0x80020005; // Host clock unavailable: I/O error.
    GuestTimespec value = {ts.tv_sec, id == 13 ? 0 : ts.tv_nsec};
    memcpy(out, &value, sizeof(value));
    note_write(out, sizeof(*out));
    return 0;
}

// The libc entry returns -1 and sets errno in the calling guest's TCB.
static int32_t posix_clock_gettime(uint32_t id, GuestTimespec *out)
{
    int32_t error = 0;
    if (out && !guest_readable((uintptr_t)out, sizeof(*out))) {
        error = 14; // EFAULT
    } else {
        int32_t result = kernel_clock_gettime(id, out);
        if (!result) return 0;
        error = (uint32_t)result & 0xff;
    }
    int32_t *slot = active->errno_slot();
    if (slot) {
        *slot = error;
        note_write(slot, sizeof(*slot));
    }
    return -1;
}

static uint64_t kernel_process_time(void)
{
    return (monotonic_ns() - active->process_start_ns) / 1000;
}

// Preserve the requested interval if a native error has no remainder output.
static int sleep_once(struct timespec *remaining)
{
    struct timespec left;
    if (!nanosleep(remaining, &left)) return 0;
    int error = errno;
    if (error == EINTR) *remaining = left;
    return error;
}

static int32_t kernel_usleep(uint32_t microseconds)
{
    struct timespec remaining = {
        .tv_sec = microseconds / 1000000,
        .tv_nsec = (long)(microseconds % 1000000) * 1000,
    };
    int error;
    do {
        error = sleep_once(&remaining);
    } while (error == EINTR);
    return error ? (int32_t)0x80020005 : 0;
}

static uint32_t posix_sleep(uint32_t seconds)
{
    if (!seconds) return 0;
    struct timespec remaining = { .tv_sec = seconds };
    if (!sleep_once(&remaining)) return 0;
    // The POSIX return value on interruption is the unslept seconds.
    return (uint32_t)remaining.tv_sec + (remaining.tv_nsec != 0);
}

static int32_t guest_gettimeofday(GuestTimeval *out, GuestTimezone *zone)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL))
        stop("STOP host gettimeofday failed\n", 21);
    if (out) {
        out->seconds = tv.tv_sec;
        out->microseconds = tv.tv_usec;
        note_write(out, sizeof(*out));
    }
    if (zone) {
        // The host may run in UTC or local time. Derive the current zone
        // instead of assuming the PS4's or the Switch user's location.
        time_t now = tv.tv_sec;
        struct tm local, utc;
        if (!localtime_r(&now, &local) || !gmtime_r(&now, &utc))
            stop("STOP host timezone conversion failed\n", 21);
        time_t utc_as_local = mktime(&utc);
        if (utc_as_local == (time_t)-1)
            stop("STOP host timezone conversion failed\n", 21);
        zone->minuteswest = (int32_t)((utc_as_local - now) / 60);
        zone->dsttime = local.tm_isdst > 0;
        note_write(zone, sizeof(*zone));
    }
    return 0;
}

static int32_t kernel_gettimeofday(GuestTimeval *out)
{
    if (!out) return (int32_t)0x80020016;
    return guest_gettimeofday(out, NULL);
}

static int32_t kernel_gettimezone(GuestTimezone *zone)
{
    if (!zone) return (int32_t)0x80020016;
    return guest_gettimeofday(NULL, zone);
}

static int32_t guest_getpagesize(void) { return 16384; }
static int32_t guest_sched_yield(void)
{ return sched_yield() ? -1 : 0; }

static void init_env(void)
{
    // The boot preparer has verified that the linked libc export is a bare RET.
}

static int register_handler(ExitHandler value)
{
    pthread_mutex_lock(&handler_lock);
    if (handler_count == handler_capacity) {
        size_t capacity = handler_capacity ? handler_capacity * 2 : 64;
        ExitHandler *next = capacity > 1024 * 1024 ? NULL :
            realloc(handlers, capacity * sizeof(*next));
        if (!next) { pthread_mutex_unlock(&handler_lock); return -1; }
        handlers = next;
        handler_capacity = capacity;
    }
    value.active = 1;
    handlers[handler_count++] = value;
    pthread_mutex_unlock(&handler_lock);
    return 0;
}

static int guest_atexit(uintptr_t callback)
{
    if (!callback) return -1;
    return register_handler((ExitHandler){.callback = callback});
}

static int guest_cxa_atexit(uintptr_t callback, void *argument, void *dso)
{
    if (!callback) return -1;
    return register_handler((ExitHandler){.callback = callback,
                                          .argument = argument, .dso = dso,
                                          .with_arg = 1});
}

void bb_switch_hle_finalize(BbSwitchHle *hle, void *dso)
{
    if (!hle || hle != active) return;
    for (;;) {
        pthread_mutex_lock(&handler_lock);
        size_t i = handler_count;
        while (i && (!handlers[i - 1].active ||
                     (dso && handlers[i - 1].dso != dso))) --i;
        if (!i) { pthread_mutex_unlock(&handler_lock); return; }
        ExitHandler handler = handlers[i - 1];
        handlers[i - 1].active = 0;
        pthread_mutex_unlock(&handler_lock);
        const uint64_t argument = (uintptr_t)handler.argument;
        hle->guest_call(handler.callback, handler.with_arg ? 1 : 0,
                        handler.with_arg ? &argument : NULL, hle->opaque);
    }
}

static void guest_finalize(void *dso) { bb_switch_hle_finalize(active, dso); }

static __attribute__((noreturn)) void guest_exit(int status)
{
    bb_switch_hle_finalize(active, NULL);
    diagnostic("Runtime: guest requested exit\n");
    exit(status);
}

static int guard_acquire(uint64_t *guard)
{
    _Atomic uint64_t *state = (_Atomic uint64_t *)guard;
    if (!guard_owner) guard_owner = atomic_fetch_add(&next_guard_owner, 1);
    for (;;) {
        uint64_t expected = 0;
        if (atomic_load_explicit(state, memory_order_acquire) & 1) return 0;
        if (atomic_compare_exchange_strong_explicit(state, &expected,
                (uint64_t)guard_owner << 32, memory_order_acq_rel,
                memory_order_acquire)) return 1;
        if (expected & 1) return 0;
        if ((uint32_t)(expected >> 32) == guard_owner)
            stop("STOP recursive static initialization\n", 21);
        sched_yield();
    }
}

static void guard_release(uint64_t *guard)
{
    atomic_store_explicit((_Atomic uint64_t *)guard, 1, memory_order_release);
}

static void guard_abort(uint64_t *guard)
{
    atomic_fetch_and_explicit((_Atomic uint64_t *)guard, UINT64_C(0xffffffff),
                              memory_order_release);
}

static __attribute__((noreturn)) void stack_fail(void)
{
    stop("STOP guest stack protector detected corruption\n", 22);
}

static void note_write(void *destination, size_t bytes)
{
    if (active->written && bytes)
        active->written((uintptr_t)destination, bytes, active->opaque);
}

static void *guest_memset(void *d, int v, size_t n)
{ memset(d, v, n); note_write(d, n); return d; }
static void *guest_memcpy(void *d, const void *s, size_t n)
{ memcpy(d, s, n); note_write(d, n); return d; }
static void *guest_memmove(void *d, const void *s, size_t n)
{ memmove(d, s, n); note_write(d, n); return d; }
static int guest_memcmp(const void *a, const void *b, size_t n)
{ return memcmp(a, b, n); }
static size_t guest_strlen(const char *s) { return strlen(s); }
static int guest_strcmp(const char *a, const char *b) { return strcmp(a, b); }
static int guest_strncmp(const char *a, const char *b, size_t n)
{ return strncmp(a, b, n); }
static char *guest_strchr(const char *s, int c) { return strchr(s, c); }
static char *guest_strstr(const char *s, const char *p) { return strstr(s, p); }

static float guest_exp2f(float x) { return exp2f(x); }
static float guest_fmodf(float x, float y) { return fmodf(x, y); }
static float guest_atanf(float x) { return atanf(x); }
static ldiv_t guest_ldiv(long x, long y) { return ldiv(x, y); }
static float guest_powf(float x, float y) { return powf(x, y); }
static float guest_modff(float x, float *whole) { return modff(x, whole); }
static double guest_modf(double x, double *whole) { return modf(x, whole); }
static float guest_expf(float x) { return expf(x); }
static float guest_tanf(float x) { return tanf(x); }
static float guest_atan2f(float y, float x) { return atan2f(y, x); }
static float guest_fsin(float x, unsigned q) { return q ? cosf(x) : sinf(x); }

// PS4 wchar_t is 16 bits, unlike the host's wchar_t.
static size_t guest_wcslen(const uint16_t *s)
{ const uint16_t *p = s; while (*p) ++p; return (size_t)(p - s); }
static uint16_t *guest_wcschr(const uint16_t *s, unsigned c)
{ for (;; ++s) { if (*s == (uint16_t)c) return (uint16_t *)s; if (!*s) return NULL; } }
static uint16_t *guest_wcsrchr(const uint16_t *s, unsigned c)
{ const uint16_t *p = NULL; for (;; ++s) { if (*s == (uint16_t)c) p = s;
  if (!*s) return (uint16_t *)p; } }
static int guest_wcscmp(const uint16_t *a, const uint16_t *b)
{ for (; *a == *b; ++a, ++b) if (!*a) return 0;
  return *a < *b ? -1 : 1; }
static int guest_wmemcmp(const uint16_t *a, const uint16_t *b, size_t n)
{ for (size_t i = 0; i < n; ++i) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  return 0; }
static uint16_t *guest_wmemcpy(uint16_t *d, const uint16_t *s, size_t n)
{ memcpy(d, s, n * 2); note_write(d, n * 2); return d; }
static uint16_t *guest_wmemset(uint16_t *d, unsigned c, size_t n)
{ for (size_t i = 0; i < n; ++i) d[i] = (uint16_t)c;
  note_write(d, n * 2); return d; }

// The libc imports the translator ran most often in play. Bound to the game's own libc they
// would be guest code the recompiler never sees; here they are host functions, reached straight
// from recompiled code.
static void *guest_memchr(const void *s, int c, size_t n) { return memchr(s, c, n); }
static char *guest_strrchr(const char *s, int c) { return strrchr(s, c); }
static int guest_strcasecmp(const char *a, const char *b)
{
    for (;; ++a, ++b) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y || !x) return x - y;
    }
}
static char *guest_strcpy(char *d, const char *s)
{ const size_t n = strlen(s) + 1; memcpy(d, s, n); note_write(d, n); return d; }
static char *guest_strncpy(char *d, const char *s, size_t n)
{ strncpy(d, s, n); note_write(d, n); return d; }
static uint16_t *guest_wmemchr(const uint16_t *s, unsigned c, size_t n)
{ for (size_t i = 0; i < n; ++i) if (s[i] == (uint16_t)c) return (uint16_t *)(s + i);
  return NULL; }
static int guest_wcsncmp(const uint16_t *a, const uint16_t *b, size_t n)
{ for (size_t i = 0; i < n; ++i) { if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
                                    if (!a[i]) return 0; }
  return 0; }
static uint16_t *guest_wcscpy(uint16_t *d, const uint16_t *s)
{ size_t n = 0; while (s[n]) ++n;
  memmove(d, s, (n + 1) * 2); note_write(d, (n + 1) * 2); return d; }
static uint16_t *guest_wcsncpy(uint16_t *d, const uint16_t *s, size_t n)
{ size_t i = 0; for (; i < n && s[i]; ++i) d[i] = s[i];
  for (; i < n; ++i) d[i] = 0;
  note_write(d, n * 2); return d; }
static uint16_t *guest_wmemmove(uint16_t *d, const uint16_t *s, size_t n)
{ memmove(d, s, n * 2); note_write(d, n * 2); return d; }
static uint16_t *guest_wcsstr(const uint16_t *s, const uint16_t *p)
{
    if (!*p) return (uint16_t *)s;
    for (; *s; ++s) {
        size_t i = 0;
        while (p[i] && s[i] == p[i]) ++i;
        if (!p[i]) return (uint16_t *)s;
    }
    return NULL;
}
static float guest_acosf(float x) { return acosf(x); }
static double guest_atan2(double y, double x) { return atan2(y, x); }
// libc's internal logarithm behind logf (flag 0), log10f (above 0) and log2f (below 0); the
// game's own calls pass 0 and 1.
static float guest_flog(float x, int base) { return base > 0 ? log10f(x) : base < 0 ? log2f(x) : logf(x); }
// libc's internal sin(x + quadrant * pi/2): sin, cos, -sin, -cos.
static double guest_sin_quadrant(double x, unsigned quadrant)
{
    switch (quadrant & 3) {
    case 0: return sin(x);
    case 1: return cos(x);
    case 2: return -sin(x);
    default: return -cos(x);
    }
}

static void *guest_tls_get_addr(const uint64_t *index)
{
    if (!index || index[0] < 2 || index[0] >= 8 ||
        !active->tls[index[0]].data ||
        index[1] >= active->tls[index[0]].memsz)
        stop("STOP unsupported TLS module or offset\n", 21);
    const unsigned module = (unsigned)index[0];
    if (!tls_blocks[module]) {
        const BbSwitchHleTlsModule *tls = &active->tls[module];
        void *block = active->alloc((size_t)tls->memsz, active->opaque);
        if (!block) stop("STOP cannot allocate module TLS\n", 21);
        memset(block, 0, (size_t)tls->memsz);
        memcpy(block, tls->data, (size_t)tls->filesz);
        tls_blocks[module] = block;
    }
    return (uint8_t *)tls_blocks[module] + index[1];
}

static void *guest_procparam(void) { return active->procparam; }
static void guest_set_heap_api(void **api) { active->application_heap_api = api; }

static const void *lea_rip_ret_target(uintptr_t code)
{
    const uint8_t *p = (const uint8_t *)code;
    if (p[0] != 0x48 || p[1] != 0x8d || p[2] != 0x05 || p[7] != 0xc3)
        return NULL;
    int32_t displacement;
    memcpy(&displacement, p + 3, sizeof(displacement));
    return (const void *)(code + 7 + (uintptr_t)(intptr_t)displacement);
}

static const void *guest_getpctype(void) { return ctype_tables[0]; }
static const void *guest_getptolower(void) { return ctype_tables[1]; }
static const void *guest_getptoupper(void) { return ctype_tables[2]; }

// Called straight from recompiled code, without the host bridge (bbcpu_mark_fast_host_kind).
static void mark_fast_math(void)
{
    static const struct { const void *fn; int kind; } fast[] = {
        {guest_exp2f, BB_FAST_F_F}, {guest_atanf, BB_FAST_F_F}, {guest_expf, BB_FAST_F_F},
        {guest_tanf, BB_FAST_F_F}, {guest_acosf, BB_FAST_F_F},
        {guest_fmodf, BB_FAST_F_FF}, {guest_powf, BB_FAST_F_FF}, {guest_atan2f, BB_FAST_F_FF},
        {guest_modff, BB_FAST_F_FP}, {guest_fsin, BB_FAST_F_FI}, {guest_flog, BB_FAST_F_FI},
        {guest_ldiv, BB_FAST_LDIV}, {guest_atan2, BB_FAST_D_DD}, {guest_sin_quadrant, BB_FAST_D_DI},
        {guest_modf, BB_FAST_D_DI},
        {guest_getpctype, BB_FAST_INT}, {guest_getptolower, BB_FAST_INT}, {guest_getptoupper, BB_FAST_INT},
        {kernel_clock_gettime, BB_FAST_INT}, {posix_clock_gettime, BB_FAST_INT}, {guest_wcsrchr, BB_FAST_INT},
        {guest_wmemchr, BB_FAST_INT}, {(const void *)bbcpu_tsc, BB_FAST_INT},
    };
    for (size_t i = 0; i < sizeof(fast) / sizeof(fast[0]); ++i) bbcpu_mark_fast_host_kind(fast[i].fn, fast[i].kind);
}

uintptr_t bb_switch_hle_resolve_native(const char *nid, int is_data,
                                       uintptr_t native, void *context)
{
    static const struct { const char *nid; int slot; } tables[] = {
        {"sUP1hBaouOw#q#q", 0}, {"1uJgoVq3bQU#q#q", 1},
        {"rcQCUr0EaRU#q#q", 2}};
    if (context != active || is_data || !native) return 0;
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); ++i) {
        if (!bb_nid_eq(nid, tables[i].nid)) continue;
        const void *table = lea_rip_ret_target(native);
        if (!table) return 0;
        ctype_tables[tables[i].slot] = table;
        return (uintptr_t)(tables[i].slot == 0 ? guest_getpctype :
               tables[i].slot == 1 ? guest_getptolower : guest_getptoupper);
    }
    return 0;
}

#define EXPORT(nid, function) if (bb_nid_eq(name, nid)) return (uintptr_t)(function)

uintptr_t bb_switch_hle_resolve(const char *name, int is_data, void *context)
{
    if (!name || context != active) return 0;
    if (is_data) {
        ImportedData *data = active->imported_data;
        EXPORT("f7uOxY9mM1U#p#J", &data->stack_canary);
        EXPORT("djxxOmW6-aw#p#J", &data->progname);
        EXPORT("ZT4ODD2Ts9o#libSceLibcInternal", &data->need_libc_internal);
        return 0;
    }
    if (active->init_env_is_ret) { EXPORT("bzQExy189ZI#q#q", init_env); }
    EXPORT("8G2LB+A3rzg#q#q", guest_atexit);
    EXPORT("tsvEmnenz48#q#q", guest_cxa_atexit);
    EXPORT("uMei1W9uyNo#q#q", guest_exit);
    EXPORT("H2e8t5ScQGc#q#q", guest_finalize);
    EXPORT("3GPpjQdAMTw#q#q", guard_acquire);
    EXPORT("9rAeANT2tyE#q#q", guard_release);
    EXPORT("2emaaluWzUw#q#q", guard_abort);
    EXPORT("Ou3iL1abvng#p#J", stack_fail);
    EXPORT("8zTFvBIAIN8#q#q", guest_memset);
    EXPORT("Q3VBxCXhUHs#q#q", guest_memcpy);
    EXPORT("+P6FRGH4LfA#q#q", guest_memmove);
    EXPORT("DfivPArhucg#q#q", guest_memcmp);
    EXPORT("j4ViWNHEgww#q#q", guest_strlen);
    EXPORT("Ovb2dSJOAuE#q#q", guest_strcmp);
    EXPORT("aesyjrHVWy4#q#q", guest_strncmp);
    EXPORT("ob5xAW4ln-0#q#q", guest_strchr);
    EXPORT("viiwFMaNamA#q#q", guest_strstr);
    EXPORT("wuAQt-j+p4o#q#q", guest_exp2f);
    EXPORT("88Vv-AzHVj8#q#q", guest_fmodf);
    EXPORT("weDug8QD-lE#q#q", guest_atanf);
    EXPORT("gfP0im5Z3g0#q#q", guest_ldiv);
    EXPORT("1D0H2KNjshE#q#q", guest_powf);
    EXPORT("3+UPM-9E6xY#q#q", guest_modff);
    EXPORT("0WMHDb5Dt94#q#q", guest_modf);
    EXPORT("8zsu04XNsZ4#q#q", guest_expf);
    EXPORT("ZE6RNL+eLbk#q#q", guest_tanf);
    EXPORT("EH-x713A99c#q#q", guest_atan2f);
    EXPORT("ZtjspkJQ+vw#q#q", guest_fsin);
    EXPORT("WkkeywLJcgU#q#q", guest_wcslen);
    EXPORT("g3ShSirD50I#q#q", guest_wcsrchr);
    EXPORT("Ezzq78ZgHPs#q#q", guest_wcschr);
    EXPORT("pNtJdE3x49E#q#q", guest_wcscmp);
    EXPORT("QJ5xVfKkni0#q#q", guest_wmemcmp);
    EXPORT("fL3O02ypZFE#q#q", guest_wmemcpy);
    EXPORT("Al8MZJh-4hM#q#q", guest_wmemset);
    // The names: upstream import_names.inc
    EXPORT("8u8lPzUEq+U#q#q", guest_memchr);
    EXPORT("9yDWMxEFdJU#q#q", guest_strrchr);
    EXPORT("AV6ipCNa4Rw#q#q", guest_strcasecmp);
    EXPORT("kiZSXIWd9vg#q#q", guest_strcpy);
    EXPORT("6sJWiWSRuqk#q#q", guest_strncpy);
    EXPORT("fnUEjBCNRVU#q#q", guest_wmemchr);
    EXPORT("E8wCoUEbfzk#q#q", guest_wcsncmp);
    EXPORT("FM5NPnLqBc8#q#q", guest_wcscpy);
    EXPORT("0nV21JjYCH8#q#q", guest_wcsncpy);
    EXPORT("Noj9PsJrsa8#q#q", guest_wmemmove);
    EXPORT("WDpobjImAb4#q#q", guest_wcsstr);
    EXPORT("QI-x0SL8jhw#q#q", guest_acosf);
    EXPORT("HUbZmOnT-Dg#q#q", guest_atan2);
    EXPORT("jjjRS7l1MPM#q#q", guest_flog);
    EXPORT("cCXjU72Z0Ow#q#q", guest_sin_quadrant);
    EXPORT("vNe1w4diLCs#p#J", guest_tls_get_addr);
    if (active->procparam) { EXPORT("959qrazPIrg#p#J", guest_procparam); }
    EXPORT("p5EcQeEeJAE#p#J", guest_set_heap_api);
    EXPORT("g8cM39EUZ6o#M#N", module_load);
    EXPORT("fMP5NHUOaMk#M#N", module_loaded);
    EXPORT("eR2bZFAAU0Q#M#N", module_unload);
    EXPORT("R9lA82OraNs#c#d", content_init);
    EXPORT("99b82IKXpH4#c#d", content_param_int);
    EXPORT("xnd8BJzAxmk#c#d", content_addon_list);
    EXPORT("j3YMu1MVNNo#D#E", user_initialize);
    EXPORT("bwFjS+bX9mA#D#E", user_terminate);
    EXPORT("CdWp0oHWGr0#D#E", user_initial);
    EXPORT("fPhymKNvK-A#D#E", user_list);
    EXPORT("1xxcMiGu2fo#D#E", user_name);
    EXPORT("yH17Q6NWtVg#D#E", user_event);
    EXPORT("uoUpLGNkygk#Z#a", common_dialog_initialize);
    EXPORT("A2CQ3kgSopQ#R#S", np_set_content_restriction);
    EXPORT("Ec63y59l9tw#R#S", np_set_title_id);
    EXPORT("XbkjbobZlCY#l#m", trophy_create_context);
    // The on-screen keyboard (the character name) on the Switch keyboard.
    EXPORT("NUeBrN7hzf0#b#c", ime_dialog_init);
    EXPORT("IADmD4tScBY#b#c", ime_dialog_get_status);
    EXPORT("x01jxu+vxlc#b#c", ime_dialog_get_result);
    EXPORT("gyTyVn+bXMw#b#c", ime_dialog_term);
    EXPORT("oBmw4xrmfKs#b#c", ime_dialog_abort);
    EXPORT("q7U6tEAQf7c#l#m", trophy_create_handle);
    EXPORT("TJCAxto9SEU#l#m", trophy_register_context);
    EXPORT("E1Wrwd07Lr8#l#m", trophy_destroy_context);
    EXPORT("GNcF4oidY0Y#l#m", trophy_destroy_handle);
    EXPORT("28xmRUFao68#l#m", trophy_unlock);
    EXPORT("YYP3f2W09og#l#m", trophy_game_info);
    EXPORT("qqUVGDgQBm0#l#m", trophy_info);
    EXPORT("10t3e5+JPnU#P#Q", np_matching_init);
    EXPORT("Mqp3lJ+sjy4#P#Q", np_matching_term);
    EXPORT("UJ+Z7Q+4ck0#J#K", netctl_register_callback);
    EXPORT("Rqm2OnZMCz0#J#K", netctl_unregister_callback);
    EXPORT("uBPlr0lbuiI#J#K", netctl_get_state);
    EXPORT("VfRSmPmj8Q8#R#S", np_register_state_callback);
    EXPORT("mjjTXh+NHWY#R#S", np_unregister_state_callback);
    EXPORT("uFJpaKNBAj4#R#S", np_register_presence_callback);
    EXPORT("eQH7nWPcAgc#R#S", np_get_state);
    EXPORT("3Zl8BePTh9Y#R#S", np_check_callback);
    EXPORT("iQw3iQPhvUQ#J#K", netctl_check_callback);
    EXPORT("ts6GlZOKRrE#n#o", playgo_init);
    EXPORT("M1Gma1ocrGE#n#o", playgo_open);
    EXPORT("73fF1MFU8hA#n#o", playgo_chunk_ids);
    EXPORT("uWIYLFkkwqk#n#o", playgo_get_locus);
    EXPORT("4AAcTU9R3XM#n#o", playgo_set_speed);
    EXPORT("hdpVEUDFW3s#L#M", ssl_init);
    EXPORT("0K1yQ6Lv-Yc#L#M", ssl_term);
    EXPORT("A9cVMUtEp4Y#K#L", http_init);
    EXPORT("Ik-KpLTlf7Q#K#L", http_term);
    EXPORT("0gYjPTR-6cY#K#L", http_template_create);
    EXPORT("6381dWF+xsQ#K#L", http_create_epoll);
    EXPORT("wYhXVfS2Et4#K#L", http_destroy_epoll);
    EXPORT("qISjDHrxONc#K#L", http_wait_request);
    EXPORT("sWQiqKvYTVA#K#L", http_abort_wait);
    EXPORT("4I8vEpuEhZ8#K#L", http_template_delete);
    EXPORT("s2-NPIvz+iA#K#L", http_template_set_nonblock);
    EXPORT("EY28T2bkN7k#K#L", http_template_add_header);
    EXPORT("f42K37mm5RM#K#L", https_enable_option);
    EXPORT("mSQCxzWTwVI#K#L", https_disable_option);
    EXPORT("dl+4eHSzUu4#N#O", ajm_initialize);
    EXPORT("MHur6qCsUus#N#O", ajm_finalize);
    EXPORT("Q3dyFuwGn64#N#O", ajm_module_register);
    EXPORT("Wi7DtlLV+KI#N#O", ajm_module_unregister);
    EXPORT("AxoDrINp4J8#N#O", ajm_instance_create);
    EXPORT("RbLbuKv8zho#N#O", ajm_instance_destroy);
    EXPORT("Nlev7Lg8k3A#E#F", net_init);
    EXPORT("cTGkc6-TBlI#E#F", net_term);
    EXPORT("dgJBaeJnGpo#E#F", net_pool_create);
    EXPORT("K7RlrTkI-mw#E#F", net_pool_destroy);
    EXPORT("JO4yuTuMoKI#J#K", netctl_nat_info);
    EXPORT("SF47kB2MNTo#E#F", net_epoll_create);
    EXPORT("Inp1lfL+Jdw#E#F", net_epoll_destroy);
    EXPORT("drjIbDbA7UQ#E#F", net_epoll_wait);
    EXPORT("w21YgGGNtBk#E#F", net_epoll_abort);
    EXPORT("HQOwnfMGipQ#E#F", net_errno_location);
    EXPORT("fZo48un7LK4#V#W", system_param_int);
    EXPORT("rPo6tV8D9bM#V#W", system_get_status);
    EXPORT("656LMQSrg6U#V#W", system_receive_event);
    EXPORT("Vo5V8KAwCmk#V#W", system_hide_splash);
    EXPORT("QBi7HCK03hw#p#J", kernel_clock_gettime);
    if (active->errno_slot) { EXPORT("lLMT9vJAck0#p#J", posix_clock_gettime); }
    EXPORT("4J2sUJmuHZQ#p#J", kernel_process_time);
    EXPORT("1jfXLRVzisc#p#J", kernel_usleep);
    EXPORT("0wu33hunNdE#I#J", posix_sleep);
    EXPORT("n88vx3C5nW8#I#J", guest_gettimeofday);
    EXPORT("n88vx3C5nW8#p#J", guest_gettimeofday);
    EXPORT("ejekcaNQNq0#p#J", kernel_gettimeofday);
    EXPORT("kOcnerypnQA#p#J", kernel_gettimezone);
    EXPORT("k+AXqu2-eBc#I#J", guest_getpagesize);
    EXPORT("k+AXqu2-eBc#p#J", guest_getpagesize);
    EXPORT("6XG4B33N09g#p#J", guest_sched_yield);
    return bb_switch_hle_rtc_resolve(name);
}

#undef EXPORT
