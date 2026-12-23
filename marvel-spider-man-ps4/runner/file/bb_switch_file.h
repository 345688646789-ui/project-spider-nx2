// SPDX-License-Identifier: GPL-2.0-or-later
// Narrow PS4 file imports for the Bloodborne Switch 2 boot path.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void (*BbSwitchFileWritten)(uintptr_t address, size_t bytes,
                                    void *opaque);

typedef struct {
    char app0[512];
    char user_root[512];
    BbSwitchFileWritten written;
    void *opaque;
    int initialized;
    uintptr_t guest_base;
    size_t guest_size;
    int32_t *(*errno_slot)(void);
} BbSwitchFile;

// One provider per process. The game root is treated as read-only. Returns
// -1 for invalid input or if another provider is active.
int bb_switch_file_init(BbSwitchFile *file, const char *app0,
                        const char *user_root, BbSwitchFileWritten written,
                        void *opaque);
void bb_switch_file_exit(BbSwitchFile *file);

// Mods. Indexes <mods_dir>/<mod>/dvdroot_ps4/...; from then on a game file (/app0/...) with
// the same path is read from the mod instead (the game's files are not changed). `choice` is
// config.ini's mods: "on" (every mod folder; for a file in two, the folder name sorting first
// wins), "off", or a comma list of folder names (the first listed wins). `skip` is config.ini's
// mods_off, a comma list of folders left out (the launcher's Mods page), or NULL. Call it after
// bb_switch_file_init and before the game's threads start. Returns the number of files.
size_t bb_switch_file_mods(const char *mods_dir, const char *choice, const char *skip,
                           void (*report)(const char *format, ...));

// Same callback shape as BbSwitchRelocOptions.resolve_import. Zero means this
// NID is not implemented, so the boot runner retains its diagnostic trap.
uintptr_t bb_switch_file_resolve(const char *nid, int is_data, void *context);

// Exposed for path tests and later SaveData/Fios providers. Returns a host
// errno value (zero on success), never an unvalidated guest-controlled path.
int bb_switch_file_translate(const BbSwitchFile *file, const char *guest,
                             char *out, size_t out_size);

// The same through the file layer in use (mods included), for the renderer's readers of
// game files (button prompts). ENOENT before bb_switch_file_init.
int bb_switch_file_translate_guest(const char *guest, char *out, size_t out_size);
