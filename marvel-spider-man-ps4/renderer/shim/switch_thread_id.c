#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
uint64_t bb_gettid(void)
{
    u64 id = 0;
    return R_SUCCEEDED(svcGetThreadId(&id, CUR_THREAD_HANDLE)) ? id : 0;
}

unsigned bb_switch_available_cores(void)
{
    u64 mask = 0;
    if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || !mask)
        return 1;
    return (unsigned)__builtin_popcountll(mask);
}

void bb_switch_background_thread(void)
{
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_PriorityMask, CUR_PROCESS_HANDLE, 0)) && mask)
        svcSetThreadPriority(CUR_THREAD_HANDLE, (unsigned)(63 - __builtin_clzll(mask)));
}

// bbport: the calling thread's CPU time in ns (all cores), for the Frame stats'
// GPU-thread us/draw (liverpool.cpp). 0 if the kernel does not say.
uint64_t bb_switch_thread_cpu_ns(void)
{
    u64 ticks = 0;
    const Result rc = svcGetInfo(&ticks, InfoType_ThreadTickCount, CUR_THREAD_HANDLE, TickCountInfo_Total);
    Result old_rc = 0;
    if (R_FAILED(rc)) old_rc = svcGetInfo(&ticks, InfoType_ThreadTickCountDeprecated, CUR_THREAD_HANDLE,
                                          TickCountInfo_Total);
    // Said once: what the kernel answered.
    static _Atomic int told;
    if (!told++)
        printf("Thread CPU time: GetInfo(ThreadTickCount) rc 0x%x, deprecated 0x%x, %llu ticks\n",
               (unsigned)rc, (unsigned)old_rc, (unsigned long long)ticks);
    if (R_FAILED(rc) && R_FAILED(old_rc)) return 0;
    const u64 freq = armGetSystemTickFreq();
    return freq ? (uint64_t)((unsigned __int128)ticks * 1000000000u / freq) : 0;
}

// bbport: where the busiest threads spend their CPU time. With dev/gpu-profile
// (BB_GPU_PROFILE=1), or BB_HOST_SAMPLE=1 alone, a sampler thread looks at each of them 1000 times
// a second: the renderer's command thread, its recording thread and draw recorder, and the game's
// main and render threads. A sample pauses the thread for a moment (svcSetThreadActivity), reads
// its pc, lr and the return addresses of the four frame records above (x29's chain), and lets it
// go on. Every 10 s:
//   "HOSTSAMPLE <thread>: N samples, M missed: pc +off pct ... | lr ... | c1 ... | c4 ..."
// with offsets from the start of the program (__start__, address 0 of the build's .elf), mapped to
// functions offline. The game's recompiled code is in the program too, so its functions show up by
// their guest address. BB_HOST_SAMPLE=0 turns the sampler off.
extern char __start__[];

static const char *const sampled_names[] = {"shadPS4:GpuCommandProcessor", "bb:VkRecorder", "bb:DrawRec",
                                            "main", "GXRenderThread"};
// The pc tables hold 65536 places (BB_HOST_SAMPLE_DUMP writes them whole every 10 s, for
// an instruction-level profile offline: logs/sm_ps4-hostsample.bin).
enum { SAMPLED = sizeof(sampled_names) / sizeof(sampled_names[0]), SAMPLE_SLOTS = 16384, PC_SLOTS = 65536 };
typedef struct {
    uint32_t offset;
    uint32_t count;
} SampleHit;
typedef struct {
    _Atomic Handle handle;
    SampleHit *pc;
    SampleHit *lr;
    SampleHit *c1, *c2, *c3, *c4; // callers from the frame-pointer chain
    uint64_t stack_lo, stack_hi; // the readable region the last frame was in
    uint32_t total;
    uint32_t missed;
} SampledThread;
static SampledThread sampled[SAMPLED];
static atomic_int sampler_started;

static int sampler_wanted(void)
{
    const char *profile = getenv("BB_GPU_PROFILE");
    const char *sample = getenv("BB_HOST_SAMPLE");
    // BB_HOST_SAMPLE=1 turns it on without the GPU timer, whose timestamps cost frame rate.
    if (sample && sample[0] == '1') return 1;
    return profile && profile[0] == '1' && !(sample && sample[0] == '0');
}

static void sample_hit(SampleHit *table, size_t slots, uint64_t address)
{
    const uint64_t base = (uint64_t)(uintptr_t)__start__;
    if (address < base || address - base >= (UINT64_C(1) << 32)) return;
    const uint32_t offset = (uint32_t)(address - base);
    size_t pos = (size_t)(((uint64_t)offset * 0x9e3779b97f4a7c15ull) >> 40) & (slots - 1);
    for (unsigned n = 0; n < 64; ++n, pos = (pos + 1) & (slots - 1))
        if (table[pos].offset == offset || !table[pos].count) {
            table[pos].offset = offset;
            ++table[pos].count;
            return;
        }
}

// One frame record (previous x29, return address) at FP, if FP is in readable memory.
static int read_frame(SampledThread *s, uint64_t fp, uint64_t record[2])
{
    if (!fp || (fp & 7)) return 0;
    if (fp < s->stack_lo || fp + 16 > s->stack_hi) {
        MemoryInfo info;
        u32 page_info;
        if (R_FAILED(svcQueryMemory(&info, &page_info, fp)) || !(info.perm & Perm_R) ||
            info.type == MemType_Unmapped || fp + 16 > info.addr + info.size)
            return 0;
        s->stack_lo = info.addr;
        s->stack_hi = info.addr + info.size;
    }
    memcpy(record, (const void *)(uintptr_t)fp, 16);
    return 1;
}

static size_t sample_top(SampleHit *table, size_t slots, uint32_t total, int top, char *text, size_t room)
{
    size_t used = 0;
    for (int k = 0; k < top && used + 24 < room; ++k) {
        SampleHit *best = NULL;
        for (size_t i = 0; i < slots; ++i)
            if (table[i].count && (!best || table[i].count > best->count)) best = &table[i];
        if (!best) break;
        used += (size_t)snprintf(text + used, room - used, " +%x %.1f", best->offset,
                                 100.0 * best->count / total);
        best->count = 0;
    }
    memset(table, 0, slots * sizeof(SampleHit));
    return used;
}

// BB_HOST_SAMPLE_DUMP=1, or a path: each thread's whole pc table for the 10 s, appended to
// logs/sm_ps4-hostsample.bin before the report clears it. A record: "HSD1", the window
// number, the thread's index in sampled_names, its samples, then the number of places and that
// many (offset, count) pairs, all u32 little-endian. The text log says "HOSTSAMPLE window N" with
// its time, to match the windows with the Frame stats lines.
static FILE *sample_dump;
static uint32_t sample_window;
static void sample_dump_open(void)
{
    const char *want = getenv("BB_HOST_SAMPLE_DUMP");
    if (!want || !want[0] || !strcmp(want, "0")) return;
    const char *path = strcmp(want, "1") ? want : "sdmc:/switch/sm_ps4/logs/sm_ps4-hostsample.bin";
    sample_dump = fopen(path, "wb");
    printf("Host sampler: whole pc tables to %s%s\n", path, sample_dump ? "" : " (could not open it)");
}
static void sample_dump_thread(unsigned t, const SampledThread *s)
{
    if (!sample_dump || !s->total) return;
    uint32_t n = 0;
    for (size_t i = 0; i < PC_SLOTS; ++i) n += s->pc[i].count != 0;
    const uint32_t head[5] = {0x31445348u /* "HSD1" */, sample_window, t, s->total, n};
    fwrite(head, sizeof(head), 1, sample_dump);
    for (size_t i = 0; i < PC_SLOTS; ++i)
        if (s->pc[i].count) fwrite(&s->pc[i], sizeof(SampleHit), 1, sample_dump);
}

static void sample_report(void)
{
    static char text[8192];
    for (unsigned t = 0; t < SAMPLED; ++t) {
        SampledThread *s = &sampled[t];
        if (!s->total && !s->missed) continue;
        size_t used = (size_t)snprintf(text, sizeof(text), "HOSTSAMPLE %s: %u samples, %u missed: pc",
                                       sampled_names[t], s->total, s->missed);
        if (s->total) {
            sample_dump_thread(t, s);
            used += sample_top(s->pc, PC_SLOTS, s->total, 80, text + used, sizeof(text) - used);
            used += (size_t)snprintf(text + used, sizeof(text) - used, " | lr");
            used += sample_top(s->lr, SAMPLE_SLOTS, s->total, 40, text + used, sizeof(text) - used);
            used += (size_t)snprintf(text + used, sizeof(text) - used, " | c1");
            used += sample_top(s->c1, SAMPLE_SLOTS, s->total, 40, text + used, sizeof(text) - used);
            used += (size_t)snprintf(text + used, sizeof(text) - used, " | c2");
            used += sample_top(s->c2, SAMPLE_SLOTS, s->total, 40, text + used, sizeof(text) - used);
            used += (size_t)snprintf(text + used, sizeof(text) - used, " | c3");
            used += sample_top(s->c3, SAMPLE_SLOTS, s->total, 40, text + used, sizeof(text) - used);
            used += (size_t)snprintf(text + used, sizeof(text) - used, " | c4");
            used += sample_top(s->c4, SAMPLE_SLOTS, s->total, 40, text + used, sizeof(text) - used);
        }
        printf("%s\n", text);
        s->total = 0;
        s->missed = 0;
    }
    if (sample_dump) {
        fflush(sample_dump);
        printf("HOSTSAMPLE window %u written\n", sample_window);
    }
    ++sample_window;
    fflush(stdout);
}

static void *sampler_main(void *argument)
{
    (void)argument;
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_PriorityMask, CUR_PROCESS_HANDLE, 0)) && mask)
        svcSetThreadPriority(CUR_THREAD_HANDLE, (unsigned)__builtin_ctzll(mask)); // the highest allowed
    printf("Host sampler: on (1000 samples a second, a report every 10 s)\n");
    sample_dump_open();
    const u64 freq = armGetSystemTickFreq();
    u64 next_report = armGetSystemTick() + 10 * freq;
    for (;;) {
        svcSleepThread(1000000);
        for (unsigned t = 0; t < SAMPLED; ++t) {
            SampledThread *s = &sampled[t];
            const Handle handle = atomic_load_explicit(&s->handle, memory_order_acquire);
            if (!handle) continue;
            if (R_FAILED(svcSetThreadActivity(handle, ThreadActivity_Paused))) {
                ++s->missed;
                continue;
            }
            ThreadContext context;
            Result rc = svcGetThreadContext3(&context, handle);
            for (int retry = 0; R_FAILED(rc) && retry < 3; ++retry) {
                svcSleepThread(0);
                rc = svcGetThreadContext3(&context, handle);
            }
            // Callers up x29's chain, while the thread's stack holds still.
            uint64_t callers[4] = {0, 0, 0, 0};
            if (R_SUCCEEDED(rc)) {
                uint64_t fp = context.fp, record[2];
                for (int level = 0; level < 4 && read_frame(s, fp, record); ++level) {
                    callers[level] = record[1];
                    if (record[0] <= fp) break; // a caller's record is higher on the stack
                    fp = record[0];
                }
            }
            svcSetThreadActivity(handle, ThreadActivity_Runnable);
            if (R_FAILED(rc)) {
                ++s->missed;
                continue;
            }
            ++s->total;
            sample_hit(s->pc, PC_SLOTS, context.pc.x);
            sample_hit(s->lr, SAMPLE_SLOTS, context.lr);
            if (callers[0]) sample_hit(s->c1, SAMPLE_SLOTS, callers[0]);
            if (callers[1]) sample_hit(s->c2, SAMPLE_SLOTS, callers[1]);
            if (callers[2]) sample_hit(s->c3, SAMPLE_SLOTS, callers[2]);
            if (callers[3]) sample_hit(s->c4, SAMPLE_SLOTS, callers[3]);
        }
        if (armGetSystemTick() >= next_report) {
            next_report += 10 * freq;
            sample_report();
        }
    }
    return NULL;
}

// Every named renderer thread's CPU time, every 10 s ("Renderer threads:"). The draw pipe's
// "stage B busy" is wall time inside its packets; against this line it shows how much of that the
// thread spent waiting for a core.
enum { NAMED = 48 };
static struct {
    char name[40];
    _Atomic Handle handle;
    uint64_t last_ticks;
    uint64_t flip_ticks; // at the last flip
} named[NAMED];
static atomic_uint named_count;
static uint64_t named_wall;

static void named_add(const char *name)
{
    if (strncmp(name, "bb:", 3) && strncmp(name, "shadPS4:", 8)) return; // the game's have their CPU lines
    const Handle self = threadGetCurHandle();
    const unsigned count = atomic_load_explicit(&named_count, memory_order_acquire);
    for (unsigned i = 0; i < count && i < NAMED; ++i)
        if (!strcmp(named[i].name, name)) { // the same thread started again
            named[i].last_ticks = 0;
            named[i].flip_ticks = 0;
            atomic_store_explicit(&named[i].handle, self, memory_order_release);
            return;
        }
    const unsigned slot = atomic_fetch_add_explicit(&named_count, 1, memory_order_acq_rel);
    if (slot >= NAMED) return;
    snprintf(named[slot].name, sizeof(named[slot].name), "%s", name);
    atomic_store_explicit(&named[slot].handle, self, memory_order_release);
}

void bb_switch_renderer_cpu_report(void)
{
    const uint64_t now = armGetSystemTick();
    const uint64_t wall = named_wall ? now - named_wall : 0;
    named_wall = now;
    char line[1024];
    size_t used = 0;
    unsigned total = 0;
    const unsigned count = atomic_load_explicit(&named_count, memory_order_acquire);
    for (unsigned i = 0; i < count && i < NAMED; ++i) {
        const Handle h = atomic_load_explicit(&named[i].handle, memory_order_acquire);
        u64 ticks = 0;
        if (!h || R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, TickCountInfo_Total))) continue;
        const uint64_t last = named[i].last_ticks;
        named[i].last_ticks = ticks;
        if (!wall || !last || ticks < last) continue;
        const unsigned percent = (unsigned)((ticks - last) * 100 / wall);
        total += percent;
        if (percent >= 2 && used + 64 < sizeof(line))
            used += (size_t)snprintf(line + used, sizeof(line) - used, "%s %s %u%%", used ? "," : "",
                                     named[i].name, percent);
    }
    if (wall && used)
        printf("Renderer threads, CPU time over %.1f s (%% of a core):%s; all %u%%\n",
               (double)wall / (double)armGetSystemTickFreq(), line, total);
}

// At every flip; with `out`, the busiest renderer threads' time on a core since the last flip.
size_t bb_switch_renderer_cpu_flip(char *out, size_t room)
{
    enum { TOP = 5 };
    unsigned top_index[TOP];
    uint64_t top_ticks[TOP] = {0};
    const unsigned count = atomic_load_explicit(&named_count, memory_order_acquire);
    for (unsigned i = 0; i < count && i < NAMED; ++i) {
        const Handle h = atomic_load_explicit(&named[i].handle, memory_order_acquire);
        u64 ticks = 0;
        if (!h || R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, TickCountInfo_Total))) continue;
        const uint64_t last = named[i].flip_ticks;
        named[i].flip_ticks = ticks;
        if (!last || ticks <= last) continue;
        const uint64_t spent = ticks - last;
        for (unsigned k = 0; k < TOP; ++k) {
            if (spent <= top_ticks[k]) continue;
            for (unsigned m = TOP - 1; m > k; --m) {
                top_ticks[m] = top_ticks[m - 1];
                top_index[m] = top_index[m - 1];
            }
            top_ticks[k] = spent;
            top_index[k] = i;
            break;
        }
    }
    if (!out || room < 64) return 0;
    const double freq = (double)armGetSystemTickFreq();
    size_t used = (size_t)snprintf(out, room, "renderer threads on a core:");
    for (unsigned k = 0; k < TOP && top_ticks[k] && used + 64 < room; ++k) {
        const char *name = named[top_index[k]].name;
        const char *colon = strchr(name, ':');
        used += (size_t)snprintf(out + used, room - used, "%s %s %.1f", k ? "," : "", colon ? colon + 1 : name,
                                 (double)top_ticks[k] * 1000.0 / freq);
    }
    used += (size_t)snprintf(out + used, room - used, " ms");
    return used < room ? used : room - 1;
}

void bb_switch_sched_renderer_thread(const char *name) __attribute__((weak)); // runner

// The calling thread, named `name`: sampled if it is one of sampled_names. The sampler starts with
// the renderer's command thread (after dev/gpu-profile is read).
void bb_switch_sampler_register(const char *name)
{
    if (!name) return;
    named_add(name);
    if (bb_switch_sched_renderer_thread) bb_switch_sched_renderer_thread(name);
    for (unsigned t = 0; t < SAMPLED; ++t) {
        if (strcmp(name, sampled_names[t])) continue;
        atomic_store_explicit(&sampled[t].handle, threadGetCurHandle(), memory_order_release);
        if (t == 0 && sampler_wanted() && !atomic_exchange(&sampler_started, 1)) {
            for (unsigned i = 0; i < SAMPLED; ++i) {
                sampled[i].pc = calloc(PC_SLOTS, sizeof(SampleHit));
                sampled[i].lr = calloc(SAMPLE_SLOTS, sizeof(SampleHit));
                sampled[i].c1 = calloc(SAMPLE_SLOTS, sizeof(SampleHit));
                sampled[i].c2 = calloc(SAMPLE_SLOTS, sizeof(SampleHit));
                sampled[i].c3 = calloc(SAMPLE_SLOTS, sizeof(SampleHit));
                sampled[i].c4 = calloc(SAMPLE_SLOTS, sizeof(SampleHit));
                if (!sampled[i].pc || !sampled[i].lr || !sampled[i].c1 || !sampled[i].c2 ||
                    !sampled[i].c3 || !sampled[i].c4) return;
            }
            pthread_t thread;
            if (pthread_create(&thread, NULL, sampler_main, NULL) == 0) pthread_detach(thread);
        }
        return;
    }
}
