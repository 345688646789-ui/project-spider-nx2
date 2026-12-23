// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic patch records only: no game data or executable bytes.
#include "patch_apply.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    uint8_t image[64] = {0};
    uint8_t patch[49] = {0};
    const uint64_t base = 0x10000000, count = 1, offset = 8, length = 8;
    const uint64_t pointer = base + 16;
    memcpy(patch, "BBPATCH2", 8);
    memcpy(patch + 8, &base, 8);
    memcpy(patch + 16, &count, 8);
    memcpy(patch + 24, &offset, 8);
    memcpy(patch + 32, &length, 8);
    memcpy(patch + 40, &pointer, 8);

    BbBootLoad load = {0, sizeof(image), 7};
    BbBootReloc reloc = {8, 0, 16, 0};
    BbSwitchBootStage stage = {0};
    stage.boot.size = sizeof(image);
    stage.boot.loads = &load;
    stage.boot.load_count = 1;
    stage.boot.relocs = &reloc;
    stage.boot.reloc_count = 1;
    stage.patches = patch;
    stage.patches_size = 48;

    char error[100] = {0};
    BbSwitchPatchStats stats;
    assert(bb_switch_apply_patches(&stage, image, sizeof(image), &stats,
                                   error, sizeof(error)) == 0);
    uint64_t result = 0;
    memcpy(&result, image + 8, 8);
    assert(result == (uintptr_t)image + 16);
    assert(stats.writes == 1 && stats.bytes == 8 &&
           stats.pointers_rebased == 1);

    // A one-byte write into a relocation slot must fail before it writes.
    patch[24] = 9;
    patch[32] = 1;
    stage.patches_size = 41;
    assert(bb_switch_apply_patches(&stage, image, sizeof(image), &stats,
                                   error, sizeof(error)) == -1);

    // Any trailing record bytes must be reported, not silently ignored.
    patch[24] = 8;
    patch[32] = 8;
    stage.patches_size = sizeof(patch);
    assert(bb_switch_apply_patches(&stage, image, sizeof(image), &stats,
                                   error, sizeof(error)) == -1);
    puts("patch apply synthetic checks passed");
    return 0;
}
