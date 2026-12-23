// SPDX-License-Identifier: MIT
#include "heap_guest.h"
#include "guest_memory.h"

#include <string.h>
#include <switch.h>

// libounce calls __libnx_initheap after envSetup and before argvSetup and
// mimalloc's _mallocInitialize. It uses these bounds to configure its arena.
extern char *fake_heap_start;
extern char *fake_heap_end;

enum { HEAP_ALIGN = 0x200000 };
#define HOST_MIN_BYTES (UINT64_C(512) << 20)
#define HEAP_PADDING_BYTES (UINT64_C(2) << 20)

static BbGuestHeapInfo g_heap_info = { .status = BB_GUEST_HEAP_NO_OVERRIDE };

static void set_allocator(uintptr_t base, size_t bytes)
{
    g_heap_info.allocator_base = base;
    g_heap_info.allocator_bytes = bytes;
    fake_heap_start = (char *)base;
    fake_heap_end = (char *)(base + bytes);
}

// The loader hands every program the same heap without clearing it, so a start after another
// program (or ourselves) finds its data; a fresh start finds zeroes. Cleared before any allocation.
static void clear_stale_allocator(void)
{
    const uint64_t start = armGetSystemTick();
    const uintptr_t base = g_heap_info.allocator_base;
    const size_t bytes = g_heap_info.allocator_bytes, step = 64 << 10;
    size_t read = 0, held = 0;
    for (size_t offset = 0; offset + sizeof(uint64_t) <= bytes; offset += step, ++read)
        if (*(const volatile uint64_t *)(base + offset)) ++held;
    if (held) memset((void *)base, 0, bytes);
    g_heap_info.stale_samples = read;
    g_heap_info.stale_held = held;
    g_heap_info.clear_ticks = armGetSystemTick() - start;
}

void __libnx_initheap(void)
{
    if (envHasHeapOverride()) {
        const uintptr_t raw = (uintptr_t)envGetHeapOverrideAddr();
        const u64 raw_bytes = envGetHeapOverrideSize();
        g_heap_info.override_base = raw;
        if (!raw || raw_bytes > SIZE_MAX || raw_bytes > UINTPTR_MAX - raw) {
            g_heap_info.status = BB_GUEST_HEAP_BAD_OVERRIDE;
            // Changing a live loader heap here could discard loader state.
            diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_BadInput));
        }
        g_heap_info.override_bytes = (size_t)raw_bytes;
        const uintptr_t end = raw + (uintptr_t)raw_bytes;
        if (raw_bytes < BB_GUEST_COMPACT_BYTES + HOST_MIN_BYTES +
                        HEAP_PADDING_BYTES) {
            g_heap_info.status = BB_GUEST_HEAP_TOO_SMALL;
            set_allocator(raw, (size_t)raw_bytes);
            return;
        }
        const uintptr_t guest = (end - BB_GUEST_COMPACT_BYTES) &
                                ~(uintptr_t)(HEAP_ALIGN - 1);
        if (guest < raw + HEAP_PADDING_BYTES ||
            guest + BB_GUEST_COMPACT_BYTES > (UINT64_C(1) << 40)) {
            g_heap_info.status = BB_GUEST_HEAP_ADDRESS_RANGE;
            set_allocator(raw, (size_t)raw_bytes);
            return;
        }
        const size_t allocator_bytes = guest - HEAP_PADDING_BYTES - raw;
        if (allocator_bytes < HOST_MIN_BYTES) {
            g_heap_info.status = BB_GUEST_HEAP_TOO_SMALL;
            set_allocator(raw, (size_t)raw_bytes);
            return;
        }
        g_heap_info.status = BB_GUEST_HEAP_OK;
        g_heap_info.guest_base = guest;
        g_heap_info.guest_bytes = BB_GUEST_COMPACT_BYTES;
        set_allocator(raw, allocator_bytes);
        clear_stale_allocator();
        return;
    }

    // KaiHEN always supplies OverrideHeap. Preserve a small host heap for
    // standalone launches, but do not claim a guest arena in that case.
    g_heap_info.status = BB_GUEST_HEAP_NO_OVERRIDE;
    void *base = NULL;
    Result rc = svcSetHeapSize(&base, UINT64_C(512) << 20);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
    set_allocator((uintptr_t)base, UINT64_C(512) << 20);
}

const BbGuestHeapInfo *bb_guest_heap_info(void)
{
    return &g_heap_info;
}

bool bb_guest_heap_available(void)
{
    return g_heap_info.status == BB_GUEST_HEAP_OK;
}
