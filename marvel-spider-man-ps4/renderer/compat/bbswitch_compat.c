// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: mmap/munmap/mprotect/madvise for the renderer on libnx (see sys/mman.h).
#include "sys/mman.h"
#include <errno.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

typedef struct { void *base; size_t size; } Mapping;
static Mapping *maps;
static size_t map_count, map_capacity;
static Mutex map_lock;
static _Atomic size_t mapped_bytes;
static _Atomic unsigned long ignored_protects;

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    (void)prot; (void)offset;
    if (!length || !(flags & MAP_ANONYMOUS) || fd != -1 || (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) ||
        (addr && (flags & MAP_SHARED))) {
        errno = ENOTSUP;
        return MAP_FAILED;
    }
    size_t size = (length + 0xfff) & ~(size_t)0xfff;
    void *p = memalign(0x1000, size);
    if (!p) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    memset(p, 0, size);
    mutexLock(&map_lock);
    if (map_count == map_capacity) {
        size_t cap = map_capacity ? map_capacity * 2 : 64;
        Mapping *grown = realloc(maps, cap * sizeof(*grown));
        if (!grown) {
            mutexUnlock(&map_lock);
            free(p);
            errno = ENOMEM;
            return MAP_FAILED;
        }
        maps = grown;
        map_capacity = cap;
    }
    maps[map_count++] = (Mapping){p, size};
    mutexUnlock(&map_lock);
    atomic_fetch_add(&mapped_bytes, size);
    if (size >= (8u << 20))
        fprintf(stderr, "bbswitch: mmap %zu MiB (total %zu MiB)\n", size >> 20,
                atomic_load(&mapped_bytes) >> 20);
    return p;
}

int munmap(void *addr, size_t length)
{
    (void)length;
    mutexLock(&map_lock);
    for (size_t i = 0; i < map_count; ++i) {
        if (maps[i].base != addr) continue;
        size_t size = maps[i].size;
        maps[i] = maps[--map_count];
        mutexUnlock(&map_lock);
        free(addr);
        atomic_fetch_sub(&mapped_bytes, size);
        return 0;
    }
    mutexUnlock(&map_lock);
    return 0; // part of a mapping: the block stays until its base is unmapped
}

int mprotect(void *addr, size_t len, int prot)
{
    (void)addr; (void)len;
    if (prot != (PROT_READ | PROT_WRITE)) atomic_fetch_add(&ignored_protects, 1);
    return 0;
}

int madvise(void *addr, size_t length, int advice)
{
    (void)addr; (void)length; (void)advice;
    return 0;
}

size_t bbswitch_mmap_bytes(void) { return atomic_load(&mapped_bytes); }
unsigned long bbswitch_mprotect_ignored(void) { return atomic_load(&ignored_protects); }

// --- POSIX calls newlib declares but libnx does not provide -----------------------------------
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

// Assertion stops park the failing thread (the crash log has already been written).
int pause(void)
{
    for (;;) svcSleepThread(INT64_MAX);
    return -1;
}

// No POSIX signals on Switch: the shader-compile watchdog cannot interrupt a stuck thread.
int pthread_kill(pthread_t thread, int sig)
{
    (void)thread; (void)sig;
    return ENOSYS;
}

// CPU-time diagnostics only; Horizon exposes no per-process rusage here.
int getrusage(int who, struct rusage *usage)
{
    (void)who;
    if (usage) memset(usage, 0, sizeof(*usage));
    return 0;
}
