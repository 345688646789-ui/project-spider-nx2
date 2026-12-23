// SPDX-License-Identifier: GPL-2.0-or-later
// Switch bridge between the bootrun and the general renderer (see bb_switch_bbgpu.h).
//
// The renderer calls a runtime interface for guest memory (runtime_memory_*), timing and a few
// platform helpers. Here they are answered from the runner's own services: the PS4 memory map
// (bb_switch_ps4mem), the bbcpu interpreter and libnx.
//
// Guest memory is identity mapped (guest address == host address in the 6 GiB arena), so backing
// reads and writes are plain copies. Horizon cannot change heap page permissions, so the
// renderer's page protections become marks in a write-watch bitmap (one bit per 4 KiB page,
// biased so that address >> 18 indexes its word) that the interpreter checks on every guest store
// (bbcpu_write_watch); a marked store calls the renderer's CPU-write hook after it lands.
#include "bb_switch_bbgpu.h"
#include "bb_switch_ps4mem.h"
#include "bb_switch_thread.h"
#include "bbgpu.h"
#include "cpu/bbcpu.h"
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
#include <switch.h>

typedef void (*RuntimeGpuRange)(uintptr_t address, uint64_t size);

// --- Symbols the renderer links against ---------------------------------------------------------
uintptr_t bbgpu_switch_guest_base;
uint64_t bb_image_base;
uint64_t runtime_disabled_optimizations;
_Thread_local jmp_buf *runtime_fault_recover; // no POSIX faults on Switch: never taken

// The interpreter's view of the watch (bbcpu/src/cpu/cpu_internal.h).
extern _Atomic(uint64_t) *volatile bbcpu_write_watch;
extern uint64_t bbcpu_write_watch_lo, bbcpu_write_watch_hi;
#define BB_WATCH_FILTER_WORDS (UINT64_C(1) << 15) // bbcpu cpu_internal.h
extern _Atomic(uint64_t) bbcpu_watch_filter[];
void bbcpu_watch_bytes_set(uint64_t address, uint64_t size, int on); // the translator's copy

static BbSwitchPs4Mem *memory;
static uintptr_t arena_lo, arena_hi;
static _Atomic(uint64_t) *watch;  // biased: watch[address >> 18]
static _Atomic(uint8_t) *traps;   // biased: traps[address >> 12], trap reasons per page
static RuntimeGpuRange hook_map, hook_unmap, hook_invalidate, hook_note_write, hook_cpu_write;
static uint64_t table_generation;
static int active;
static uint64_t start_tick;

static bool in_arena(uintptr_t address, uint64_t size)
{
    return size && address >= arena_lo && address < arena_hi && size <= arena_hi - address;
}

// --- Write watch ---------------------------------------------------------------------------------
static uint64_t page_mask(uint64_t word, uint64_t first, uint64_t last)
{
    const uint64_t lo = word == first >> 6 ? first & 63 : 0, hi = word == last >> 6 ? last & 63 : 63;
    return (hi == 63 ? ~UINT64_C(0) : (UINT64_C(2) << hi) - 1) & ~((UINT64_C(1) << lo) - 1);
}

void runtime_memory_set_write_watch(uintptr_t address, uint64_t size, int on)
{
    if (!watch || !size || address < arena_lo || address >= arena_hi) return;
    if (size > arena_hi - address) size = arena_hi - address;
    const uint64_t first = address >> 12, last = (address + size - 1) >> 12;
    // The translator's byte per page goes on after the filter and off before it.
    if (!on) bbcpu_watch_bytes_set(address, size, 0);
    for (uint64_t word = first >> 6; word <= last >> 6; ++word) {
        const uint64_t mask = page_mask(word, first, last);
        // The store stubs' filter (bbcpu cpu_internal.h), set after the exact bits and
        // cleared before them: a store the filter lets through is never one the table watches.
        _Atomic(uint64_t) *filter = &bbcpu_watch_filter[word & (BB_WATCH_FILTER_WORDS - 1)];
        if (on) {
            atomic_fetch_or_explicit(&watch[word], mask, memory_order_release);
            atomic_fetch_or_explicit(filter, mask, memory_order_release);
        } else {
            atomic_fetch_and_explicit(filter, ~mask, memory_order_release);
            atomic_fetch_and_explicit(&watch[word], ~mask, memory_order_release);
        }
    }
    if (on) bbcpu_watch_bytes_set(address, size, 1);
}

static bool watched(uintptr_t address, uint64_t size)
{
    if (!watch || !in_arena(address, size)) return false;
    const uint64_t first = address >> 12, last = (address + size - 1) >> 12;
    for (uint64_t word = first >> 6; word <= last >> 6; ++word)
        if (atomic_load_explicit(&watch[word], memory_order_acquire) & page_mask(word, first, last))
            return true;
    return false;
}

void runtime_memory_note_cpu_write(uintptr_t address, uint64_t size)
{
    RuntimeGpuRange hook = hook_cpu_write;
    if (hook && watched(address, size)) hook(address, size);
}

// Strong definition over bbcpu's weak default: a guest store hit a watched page.
void bbcpu_write_watch_hit(uint64_t address, uint64_t size)
{
    RuntimeGpuRange hook = hook_cpu_write;
    if (hook) hook((uintptr_t)address, size);
}

void runtime_memory_set_cpu_write_hook(RuntimeGpuRange hook)
{
    hook_cpu_write = hook;
    if (watch && hook) {
        bbcpu_write_watch_lo = arena_lo;
        bbcpu_write_watch_hi = arena_hi;
        __atomic_store_n(&bbcpu_write_watch, watch, __ATOMIC_RELEASE);
    }
}

// --- Mapping hooks -------------------------------------------------------------------------------
static void bridge_map(uintptr_t address, uint64_t size)
{
    __atomic_add_fetch(&table_generation, 1, __ATOMIC_ACQ_REL);
    RuntimeGpuRange hook = hook_map;
    if (hook) hook(address, size);
}

static void bridge_unmap(uintptr_t address, uint64_t size)
{
    __atomic_add_fetch(&table_generation, 1, __ATOMIC_ACQ_REL);
    runtime_memory_set_write_watch(address, size, 0);
    RuntimeGpuRange hook = hook_unmap;
    if (hook) hook(address, size);
}

void runtime_memory_set_gpu_hooks(RuntimeGpuRange map, RuntimeGpuRange unmap,
                                  RuntimeGpuRange invalidate)
{
    hook_map = map;
    hook_unmap = unmap;
    hook_invalidate = invalidate;
    // Re-registering replays every existing direct/flexible mapping through bridge_map.
    bb_switch_ps4mem_set_gpu_hooks(memory, bridge_map, bridge_unmap);
}

void runtime_memory_set_note_write_hook(RuntimeGpuRange note) { hook_note_write = note; }

const uint64_t *runtime_memory_generation(void) { return &table_generation; }

// --- Mapping queries -----------------------------------------------------------------------------
enum { QUERY_FLEX = 1, QUERY_DIRECT = 2, QUERY_COMMITTED = 16, GPU_PROT = 0x30 };

static bool query(uintptr_t address, BbSwitchPs4VirtualQuery *q)
{
    return memory && bb_switch_ps4mem_query(memory, address, q) == 0;
}

// How much of the guest pool (direct + flexible memory) the game has committed, for sizing
// the split between the guest arena and the host heap. Called with the heap report.
void bb_switch_guest_memory_report(void)
{
    uintptr_t base = 0;
    uint64_t bytes = 0;
    if (!memory || bb_switch_ps4mem_pool(memory, &base, &bytes)) return;
    uint64_t direct = 0, flex = 0;
    const uintptr_t end = base + bytes;
    for (uintptr_t at = base; at < end;) {
        BbSwitchPs4VirtualQuery q;
        if (!query(at, &q) || q.end <= at) {
            at = (at | 0x3fff) + 1;
            continue;
        }
        const uint64_t span = (q.end < end ? q.end : end) - at;
        if (q.flags & QUERY_COMMITTED) {
            if (q.flags & QUERY_DIRECT) direct += span;
            else if (q.flags & QUERY_FLEX) flex += span;
        }
        at = q.end;
    }
    fprintf(stderr, "Guest memory: %llu MiB direct and %llu MiB flexible committed, of a %llu MiB pool\n",
            (unsigned long long)(direct >> 20), (unsigned long long)(flex >> 20),
            (unsigned long long)(bytes >> 20));
}

void runtime_memory_note_write(uintptr_t address, uint64_t size)
{
    RuntimeGpuRange hook = hook_note_write ? hook_note_write : hook_invalidate;
    if (!hook || !size || address > UINTPTR_MAX - size) return;
    const uintptr_t end = address + size;
    for (uintptr_t at = address; at < end;) {
        BbSwitchPs4VirtualQuery q;
        if (!query(at, &q)) {
            at = (at | 0x3fff) + 1; // the PS4 memory map's 16 KiB pages
            continue;
        }
        if ((q.flags & QUERY_COMMITTED) && (q.protection & GPU_PROT))
            hook(at, (q.end < end ? q.end : end) - at);
        at = q.end;
    }
}

int runtime_memory_region(uintptr_t address, uintptr_t *start, uintptr_t *end, int *mapped)
{
    BbSwitchPs4VirtualQuery q;
    if (query(address, &q)) {
        *start = q.start;
        *end = q.end;
        *mapped = (q.flags & QUERY_COMMITTED) != 0;
        return 1;
    }
    if (!in_arena(address, 1)) return 0;
    *start = address & ~(uintptr_t)0x3fff; // an unmapped 16 KiB gap
    *end = *start + 0x4000;
    *mapped = 0;
    return 1;
}

uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size)
{
    uint64_t length = 0;
    while (length < size) {
        BbSwitchPs4VirtualQuery q;
        if (!query(address + length, &q) || !(q.flags & QUERY_COMMITTED)) break;
        length = q.end - address;
    }
    return length < size ? length : size;
}

int runtime_memory_is_mapped(uintptr_t address, uint64_t size)
{
    return size && runtime_memory_clamp(address, size) == size;
}

int runtime_memory_vma_info(uintptr_t address, int *prot, int *type, uintptr_t *end)
{
    BbSwitchPs4VirtualQuery q;
    if (!query(address, &q) || !(q.flags & QUERY_COMMITTED)) return 0;
    *prot = q.protection;
    *type = (q.flags & QUERY_DIRECT) ? q.memory_type : -1;
    *end = q.end;
    return 1;
}

int runtime_memory_direct_phys(uintptr_t address, uint64_t *phys, uintptr_t *end)
{
    BbSwitchPs4VirtualQuery q;
    if (!query(address, &q) || !(q.flags & QUERY_DIRECT)) return 0;
    *phys = q.offset + (address - q.start);
    *end = q.end;
    return 1;
}

// The unified pool (the renderer's path when the GPU has no sparse buffers, as NVK on Switch):
// direct then flexible memory, one contiguous host range the GPU imports once
// (VK_EXT_external_memory_host). Identity view: a mapping's pool offset is address - base.
int runtime_memory_pool_view(void **base, uint64_t *size)
{
    uintptr_t pool = 0;
    uint64_t bytes = 0;
    if (bb_switch_ps4mem_pool(memory, &pool, &bytes)) return 0;
    *base = (void *)pool;
    *size = bytes;
    return 1;
}
int runtime_memory_pool_phys(uintptr_t address, uint64_t *phys, uintptr_t *end)
{
    uintptr_t pool = 0;
    uint64_t bytes = 0;
    BbSwitchPs4VirtualQuery q;
    if (bb_switch_ps4mem_pool(memory, &pool, &bytes) || !query(address, &q) ||
        !(q.flags & (QUERY_DIRECT | QUERY_FLEX)) || address < pool || q.end > pool + bytes)
        return 0;
    *phys = address - pool;
    *end = q.end;
    return 1;
}

void runtime_memory_read_backing(uintptr_t address, void *data, uint64_t size)
{
    const uint64_t mapped = runtime_memory_clamp(address, size);
    if (mapped) memcpy(data, (const void *)address, mapped);
    if (mapped < size) memset((unsigned char *)data + mapped, 0, size - mapped);
}

int runtime_memory_write_backing(uintptr_t address, const void *data, uint64_t size)
{
    if (!runtime_memory_is_mapped(address, size)) return 0;
    memcpy((void *)address, data, size);
    return 1;
}

// Trap reasons are kept for the renderer's bookkeeping; no access is trapped on Switch.
void runtime_memory_trap(uintptr_t address, uint64_t size, unsigned reason, int on)
{
    if (!traps || !size || address < arena_lo || address >= arena_hi) return;
    if (size > arena_hi - address) size = arena_hi - address;
    for (uintptr_t page = address >> 12, last = (address + size - 1) >> 12; page <= last; ++page) {
        if (on) atomic_fetch_or(&traps[page], (uint8_t)reason);
        else atomic_fetch_and(&traps[page], (uint8_t)~reason);
    }
}
unsigned runtime_memory_trap_reasons(uintptr_t address)
{
    return traps && address >= arena_lo && address < arena_hi ? atomic_load(&traps[address >> 12]) : 0;
}

// --- Threads, timing, guest calls ------------------------------------------------------------------
int32_t *runtime_errno(void)
{
    static _Thread_local int32_t host_errno;
    int32_t *slot = bb_switch_thread_errno_slot();
    return slot ? slot : &host_errno;
}

uint64_t runtime_guest_call(const void *fn, int count, const uint64_t *args)
{
    return bbcpu_call((uintptr_t)fn, count, args);
}

uint64_t runtime_tsc_frequency(void) { return armGetSystemTickFreq(); }
uint64_t runtime_process_time_counter(void) { return armGetSystemTick(); }
uint64_t runtime_process_time_us(void) { return armTicksToNs(armGetSystemTick() - start_tick) / 1000; }

size_t bb_read_memory(void *dst, uintptr_t src, size_t n)
{
    const uint64_t mapped = runtime_memory_clamp(src, n);
    if (mapped) memcpy(dst, (const void *)src, mapped);
    return (size_t)mapped;
}
// The kernel's tick count for the thread, all of it reported as user time.
uint64_t bb_switch_thread_cpu_ns(void); // renderer/shim/switch_thread_id.c
void bb_thread_cpu_time(struct timeval *user, struct timeval *system)
{
    const uint64_t us = bb_switch_thread_cpu_ns() / 1000u;
    if (user) *user = (struct timeval){.tv_sec = (time_t)(us / 1000000u), .tv_usec = (suseconds_t)(us % 1000000u)};
    if (system) *system = (struct timeval){0};
}

// --- Thread stacks ----------------------------------------------------------------------------------
// libnx gives a thread created without attributes a small stack (the runner sizes its own guest
// host threads to 1 MiB for that reason). The renderer's threads come from std::thread, which
// passes none, and SDL's Switch backend and the shader translator overflow it on the window
// thread. The link wraps pthread_create (-Wl,--wrap=pthread_create); attribute-less creations get
// BBGPU_THREAD_STACK.
#define BBGPU_THREAD_STACK (4u << 20)
int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start)(void *), void *arg);
static void last_words(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Every thread's start and end, with its entry address (map with the build's ELF:
// address - "runner text" = ELF address), so a process that dies silently still shows which
// threads were running. The first 96 threads are traced.
typedef struct {
    void *(*start)(void *);
    void *arg;
    unsigned id;
} TracedStart;
static _Atomic unsigned thread_serial;
// Every thread may run on any core the process is allowed (its ideal core kept). Created with
// libnx's default, a thread stays on one core: the game's workers, its sound mixer and its main
// thread would queue on the same cores while others idle.
static void spread_thread(void)
{
    static _Atomic uint32_t process_mask;
    uint32_t mask = atomic_load_explicit(&process_mask, memory_order_relaxed);
    if (!mask) {
        u64 m = 0;
        mask = R_SUCCEEDED(svcGetInfo(&m, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && m ? (uint32_t)m : 1;
        if (!atomic_exchange(&process_mask, mask))
            last_words("Threads: the process may use cores %#x; every thread may run on any of them\n",
                       (unsigned)mask);
    }
    if (mask & (mask - 1)) svcSetThreadCoreMask(CUR_THREAD_HANDLE, -3, mask);
}
// The renderer's named threads (renderer/shim/switch_thread_id.c), for the runner's 10 s report.
void bb_switch_renderer_cpu_report(void);
void bb_switch_host_thread_report(void)
{
    bb_switch_renderer_cpu_report();
}
// Which threads still run, before the port relaunches itself for the launcher.
enum { LIVE_SLOTS = 1024 };
static void *_Atomic live_entry[LIVE_SLOTS]; // by thread number; NULL once it ended
static _Atomic int live_threads;
int bb_switch_live_threads(char *names, size_t size)
{
    size_t used = 0;
    if (names && size) names[0] = '\0';
    for (unsigned i = 0; i < LIVE_SLOTS; ++i) {
        void *entry = atomic_load_explicit(&live_entry[i], memory_order_acquire);
        if (!entry || !names || used + 24 >= size) continue;
        const int n = snprintf(names + used, size - used, "%s#%u %p", used ? ", " : "", i + 1, entry);
        if (n > 0) used += (size_t)n;
    }
    return atomic_load(&live_threads);
}

static void *traced_thread(void *p)
{
    TracedStart s = *(TracedStart *)p;
    free(p);
    atomic_fetch_add(&live_threads, 1);
    if (s.id <= LIVE_SLOTS) atomic_store_explicit(&live_entry[s.id - 1], (void *)s.start, memory_order_release);
    spread_thread();
    // Not synced to SD (last_words): loads end game threads one by one, 3-5 ms each when synced.
    if (s.id <= 96) fprintf(stderr, "thread %u start entry %p\n", s.id, (void *)s.start);
    void *result = s.start(s.arg);
    if (s.id <= 96) fprintf(stderr, "thread %u end\n", s.id);
    if (s.id <= LIVE_SLOTS) atomic_store_explicit(&live_entry[s.id - 1], NULL, memory_order_release);
    atomic_fetch_sub(&live_threads, 1);
    return result;
}
static int create_traced(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *),
                         void *arg)
{
    const unsigned id = atomic_fetch_add(&thread_serial, 1) + 1;
    TracedStart *s = malloc(sizeof(*s));
    if (!s) return __real_pthread_create(thread, attr, start, arg);
    *s = (TracedStart){start, arg, id};
    const int rc = __real_pthread_create(thread, attr, traced_thread, s);
    if (rc) free(s);
    return rc;
}
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start)(void *), void *arg)
{
    if (attr) return create_traced(thread, attr, start, arg);
    pthread_attr_t sized;
    if (pthread_attr_init(&sized)) return create_traced(thread, NULL, start, arg);
    pthread_attr_setstacksize(&sized, BBGPU_THREAD_STACK);
    const int rc = create_traced(thread, &sized, start, arg);
    pthread_attr_destroy(&sized);
    return rc;
}

// libnx has no pthread_detach: it returns ENOSYS, and std::thread::detach() turns that into an
// uncaught std::system_error (bbgpu_init detaches its window thread). The link wraps it
// (-Wl,--wrap=pthread_detach): when libnx declines, a 64 KiB helper joins the thread once it
// ends, so its stack is still reclaimed, and detach succeeds.
int __real_pthread_detach(pthread_t thread);
static void *reap_detached(void *box)
{
    pthread_t thread = *(pthread_t *)box;
    free(box);
    pthread_join(thread, NULL);
    return NULL;
}
int __wrap_pthread_detach(pthread_t thread)
{
    const int rc = __real_pthread_detach(thread);
    if (rc != ENOSYS) return rc;
    pthread_t *box = malloc(sizeof(*box));
    if (!box) return 0; // the thread's resources stay until the process ends
    *box = thread;
    pthread_attr_t small;
    pthread_t reaper;
    if (pthread_attr_init(&small)) {
        free(box);
        return 0;
    }
    pthread_attr_setstacksize(&small, 64u << 10);
    if (__real_pthread_create(&reaper, &small, reap_detached, box)) free(box);
    pthread_attr_destroy(&small);
    return 0;
}

// svcQueryMemory for the renderer's diagnostics (its sources cannot include switch.h).
int bb_switch_query_memory(const void *p, uint64_t *addr, uint64_t *size, uint32_t *type,
                           uint32_t *attr, uint32_t *perm)
{
    MemoryInfo info = {0};
    u32 page_info = 0;
    const Result rc = svcQueryMemory(&info, &page_info, (u64)(uintptr_t)p);
    *addr = info.addr;
    *size = info.size;
    *type = info.type;
    *attr = info.attr;
    *perm = info.perm;
    return (int)rc;
}

// --- Last words ----
// Every way the process can end on purpose logs its caller first (synced to SD): the C exits,
// libnx's fatal paths and svcBreak. Only a CPU fault the exception handler misses stays silent.
#include <stdarg.h>
// A GPU crash report being printed (vk_breadcrumbs.cpp) is waited for, 5 s at most, so another
// thread cannot end the process partway through it.
int bb_gpu_crash_report_busy(void);
static void wait_for_crash_report(void)
{
    for (int i = 0; i < 500 && bb_gpu_crash_report_busy(); ++i)
        svcSleepThread(10000000ll);
}
static void last_words(const char *fmt, ...)
{
    wait_for_crash_report();
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fflush(stderr);
    (void)fsync(2);
}
_Noreturn void __real_exit(int code);
_Noreturn void __real__exit(int code);
_Noreturn void __real__Exit(int code);
_Noreturn void __real_diagAbortWithResult(Result res);
_Noreturn void __real_fatalThrow(Result err);
void __real_fatalThrowWithPolicy(Result err, FatalPolicy type);
Result __real_svcBreak(u32 reason, uintptr_t address, uintptr_t size);
_Noreturn void __wrap_exit(int code)
{
    last_words("bbgpu FATAL: exit(%d) from %p\n", code, __builtin_return_address(0));
    __real_exit(code);
}
_Noreturn void __wrap__exit(int code)
{
    last_words("bbgpu FATAL: _exit(%d) from %p\n", code, __builtin_return_address(0));
    __real__exit(code);
}
_Noreturn void __wrap__Exit(int code)
{
    last_words("bbgpu FATAL: _Exit(%d) from %p\n", code, __builtin_return_address(0));
    __real__Exit(code);
}
_Noreturn void __wrap_diagAbortWithResult(Result res)
{
    last_words("bbgpu FATAL: libnx diagAbortWithResult(%#x: module %u desc %u) from %p\n", res,
               R_MODULE(res), R_DESCRIPTION(res), __builtin_return_address(0));
    __real_diagAbortWithResult(res);
}
_Noreturn void __wrap_fatalThrow(Result err)
{
    last_words("bbgpu FATAL: libnx fatalThrow(%#x: module %u desc %u) from %p\n", err,
               R_MODULE(err), R_DESCRIPTION(err), __builtin_return_address(0));
    __real_fatalThrow(err);
}
void __wrap_fatalThrowWithPolicy(Result err, FatalPolicy type)
{
    last_words("bbgpu FATAL: libnx fatalThrowWithPolicy(%#x: module %u desc %u, policy %d) from %p\n",
               err, R_MODULE(err), R_DESCRIPTION(err), (int)type, __builtin_return_address(0));
    __real_fatalThrowWithPolicy(err, type);
}
Result __wrap_svcBreak(u32 reason, uintptr_t address, uintptr_t size)
{
    last_words("bbgpu FATAL: svcBreak(reason %#x, %#lx, %#lx) from %p\n", reason,
               (unsigned long)address, (unsigned long)size, __builtin_return_address(0));
    return __real_svcBreak(reason, address, size);
}

// abort() raises no CPU exception, so the runner's fault handler records nothing. The link wraps it
// (-Wl,--wrap=abort): the caller's address goes to the SD log first. Map it with the build's ELF:
// address - "runner text" from the log's first lines = ELF address.
extern const char __code_start[];
_Noreturn void __real_abort(void);
_Noreturn void __wrap_abort(void)
{
    fprintf(stderr, "bbgpu FATAL: abort() from %p (runner text %p)\n", __builtin_return_address(0),
            (void *)__code_start);
    fflush(stderr);
    (void)fsync(2);
    __real_abort();
}
void bbgpu_switch_install_crash_hooks(void);
void bbgpu_switch_import_pool_rest(void (*log)(const char *));

// --- Start and import routing ----------------------------------------------------------------------
// The renderer's GnmDriver, VideoOut and kernel event queues. Every event-queue call goes to the
// renderer, since flip and end-of-pipe events live in its queues.
static const char *const owned[] = {
    "sceKernelCreateEqueue", "sceKernelDeleteEqueue", "sceKernelWaitEqueue",
    "sceKernelAddUserEvent", "sceKernelAddUserEventEdge", "sceKernelTriggerUserEvent",
    "sceKernelDeleteUserEvent", "sceKernelAddTimerEvent", "sceKernelDeleteTimerEvent",
    "sceKernelAddHRTimerEvent", "sceKernelDeleteHRTimerEvent", "sceKernelGetEventData",
    "sceKernelGetEventFilter", "sceKernelGetEventId", "sceKernelGetEventUserData",
    "sceGnmAddEqEvent", "sceGnmAreSubmitsAllowed", "sceGnmDeleteEqEvent", "sceGnmDingDong",
    "sceGnmDispatchInitDefaultHardwareState", "sceGnmDrawInitDefaultHardwareState200",
    "sceGnmDriverCaptureInProgress", "sceGnmDriverTriggerCapture", "sceGnmGetEqEventType",
    "sceGnmGetTheTessellationFactorRingBufferBaseAddress", "sceGnmInsertPopMarker",
    "sceGnmInsertPushColorMarker", "sceGnmInsertPushMarker", "sceGnmInsertSetMarker",
    "sceGnmInsertWaitFlipDone", "sceGnmIsUserPaEnabled", "sceGnmLogicalCuMaskToPhysicalCuMask",
    "sceGnmMapComputeQueue", "sceGnmMapComputeQueueWithPriority", "sceGnmSetCsShader",
    "sceGnmSetEsShader", "sceGnmSetGsShader", "sceGnmSetHsShader", "sceGnmSetLsShader",
    "sceGnmSetPsShader", "sceGnmSetVsShader", "sceGnmSubmitAndFlipCommandBuffers",
    "sceGnmSubmitCommandBuffers", "sceGnmSubmitDone", "sceGnmUnmapComputeQueue",
    "sceGnmUpdateGsShader", "sceGnmUpdateHsShader", "sceGnmUpdatePsShader",
    "sceGnmUpdateVsShader", "sceGnmValidateCommandBuffers",
    "sceVideoOutSetBufferAttribute", "sceVideoOutAddFlipEvent", "sceVideoOutRegisterBuffers",
    "sceVideoOutSetFlipRate", "sceVideoOutSubmitFlip", "sceVideoOutGetFlipStatus",
    "sceVideoOutOpen", "sceVideoOutClose",
    // Unlocked for PS4 Marvel's Spider-Man (CUSA11995) — all 63 verified in renderer shim:
    "sceGnmBeginWorkload", "sceGnmComputeWaitOnAddress", "sceGnmComputeWaitSemaphore",
    "sceGnmCreateWorkloadStream", "sceGnmDestroyWorkloadStream", "sceGnmDingDongForWorkload",
    "sceGnmDispatchDirect", "sceGnmDispatchIndirect", "sceGnmDispatchIndirectOnMec",
    "sceGnmDrawIndex", "sceGnmDrawIndexAuto", "sceGnmDrawIndexIndirect",
    "sceGnmDrawIndexIndirectCountMulti", "sceGnmDrawIndexMultiInstanced", "sceGnmDrawIndexOffset",
    "sceGnmDrawIndirect", "sceGnmDrawIndirectCountMulti", "sceGnmDrawInitDefaultHardwareState350",
    "sceGnmDrawInitToDefaultContextState400", "sceGnmDrawOpaqueAuto", "sceGnmDriverTraceInProgress",
    "sceGnmEndWorkload", "sceGnmGetGpuBlockStatus", "sceGnmGetGpuInfoStatus",
    "sceGnmGetLastWaitedAddress", "sceGnmGetNumTcaUnits", "sceGnmGetOffChipTessellationBufferSize",
    "sceGnmGetPhysicalCounterFromVirtualized", "sceGnmGetProtectionFaultTimeStamp", "sceGnmGetShaderProgramBaseAddress",
    "sceGnmGetShaderStatus", "sceGnmInsertDingDongMarker", "sceGnmInsertThreadTraceMarker",
    "sceGnmLogicalTcaUnitToPhysical", "sceGnmRequestFlipAndSubmitDoneForWorkload", "sceGnmResetVgtControl",
    "sceGnmSetCsShaderWithModifier", "sceGnmSetEmbeddedPsShader", "sceGnmSetEmbeddedVsShader",
    "sceGnmSetPsShader350", "sceGnmSetVgtControl", "sceGnmSetWaveLimitMultipliers",
    "sceGnmSubmitAndFlipCommandBuffersForWorkload", "sceGnmSubmitCommandBuffersForWorkload", "sceGnmUpdatePsShader350",
    "sceGnmValidateDisableDiagnostics", "sceGnmValidateDisableDiagnostics2", "sceGnmValidateDispatchCommandBuffers",
    "sceGnmValidateDrawCommandBuffers", "sceGnmValidateGetDiagnosticInfo", "sceGnmValidateGetDiagnostics",
    "sceGnmValidateGetVersion", "sceGnmValidateOnSubmitEnabled", "sceGnmValidateResetState",
    "sceGnmValidationRegisterMemoryCheckCallback", "sceVideoOutAdjustColor_", "sceVideoOutColorSettingsSetGamma_",
    "sceVideoOutConfigureOutputMode_", "sceVideoOutGetDeviceCapabilityInfo_", "sceVideoOutGetResolutionStatus",
    "sceVideoOutIsFlipPending", "sceVideoOutModeSetAny_", "sceVideoOutSubmitChangeBufferAttribute",
    // v4: remaining 12 GNM + Razor imports (already exported by shadps4/gnmdriver.cpp):
    "sceGnmRequestFlipAndSubmitDone", "sceGnmFlushGarlic", "sceGnmGetEqTimeStamp",
    "sceGnmSetGsRingSizes", "sceGnmInsertSetColorMarker", "sceGnmLogicalCuIndexToPhysicalCuIndex",
    "sceGnmDebugHardwareStatus", "sceGnmDisableMipStatsReport", "sceGnmRequestMipStatsReportAndReset",
    "sceGnmSetupMipStatsReport", "sceRazorCaptureImmediate", "sceRazorIsLoaded",
};

int bb_switch_bbgpu_active(void) { return active; }

uintptr_t bb_switch_bbgpu_resolve(const char *nid, const char *symbol)
{
    if (!active || !nid || !symbol) return 0;
    for (size_t i = 0; i < sizeof(owned) / sizeof(owned[0]); ++i) {
        if (strcmp(owned[i], symbol)) continue;
        static int logged;
        const bool log_it = logged < 5;
        if (log_it) {
            fprintf(stderr, "bbgpu step: link: resolve %s\n", symbol);
            fflush(stderr);
            (void)fsync(2);
        }
        const uintptr_t fn = bbgpu_resolve(nid);
        if (log_it) {
            ++logged;
            fprintf(stderr, "bbgpu step: link: %s -> %#lx\n", symbol, (unsigned long)fn);
            fflush(stderr);
            (void)fsync(2);
        }
        return fn;
    }
    return 0;
}

static int fail(char *error, size_t size, const char *message)
{
    if (error && size) snprintf(error, size, "%s", message);
    return -1;
}

// Before the port relaunches itself for the launcher (bb_switch_bbgpu.h).
int bb_switch_bbgpu_shutdown(void (*log)(const char *format, ...))
{
    if (!bb_switch_bbgpu_active()) return 0;
    return bbgpu_shutdown(log);
}

int bb_switch_bbgpu_init(const BbSwitchBbgpuConfig *c, char *error, size_t error_size)
{
    if (!c || !c->memory || !c->guest_base || !c->guest_bytes || !c->image)
        return fail(error, error_size, "bbgpu: incomplete configuration");
    if (c->guest_bytes > (UINT64_C(6) << 30))
        return fail(error, error_size, "bbgpu: guest arena larger than the renderer's 6 GiB tables");
    memory = c->memory;
    arena_lo = c->guest_base;
    arena_hi = c->guest_base + c->guest_bytes;
    bbgpu_switch_guest_base = c->guest_base;
    bb_image_base = (uint64_t)(uintptr_t)c->image;
    start_tick = armGetSystemTick();

    const uint64_t first_word = arena_lo >> 18, words = ((arena_hi - 1) >> 18) - first_word + 1;
    _Atomic(uint64_t) *watch_storage = calloc(words, sizeof(*watch_storage));
    const uint64_t first_page = arena_lo >> 12, pages = ((arena_hi - 1) >> 12) - first_page + 1;
    _Atomic(uint8_t) *trap_storage = calloc(pages, 1);
    if (!watch_storage || !trap_storage) {
        free(watch_storage);
        free(trap_storage);
        return fail(error, error_size, "bbgpu: cannot allocate the write-watch tables");
    }
    watch = watch_storage - first_word;
    traps = trap_storage - first_page;

    // Guest memory is copied into GPU buffers and kept coherent through the write watch; the
    // in-place modes need host memory import or page faults, which this target has neither of.
    // The renderer's data (shader/pipeline caches, its user tree) under the port's SD folder;
    // its path table is fixed on first use, so this must precede bbgpu_init. Info-level renderer
    // messages go to the diagnostic log.
    setenv("BB_GPU_USER_DIR", c->user_dir ? c->user_dir : "sdmc:/switch/sm_ps4/user", 1);
    setenv("BB_GPU_LOG", "info", 0);
    setenv("BB_GUEST_IN_PLACE", "0", 1);
    // The game's memory pool is imported in 2 GiB windows that do not overlap (buffer_cache.h):
    // the Switch driver refuses memory imported twice and one import of the whole pool.
    setenv("BB_POOL_SPLIT", "1", 1);
    // sdmc:/switch/sm_ps4/dev/env.txt, one BB_NAME=value per line, sets those settings
    // (only names starting with BB_) without a rebuild. Nothing without the file.
    {
        FILE *env = fopen("sdmc:/switch/sm_ps4/dev/env.txt", "rb");
        if (env) {
            char line[256];
            while (fgets(line, sizeof(line), env)) {
                char *end = line + strlen(line);
                while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
                char *eq = strchr(line, '=');
                if (strncmp(line, "BB_", 3) != 0 || !eq || eq == line) continue;
                *eq = 0;
                setenv(line, eq + 1, 1);
                fprintf(stderr, "bbgpu: sdmc:/switch/sm_ps4/dev/env.txt sets %s=%s\n", line, eq + 1);
            }
            fclose(env);
        }
        // The renderer reads BB_FRAME_STATS before this file is applied; read it again.
        extern void bb_switch_stats_refresh(void);
        bb_switch_stats_refresh();
    }
    // BB_DISABLED_OPTIMIZATIONS=<hex> (env.txt): BbToggle bits switched off for the run.
    {
        const char *off = getenv("BB_DISABLED_OPTIMIZATIONS");
        if (off && off[0]) {
            runtime_disabled_optimizations = strtoull(off, NULL, 16);
            fprintf(stderr, "bbgpu: optimizations switched off: %#llx\n",
                    (unsigned long long)runtime_disabled_optimizations);
        }
    }
    // BB_DRIVER_SHADER_CACHE=0 (env.txt): the driver's disk cache
    // (sdmc:/config/ouncevk/shader-cache) is neither read nor written this run, as on a fresh install.
    {
        const char *driver_cache = getenv("BB_DRIVER_SHADER_CACHE");
        if (driver_cache && driver_cache[0] == '0') {
            setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
            fprintf(stderr, "bbgpu: driver shader cache off for this run (BB_DRIVER_SHADER_CACHE=0)\n");
        }
    }
    // sdmc:/switch/sm_ps4/dev/crash-hunt makes every draw and dispatch a submission of
    // its own (BB_SUBMIT_EACH, vk_rasterizer.cpp), so the breadcrumb report names the one command
    // the GPU failed on. Slow.
    {
        FILE *hunt = fopen("sdmc:/switch/sm_ps4/dev/crash-hunt", "rb");
        if (hunt) {
            fclose(hunt);
            setenv("BB_SUBMIT_EACH", "1", 1);
            fputs("bbgpu: crash hunt ON (sdmc:/switch/sm_ps4/dev/crash-hunt): one submission per command\n",
                  stderr);
        }
    }
    // sdmc:/switch/sm_ps4/dev/push-sync: Mesa waits for every submission, so a GPU fault
    // fails the submission that caused it (ignored if this NVK build does not read NVK_DEBUG).
    {
        FILE *on = fopen("sdmc:/switch/sm_ps4/dev/push-sync", "rb");
        if (on) {
            fclose(on);
            setenv("NVK_DEBUG", "push_sync", 0);
            fputs("bbgpu: NVK push_sync on (dev/push-sync)\n", stderr);
        } else {
            fputs("bbgpu: NVK push_sync off\n", stderr);
        }
    }
    // The texture cache's eviction budget: GPU memory is the host heap shared with everything else
    // (the driver has no VK_EXT_memory_budget). Idle eviction from 358 MB, pressure from 435,
    // critical from 486.
    setenv("BB_GC_BUDGET_CAP_MB", "512", 0);
    // Staging memory bounded too (vk_staging_buffer_pool.cpp): the upload ring keeps 64 MiB when
    // idle and grows to 128 MiB at most; large one-off staging buffers are capped at 128 MiB and
    // freed when idle.
    setenv("BB_STAGING_KEEP_MB", "64", 0);
    setenv("BB_STAGING_CAP_MB", "128", 0);
    setenv("BB_STAGING_LARGE_CAP_MB", "128", 0);
    setenv("BB_STAGING_TRIM_LARGE", "1", 0);
    // Under memory pressure, textures unused for 2 s go (default 5): with 5, a busy area evicts
    // nothing before the heap runs out.
    setenv("BB_GC_PRESSURE_IDLE_SECONDS", "2", 0);
    // sdmc:/switch/sm_ps4/dev/gpu-profile: GPU time per frame by render pass
    // (vk_gpu_profiler.h), printed every 5 s.
    {
        FILE *on = fopen("sdmc:/switch/sm_ps4/dev/gpu-profile", "rb");
        if (on) {
            fclose(on);
            setenv("BB_GPU_PROFILE", "1", 0);
            fputs("bbgpu: GPU profile ON (sdmc:/switch/sm_ps4/dev/gpu-profile)\n", stderr);
        }
    }
    setenv("BB_IMAGE_TRAPS", "0", 1);
    setenv("BB_UFFD", "0", 1);
    // Mapping table generation counts from the start (replay before the renderer registers).
    bb_switch_ps4mem_set_gpu_hooks(memory, bridge_map, bridge_unmap);

    uint64_t sdk = 0;
    if (c->procparam && c->procparam <= c->image_size && c->image_size - c->procparam >= 24)
        memcpy(&sdk, c->image + c->procparam + 16, sizeof(sdk));
    BbGpuConfig config = {
        .title = c->title ? c->title : "Bloodborne",
        .serial = c->serial ? c->serial : "CUSA00900",
        .user_dir = c->user_dir ? c->user_dir : "sdmc:/switch/sm_ps4/user",
        .sdk_version = (uint32_t)sdk,
        .psf_attributes = c->psf_attributes,
        .width = 1920,
        .height = 1080,
    };
    bbgpu_switch_install_crash_hooks();
    bbgpu_register_kernel();
    if (bbgpu_init(&config) != 0) return fail(error, error_size, "bbgpu: renderer start failed");
    fputs("bbgpu step: bridge: renderer returned\n", stderr);
    fflush(stderr);
    (void)fsync(2);
    active = 1;
    fprintf(stderr, "bbgpu: general renderer ready (%u exports, SDK %#x, arena %#lx + %lu MiB)\n",
            bbgpu_symbol_count(), (unsigned)sdk, (unsigned long)arena_lo,
            (unsigned long)(c->guest_bytes >> 20));
    fflush(stderr);
    return 0;
}
