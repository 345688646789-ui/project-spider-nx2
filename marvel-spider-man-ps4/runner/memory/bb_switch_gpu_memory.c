// SPDX-License-Identifier: GPL-2.0-or-later
#include "bb_switch_gpu_memory.h"
#include "bb_guest_copy.h"
#include <string.h>

// A combined EOP flip reenters the memory pin while its PM4 stream is still live.
// The runner binds one guest address space for its entire lifetime.
static _Thread_local unsigned pin_depth;

void bb_gpu_memory_pin(void *context)
{
    BbSwitchGpuMemory *memory = context;
    if (!pin_depth++) bb_ps4mem_gpu_pin(memory->ps4mem);
}

void bb_gpu_memory_unpin(void *context)
{
    BbSwitchGpuMemory *memory = context;
    if (!--pin_depth) bb_ps4mem_gpu_unpin(memory->ps4mem);
}

static void *gpu_memory_map_impl(void *context, uintptr_t address, size_t bytes,
                                 unsigned access, int allow_wo_read)
{
    BbSwitchGpuMemory *m = context;
    if (!m || !address || !bytes || bytes > UINTPTR_MAX - address ||
        !access || (access & ~3u)) return NULL;
    if (!bb_guest_low_contains(m->space, address, bytes)) {
        return allow_wo_read
            ? bb_ps4mem_span_pinned_allow_wo(m->ps4mem, address, bytes, access)
            : bb_ps4mem_gpu_span_pinned(m->ps4mem, address, bytes, access);
    }
    if (m->boot && address >= m->image && address - m->image < m->boot->size) {
        uint64_t offset = address - m->image;
        for (size_t i = 0; i < m->boot->load_count; ++i) {
            const BbBootLoad *segment = &m->boot->loads[i];
            if (offset < segment->vaddr || bytes > segment->memsz ||
                offset - segment->vaddr > segment->memsz - bytes) continue;
            if (((access & 1) && !(segment->flags & 4)) ||
                ((access & 2) && !(segment->flags & 2))) return NULL;
            return (void *)address;
        }
        return NULL;
    }
    return (void *)address;
}

void *bb_gpu_memory_map(void *context, uintptr_t address, size_t bytes, unsigned access)
{
    return gpu_memory_map_impl(context, address, bytes, access, 0);
}

void *bb_gpu_memory_map_allow_wo(void *context, uintptr_t address, size_t bytes, unsigned access)
{
    return gpu_memory_map_impl(context, address, bytes, access, 1);
}

static uintptr_t copy_base;
static size_t copy_bytes;

void bb_guest_copy_bind(uintptr_t guest_base, size_t guest_bytes)
{
    copy_base = guest_base;
    copy_bytes = guest_bytes;
}

static int guest_range(uintptr_t address, size_t bytes)
{
    if (!copy_base || address < copy_base) return 0;
    const uintptr_t offset = address - copy_base;
    return offset <= copy_bytes && bytes <= copy_bytes - offset;
}

int bb_guest_copy(uintptr_t base, size_t offset, void *out, size_t bytes)
{
    if (!out || !guest_range(base, 0) || offset > UINTPTR_MAX - base ||
        !guest_range(base + offset, bytes)) return 0;
    memmove(out, (const void *)(base + offset), bytes);
    return 1;
}
