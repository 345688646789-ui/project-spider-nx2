// SPDX-License-Identifier: GPL-2.0-or-later
// Thread placement: the game's main thread on a core of its own, and the game's spin waits.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// Main on a core of its own. Otherwise main moves over all six cores, shares each with threads of
// its priority and leaves its L2 behind at each move. When on, main runs only on one core and
// every game and renderer thread only on the others.
// dev/env.txt BB_MAIN_CORE: on (default), off, or a core number (on).
enum { PINNED_MAX = 192 };
typedef struct { Handle handle; s32 ideal; u32 mask; int is_main; char name[32]; } Pinned;
static Pinned pinned[PINNED_MAX];
static int pinned_count;
static int pin_mode = -1; // 0 off, 1 on
static int pin_core = -1;
static u32 app_cores;
static unsigned pin_next;

static void pin_apply(const Pinned *p)
{
    if (pin_core < 0) return;
    if (p->is_main) {
        svcSetThreadCoreMask(p->handle, pin_core, 1u << pin_core);
    } else {
        const u32 mask = (p->mask ? p->mask : app_cores) & ~(1u << pin_core);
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
    else if (env && env[0] >= '0' && env[0] <= '9' && !env[1]) pin_core = env[0] - '0';
    if (pin_core < 0 || !(app_cores >> pin_core & 1)) pin_core = app_cores ? 31 - __builtin_clz(app_cores) : -1;
    if (pin_mode == 0 || __builtin_popcount(app_cores) < 3) pin_core = -1;
    fprintf(stderr, "Main core: %s (app cores 0x%x; core %d to main alone)\n", pin_core < 0 ? "off" : "on",
            (unsigned)app_cores, pin_core);
}

static void pin_register(const char *name, int is_main, int by_name)
{
    s32 ideal = -1;
    u64 mask = 0;
    const Handle self = threadGetCurHandle();
    if (R_FAILED(svcGetThreadCoreMask(&ideal, &mask, self))) return;
    pthread_mutex_lock(&lock);
    pin_start();
    if (pin_core >= 0) {
        Pinned *p = NULL;
        if (by_name)
            for (int i = 0; i < pinned_count && !p; ++i)
                if (!pinned[i].is_main && !strcmp(pinned[i].name, name)) p = &pinned[i];
        if (!p && pinned_count < PINNED_MAX) p = &pinned[pinned_count++];
        if (p) {
            p->handle = self;
            p->ideal = ideal;
            p->mask = (u32)mask;
            p->is_main = is_main;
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
    pin_register(name, !strcmp(name, "main"), 0);
}

// The renderer's shim (switch_thread_id.c): each renderer thread as it is named.
void bb_switch_sched_renderer_thread(const char *name)
{
    if (name) pin_register(name, 0, 1);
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
