// SPDX-License-Identifier: MIT
#include <pthread.h>
#include "../../thread/bb_leave.h"
#include "crash_report.h"
#include <switch.h>
#include <cpu/bbcpu.h>
#include <inttypes.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const char __code_start[], __rodata_start[];
_Alignas(16) unsigned char __nx_exception_stack[32768];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
// The loader keeps a debug session on the app: with the default (0) every CPU fault goes to that
// debugger and the process ends without reaching __libnx_exception_handler. 1: our handler runs
// even while a debugger is attached.
u32 __nx_exception_ignoredebug = 1;
static FsFile file;
static int file_open;
static uintptr_t image_base;
static atomic_flag fault_started = ATOMIC_FLAG_INIT;
static volatile int main_log_fd = -1;
void bb_crash_set_log_fd(int fd) { main_log_fd = fd; }

// v6: plain write()+fsync() copy of a record into sm_ps4_log.txt. No stdio, no locks: safe from
// the exception stack even if the faulting thread held the log lock.
static void emergency_log(const char *data, size_t n)
{
    const int fd = main_log_fd;
    if (fd < 0) return;
    while (n) {
        const ssize_t w = write(fd, data, n);
        if (w <= 0) break;
        data += w;
        n -= (size_t)w;
    }
    (void)fsync(fd);
}

// Record the first entrance and return of distinct imports. These lines stay on
// the SD card even for loader/system errors that bypass the process exception hook.
enum { TABLE_SIZE = 2048 };
typedef struct { uintptr_t target; const char *name; _Atomic int seen; } Import;
static Import imports[TABLE_SIZE];
static _Thread_local struct { uintptr_t target, rip, sp; unsigned active; } recent;
static size_t hash(uintptr_t target) { return (target >> 3) * 2654435761u & (TABLE_SIZE-1); }

// Integer arguments only, an integer result, no look at the guest stack.
static const char *const fast_imports[] = {
    "scePthreadMutexLock", "scePthreadMutexUnlock", "scePthreadMutexTrylock",
    "pthread_mutex_lock", "pthread_mutex_unlock", "pthread_mutex_trylock",
    "scePthreadRwlockRdlock", "scePthreadRwlockWrlock", "scePthreadRwlockUnlock",
    "scePthreadCondSignal", "scePthreadCondBroadcast", "pthread_cond_signal", "pthread_cond_broadcast",
    "scePthreadSelf", "pthread_self",
    "memcpy", "memset", "memmove", "memcmp", "strlen", "strcmp", "strncmp", "strchr",
    "wcslen", "wcschr", "wcscmp", "wmemcmp", "wmemcpy", "wmemset", "wmemmove",
    "sceGnmIsUserPaEnabled", "sceGnmSetPsShader", "sceGnmSetVsShader",
    "sceGnmSetCsShader", "sceGnmInsertPushMarker", "sceGnmInsertPopMarker",
};

// What the main thread waits in (condition and semaphore waits), by the game code on its stack:
// "WAITS main: +return<+caller<+caller ms/count" every 5 s, after its CPU line. Game code only,
// 512 words deep, 5 callers.
enum { WAIT_TARGETS = 8, WAIT_SLOTS = 32, WAIT_DEPTH = 5, WAIT_SCAN = 512 };
static const uint64_t GUEST_TEXT_END = 0x2bc1000; // the eboot's code (.text)
static const char *const wait_imports[] = {
    "scePthreadCondWait", "scePthreadCondTimedwait", "pthread_cond_wait", "pthread_cond_timedwait",
    "sceKernelWaitSema", "sceKernelWaitEventFlag",
};
static uintptr_t wait_targets[WAIT_TARGETS];
static unsigned wait_target_count;
typedef struct { uint64_t chain[WAIT_DEPTH]; uint64_t ticks; uint32_t calls; } WaitSite;
static _Thread_local WaitSite wait_sites[WAIT_SLOTS];
static _Thread_local uint64_t wait_chain[WAIT_DEPTH];
static _Thread_local int wait_timed;

void bb_crash_bind(uintptr_t target, const char *name)
{
    if (!target || !name) return;
    for (size_t i = 0; i < sizeof(wait_imports) / sizeof(wait_imports[0]); ++i)
        if (!strcmp(name, wait_imports[i]) && wait_target_count < WAIT_TARGETS) wait_targets[wait_target_count++] = target;
    for (size_t i = 0; i < sizeof(fast_imports) / sizeof(fast_imports[0]); ++i)
        if (!strcmp(name, fast_imports[i])) bbcpu_mark_fast_host((const void *)target);
    size_t pos = hash(target);
    for (unsigned count=0; count<TABLE_SIZE; ++count, pos=(pos+1)&(TABLE_SIZE-1)) {
        if (imports[pos].target == target) return;
        if (!imports[pos].target) { imports[pos].target=target; imports[pos].name=name; return; }
    }
}

static const char *import_name(uintptr_t target);
// Every error a host call returns (an SCE code 0x8xxxxxxx or a negative value, 32-bit),
// counted by call and code from all threads: a load that never finishes usually polls a call that
// keeps failing. Reported every 30 s with the thread list ("ERRORS name code xN arg0").
enum { ERROR_SLOTS = 512 };
typedef struct { uintptr_t target; uint32_t code; _Atomic uint32_t count; uint64_t arg0; } ErrorCount;
static ErrorCount error_counts[ERROR_SLOTS];
static void note_error(uintptr_t target, const uint64_t args[3], uint64_t rax)
{
    const uint32_t code = (uint32_t)rax, high = (uint32_t)(rax >> 32);
    if (code < 0x80000000u || (high != 0 && high != 0xffffffffu)) return;
    if ((int64_t)rax >= 0) {
        const char *ename = import_name(target);
        if (ename && (!strcmp(ename, "lseek") || !strcmp(ename, "sceKernelLseek"))) return;
    }
    size_t pos = (size_t)(((target ^ code) * 0x9e3779b97f4a7c15ull) >> 55) & (ERROR_SLOTS - 1);
    for (unsigned n = 0; n < 32; ++n, pos = (pos + 1) & (ERROR_SLOTS - 1)) {
        ErrorCount *e = &error_counts[pos];
        uintptr_t seen = __atomic_load_n(&e->target, __ATOMIC_ACQUIRE);
        if (!seen) {
            uintptr_t expected = 0;
            if (__atomic_compare_exchange_n(&e->target, &expected, target, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                e->code = code;
                seen = target;
            } else seen = expected;
        }
        if (seen == target && e->code == code) {
            atomic_fetch_add_explicit(&e->count, 1, memory_order_relaxed);
            e->arg0 = args[0];
            return;
        }
    }
}
static void error_report(void)
{
    for (int k = 0; k < 30; ++k) {
        ErrorCount *best = NULL;
        uint32_t best_count = 0;
        for (int i = 0; i < ERROR_SLOTS; ++i) {
            const uint32_t c = atomic_load_explicit(&error_counts[i].count, memory_order_relaxed);
            if (error_counts[i].target && c > best_count) { best = &error_counts[i]; best_count = c; }
        }
        if (!best) break;
        const char *name = import_name(best->target);
        fprintf(stderr, "ERRORS %s %#x x%u (arg0 %#llx) in 30 s\n", name ? name : "?", best->code, best_count,
                (unsigned long long)best->arg0);
        atomic_store_explicit(&best->count, 0, memory_order_relaxed);
    }
}

// Whether a save is mounted (sceSaveDataMount to sceSaveDataUmount) and when one last ended, for
// the Hitch lines.
static _Atomic int save_window;
static _Atomic uint64_t save_ended;
void bb_crash_save_window(int on)
{
    if (!on) atomic_store(&save_ended, armGetSystemTick());
    atomic_store(&save_window, on);
}
static const char *import_name(uintptr_t target)
{
    size_t pos = hash(target);
    for (unsigned count=0; count<TABLE_SIZE && imports[pos].target; ++count, pos=(pos+1)&(TABLE_SIZE-1))
        if (imports[pos].target == target) return imports[pos].name;
    return NULL;
}

// Each guest thread's CPU use and where it goes, every 5 s, for threads at 5% or more:
// "CPU <thread>: N% of a core, host calls M% (top: name ms/count ...)". Host-call time is timed
// at the outermost host call of the thread (enter/leave below).
enum { PROFILE_SLOTS = 64, HOST_TIMED_EVERY = 8 }; // HOST_TIMED_EVERY: see enter()
typedef struct { uintptr_t target; uint64_t ticks; uint32_t calls; } HostProfile;
static _Thread_local uint64_t cpu_next, cpu_last_ticks, cpu_last_wall, host_ticks, host_start;
static _Thread_local unsigned host_depth;
// The thread bridge (thread/bb_switch_thread.c) asks how deep a thread is in port calls.
unsigned bb_crash_port_depth(void) { return host_depth; }
static _Thread_local uintptr_t host_target;
static _Thread_local HostProfile host_profile[PROFILE_SLOTS];
extern void bb_switch_big_alloc_report(void) __attribute__((weak));     // bridge
extern void bb_switch_guest_memory_report(void) __attribute__((weak)); // bridge
// v20 telemetry (weak: absent when the pieces are not linked).
extern void bb_switch_ps4mem_flex_usage(uint64_t *, uint64_t *, uint64_t *) __attribute__((weak));
extern void bb_guest_low_usage(size_t *, size_t *) __attribute__((weak));
extern void bb_host_memory_stats(unsigned long long *, unsigned long long *, unsigned long long *,
                                 unsigned long long *) __attribute__((weak));
static void bb_v20_memory_telemetry(void)
{
    uint64_t flex = 0, flex_peak = 0, flex_total = 0;
    size_t low = 0, low_total = 0;
    unsigned long long rt = 0, rf = 0, rl = 0, hf = 0;
    if (bb_switch_ps4mem_flex_usage) bb_switch_ps4mem_flex_usage(&flex, &flex_peak, &flex_total);
    if (bb_guest_low_usage) bb_guest_low_usage(&low, &low_total);
    if (bb_host_memory_stats) bb_host_memory_stats(&rt, &rf, &rl, &hf);
    fprintf(stderr, "Memory v20: guest flexible %llu MiB mapped (peak %llu) of %llu; guest low %zu MiB used of %zu; "
            "big-alloc region %llu MiB total, %llu free, largest free run %llu MiB; "
            "regular heap %llu MiB free (64 KiB units)\n",
            (unsigned long long)(flex >> 20), (unsigned long long)(flex_peak >> 20),
            (unsigned long long)(flex_total >> 20), low >> 20, low_total >> 20,
            rt >> 20, rf >> 20, rl >> 20, hf >> 20);
}
extern void bb_switch_host_thread_report(void) __attribute__((weak));  // bridge
extern void bb_switch_file_io_report(void) __attribute__((weak));      // file
static _Atomic uint64_t v35_main_wait_calls, v35_main_wait_ticks;
static _Atomic uint64_t v36_rt_host_calls, v36_rt_host_ticks;
static _Thread_local int v36_is_rt = -1;

static void host_profile_add(uintptr_t target, uint64_t ticks)
{
    size_t pos = (target >> 4) & (PROFILE_SLOTS - 1);
    for (unsigned n = 0; n < PROFILE_SLOTS; ++n, pos = (pos + 1) & (PROFILE_SLOTS - 1)) {
        HostProfile *p = &host_profile[pos];
        if (p->target == target || !p->target) {
            p->target = target;
            p->ticks += ticks;
            p->calls += HOST_TIMED_EVERY; // each timed call stands for that many
            return;
        }
    }
}

static int is_wait(uintptr_t target)
{
    for (unsigned i = 0; i < wait_target_count; ++i)
        if (wait_targets[i] == target) return 1;
    return 0;
}

// The first WAIT_DEPTH words on the guest stack from `sp` that point into the game's code.
static void wait_stack(uintptr_t sp)
{
    memset(wait_chain, 0, sizeof(wait_chain));
    MemoryInfo info;
    u32 page;
    if (!sp || (sp & 7) || R_FAILED(svcQueryMemory(&info, &page, sp)) || !(info.perm & Perm_R)) return;
    const uint64_t end = info.addr + info.size;
    unsigned n = 0;
    for (uint64_t p = sp; p + 8 <= end && p < sp + WAIT_SCAN * 8 && n < WAIT_DEPTH; p += 8) {
        const uint64_t v = *(const volatile uint64_t *)(uintptr_t)p;
        if (v >= image_base + 0x1000 && v < image_base + GUEST_TEXT_END) wait_chain[n++] = v - image_base;
    }
}

static void wait_add(uint64_t ticks)
{
    size_t pos = (size_t)((wait_chain[0] ^ wait_chain[1] * 31 ^ wait_chain[2] * 961 ^ wait_chain[3] * 29791) >> 2) &
                 (WAIT_SLOTS - 1);
    for (unsigned n = 0; n < WAIT_SLOTS; ++n, pos = (pos + 1) & (WAIT_SLOTS - 1)) {
        WaitSite *w = &wait_sites[pos];
        if (!w->calls || !memcmp(w->chain, wait_chain, sizeof(wait_chain))) {
            memcpy(w->chain, wait_chain, sizeof(wait_chain));
            w->ticks += ticks;
            w->calls += HOST_TIMED_EVERY;
            return;
        }
    }
}

static void wait_report(uint64_t freq)
{
    char text[1600];
    size_t used = 0;
    for (int k = 0; k < 8 && used < sizeof(text) - 160; ++k) {
        WaitSite *best = NULL;
        for (int i = 0; i < WAIT_SLOTS; ++i)
            if (wait_sites[i].ticks && (!best || wait_sites[i].ticks > best->ticks)) best = &wait_sites[i];
        if (!best) break;
        for (int d = 0; d < WAIT_DEPTH && best->chain[d]; ++d)
            used += (size_t)snprintf(text + used, sizeof(text) - used, d ? "<+%#llx" : " +%#llx",
                                     (unsigned long long)best->chain[d]);
        used += (size_t)snprintf(text + used, sizeof(text) - used, " %.1fms/%u",
                                 (double)best->ticks * 1000.0 / (double)freq, best->calls);
        best->ticks = 0;
    }
    if (used) fprintf(stderr, "WAITS %s:%s\n", bbcpu_get_thread_label(), text);
}

// Every 10 s on the sampler thread: the host heap (the GPU driver grows into it); the guest memory
// walk (40-60 ms) only with BB_GUEST_MEMORY_REPORT=1.
static void memory_report(void)
{
    static int guest_walk = -1;
    if (guest_walk < 0) guest_walk = getenv("BB_GUEST_MEMORY_REPORT") != NULL;
    const u64 total = heapGetTotalSize(), free_bytes = heapGetFreeSize();
    fprintf(stderr, "Heap: %llu MiB host heap, %llu MiB in use, %llu MiB free\n",
            (unsigned long long)(total >> 20), (unsigned long long)((total - free_bytes) >> 20),
            (unsigned long long)(free_bytes >> 20));
    if (bb_switch_big_alloc_report) bb_switch_big_alloc_report();
    bb_v20_memory_telemetry();
    if (guest_walk && bb_switch_guest_memory_report) bb_switch_guest_memory_report();
    if (bb_switch_host_thread_report) bb_switch_host_thread_report();
    if (bb_switch_file_io_report) bb_switch_file_io_report();
    {
        const uint64_t wc = atomic_exchange_explicit(&v35_main_wait_calls, 0, memory_order_relaxed);
        const uint64_t wt = atomic_exchange_explicit(&v35_main_wait_ticks, 0, memory_order_relaxed);
        const uint64_t rc = atomic_exchange_explicit(&v36_rt_host_calls, 0, memory_order_relaxed);
        const uint64_t rt = atomic_exchange_explicit(&v36_rt_host_ticks, 0, memory_order_relaxed);
        if (wc || rc) {
            const double freq = (double)armGetSystemTickFreq();
            const double wms = (double)wt * 1000.0 / freq;
            const double rms = (double)rt * 1000.0 / freq;
            fprintf(stderr, "v36 LOAD (10s): main_wait %llu calls, %.1f ms (avg %.1f ms) | rt_host %llu calls, %.1f ms\n",
                    (unsigned long long)wc, wms, wc ? (wms / (double)wc) : 0.0,
                    (unsigned long long)rc, rms);
        }
    }
}

static void sample_thread_cpu(void)
{
    const uint64_t now = armGetSystemTick();
    const uint64_t freq = armGetSystemTickFreq();
    if (now < cpu_next) return;
    cpu_next = now + 5 * freq;
    u64 ticks = 0;
    if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, CUR_THREAD_HANDLE, UINT64_MAX))) return;
    if (cpu_last_wall && now > cpu_last_wall) {
        const uint64_t wall = now - cpu_last_wall;
        const unsigned percent = (unsigned)((ticks - cpu_last_ticks) * 100 / wall);
        if (percent >= 5) {
            char top[1600] = "";
            const int top_count = strcmp(bbcpu_get_thread_label(), "main") ? 6 : 16;
            size_t used = 0;
            for (int k = 0; k < top_count; ++k) {
                HostProfile *best = NULL;
                for (int i = 0; i < PROFILE_SLOTS; ++i)
                    if (host_profile[i].target && (!best || host_profile[i].ticks > best->ticks))
                        best = &host_profile[i];
                if (!best || !best->ticks) break;
                const char *name = import_name(best->target);
                if (used < sizeof(top) - 96)
                    used += (size_t)snprintf(top + used, sizeof(top) - used, " %s %.1fms/%u",
                                             name ? name : "?", (double)best->ticks * 1000.0 / (double)freq,
                                             best->calls);
                best->ticks = 0; // taken
            }
            fprintf(stderr, "CPU %s: %u%% of a core (on core %u), host calls %u%%%s%s%s\n",
                    bbcpu_get_thread_label(), percent, (unsigned)svcGetCurrentProcessorNumber(), (unsigned)(host_ticks * 100 / wall), top[0] ? " (top:" : "",
                    top[0] ? top : "", top[0] ? ")" : "");
            wait_report(freq);
        }
    }
    memset(host_profile, 0, sizeof(host_profile));
    memset(wait_sites, 0, sizeof(wait_sites));
    host_ticks = 0;
    cpu_last_ticks = ticks;
    cpu_last_wall = now;
}

// The game makes ~2 million host calls a second, so one outermost call in HOST_TIMED_EVERY,
// picked at random (a fixed stride could keep landing on one of a loop's calls), is timed and
// counted HOST_TIMED_EVERY times, and the thread's 5 s report is due only then.
static _Thread_local uint32_t host_pick = 0x9e3779b9u;
static _Thread_local int host_timed;
// The host call the main and render threads are in, for the sampler's Hitch lines.
enum { HITCH_THREADS = 2 };
static _Atomic uintptr_t hitch_host[HITCH_THREADS];
static _Thread_local int hitch_slot = -1; // 0 main, 1 GXRenderThread, 2 other
static void *enter(uintptr_t target,uintptr_t rip,uintptr_t sp)
{
    recent.target=target; recent.rip=rip; recent.sp=sp; recent.active=1;
    if (!host_depth) {
        if (__builtin_expect(hitch_slot < 0, 0)) {
            const char *label = bbcpu_get_thread_label();
            if (strcmp(label, "unnamed"))
                hitch_slot = !strcmp(label, "main") ? 0 : (!strcmp(label, "GXRenderThread") || !strcmp(label, "Render Thread")) ? 1 : 2;
        }
        if (hitch_slot == 0 || hitch_slot == 1)
            atomic_store_explicit(&hitch_host[hitch_slot], target, memory_order_relaxed);
    }
    if (!host_depth++) {
        uint32_t x = host_pick;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        host_pick = x;
        host_timed = (x & (HOST_TIMED_EVERY - 1)) == 0;
        wait_timed = 0;
        if (host_timed) {
            sample_thread_cpu();
            host_target = target;
            if (is_wait(target) && !strcmp(bbcpu_get_thread_label(), "main")) {
                wait_timed = 1;
                wait_stack(sp);
            }
            host_start = armGetSystemTick();
        }
    }
    size_t pos = hash(target);
    for (unsigned count=0; count<TABLE_SIZE && imports[pos].target; ++count, pos=(pos+1)&(TABLE_SIZE-1)) {
        Import *im=&imports[pos];
        if (im->target != target) continue;
        if (!atomic_load_explicit(&im->seen,memory_order_relaxed) &&
            !atomic_exchange_explicit(&im->seen,1,memory_order_relaxed)) {
            fprintf(stderr,"FIRST enter %s guest PC %#" PRIxPTR "\n",im->name,rip);
            fflush(stderr);
            return im;
        }
        break;
    }
    return NULL;
}
static void leave(void *first)
{
    recent.active=0;
    if (host_depth == 1 && (hitch_slot == 0 || hitch_slot == 1))
        atomic_store_explicit(&hitch_host[hitch_slot], 0, memory_order_relaxed);
    if (host_depth && !--host_depth && host_timed) {
        const uint64_t spent = (armGetSystemTick() - host_start) * HOST_TIMED_EVERY;
        host_ticks += spent;
        host_profile_add(host_target, spent);
        if (wait_timed) {
            wait_add(spent);
            atomic_fetch_add_explicit(&v35_main_wait_calls, HOST_TIMED_EVERY, memory_order_relaxed);
            atomic_fetch_add_explicit(&v35_main_wait_ticks, spent, memory_order_relaxed);
            wait_timed = 0;
        }
        if (v36_is_rt < 0) v36_is_rt = (strcmp(bbcpu_get_thread_label(), "Render Thread") == 0);
        if (v36_is_rt) {
            atomic_fetch_add_explicit(&v36_rt_host_calls, HOST_TIMED_EVERY, memory_order_relaxed);
            atomic_fetch_add_explicit(&v36_rt_host_ticks, spent, memory_order_relaxed);
        }
    }
    if (first) {
        Import *im = first;
        fprintf(stderr,"FIRST return %s\n",im->name);
        fflush(stderr);
    }
    // + and - held: a game thread out of its outermost port call ends here when it holds none of
    // the game's locks (thread/bb_leave.h).
    if (__builtin_expect(bb_leaving(), 0) && !host_depth) bb_leave_at_boundary();
}

// Where the busiest threads are, sampled 1000 times a second from a host thread: each
// thread's guest rip (the function the generated code last called into, or the return address
// in its caller after the call). Costs the game nothing. Every 10 s:
// "SAMPLE <thread>: N samples: +offset percent ..." (offsets in the eboot; mapped offline).
static const char *const sample_names[] = {"FMOD mixer thread", "main", "Render Thread", "GXRenderThread",
                                           "Core.Res.PostProcessor_0", "Core.Res.PostProcessor_2",
                                           "FD4JobWorker:0", "HavokWorkerThread", "GXWorker", "CSChrThread0"};
enum { SAMPLE_THREADS = sizeof(sample_names) / sizeof(sample_names[0]), SAMPLE_SLOTS = 8192 };
typedef struct { uint64_t offset; uint32_t count; } RipCount;
static RipCount *sample_tables[SAMPLE_THREADS];
static uint32_t sample_total[SAMPLE_THREADS];

static void sample_add(unsigned t, uint64_t offset)
{
    RipCount *table = sample_tables[t];
    size_t pos = (size_t)((offset * 0x9e3779b97f4a7c15ull) >> 51) & (SAMPLE_SLOTS - 1);
    for (unsigned n = 0; n < 64; ++n, pos = (pos + 1) & (SAMPLE_SLOTS - 1))
        if (table[pos].offset == offset || !table[pos].count) {
            table[pos].offset = offset;
            ++table[pos].count;
            ++sample_total[t];
            return;
        }
}

static void sample_report(unsigned t)
{
    RipCount *table = sample_tables[t];
    if (!sample_total[t]) return;
    // The top 120: a short list leaves most of the main thread's samples out.
    static char text[4096];
    size_t used = 0;
    for (int k = 0; k < 120 && used < sizeof(text) - 40; ++k) {
        RipCount *best = NULL;
        for (int i = 0; i < SAMPLE_SLOTS; ++i)
            if (table[i].count && (!best || table[i].count > best->count)) best = &table[i];
        if (!best) break;
        used += (size_t)snprintf(text + used, sizeof(text) - used, " +%#llx %.1f%%",
                                 (unsigned long long)best->offset,
                                 100.0 * best->count / sample_total[t]);
        best->count = 0;
    }
    fprintf(stderr, "SAMPLE %s: %u samples:%s\n", sample_names[t], sample_total[t], text);
    memset(table, 0, SAMPLE_SLOTS * sizeof(RipCount));
    sample_total[t] = 0;
}

// The last ~2 s of main and GXRenderThread samples with their time. A flip that comes
// 50 ms or more after the last one prints where those threads were in between:
// "Hitch: N ms frame; main: +offset % [host call] ...; render: ..." (bb_hitch_flip).
// The sampler stops before the port relaunches itself for the launcher (bb_crash_stop_threads).
static atomic_int sampler_stop, sampler_running;
enum { HITCH_RING = 2048, HITCH_TOP = 6 };
typedef struct { uint64_t tick, offset; uintptr_t host; } TimedSample;
static TimedSample hitch_ring[HITCH_THREADS][HITCH_RING];
static _Atomic uint32_t hitch_pos[HITCH_THREADS];

static void hitch_record(unsigned h, uint64_t tick, uint64_t offset)
{
    const uint32_t p = atomic_load_explicit(&hitch_pos[h], memory_order_relaxed);
    TimedSample *s = &hitch_ring[h][p & (HITCH_RING - 1)];
    s->tick = tick;
    s->offset = offset;
    s->host = atomic_load_explicit(&hitch_host[h], memory_order_relaxed);
    atomic_store_explicit(&hitch_pos[h], p + 1, memory_order_release);
}

static size_t hitch_summary(unsigned h, uint64_t start, uint64_t end, char *out, size_t room)
{
    typedef struct { uint64_t offset; uintptr_t host; unsigned count; } Spot;
    Spot spots[64];
    unsigned used = 0, total = 0;
    const uint32_t p = atomic_load_explicit(&hitch_pos[h], memory_order_acquire);
    for (uint32_t k = 1; k < HITCH_RING && k <= p; ++k) {
        const TimedSample s = hitch_ring[h][(p - k) & (HITCH_RING - 1)];
        if (s.tick < start) break;
        if (s.tick > end) continue;
        ++total;
        unsigned i = 0;
        while (i < used && (spots[i].offset != s.offset || spots[i].host != s.host)) ++i;
        if (i == used) {
            if (used == 64) continue;
            spots[used++] = (Spot){s.offset, s.host, 0};
        }
        ++spots[i].count;
    }
    size_t n = (size_t)snprintf(out, room, " %s %u samples:", h ? "render" : "main", total);
    for (int k = 0; k < HITCH_TOP && n < room - 80; ++k) {
        Spot *best = NULL;
        for (unsigned i = 0; i < used; ++i)
            if (spots[i].count && (!best || spots[i].count > best->count)) best = &spots[i];
        if (!best) break;
        const char *name = best->host ? import_name(best->host) : NULL;
        n += (size_t)snprintf(out + n, room - n, " +%#llx%s%s %u%%", (unsigned long long)best->offset,
                              best->host ? " in " : "", best->host ? (name ? name : "?") : "",
                              best->count * 100 / total);
        best->count = 0;
    }
    return n < room ? n : room - 1;
}

void bb_hitch_flip(double frame_ms, const char *gpu_text)
{
    static uint64_t last_flip, next_ok;
    static unsigned lines;
    const uint64_t now = armGetSystemTick(), freq = armGetSystemTickFreq();
    const uint64_t start = last_flip;
    last_flip = now;
    if (!start || frame_ms < 50.0 || !atomic_load(&sampler_running) || now < next_ok || lines >= 4000) return;
    next_ok = now + freq / 5;
    ++lines;
    char text[1400];
    size_t n = (size_t)snprintf(text, sizeof(text), "Hitch: %.1f ms frame;", frame_ms);
    for (unsigned h = 0; h < HITCH_THREADS && n < sizeof(text) - 200; ++h)
        n += hitch_summary(h, start, now, text + n, sizeof(text) - n);
    if (atomic_load(&save_window) || atomic_load(&save_ended) >= start)
        n += (size_t)snprintf(text + n, sizeof(text) - n, "; save files written");
    fprintf(stderr, "%s%s%s\n", text, gpu_text && gpu_text[0] ? "; " : "", gpu_text ? gpu_text : "");
}

// Where every guest thread is, every 30 s: "WHERE <thread>: +rip <- +return" (offsets in
// the eboot; a thread waiting in a host call sits at the import stub it called, its caller's
// return address on top of its stack). Finds what a stalled load waits on.
static uint64_t guest_word(uint64_t address)
{
    MemoryInfo info;
    u32 page;
    if (!address || (address & 7) || R_FAILED(svcQueryMemory(&info, &page, address)) ||
        !(info.perm & Perm_R) || info.type == MemType_Unmapped)
        return 0;
    return *(const volatile uint64_t *)(uintptr_t)address;
}
static void where_line(const char *name, uint64_t rip, uint64_t rsp, void *arg)
{
    (void)arg;
    const int rip_in = rip >= image_base && rip - image_base < (UINT64_C(1) << 32);
    uint64_t frames[WAIT_DEPTH];
    unsigned nframes = 0;
    MemoryInfo info;
    u32 page;
    if (rsp && !(rsp & 7) && R_SUCCEEDED(svcQueryMemory(&info, &page, rsp)) &&
        (info.perm & Perm_R) && info.type != MemType_Unmapped) {
        const uint64_t end = info.addr + info.size;
        for (uint64_t p = rsp; p + 8 <= end && p < rsp + WAIT_SCAN * 8 && nframes < WAIT_DEPTH; p += 8) {
            const uint64_t v = *(const volatile uint64_t *)(uintptr_t)p;
            if (v >= image_base + 0x1000 && v < image_base + GUEST_TEXT_END)
                frames[nframes++] = v - image_base;
        }
    }
    char chain[256];
    size_t used = 0;
    if (nframes) {
        for (unsigned i = 0; i < nframes && used < sizeof(chain) - 32; ++i)
            used += (size_t)snprintf(chain + used, sizeof(chain) - used, " <- +%#llx",
                                     (unsigned long long)frames[i]);
    } else {
        const uint64_t ret = guest_word(rsp);
        const int ret_in = ret >= image_base && ret - image_base < (UINT64_C(1) << 32);
        snprintf(chain, sizeof(chain), " <- %s%#llx", ret_in ? "+" : "",
                 (unsigned long long)(ret_in ? ret - image_base : ret));
    }
    fprintf(stderr, "WHERE %s: %s%#llx%s\n", name, rip_in ? "+" : "",
            (unsigned long long)(rip_in ? rip - image_base : rip), chain);
}


static void *rip_sampler(void *arg)
{
    (void)arg;
    const uint64_t freq = armGetSystemTickFreq();
    uint64_t next_report = armGetSystemTick() + 10 * freq;
    for (;;) {
        svcSleepThread(1000000);
        if (atomic_load(&sampler_stop)) break;
        const uint64_t tick = armGetSystemTick();
        for (unsigned t = 0; t < SAMPLE_THREADS; ++t) {
            uint64_t rips[4];
            const size_t n = bbcpu_thread_rips(sample_names[t], rips, 4);
            for (size_t i = 0; i < n; ++i)
                if (rips[i] >= image_base && rips[i] - image_base < (UINT64_C(1) << 32))
                    sample_add(t, rips[i] - image_base);
            if ((t == 1 || t == 2) && n)
                hitch_record(t - 1, tick, rips[0] >= image_base ? rips[0] - image_base : rips[0]);
        }
        if (armGetSystemTick() >= next_report) {
            next_report += 10 * freq;
            for (unsigned t = 0; t < SAMPLE_THREADS; ++t) sample_report(t);
            memory_report();
            static unsigned reports;
            if (++reports % 3 == 0) { bbcpu_thread_states(where_line, NULL); error_report(); }
        }
    }
    atomic_store(&sampler_running, 0);
    return NULL;
}

static void start_rip_sampler(void)
{
    for (unsigned t = 0; t < SAMPLE_THREADS; ++t) {
        sample_tables[t] = calloc(SAMPLE_SLOTS, sizeof(RipCount));
        if (!sample_tables[t]) return;
    }
    pthread_t thread;
    atomic_store(&sampler_running, 1);
    if (pthread_create(&thread, NULL, rip_sampler, NULL) == 0) pthread_detach(thread);
    else atomic_store(&sampler_running, 0);
}

// The sampler and the recompiler's report thread end (each within ~1 s at most).
void bb_crash_stop_threads(void)
{
    atomic_store(&sampler_stop, 1);
    bbcpu_recomp_stop_report();
    for (int i = 0; i < 100 && atomic_load(&sampler_running); ++i) svcSleepThread(10000000);
}

void bb_crash_guest(uintptr_t image)
{
    image_base=image;
    bbcpu_set_host_result_trace(note_error); // errors always counted
    start_rip_sampler();
    bbcpu_set_host_trace(enter,leave,(uintptr_t)__code_start,(uintptr_t)__rodata_start);
    bbcpu_set_fast_host_gate((const int *)&bb_leave_mode);
}

void bb_crash_prepare(void)
{
    FsFileSystem *sd=fsdevGetDeviceFileSystem("sdmc");
    if (!sd) return;
    char path[96];
    for (unsigned i=0;i<256;++i) {
        snprintf(path,sizeof(path),"/switch/sm_ps4/logs/sm_ps4-fault-%03u.txt",i);
        Result rc=fsFsCreateFile(sd,path,0,0);
        if (R_FAILED(rc)) {
            if (R_VALUE(rc)==0x402) continue; // FS path already exists
            fprintf(stderr,"Cannot create fault log (%#x)\n",rc); return;
        }
        rc=fsFsOpenFile(sd,path,FsOpenMode_Write | FsOpenMode_Append,&file);
        if (R_FAILED(rc)) return;
        const char head[]="Marvel's Spider-Man (PS4) Switch 2 diagnostic. Armed for native process fault.\n";
        file_open=R_SUCCEEDED(fsFileWrite(&file,0,head,sizeof(head)-1,FsWriteOption_Flush));
        if (file_open) fprintf(stderr,"Crash record on SD: %s; runner text %#" PRIxPTR "\n",
                                path,(uintptr_t)__code_start);
        return;
    }
}

typedef struct { char data[2048]; size_t n; } Report;
static void line(Report *r,const char *name,uint64_t value)
{
    size_t n=strlen(name);
    if (n+22>sizeof(r->data)-r->n) return;
    memcpy(r->data+r->n,name,n); r->n+=n;
    memcpy(r->data+r->n," 0x",3); r->n+=3;
    for(int i=15;i>=0;--i) r->data[r->n++]="0123456789abcdef"[(value>>(i*4))&15];
    r->data[r->n++]='\n';
}

void bbcpu_jit_stats(uint64_t *blocks, uint64_t *fallbacks);

// libounce invokes this process-local hook on its dedicated exception stack.
// Persist the native context before querying interpreter TLS. No stdio or guest
// address is used to obtain the native PC, link register or fault address.
void __libnx_exception_handler(ThreadExceptionDump *d)
{
    // v6: say at once, in the main log, that the handler ran, before touching the fault file or
    // any interpreter state. If the process dies here, this line is still on the SD card.
    if (!atomic_flag_test_and_set(&fault_started)) {
        static const char entered[] = "\nNATIVE FAULT: __libnx_exception_handler entered (v6)\n";
        emergency_log(entered, sizeof(entered) - 1);
        Report r={0};
        line(&r,"exception",d->error_desc); line(&r,"native_pc",d->pc.x);
        line(&r,"native_pc_runner_offset",d->pc.x - (uintptr_t)__code_start);
        line(&r,"native_lr",d->lr.x);
        line(&r,"native_lr_runner_offset",d->lr.x - (uintptr_t)__code_start);
        line(&r,"native_sp",d->sp.x);
        line(&r,"far",d->far.x); line(&r,"esr",d->esr);
        line(&r,"runner_base",(uintptr_t)__code_start); line(&r,"guest_base",image_base);
        line(&r,"fault_file_open",(uint64_t)file_open);
        emergency_log(r.data, r.n);
        if (file_open)
            (void)fsFileWrite(&file,0,r.data,r.n,FsWriteOption_Flush);
        r.n=0;
        for (unsigned i=0;i<29;++i) {
            char key[]={'x',(char)('0'+i/10),(char)('0'+i%10),0};
            line(&r,key,d->cpu_gprs[i].x);
        }
        line(&r,"guest_rip",bbcpu_guest_rip()); line(&r,"last_host",recent.target);
        line(&r,"last_guest_pc",recent.rip); line(&r,"last_guest_sp",recent.sp);
        line(&r,"in_host_call",recent.active);
        uint64_t jit_blocks=0, jit_fallbacks=0;
        bbcpu_jit_stats(&jit_blocks,&jit_fallbacks);
        line(&r,"jit_blocks",jit_blocks);
        emergency_log(r.data, r.n);
        if (file_open) {
            s64 size=0;
            if (R_FAILED(fsFileGetSize(&file,&size)) || size < 0) size = 0;
            (void)fsFileWrite(&file,size,r.data,r.n,FsWriteOption_Flush);
        }
    }
    svcExitProcess();
}

// Where every game thread is (game threads that did not end for the launcher).
void bb_crash_report_where(void)
{
    bbcpu_thread_states(where_line, NULL);
}
