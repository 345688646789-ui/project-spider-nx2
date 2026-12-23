// SPDX-License-Identifier: GPL-2.0-or-later
// The player's patches and cheats.
//
// Patches: <folder>/user/patches/*.xml and <folder>/user/patches/<repository>/*.xml in the shadPS4/GoldHEN
// patch format (<Patch><Metadata Name AppVer AppElf isEnabled><PatchList><Line .../>). The patch
// builder (runtime_patches.c) applies the enabled ones with the game's own patches at boot.
//
// The release ships the port's own files there:
// user/patches/bloodborne-ounce.xml and user/cheats/bloodborne-ounce.json, loose files the player
// can remove, replace or edit. Their cheat lines carry "size" and "check" (an FNV-1a 64 hash of the
// bytes a line replaces) in place of GoldHEN's "off" bytes, so they hold no game bytes.
//
// Cheats: <folder>/user/cheats/*.json in the shadPS4/GoldHEN cheat format (id, version, process, mods:
// [{name, type, memory: [{offset, on, off}]}], optional master: {memory}). Every cheat is off
// until it is switched on; an enabled one is written into the game's image once at boot, and
// only when the bytes there are the cheat's "off" bytes (the same game version), so a cheat for
// another version is skipped instead of breaking the game. The in-game menu switches cheats
// while the game runs (bb_user_cheats_sync); the launcher's choices apply at boot.
//
// Which ones are on: <folder>/user/patches/enabled.json and <folder>/user/cheats/enabled.json, each
// {"enabled": [keys], "disabled": [keys]}; a key is "<file>/<name>" with the file relative to
// its folder. The launcher's "Patches & cheats" page writes them.
//
// <folder> is the port's folder, sdmc:/switch/bloodborne-ounce on the console (user/ is shadPS4's
// user folder layout, so a shadPS4 user/patches or user/cheats folder can be copied in).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "runtime_prepare.h"

typedef struct {
    char key[384];     // "<file>/<name>", as enabled.json lists it
    char name[160];    // the patch's or cheat's name
    char detail[192];  // author, file and note, for the menu's description line
    uint8_t cheat;     // 1 cheat, 0 patch
    uint8_t default_on;
    uint8_t on;
} BbUserModItem;

// Every patch and cheat for this game (CUSA00900 and the other Bloodborne releases, 01.09,
// eboot.bin) under FOLDER with its state, patches first; *ITEMS is malloc'd (free it). Returns the
// count (0 with *ITEMS NULL when there are none).
size_t bb_user_mods_list(const char *folder, BbUserModItem **items);

// Writes enabled.json for patches and cheats from ITEMS' on flags (only the ones that differ from
// their default), keeping keys of files that are not there now. 0 on success; else -1 with the
// reason in ERROR. Creates the folders' enabled.json only when something is switched.
int bb_user_mods_save(const char *folder, const BbUserModItem *items, size_t count,
                      char *error, size_t error_size);

// Writes the enabled cheats into IMAGE: the guest image just copied from BOOT's image (which must
// still hold the original bytes), before relocation and before PATCHES (the BBPATCH2 blob; a
// cheat that shares bytes with a patch is skipped, since the patch would undo it). USE is
// config.ini cheats (0: none written now), and every cheat of every file is kept, with what each
// line replaces, for bb_user_cheats_sync; IMAGE must stay mapped. Lines go to REPORT. Returns how
// many cheats were applied.
size_t bb_user_cheats_apply(const BbBoot *boot, const uint8_t *patches, size_t patches_size,
                            void *image, const char *folder, const char *app_version, int use,
                            void (*report)(const char *format, ...));

// How many cheats FOLDER's user/cheats/enabled.json switches on, read before the image is
// made (the cheat files' own checks against the image come later, in bb_user_cheats_apply).
size_t bb_user_cheats_wanted(const char *folder, const char *app_version);

// While the game runs (the in-game menu, after saving): writes in or takes out cheats so the
// running game has the ones FOLDER's user/cheats/enabled.json switches on, or none when USE is 0
// (config.ini cheats = off). Each change and each cheat that can't be switched goes to REPORT.
// Returns how many cheats changed. Does nothing before bb_user_cheats_apply.
size_t bb_user_cheats_sync(const char *folder, int use, void (*report)(const char *format, ...));
