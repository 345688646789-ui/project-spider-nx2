// SPDX-License-Identifier: GPL-2.0-or-later
// BBPATCH2 application, adapted from bloodborne-runtime/src/probe.c.
#include "patch_apply.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t read_le64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (int bit = 7; bit >= 0; --bit)
        value = (value << 8) | bytes[bit];
    return value;
}

static int fail(char *error, size_t error_size, const char *why)
{
    if (error && error_size)
        snprintf(error, error_size, "%s", why);
    return -1;
}

static int in_load(const BbBoot *boot, uint64_t offset, uint64_t bytes)
{
    for (size_t i = 0; i < boot->load_count; ++i) {
        const BbBootLoad *load = &boot->loads[i];
        if (offset >= load->vaddr && bytes <= load->memsz &&
            offset - load->vaddr <= load->memsz - bytes)
            return 1;
    }
    return 0;
}

static int overlaps(const BbBootReloc *reloc, uint64_t offset, uint64_t bytes)
{
    const uint64_t width = reloc->kind == 3 ? 4 : 8;
    return reloc->target < offset + bytes && offset < reloc->target + width;
}

int bb_switch_apply_patches(const BbSwitchBootStage *stage,
                            void *mapped_image, size_t mapped_size,
                            BbSwitchPatchStats *stats,
                            char *error, size_t error_size)
{
    if (stats)
        memset(stats, 0, sizeof(*stats));
    /* Stage 1 v3 Spider-Man: no patches (boot_stage.c leaves patches NULL, size 0): nothing to write. */
    if (stage && mapped_image && !stage->patches && !stage->patches_size &&
        mapped_size >= stage->boot.size)
        return 0;
    if (!stage || !mapped_image || !stage->patches ||
        mapped_size < stage->boot.size || stage->patches_size < 24)
        return fail(error, error_size, "patch inputs are missing or truncated");
    const BbBoot *boot = &stage->boot;
    const uint8_t *blob = stage->patches;
    const size_t blob_size = stage->patches_size;
    if (memcmp(blob, "BBPATCH2", 8))
        return fail(error, error_size, "patch blob is not BBPATCH2");
    const uint64_t patch_base = read_le64(blob + 8);
    const uint64_t count = read_le64(blob + 16);
    if (count > (blob_size - 24) / 17)
        return fail(error, error_size, "patch entry count exceeds blob size");
    size_t cursor = 24;
    BbSwitchPatchStats result = {0};
    for (uint64_t i = 0; i < count; ++i) {
        if (blob_size - cursor < 16)
            return fail(error, error_size, "truncated patch entry header");
        const uint64_t offset = read_le64(blob + cursor);
        const uint64_t length = read_le64(blob + cursor + 8);
        cursor += 16;
        if (!length || length > 4096 || length > blob_size - cursor ||
            offset > boot->size || length > boot->size - offset ||
            !in_load(boot, offset, length))
            return fail(error, error_size, "patch entry is outside a loaded segment");

        // Validate the original relocation slots before changing any bytes.
        for (size_t r = 0; r < boot->reloc_count; ++r) {
            const BbBootReloc *reloc = &boot->relocs[r];
            if (!overlaps(reloc, offset, length))
                continue;
            if (reloc->kind || length < 8 || reloc->target < offset ||
                reloc->target - offset > length - 8)
                return fail(error, error_size, "patch overlaps a non-pointer relocation");
            const uint64_t value = read_le64(blob + cursor + reloc->target - offset);
            if (value < patch_base || !in_load(boot, value - patch_base, 1))
                return fail(error, error_size, "patch pointer leaves the guest image");
        }

        uint8_t *target = (uint8_t *)mapped_image + offset;
        memcpy(target, blob + cursor, (size_t)length);
        for (size_t r = 0; r < boot->reloc_count; ++r) {
            const BbBootReloc *reloc = &boot->relocs[r];
            if (!overlaps(reloc, offset, length))
                continue;
            const uint64_t value = read_le64(target + reloc->target - offset);
            const uint64_t rebased = (uint64_t)(uintptr_t)mapped_image +
                                     (value - patch_base);
            memcpy(target + reloc->target - offset, &rebased, sizeof(rebased));
            ++result.pointers_rebased;
        }
        cursor += (size_t)length;
        ++result.writes;
        result.bytes += length;
    }
    if (cursor != blob_size)
        return fail(error, error_size, "trailing data in patch blob");
    if (stats)
        *stats = result;
    return 0;
}
