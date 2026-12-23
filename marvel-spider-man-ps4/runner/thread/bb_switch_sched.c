// SPDX-License-Identifier: GPL-2.0-or-later
// Thread placement (v34 Spider-Man Switch 2 tuning):
// Give 98%-busy Render Thread and 61-85%-busy GpuCommandProcessor dedicated cores
// so they keep hot L2 caches and never starve main, Asset Load, Archive IO, or Job workers.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// dev/env.txt BB_MAIN_CORE:
//   "off"    -> disable pinning
//   default  -> v34 pinning on 6-core Switch 2 (app_cores 0x3f):
//               Render Thread -> highest core (5)
//               shadPS4:GpuCommandProcessor -> second-highest core (4)
//               all other threads (main, Archive IO, Asset Load, Texture Streaming, Job workers, VkRecorder) -> remaining cores (0x0f)
enum { PINNED_MAX = 192 };
enum { ROLE_OTHER = 0, ROLE_RENDER = 1, ROLE_GPU_CMD = 2 };
typedef struct { Handle handle; s32 ideal; u32 mask; int role; char name[32]; } Pinned;
static Pinned pinned[PINNED_MAX];
static int pinned_count;
static int pin_mode = -1; // 0 off, 1 on
static int render_core = -1;
static int gpucmd_core = -1;
static u32 app_cores;
static unsigned pin_next;

static int highest_bit(u32 m)
{
    return m ? 31 - __builtin_clz(m) : -1;
}

static void pin_apply(const Pinned *p)
{
    if (render_core < 0) return;
    if (p->role == ROLE_RENDER) {
        svcSetThreadCoreMask(p->handle, render_core, 1u << render_core);
    } else if (p->role == ROLE_GPU_CMD && gpucmd_core >= 0) {
        svcSetThreadCoreMask(p->handle, gpucmd_core, 1u << gpucmd_core);
    } else {
        u32 reserved = (1u << render_core) | (gpucmd_core >= 0 ? (1u << gpucmd_core) : 0u);
        const u32 mask = (p->mask ? p->mask : app_cores) & ~reserved;
        if (!mask) return;
        s32 ideal = p->ideal;
        while (ideal < 0 || ideal > 31 || !(mask >> ideal & 1)) ideal = (s32)(pin_next++ % 32);
        svcSetThreadCoreMask(p->handle, ideal, mask);
    }
}

// Once, under `lock`.
static void pin_start(void)
{
    if (pin_mode >= 0) return;
    const char *env = getenv("BB_MAIN_CORE");
    u64 cores = 0;
    if (R_FAILED(svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) cores = 0;
    app_cores = (u32)cores;
    pin_mode = 1;
    if (env && !strcmp(env, "off")) pin_mode = 0;
    if (pin_mode == 0 || __builtin_popcount(app_cores) < 4) {
        render_core = -1;
        gpucmd_core = -1;
    } else {
        render_core = highest_bit(app_cores);
        u32 rest = app_cores & ~(1u << render_core);
        gpucmd_core = (__builtin_popcount(app_cores) >= 5) ? highest_bit(rest) : -1;
    }
    u32 other_mask = app_cores & ~((render_core >= 0 ? (1u << render_core) : 0u) |
                                   (gpucmd_core >= 0 ? (1u << gpucmd_core) : 0u));
    fprintf(stderr, "Core pinning (v34): %s (app cores 0x%x; Render Thread -> core %d, GpuCommandProcessor -> core %d, others -> 0x%x)\n",
            render_core < 0 ? "off" : "on", (unsigned)app_cores, render_core, gpucmd_core, (unsigned)other_mask);
}

static void pin_register(const char *name, int role, int by_name)
{
    s32 ideal = -1;
    u64 mask = 0;
    const Handle self = threadGetCurHandle();
    if (R_FAILED(svcGetThreadCoreMask(&ideal, &mask, self))) return;
    pthread_mutex_lock(&lock);
    pin_start();
    if (render_core >= 0) {
        Pinned *p = NULL;
        if (by_name)
            for (int i = 0; i < pinned_count && !p; ++i)
                if (pinned[i].role == role && !strcmp(pinned[i].name, name)) p = &pinned[i];
        if (!p && pinned_count < PINNED_MAX) p = &pinned[pinned_count++];
        if (p) {
            p->handle = self;
            p->ideal = ideal;
            p->mask = (u32)mask;
            p->role = role;
            snprintf(p->name, sizeof(p->name), "%s", name);
            pin_apply(p);
        }
    }
    pthread_mutex_unlock(&lock);
}

// bb_switch_thread.c: each game thread at its start (initial), main when it attaches.
void bb_switch_thread_sched(const char *name, int prio, uint64_t affinity, int initial)
{
    (void)prio;
    (void)affinity;
    if (!initial || !name) return;
    int role = !strcmp(name, "Render Thread") ? ROLE_RENDER : ROLE_OTHER;
    pin_register(name, role, 0);
}

// The renderer's shim (switch_thread_id.c): each renderer thread as it is named.
void bb_switch_sched_renderer_thread(const char *name)
{
    if (!name) return;
    int role = !strcmp(name, "shadPS4:GpuCommandProcessor") ? ROLE_GPU_CMD : ROLE_OTHER;
    pin_register(name, role, 1);
}

// Spin waits in game code (pause, and the job system's wait at 0x21b8710, which spins on the
// worker queues' locks while the workers run the jobs it waits for).
void bb_spin_wait(void)
{
    __asm__ volatile("yield");
}

// The calling thread ends: its handle may be reused.
void bb_switch_sched_forget(void)
{
    const Handle self = threadGetCurHandle();
    pthread_mutex_lock(&lock);
    for (int i = 0; i < pinned_count; ++i)
        if (pinned[i].handle == self) {
            pinned[i] = pinned[--pinned_count];
            break;
        }
    pthread_mutex_unlock(&lock);
}
