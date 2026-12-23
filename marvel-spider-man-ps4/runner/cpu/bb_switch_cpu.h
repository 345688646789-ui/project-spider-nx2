// SPDX-License-Identifier: GPL-2.0-or-later
// CPU entry for a user-owned, prepared Bloodborne image on Switch 2.
#ifndef BB_SWITCH_CPU_H
#define BB_SWITCH_CPU_H

#include <stddef.h>
#include <stdint.h>
#include "runtime_prepare.h"

#ifdef __cplusplus
extern "C" {
#endif

// The allocator must return writable memory below 1 TiB. bbcpu uses it for
// guest stacks, including the stacks of calls into linked PS4 modules.
typedef void *(*BbSwitchCpuLowAlloc)(size_t bytes, int prot, void *context);
void bb_switch_cpu_set_low_allocator(BbSwitchCpuLowAlloc allocator, void *context);

// Register the executable parts of a prepared-and-relocated image with bbcpu.
// mapped_image is the image's actual low guest VA, not boot->image's temporary
// host buffer. Call after applying relocations and before any guest call.
// The optional trap range is where the loader writes x86-64 import stubs.
int bb_switch_cpu_register(const BbBoot *boot, void *mapped_image,
                           const void *traps, size_t traps_size,
                           char *error, size_t error_size);

// Execute a guest function. bb_switch_cpu_enter uses a stack supplied by the
// caller; bb_switch_cpu_call obtains one through the low allocator.
uint64_t bb_switch_cpu_call(uintptr_t address, int argc, const uint64_t *args);
uint64_t bb_switch_cpu_enter(uintptr_t address, int argc, const uint64_t *args,
                             void *stack, size_t stack_size);

#ifdef __cplusplus
}
#endif
#endif
