// SPDX-License-Identifier: GPL-2.0-or-later
// The launcher's Cheats, Patches and Mods pages (bb_launcher_extend, the weak hook in
// bb_launcher_switch.c). Cheats and patches come from bb_user_mods_list (user/patches and
// user/cheats, the release's bloodborne-ounce files among them); a changed row is saved into
// user/patches/enabled.json or user/cheats/enabled.json. See bb_user_mods.h.
//
// Each page opens on a "Use cheats" / "Use patches" / "Use mods" row, config.ini's cheats /
// patches / mods (on by default), which the boot reads (boot_stage.c, main.c). Setting it to No
// keeps each row's own setting. In the in-game menu the cheat rows and "Use cheats" change the
// running game at once (bb_ingame_switch.c calls bb_user_cheats_sync after each save).
// Each folder of mods/ with a dvdroot_ps4 in it has a row; the ones switched off are config.ini's
// mods_off (the boot leaves them out: main.c, bb_switch_file_mods). All three pages are off while
// online.
#include "bb_launcher.h"
#include "bb_user_mods.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#ifndef BB_LAUNCHER_FOLDER
#define BB_LAUNCHER_FOLDER "sdmc:/switch/sm_ps4"
#endif

// The pages' rows point into these for as long as the menu lives (the process, on the console).
static BbUserModItem *g_items;
static size_t g_count;

static int save_item(void *context, const char *key, const char *value, int index, char *error,
                     size_t error_size)
{
    (void)key;
    (void)value;
    BbUserModItem *item = context;
    item->on = (uint8_t)(index != 0);
    // Every changed row saves the whole list: two small files, and the result is the same however
    // many rows changed.
    return bb_user_mods_save(BB_LAUNCHER_FOLDER, g_items, g_count, error, error_size);
}

// config.ini's patches or cheats: on unless it says off.
static int table_on(const char *key)
{
    char value[16] = "";
    return !(bb_config_get(BB_LAUNCHER_FOLDER "/config.ini", key, value, sizeof(value)) &&
             !strcmp(value, "off"));
}

// Cheats and patches stay off while online play is on.
static const char *cheats_held(void *context, const BbLauncher *menu)
{
    (void)context;
    return bb_launcher_value(menu, "online") == 1 ? "Cheats are disabled while online play is on." : NULL;
}
static const char *patches_held(void *context, const BbLauncher *menu)
{
    (void)context;
    return bb_launcher_value(menu, "online") == 1 ? "Patches are disabled while online play is on." : NULL;
}

static int add_table(BbLauncher *menu, int cheats)
{
    const int page = bb_launcher_add_page(menu, cheats ? "Cheats" : "Patches");
    if (page < 0)
        return page;
    // It decides whether the list below is used at all; it changes none of its rows.
    const BbLauncherRow all = {
        .key = cheats ? "cheats" : "patches",
        .label = cheats ? "Use cheats" : "Use patches",
        .help = cheats ? "Uses the cheats switched on below."
                       : "Starts the game with the patches switched on below.",
        .count = 2,
        .values = {"off", "on"},
        .shown = {"No", "Yes"},
        .index = table_on(cheats ? "cheats" : "patches"),
        .fallback = 1,
        .emphasis = 1, // No dims the list below it
        .live = cheats, // in game, cheats go in and out at once
        .held = cheats ? cheats_held : patches_held,
    };
    bb_launcher_add_row(menu, page, &all);
    size_t shown = 0;
    for (size_t i = 0; i < g_count; ++i) {
        BbUserModItem *item = &g_items[i];
        if ((int)item->cheat != cheats)
            continue;
        ++shown;
        const BbLauncherRow row = {
            .key = item->key,
            .label = item->name,
            .help = item->detail,
            .count = 2,
            .values = {"off", "on"},
            .shown = {"Off", "On"},
            .index = item->on,
            .fallback = item->default_on,
            .save = save_item,
            .context = item,
            .live = cheats,
        };
        bb_launcher_add_row(menu, page, &row);
    }
    if (!shown) {
        const BbLauncherRow none = {
            .key = cheats ? "cheat_files" : "patch_files",
            .label = cheats ? "No cheat files found" : "No patch files found",
            .help = cheats ? "Put cheat files (.json) in user/cheats, next to config.ini."
                           : "Put patch files (.xml) in user/patches, next to config.ini.",
            .count = 1,
            .values = {"none"},
            .shown = {"-"},
            .read_only = 1,
        };
        bb_launcher_add_row(menu, page, &none);
    }
    return page;
}

enum { MODS_MAX = 64 };
typedef struct {
    char name[128];
    char key[136]; // "mod:" and the name: never one of config.ini's keys
    char help[192];
    uint8_t on;
} ModRow;
static ModRow g_mods[MODS_MAX];
static size_t g_mod_count;

// Whether `name` is in a comma list (config.ini's mods_off).
static int listed(const char *list, const char *name)
{
    const size_t length = strlen(name);
    for (const char *p = list; *p;) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        const char *end = p;
        while (*end && *end != ',') ++end;
        const char *last = end;
        while (last > p && (last[-1] == ' ' || last[-1] == '\t')) --last;
        if ((size_t)(last - p) == length && !strncasecmp(p, name, length)) return 1;
        p = end;
    }
    return 0;
}

static int mod_order(const void *a, const void *b)
{
    return strcasecmp(((const ModRow *)a)->name, ((const ModRow *)b)->name);
}

static int save_mod(void *context, const char *key, const char *value, int index, char *error,
                    size_t error_size)
{
    (void)key;
    (void)value;
    ((ModRow *)context)->on = (uint8_t)(index != 0);
    char off[1024] = "";
    size_t used = 0;
    for (size_t i = 0; i < g_mod_count; ++i) {
        if (g_mods[i].on) continue;
        const int n = snprintf(off + used, sizeof(off) - used, "%s%s", used ? ", " : "", g_mods[i].name);
        if (n < 0 || (size_t)n >= sizeof(off) - used) {
            snprintf(error, error_size, "too many mods switched off to save");
            return -1;
        }
        used += (size_t)n;
    }
    const char *keys[] = {"mods_off"};
    const char *values[] = {off};
    return bb_launcher_config_write(BB_LAUNCHER_FOLDER "/config.ini", keys, values, 1, error, error_size);
}

static const char *mods_held(void *context, const BbLauncher *menu)
{
    (void)context;
    return bb_launcher_value(menu, "online") == 1 ? "Mods are disabled while online play is on." : NULL;
}

static int add_mods(BbLauncher *menu)
{
    char off[1024] = "", use[256] = "";
    bb_config_get(BB_LAUNCHER_FOLDER "/config.ini", "mods_off", off, sizeof(off));
    const int has_use = bb_config_get(BB_LAUNCHER_FOLDER "/config.ini", "mods", use, sizeof(use));
    g_mod_count = 0;
    DIR *dir = opendir(BB_LAUNCHER_FOLDER "/mods");
    struct dirent *entry;
    while (dir && (entry = readdir(dir)) && g_mod_count < MODS_MAX) {
        if (entry->d_name[0] == '.' || strlen(entry->d_name) >= sizeof(g_mods[0].name)) continue;
        char probe[512];
        struct stat st;
        if (snprintf(probe, sizeof(probe), BB_LAUNCHER_FOLDER "/mods/%s/dvdroot_ps4", entry->d_name) >=
                (int)sizeof(probe) ||
            stat(probe, &st) || !S_ISDIR(st.st_mode))
            continue;
        ModRow *mod = &g_mods[g_mod_count++];
        snprintf(mod->name, sizeof(mod->name), "%s", entry->d_name);
        mod->on = (uint8_t)!listed(off, mod->name);
    }
    if (dir) closedir(dir);
    qsort(g_mods, g_mod_count, sizeof(g_mods[0]), mod_order);

    const int page = bb_launcher_add_page(menu, "Mods");
    if (page < 0)
        return page;
    const BbLauncherRow all = {
        .key = "mods",
        .label = "Use mods",
        .help = "Uses the mods switched on below.",
        .count = 2,
        .values = {"off", "on"},
        .shown = {"No", "Yes"},
        .index = !(has_use && (!strcasecmp(use, "off") || !strcmp(use, "0"))),
        .fallback = 1,
        .emphasis = 1,
        .held = mods_held,
    };
    bb_launcher_add_row(menu, page, &all);
    for (size_t i = 0; i < g_mod_count; ++i) {
        ModRow *mod = &g_mods[i];
        snprintf(mod->key, sizeof(mod->key), "mod:%s", mod->name);
        snprintf(mod->help, sizeof(mod->help), "Files in mods/%s/dvdroot_ps4 replace the game's own.", mod->name);
        const BbLauncherRow row = {
            .key = mod->key,
            .label = mod->name,
            .help = mod->help,
            .count = 2,
            .values = {"off", "on"},
            .shown = {"Off", "On"},
            .index = mod->on,
            .fallback = 1,
            .save = save_mod,
            .context = mod,
        };
        bb_launcher_add_row(menu, page, &row);
    }
    if (!g_mod_count) {
        const BbLauncherRow none = {
            .key = "mod_folders",
            .label = "No mods found",
            .help = "Put each mod in mods/<name>/dvdroot_ps4, next to config.ini.",
            .count = 1,
            .values = {"none"},
            .shown = {"-"},
            .read_only = 1,
        };
        bb_launcher_add_row(menu, page, &none);
    }
    return page;
}

void bb_launcher_extend(BbLauncher *menu, int offline)
{
    free(g_items);
    g_items = NULL;
    g_count = bb_user_mods_list(BB_LAUNCHER_FOLDER, &g_items);
    const int cheats = add_table(menu, 1);
    if (!offline) bb_launcher_page_off(menu, cheats);
    const int patches = add_table(menu, 0);
    if (!offline) bb_launcher_page_off(menu, patches);
    const int mods = add_mods(menu);
    if (!offline) bb_launcher_page_off(menu, mods);
}
