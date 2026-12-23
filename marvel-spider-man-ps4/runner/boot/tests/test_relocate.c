// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic image and import names only; no proprietary executable bytes.
#include "relocate.h"
#include "import_names.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void unexpected_import(uint32_t index, uintptr_t first_argument)
{
    (void)index;
    (void)first_argument;
}

static uintptr_t resolve_import(const char *name, int is_data, void *context)
{
    (void)context;
    if (!is_data && !strcmp(name, "known_function"))
        return 0x100000;
    if (is_data && !strcmp(name, "known_data"))
        return 0x200000;
    return 0;
}

static uintptr_t redirect_native(const char *name, int is_data,
                                 uintptr_t native_address, void *context)
{
    (void)native_address;
    (void)context;
    return !is_data && !strcmp(name, "native_function") ? 0x300000 : 0;
}

static void track_missing(const char *nid, void *context)
{
    unsigned *seen = context;
    if (!strcmp(nid, "f7uOxY9mM1U#p#J")) ++seen[0];
    else if (!strcmp(nid, "native_function")) ++seen[1];
    else assert(0);
}

static uint64_t slot(const uint8_t *image, size_t offset)
{
    uint64_t value;
    memcpy(&value, image + offset, sizeof(value));
    return value;
}

int main(void)
{
    assert(!strcmp(bb_switch_import_symbol("f7uOxY9mM1U#p#J"),
                   "__stack_chk_guard"));
    assert(bb_switch_import_symbol("f7uOxY9mM1U#wrong#scope") == NULL);
    assert(bb_switch_import_symbol("unknown_function") == NULL);
    uint8_t image[128] = {0};
    uint8_t traps[4 * 32] = {0};
    BbBootLoad load = {0, sizeof(image), 7};
    char names[4][128] = {
        "known_function", "unknown_function", "known_data", "native_function"
    };
    BbBootReloc relocations[] = {
        {0, 0, 64, 0},
        {8, 1, 0, 0},
        {16, 1, 1, 0},
        {24, 3, 0, 0},
        {32, 2, 2, 3},
    };
    BbBoot boot = {0};
    boot.size = sizeof(image);
    boot.loads = &load;
    boot.load_count = 1;
    boot.names = names;
    boot.name_count = 4;
    boot.relocs = relocations;
    boot.reloc_count = sizeof(relocations) / sizeof(relocations[0]);

    char error[256] = {0};
    assert(bb_switch_make_function_traps(&boot, traps, sizeof(traps),
                                         unexpected_import, error,
                                         sizeof(error)) == 0);
    assert(!memcmp(traps + 32, "\x48\x89\xfe\xbf", 4));
    uint32_t trap_index;
    memcpy(&trap_index, traps + 32 + 4, sizeof(trap_index));
    assert(trap_index == 1);
    assert(!memcmp(traps + 32 + 8, "\x48\xb8", 2));
    assert(!memcmp(traps + 32 + 18, "\xff\xe0", 2));
    assert(traps[32 + 20] == 0xcc && traps[32 + 31] == 0xcc);
    uintptr_t embedded_handler, expected_handler = 0;
    BbSwitchImportTrap handler = unexpected_import;
    memcpy(&expected_handler, &handler, sizeof(expected_handler));
    memcpy(&embedded_handler, traps + 32 + 10, sizeof(embedded_handler));
    assert(embedded_handler == expected_handler);

    BbSwitchRelocOptions options = {
        .resolve_import = resolve_import,
        .function_traps = traps,
        .function_traps_size = sizeof(traps),
        .tls_displacement = 0x12345678,
    };
    BbSwitchRelocStats stats;
    assert(bb_switch_relocate(&boot, image, sizeof(image), &options, &stats,
                              error, sizeof(error)) == 0);
    assert(slot(image, 0) == (uintptr_t)image + 64);
    assert(slot(image, 8) == 0x100000);
    assert(slot(image, 16) == (uintptr_t)(traps + 32));
    uint32_t tls;
    memcpy(&tls, image + 24, sizeof(tls));
    assert(tls == 0x12345678);
    assert(slot(image, 32) == 0x200003);
    assert(stats.base_relative == 1 && stats.host_imports == 2 &&
           stats.function_traps == 1 && stats.tls_slots == 1 &&
           !strcmp(stats.first_unresolved_function, "unknown_function"));

    // Use a linked native executable export when host resolution declines it.
    struct BbBootBinding binding = {3, 64, 1};
    BbBootReloc native_reloc = {40, 1, 3, 0};
    boot.linked = boot.init_env_is_ret = 1;
    boot.bindings = &binding;
    boot.binding_count = 1;
    boot.relocs = &native_reloc;
    boot.reloc_count = 1;
    options.use_native_bindings = 1;
    options.resolve_native = redirect_native;
    assert(bb_switch_relocate(&boot, image, sizeof(image), &options, &stats,
                              error, sizeof(error)) == 0);
    assert(slot(image, 40) == 0x300000 && stats.native_bindings == 1);
    options.resolve_native = NULL;
    assert(bb_switch_relocate(&boot, image, sizeof(image), &options, &stats,
                              error, sizeof(error)) == 0);
    assert(slot(image, 40) == (uintptr_t)image + 64);

    // An unsupported data import must fail before any relocation is written.
    memset(image, 0xa5, sizeof(image));
    boot.linked = 0;
    boot.relocs = relocations;
    boot.reloc_count = 2;
    strcpy(names[1], "f7uOxY9mM1U#p#J");
    relocations[1] = (BbBootReloc){8, 2, 1, 0};
    assert(bb_switch_relocate(&boot, image, sizeof(image), &options, &stats,
                              error, sizeof(error)) == -1);
    assert(strstr(error, "__stack_chk_guard") != NULL);
    assert(strstr(error, "f7uOxY9mM1U#p#J") != NULL);
    unsigned seen[2] = {0};
    options.context = seen;
    options.missing_data = track_missing;
    relocations[2] = (BbBootReloc){16, 2, 1, 0};
    relocations[3] = (BbBootReloc){24, 2, 3, 0};
    boot.reloc_count = 4;
    assert(bb_switch_relocate(&boot, image, sizeof(image), &options, &stats,
                              error, sizeof(error)) == -1);
    assert(seen[0] == 1 && seen[1] == 1);
    boot.reloc_count = 2;
    for (size_t i = 0; i < sizeof(image); ++i)
        assert(image[i] == 0xa5);

    // An unsupported function import also fails if no trap range is supplied.
    strcpy(names[1], "unknown_function");
    relocations[1].kind = 1;
    options.function_traps = NULL;
    assert(bb_switch_relocate(&boot, image, sizeof(image), &options, &stats,
                              error, sizeof(error)) == -1);
    assert(strstr(error, "unknown_function") != NULL);

    puts("relocation and import trap synthetic checks passed");
    return 0;
}
