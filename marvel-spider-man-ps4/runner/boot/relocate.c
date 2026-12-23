// SPDX-License-Identifier: GPL-2.0-or-later
// BbBoot relocation rules and x86 import stubs, adapted from
// bloodborne-runtime/src/probe.c (GPL-2.0-or-later).
#include "relocate.h"
#include "import_names.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FUNCTION_TRAP_STRIDE = 32 };

static int fail(char *error, size_t error_size, const char *format, ...)
{
    if (error && error_size) {
        va_list args;
        va_start(args, format);
        vsnprintf(error, error_size, format, args);
        va_end(args);
    }
    return -1;
}

static int in_load(const BbBoot *boot, uint64_t offset, uint64_t bytes,
                   int executable)
{
    for (size_t i = 0; i < boot->load_count; ++i) {
        const BbBootLoad *load = &boot->loads[i];
        if (offset >= load->vaddr && bytes <= load->memsz &&
            offset - load->vaddr <= load->memsz - bytes &&
            (!executable || (load->flags & 1)))
            return 1;
    }
    return 0;
}

static const struct BbBootBinding *binding_for(const BbBoot *boot, size_t index)
{
    for (size_t i = 0; i < boot->binding_count; ++i)
        if (boot->bindings[i].index == index)
            return &boot->bindings[i];
    return NULL;
}

int bb_switch_make_function_traps(const BbBoot *boot, void *trap_memory,
                                   size_t trap_size, BbSwitchImportTrap handler,
                                   char *error, size_t error_size)
{
    if (!boot || !trap_memory || !handler ||
        boot->name_count > UINT32_MAX ||
        boot->name_count > trap_size / FUNCTION_TRAP_STRIDE)
        return fail(error, error_size, "function trap range is too small");
    _Static_assert(sizeof(handler) == sizeof(uintptr_t),
                   "function pointers must fit a guest trap slot");
    uintptr_t handler_address = 0;
    memcpy(&handler_address, &handler, sizeof(handler_address));
    uint8_t *traps = trap_memory;
    for (size_t i = 0; i < boot->name_count; ++i) {
        uint8_t *t = traps + i * FUNCTION_TRAP_STRIDE;
        memset(t, 0xcc, FUNCTION_TRAP_STRIDE);
        const uint32_t index = (uint32_t)i;
        t[0] = 0x48; t[1] = 0x89; t[2] = 0xfe; // mov rsi,rdi
        t[3] = 0xbf; memcpy(t + 4, &index, 4); // mov edi,index
        t[8] = 0x48; t[9] = 0xb8; // movabs rax,handler
        memcpy(t + 10, &handler_address, 8);
        t[18] = 0xff; t[19] = 0xe0; // jmp rax
    }
    return 0;
}

int bb_switch_relocate(const BbBoot *boot, void *mapped_image,
                       size_t mapped_size, const BbSwitchRelocOptions *options,
                       BbSwitchRelocStats *stats,
                       char *error, size_t error_size)
{
    if (stats)
        memset(stats, 0, sizeof(*stats));
    if (!boot || !mapped_image || !options || !boot->loads ||
        mapped_size < boot->size ||
        (boot->reloc_count && !boot->relocs) ||
        (boot->name_count && !boot->names) ||
        (boot->binding_count && !boot->bindings))
        return fail(error, error_size, "boot relocation inputs are incomplete");
    if (boot->size > UINTPTR_MAX - (uintptr_t)mapped_image)
        return fail(error, error_size, "mapped guest image address overflows");
    if (boot->reloc_count > SIZE_MAX / sizeof(uint64_t))
        return fail(error, error_size, "relocation table is too large");
    uint64_t *values = malloc((boot->reloc_count ? boot->reloc_count : 1) *
                              sizeof(*values));
    if (!values)
        return fail(error, error_size, "out of memory resolving imports");

    BbSwitchRelocStats result = {0};
    uint8_t *missing = NULL;
    const char *first_missing = NULL;
    const uintptr_t base = (uintptr_t)mapped_image;
    for (size_t i = 0; i < boot->reloc_count; ++i) {
        const BbBootReloc *reloc = &boot->relocs[i];
        const uint64_t width = reloc->kind == 3 ? 4 : 8;
        if (!in_load(boot, reloc->target, width, 0) ||
            reloc->target > mapped_size || width > mapped_size - reloc->target) {
            fail(error, error_size, "relocation %zu is outside a loaded segment", i);
            goto failed;
        }
        if (reloc->kind == 0) {
            if (reloc->addend) {
                fail(error, error_size, "base relocation %zu has an addend", i);
                goto failed;
            }
            values[i] = (uint64_t)(base + (uintptr_t)(uint64_t)reloc->value);
            ++result.base_relative;
            continue;
        }
        if (reloc->kind == 3) {
            if (reloc->value || reloc->addend) {
                fail(error, error_size, "TLS relocation %zu has unexpected data", i);
                goto failed;
            }
            values[i] = options->tls_displacement;
            ++result.tls_slots;
            continue;
        }
        if ((reloc->kind != 1 && reloc->kind != 2) ||
            reloc->value < 0 || (uint64_t)reloc->value >= boot->name_count ||
            reloc->addend < 0 || reloc->addend >= 4096 ||
            (reloc->kind == 1 && reloc->addend)) {
            fail(error, error_size, "import relocation %zu is invalid", i);
            goto failed;
        }
        const size_t index = (size_t)reloc->value;
        const int is_data = reloc->kind == 2;
        const char *name = boot->names[index];
        if (!memchr(name, 0, 128)) {
            fail(error, error_size, "import %zu has no terminator", index);
            goto failed;
        }

        uintptr_t resolved = options->resolve_import ?
            options->resolve_import(name, is_data, options->context) : 0;
        if (resolved) {
            ++result.host_imports;
        } else if (options->use_native_bindings && boot->linked &&
                   boot->init_env_is_ret) {
            const struct BbBootBinding *binding = binding_for(boot, index);
            if (binding) {
                if (binding->kind != reloc->kind ||
                    !in_load(boot, binding->address,
                             (uint64_t)reloc->addend + 1, !is_data)) {
                    char label[256];
                    bb_switch_import_label(label, sizeof(label), name);
                    fail(error, error_size,
                         "native binding for %s has wrong kind or range", label);
                    goto failed;
                }
                const uintptr_t native = base + binding->address;
                resolved = options->resolve_native ?
                    options->resolve_native(name, is_data, native,
                                            options->context) : 0;
                if (!resolved)
                    resolved = native;
                ++result.native_bindings;
            }
        }
        if (!resolved) {
            if (is_data) {
                if (options->missing_data) {
                    if (!missing) {
                        missing = calloc(boot->name_count, 1);
                        if (!missing) {
                            fail(error, error_size, "out of memory listing missing data imports");
                            goto failed;
                        }
                    }
                    if (!first_missing)
                        first_missing = name;
                    if (!(missing[index] & 1)) {
                        missing[index] |= 1;
                        options->missing_data(name, options->context);
                    }
                    continue;
                }
                char label[256];
                bb_switch_import_label(label, sizeof(label), name);
                fail(error, error_size, "unsupported PS4 data import: %s", label);
                goto failed;
            }
            if (!options->function_traps ||
                index >= options->function_traps_size / FUNCTION_TRAP_STRIDE) {
                char label[256];
                bb_switch_import_label(label, sizeof(label), name);
                fail(error, error_size, "unsupported PS4 function import: %s", label);
                goto failed;
            }
            const uintptr_t trap_base = (uintptr_t)options->function_traps;
            const size_t trap_offset = index * FUNCTION_TRAP_STRIDE;
            if (trap_offset > UINTPTR_MAX - trap_base) {
                char label[256];
                bb_switch_import_label(label, sizeof(label), name);
                fail(error, error_size, "function trap address overflows for %s", label);
                goto failed;
            }
            resolved = trap_base + trap_offset;
            // Each distinct function that links to a trap, once (bit 2 of `missing`).
            if (options->missing_function) {
                if (!missing && !(missing = calloc(boot->name_count, 1))) {
                    fail(error, error_size, "out of memory listing missing function imports");
                    goto failed;
                }
                if (!(missing[index] & 2)) {
                    missing[index] |= 2;
                    options->missing_function(name, options->context);
                }
            }
            if (!result.first_unresolved_function[0])
                snprintf(result.first_unresolved_function,
                         sizeof(result.first_unresolved_function), "%s", name);
            ++result.function_traps;
        }
        if ((uintptr_t)reloc->addend > UINTPTR_MAX - resolved) {
            char label[256];
            bb_switch_import_label(label, sizeof(label), name);
            fail(error, error_size, "import address overflow for %s", label);
            goto failed;
        }
        values[i] = (uint64_t)(resolved + (uintptr_t)reloc->addend);
    }

    if (first_missing) {
        char label[256];
        bb_switch_import_label(label, sizeof(label), first_missing);
        fail(error, error_size, "unsupported PS4 data import: %s", label);
        goto failed;
    }
    for (size_t i = 0; i < boot->reloc_count; ++i) {
        const BbBootReloc *reloc = &boot->relocs[i];
        uint8_t *target = (uint8_t *)mapped_image + reloc->target;
        if (reloc->kind == 3) {
            const uint32_t tls = (uint32_t)values[i];
            memcpy(target, &tls, sizeof(tls));
        } else {
            memcpy(target, &values[i], sizeof(values[i]));
        }
    }
    free(missing);
    free(values);
    if (stats)
        *stats = result;
    return 0;

failed:
    free(missing);
    free(values);
    return -1;
}
