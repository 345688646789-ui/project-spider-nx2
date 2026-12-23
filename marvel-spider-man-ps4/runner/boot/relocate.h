// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "runtime_prepare.h"

#include <stddef.h>
#include <stdint.h>

typedef uintptr_t (*BbSwitchResolveImport)(const char *name, int is_data,
                                            void *context);
typedef uintptr_t (*BbSwitchResolveNative)(const char *name, int is_data,
                                            uintptr_t native_address,
                                            void *context);
typedef void (*BbSwitchImportTrap)(uint32_t index, uintptr_t first_argument);

typedef struct {
    BbSwitchResolveImport resolve_import;
    BbSwitchResolveNative resolve_native;
    void *context;
    const void *function_traps;
    size_t function_traps_size;
    uint32_t tls_displacement;
    int use_native_bindings;
    // Report each distinct missing data import before ending this preflight.
    void (*missing_data)(const char *nid, void *context);
    // Each distinct function import that links to a stop trap, once, so the log lists every gap.
    void (*missing_function)(const char *nid, void *context);
} BbSwitchRelocOptions;

typedef struct {
    size_t base_relative;
    size_t host_imports;
    size_t native_bindings;
    size_t function_traps;
    size_t tls_slots;
    char first_unresolved_function[128];
} BbSwitchRelocStats;

// Write probe.c's 32-byte x86-64 import stubs in writable low guest memory:
// mov rsi,rdi; mov edi,index; movabs rax,handler; jmp rax. The CPU adapter must
// register the resulting range as guest code. Handler must log the unsupported
// import and terminate that guest call; it must never return into the stub.
int bb_switch_make_function_traps(const BbBoot *boot, void *trap_memory,
                                   size_t trap_size, BbSwitchImportTrap handler,
                                   char *error, size_t error_size);

// Relocate an already copied, writable guest image. All entries are validated
// and resolved before any bytes are changed. An import uses the host callback,
// then a linked native binding (if enabled), then a function trap. Unresolved
// data imports fail closed: there is no Switch guest fault handler for them.
int bb_switch_relocate(const BbBoot *boot, void *mapped_image,
                       size_t mapped_size, const BbSwitchRelocOptions *options,
                       BbSwitchRelocStats *stats,
                       char *error, size_t error_size);
