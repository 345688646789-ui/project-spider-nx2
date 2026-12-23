// SPDX-License-Identifier: GPL-2.0-or-later
#define _XOPEN_SOURCE 700
#include "../bb_switch_thread.h"

#include <assert.h>
#include <signal.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <string.h>

static alignas(64) unsigned char arena[2 * 1024 * 1024];
static _Atomic size_t offset = 512;
static int32_t (*mask)(int32_t, const void *, void *);

static void *allocate(size_t bytes, void *opaque)
{
    (void)opaque;
    size_t begin = atomic_fetch_add(&offset, (bytes + 63) / 64 * 64);
    assert(bytes <= sizeof(arena) && begin <= sizeof(arena) - bytes);
    return arena + begin;
}

static void set_pointer(uintptr_t tcb, void *opaque) { (void)tcb; (void)opaque; }
static void set_label(const char *name, void *opaque) { (void)name; (void)opaque; }

static uint64_t enter(uintptr_t fn, uintptr_t arg, void *stack, size_t bytes, void *opaque)
{
    (void)stack; (void)bytes; (void)opaque;
    assert(fn == 1 && arg == 2);
    uint32_t *query = (uint32_t *)(arena + 96);
    assert(mask(0, NULL, query) == 0);
    assert(query[0] == 8 && query[3] == 0x80000000); // Inherited across guest pthread_create.
    assert(mask(2, query, query) == 0);
    assert(query[0] == 8);
    assert(mask(99, NULL, query) == 0 && query[0] == 0 && query[3] == 0);
    return 3;
}

int main(void)
{
    BbSwitchThreadState state;
    BbSwitchThreadCallbacks cb = {.alloc_guest = allocate, .enter_guest = enter,
                                  .set_pointer = set_pointer, .set_label = set_label};
    assert(bb_switch_thread_init(&state, &cb, NULL, 0, 0, 16) == 0);
    state.guest_base = (uintptr_t)arena;
    state.guest_size = sizeof(arena);
    assert(bb_switch_thread_attach_main(&state) == 0);
#define IMPORT(nid) ((void *)bb_switch_thread_resolve(nid, 0, &state))
    mask = IMPORT("6xVpy0Fdq+I#p#J");
    assert(mask && (void *)mask == IMPORT("aPcyptbOiZs#p#J"));
    assert(!bb_switch_thread_resolve("6xVpy0Fdq+I#p#J", 1, &state));
    int32_t *(*error_slot)(void) = IMPORT("9BcDykPmo1I#p#J");
    int32_t (*create)(void **, void **, uintptr_t, void *, const char *) = IMPORT("6UgtwV+0zb4#p#J");
    int32_t (*join)(void *, void **) = IMPORT("onNY9Byn-W8#p#J");
    sigset_t host_before, host_after;
    assert(pthread_sigmask(SIG_SETMASK, NULL, &host_before) == 0);
    uint32_t *input = (uint32_t *)arena, *output = (uint32_t *)(arena + 32);
    input[0] = (1u << 8) | (1u << 16) | 8; // Guest SIGKILL, SIGSTOP and a valid bit.
    input[3] = 0x80000000;
    assert(mask(1, input, output) == 0 && output[0] == 0);
    assert(mask(0, NULL, output) == 0 && output[0] == 8 && output[3] == 0x80000000);
    assert(mask(0, input, output) == -1 && *error_slot() == 22);
    assert(mask(1, input, (void *)UINTPTR_MAX) == -1 && *error_slot() == 14);
    assert(mask(2, arena + sizeof(arena) - 15, NULL) == -1 && *error_slot() == 14);
    void *child, *result;
    assert(create(&child, NULL, 1, (void *)2, "signal mask test") == 0);
    assert(join(child, &result) == 0 && result == (void *)3);
    assert(mask(0, NULL, output) == 0 && output[0] == 8 && output[3] == 0x80000000);
    uint32_t *end = (uint32_t *)(arena + sizeof(arena) - 16);
    memset(end, 0xff, 16);
    assert(mask(3, end, end) == 0 && end[0] == 8); // Aliasing input/output at arena boundary.
    assert(mask(0, NULL, output) == 0 && output[0] == 0xfffefeff && output[1] == UINT32_MAX);
    assert(pthread_sigmask(SIG_SETMASK, NULL, &host_after) == 0);
    assert(memcmp(&host_before, &host_after, sizeof(host_after)) == 0);
}
