// SPDX-License-Identifier: GPL-2.0-or-later
#include "bb_switch_cpu.h"
#include "cpu/bbcpu.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>

static BbSwitchCpuLowAlloc low_alloc;
static void *low_context;

void bb_switch_cpu_set_low_allocator(BbSwitchCpuLowAlloc allocator, void *context) {
    low_alloc = allocator;
    low_context = context;
}

// Upstream bbcpu's host-to-guest calls allocate their own guest stack here.
// The memory adapter, not malloc, must supply an address that fits the game's
// 40-bit pointers and is mapped writable on this process.
void *runtime_low_map(size_t size, int prot) {
    return low_alloc ? low_alloc(size, prot, low_context) : NULL;
}

static int bad(char *error, size_t cap, const char *format, ...) {
    if (error && cap) {
        va_list args;
        va_start(args, format);
        vsnprintf(error, cap, format, args);
        va_end(args);
    }
    return -1;
}

int bb_switch_cpu_register(const BbBoot *boot, void *mapped_image,
                           const void *traps, size_t traps_size,
                           char *error, size_t error_size) {
    if (error && error_size) error[0] = '\0';
    if (!boot || !mapped_image || !boot->loads || !boot->load_count)
        return bad(error, error_size, "missing prepared image or load segments");
    if (!low_alloc)
        return bad(error, error_size, "guest low-memory allocator is not configured");
    if (!bbcpu_enabled())
        return bad(error, error_size, "bbcpu is disabled on this build");
    if ((uintptr_t)mapped_image >= (UINT64_C(1) << 40) ||
        boot->size > (UINT64_C(1) << 40) - (uintptr_t)mapped_image)
        return bad(error, error_size, "image is outside 40-bit guest address space");

    size_t executable = 0;
    int entry_executable = 0;
    for (size_t i = 0; i < boot->load_count; ++i) {
        const BbBootLoad *load = &boot->loads[i];
        if (load->vaddr > boot->size || load->memsz > boot->size - load->vaddr)
            return bad(error, error_size, "load segment %zu is outside image", i);
        if (!(load->flags & 1) || !load->memsz) continue;
        if (boot->entry >= load->vaddr && boot->entry - load->vaddr < load->memsz)
            entry_executable = 1;
        executable++;
    }
    if (!executable || !entry_executable)
        return bad(error, error_size, "game entry is outside executable segments");
    // Upstream decode.c has a fixed 16-range table; leave one slot for traps.
    if (executable > 16u - (traps_size != 0))
        return bad(error, error_size, "too many executable guest ranges for bbcpu");
    if (traps_size && (!traps || (uintptr_t)traps >= (UINT64_C(1) << 40) ||
                       traps_size > (UINT64_C(1) << 40) - (uintptr_t)traps))
        return bad(error, error_size, "import traps are outside guest address space");

    // The linked module loader rewrites fs:[0] TCB loads into gs:[0]. On
    // Switch the bbcpu interpreter's gs_base points directly at its TCB slot.
    bbcpu_set_tls_displacement(0);
    for (size_t i = 0; i < boot->load_count; ++i) {
        const BbBootLoad *load = &boot->loads[i];
        if (!(load->flags & 1) || !load->memsz) continue;
        // With its last 16 KiB page's tail, as the PS4 maps it (zeros past the segment's end,
        // still executable): cheats put their own code there (bb_user_mods.c). Never past the
        // next segment or the image.
        uint64_t end = (load->vaddr + load->memsz + 0x3fff) & ~UINT64_C(0x3fff);
        for (size_t k = 0; k < boot->load_count; ++k)
            if (boot->loads[k].vaddr > load->vaddr && boot->loads[k].vaddr < end)
                end = boot->loads[k].vaddr;
        if (end > boot->size) end = boot->size;
        if (end < load->vaddr + load->memsz) end = load->vaddr + load->memsz;
        bbcpu_add_guest_code((uintptr_t)mapped_image + load->vaddr,
                             (size_t)(end - load->vaddr));
    }
    if (traps_size) bbcpu_add_guest_code((uintptr_t)traps, traps_size);
    printf("CPU: registered %zu executable image segments; entry %#" PRIxPTR "\n",
           executable, (uintptr_t)mapped_image + boot->entry);
    return 0;
}

uint64_t bb_switch_cpu_call(uintptr_t address, int argc, const uint64_t *args) {
    return bbcpu_call(address, argc, args);
}

uint64_t bb_switch_cpu_enter(uintptr_t address, int argc, const uint64_t *args,
                             void *stack, size_t stack_size) {
    return bbcpu_call_on_stack(address, argc, args, stack, stack_size);
}
