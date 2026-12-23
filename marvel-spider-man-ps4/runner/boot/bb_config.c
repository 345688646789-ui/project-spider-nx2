// config.ini, the player's settings (sdmc:/switch/bloodborne-ounce/config.ini).
// Read by the patch builder (render_res, the effects, model_lod: runtime_patches.c) and the frame
// rate (fps: bb_frame_rate.c) when the game starts, and the file layer (mods: main.c). When there is none, this writes one with every
// setting at its default and explained, so it can be edited without knowing the names.
// The launcher (runner/launcher) shows them at start and saves what the player changes.
#include <stdio.h>
#include <string.h>
#include <strings.h>

// `key`'s value in the settings file (key = value lines, '#' comments, later lines win),
// copied to `value`; 0 if it has none.
int bb_config_get(const char *path, const char *key, char *value, size_t size) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    char line[2048]; // online_token can be several hundred characters
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        char *k_end = eq;
        while (k_end > p && (k_end[-1] == ' ' || k_end[-1] == '\t')) --k_end;
        if ((size_t)(k_end - p) != strlen(key) || strncmp(p, key, (size_t)(k_end - p))) continue;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') ++v;
        char *end = v + strlen(v);
        while (end > v && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        snprintf(value, size, "%s", v);
        found = 1;
    }
    fclose(f);
    return found;
}

// The performance overlay's items (bb_launcher.h: BB_OVERLAY_*, bit i is ITEM_NAMES[i]), for
// the launcher, the in-game menu and main.c, which passes them on in BB_PERF_OVERLAY_ITEMS.
static const char *const ITEM_NAMES[] = {"framerate", "frametime", "graph", "clocks",
                                         "temperature", "memory", "battery"};
enum { ITEM_COUNT = sizeof(ITEM_NAMES) / sizeof(ITEM_NAMES[0]), ITEMS_ALL = (1u << ITEM_COUNT) - 1,
       ITEMS_FPS = 3 /* framerate, frametime: perf_overlay = fps */ };

unsigned bb_config_overlay_parse(const char *names) {
    unsigned items = 0;
    const char *p = names ? names : "";
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') ++p;
        size_t n = 0;
        while (p[n] && p[n] != ',' && p[n] != ' ' && p[n] != '\t') ++n;
        if (!n) break;
        if (n == 3 && !strncasecmp(p, "fps", 3)) items |= ITEMS_FPS;
        else if ((n == 4 && !strncasecmp(p, "full", 4)) || (n == 3 && !strncasecmp(p, "all", 3))) items |= ITEMS_ALL;
        for (size_t i = 0; i < ITEM_COUNT; ++i)
            if (strlen(ITEM_NAMES[i]) == n && !strncasecmp(p, ITEM_NAMES[i], n)) items |= 1u << i;
        p += n;
    }
    return items;
}

void bb_config_overlay_text(unsigned items, char *out, size_t size) {
    size_t used = 0;
    if (size) out[0] = 0;
    for (size_t i = 0; i < ITEM_COUNT; ++i) {
        if (!(items & 1u << i) || used >= size) continue;
        used += (size_t)snprintf(out + used, size - used, "%s%s", used ? "," : "", ITEM_NAMES[i]);
    }
}

unsigned bb_config_overlay(const char *path, int *on) {
    char mode[32] = "off", names[256] = "";
    bb_config_get(path, "perf_overlay", mode, sizeof(mode));
    const int fps = !strcasecmp(mode, "fps"), full = !strcasecmp(mode, "full");
    if (on) *on = fps || full || !strcasecmp(mode, "on") || !strcmp(mode, "1");
    if (bb_config_get(path, "perf_overlay_items", names, sizeof(names))) return bb_config_overlay_parse(names);
    return full ? ITEMS_ALL : ITEMS_FPS;
}

// 1 if the file mentions `key` at all (set or commented out).
static int mentions(const char *path, const char *key) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char line[256];
    int found = 0;
    const size_t n = strlen(key);
    while (!found && fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '#') ++p;
        if (!strncmp(p, key, n) && (p[n] == ' ' || p[n] == '\t' || p[n] == '=')) found = 1;
    }
    fclose(f);
    return found;
}

// Each block below is appended once to an older config.ini that lacks it (bb_config_ensure).
#define MODS_SETTING \
    "\n" \
    "# Mods: files in mods/<mod>/dvdroot_ps4/ are read in place of the game's own files of the\n" \
    "# same path (the game's files are not changed).\n" \
    "#   on      every mod in the mods folder (default); when two have the same file, the one\n" \
    "#           whose folder name sorts first is used.\n" \
    "#   off     the game's own files only.\n" \
    "#   a, b    only these mod folders, by name; the first one listed wins.\n" \
    "# Online play turns mods off. mods_off lists the mod folders switched off\n" \
    "# (the launcher's Mods page).\n" \
    "mods = on\n" \
    "# mods_off =\n"

#define MORE_GRAPHICS_SETTINGS \
    "\n" \
    "# More options: 1 on, 0 off. Remove the # at the start of a line to use it.\n" \
    "# Screen-space reflections, which the original game never used (slower):\n" \
    "# effect_ssr = 0\n" \
    "# The game's tiled-light grid sized for the 1080p screen (fewer light draws):\n" \
    "# light_grid_1080p = 0\n" \
    "# Corpses and loose objects resist being pushed around (less physics work):\n" \
    "# lower_corpse_physics = 0\n" \
    "# Skip the logo videos at start:\n" \
    "# skip_intro = 0\n"

#define PROMPTS_SETTING \
    "\n" \
    "# Button prompts in menus and messages.\n" \
    "#   switch       the Switch 2 buttons (default). The icons are \"Switch Button Icons and\n" \
    "#                Controls\" by Zacksly (https://zacksly.itch.io), CC BY 3.0, recoloured\n" \
    "#                and resized to match the game's.\n" \
    "#   playstation  the game's own PS4 buttons.\n" \
    "button_prompts = switch\n"

#define SWAP_SETTING \
    "\n" \
    "# Face buttons. off (default): by position, like the PS4: B is cross, A circle, Y square and\n" \
    "# X triangle. on: A and B trade places, and X and Y too, in play as well as in menus (A is\n" \
    "# cross, B circle, X square, Y triangle). The button icons follow. Takes effect the next\n" \
    "# time the game starts.\n" \
    "swap_ab_xy = off\n"

#define PRECACHE_SETTING \
    "\n" \
    "# Shader pre-cache: at start, build every shader and pipeline that earlier sessions saved.\n" \
    "#   off  (default in v31) build each one when first drawn (Mesa disk cache still helps): instant boot.\n" \
    "#   on   preload all saved pipelines at start (slow on large caches).\n" \
    "shader_precache = off\n"

#define WAIT_SETTING \
    "\n" \
    "# Shader wait: what a draw does when its shader is still being built in the background.\n" \
    "#   on   wait for it (default): a short hitch the first time something new is drawn.\n" \
    "#   off  skip it until it is ready: fewer hitches, but the object can be missing for a\n" \
    "#        moment the first time it appears.\n" \
    "shader_wait = on\n"

// The performance overlay (renderer/bridge/bb_switch_perf_overlay.cpp).
#define OVERLAY_SETTING \
    "\n" \
    "# Performance overlay, a panel at the top right while you play.\n" \
    "#   off   (default)\n" \
    "#   on    the items perf_overlay_items lists.\n" \
    "#   fps   the frame rate and frame time; full: everything (when perf_overlay_items is not set).\n" \
    "# Whatever this is, hold + and - together for 2 seconds to return to the launcher.\n" \
    "perf_overlay = off\n" \
    OVERLAY_ITEMS_SETTING

#define OVERLAY_ITEMS_SETTING \
    "# What it shows, any of: framerate, frametime, graph (the frame-time graph), clocks (CPU,\n" \
    "# GPU and memory), temperature, memory, battery. Comma separated.\n" \
    "perf_overlay_items = framerate,frametime\n"

#define SHADER_OVERLAY_SETTING \
    "\n" \
    "# Shader overlay: \"Caching shaders\" at the top right while new shaders are being built\n" \
    "# (the likely cause of a hitch), whether or not the performance overlay is on.\n" \
    "#   off  never shown.\n" \
    "#   on   (default) shown only while shaders are being built.\n" \
    "shader_overlay = on\n"

#define LAUNCHER_SETTING \
    "\n" \
    "# Launcher: a menu at start to change these settings before the game (it saves them here).\n" \
    "#   on   (default)\n" \
    "#   off  the game starts at once. Hold L or R while it starts to open the menu anyway.\n" \
    "launcher = on\n"

#define PATCHES_CHEATS_SETTINGS \
    "\n" \
    "# Use your patch files (user/patches) and cheat files (user/cheats): the launcher's\n" \
    "# \"Use patches\" and \"Use cheats\". Each patch and cheat keeps its own on/off switch.\n" \
    "#   on   (default) the ones switched on are used\n" \
    "#   off  none of them are used; their switches are kept for later\n" \
    "patches = on\n" \
    "cheats = on\n"

#define DLC_SETTING \
    "\n" \
    "# The Old Hunters (DLC). Its areas are in the game's own files; this tells the game to use\n" \
    "# them, as the Game of the Year edition does (app parameter 1's tens digit).\n" \
    "#   on   (default) The Old Hunters is available\n" \
    "#   off  the game as the plain edition starts\n" \
    "old_hunters = on\n"

#define TROPHY_SETTINGS \
    "\n" \
    "# Trophies: each one the game unlocks is kept in user/trophies/ and shown in a popup.\n" \
    "#   on   (default)\n" \
    "#   off  kept, but no popup.\n" \
    "trophy_popups = on\n" \
    "# Trophy names, grades and the platinum need the PS4 trophy key: 32 hex digits from your\n" \
    "# own PS4's system software (the key shadPS4 also asks for). It is not included with the\n" \
    "# port. Without it, trophies still unlock and show their icon. Remove the # to set it:\n" \
    "# trophy_key = \n"

// Appended to a config.ini with no render_res line (one it has, native included, is kept).
#define RENDER_RES_SETTING \
    "\n" \
    "# Resolution of the 3D scene (1280x720 by default). The HUD and menus stay at 1920x1080.\n" \
    "#   native     1920x1080.\n" \
    "#   1600x900, 1440x810, 1280x720 (default), 960x540, 800x450: lower is faster and softer (640x360 up to 1920x1080).\n" \
    "render_res = 1280x720\n"

#define CUTSCENE_SETTING \
    "\n" \
    "# Cutscenes at 30 fps.\n" \
    "#   on   (default)\n" \
    "#   off  at the frame rate above.\n" \
    "cutscene_30fps = on\n"

#define ONLINE_SETTINGS \
    "\n" \
    "# Online play: co-op, chalice dungeons included, through The Hunter's Dream\n" \
    "# (thehuntersdream.com), with other bloodborne-ounce players and the server's other players.\n" \
    "#   off  (default) offline\n" \
    "#   on   needs your account's name and token below. Cheats must be off: with any cheat\n" \
    "#        switched on, the game starts offline.\n" \
    "online = off\n" \
    "# Your The Hunter's Dream account: its name and its token. The launcher's Online page\n" \
    "# fills them in when you link the console (Link account) and clears them when you unlink it.\n" \
    "# The token stays in this file and is never written to the logs.\n" \
    "online_name = \n" \
    "online_token = \n"

static const char DEFAULT_CONFIG[] =
    "# Bloodborne for Switch 2: settings.\n"
    "# One \"key = value\" a line; lines starting with # are ignored.\n"
    "# Changes apply the next time the game starts.\n"
    "\n"
    "# Frame rate.\n"
    "#   30      locked at 30 fps, the game's own pacing.\n"
    "#   40      unlocked up to 40 fps.\n"
    "#   60      unlocked up to 60 fps (default). The game runs at its real speed from 30 to 60 fps;\n"
    "#           below 30 it slows down, as on the PS4. Any other number: up to that many fps.\n"
    "#   uncap   no limit of its own.\n"
    "fps = 60\n"
    CUTSCENE_SETTING
    "\n"
    "# Resolution of the 3D scene. The HUD and menus stay at 1920x1080.\n"
    "#   native     1920x1080.\n"
    "#   1600x900, 1440x810, 1280x720 (default), 960x540, 800x450: lower is faster and softer (640x360 up to\n"
    "#   1920x1080).\n"
    "render_res = 1280x720\n"
    "\n"
    "# Effects: 1 on, 0 off (off is faster). Remove the # at the start of a line to use it.\n"
    "# These three are off by default on Switch (set 1 to turn one on):\n"
    "# effect_motion_blur = 0\n"
    "# effect_ssao = 0\n"
    "# effect_dynamic_shadows = 0\n"
    "# These are on by default:\n"
    "# effect_dof = 1\n"
    "# effect_bloom = 1\n"
    "# effect_chromatic_aberration = 1\n"
    "# effect_game_aa = 1\n"
    "\n"
    "# Model detail: -2 highest, 0 the game's own (default), 1 lower, 2 lowest (faster).\n"
    "# model_lod = 0\n"
    "\n"
    "# Texture filtering: game (default, the PS4's own: fastest), or 2, 4, 8, 16 times\n"
    "# anisotropic (sharper floors and walls at an angle, slower on the GPU).\n"
    "# anisotropy = game\n"
    MORE_GRAPHICS_SETTINGS
    PROMPTS_SETTING
    SWAP_SETTING
    PRECACHE_SETTING
    WAIT_SETTING
    OVERLAY_SETTING
    SHADER_OVERLAY_SETTING
    MODS_SETTING
    LAUNCHER_SETTING
    PATCHES_CHEATS_SETTINGS
    DLC_SETTING
    TROPHY_SETTINGS
    ONLINE_SETTINGS;

// `path`'s file if it is missing (its folder exists: main.c makes it). 1 if written.
int bb_config_ensure(const char *path, void (*report)(const char *format, ...)) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        // The launcher saves config.ini as config.ini.tmp, then removes config.ini and
        // renames the new one (the SD card's rename does not replace a file). Stopped between
        // the two, only the new one is left: it is complete, so it is config.ini.
        char temp[512];
        snprintf(temp, sizeof(temp), "%s.tmp", path);
        if (!rename(temp, path)) {
            report("Settings: %s restored from %s (a save cut short)\n", path, temp);
            f = fopen(path, "rb");
        }
    }
    if (f) {
        fclose(f);
        report("Settings: %s\n", path);
        if (!mentions(path, "mods") && (f = fopen(path, "ab"))) {
            fwrite(MODS_SETTING, 1, sizeof(MODS_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the mods setting (on) to %s\n", path);
        }
        if (!mentions(path, "light_grid_1080p") && (f = fopen(path, "ab"))) {
            fwrite(MORE_GRAPHICS_SETTINGS, 1, sizeof(MORE_GRAPHICS_SETTINGS) - 1, f);
            fclose(f);
            report("Settings: added the options (explained, commented out) to %s\n", path);
        }
        if (!mentions(path, "button_prompts") && (f = fopen(path, "ab"))) {
            fwrite(PROMPTS_SETTING, 1, sizeof(PROMPTS_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the button_prompts setting (switch) to %s\n", path);
        }
        if (!mentions(path, "swap_ab_xy") && (f = fopen(path, "ab"))) {
            fwrite(SWAP_SETTING, 1, sizeof(SWAP_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the swap_ab_xy setting (off) to %s\n", path);
        }
        if (!mentions(path, "shader_precache") && (f = fopen(path, "ab"))) {
            fwrite(PRECACHE_SETTING, 1, sizeof(PRECACHE_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the shader_precache setting (off) to %s\n", path);
        }
        if (!mentions(path, "shader_wait") && (f = fopen(path, "ab"))) {
            fwrite(WAIT_SETTING, 1, sizeof(WAIT_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the shader_wait setting (on) to %s\n", path);
        }
        if (!mentions(path, "perf_overlay") && (f = fopen(path, "ab"))) {
            fwrite(OVERLAY_SETTING, 1, sizeof(OVERLAY_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the perf_overlay setting (off) to %s\n", path);
        } else if (!mentions(path, "perf_overlay_items") && (f = fopen(path, "ab"))) {
            // Not set, perf_overlay = fps or full still decide (bb_config_overlay).
            static const char items[] = "\n# Performance overlay: what it shows, any of: framerate,\n"
                                        "# frametime, graph, clocks, temperature, memory, battery. When this\n"
                                        "# is not set, perf_overlay = fps shows framerate,frametime and full all.\n"
                                        "# perf_overlay_items = framerate,frametime\n";
            fwrite(items, 1, sizeof(items) - 1, f);
            fclose(f);
            report("Settings: added the perf_overlay_items setting (commented out) to %s\n", path);
        }
        char res[64];
        if (!bb_config_get(path, "render_res", res, sizeof(res)) && (f = fopen(path, "ab"))) {
            fwrite(RENDER_RES_SETTING, 1, sizeof(RENDER_RES_SETTING) - 1, f);
            fclose(f);
            report("Settings: added render_res = 1280x720 (the default) to %s\n", path);
        }
        if (!mentions(path, "shader_overlay") && (f = fopen(path, "ab"))) {
            fwrite(SHADER_OVERLAY_SETTING, 1, sizeof(SHADER_OVERLAY_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the shader_overlay setting (on) to %s\n", path);
        }
        if (!mentions(path, "trophy_popups") && (f = fopen(path, "ab"))) {
            fwrite(TROPHY_SETTINGS, 1, sizeof(TROPHY_SETTINGS) - 1, f);
            fclose(f);
            report("Settings: added the trophy settings (popups on, no key) to %s\n", path);
        }
        if (!mentions(path, "launcher") && (f = fopen(path, "ab"))) {
            fwrite(LAUNCHER_SETTING, 1, sizeof(LAUNCHER_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the launcher setting (on) to %s\n", path);
        }
        if (!mentions(path, "cheats") && (f = fopen(path, "ab"))) {
            fwrite(PATCHES_CHEATS_SETTINGS, 1, sizeof(PATCHES_CHEATS_SETTINGS) - 1, f);
            fclose(f);
            report("Settings: added the patches and cheats settings (on) to %s\n", path);
        }
        if (!mentions(path, "old_hunters") && (f = fopen(path, "ab"))) {
            fwrite(DLC_SETTING, 1, sizeof(DLC_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the old_hunters setting (on) to %s\n", path);
        }
        if (!mentions(path, "cutscene_30fps") && (f = fopen(path, "ab"))) {
            fwrite(CUTSCENE_SETTING, 1, sizeof(CUTSCENE_SETTING) - 1, f);
            fclose(f);
            report("Settings: added the cutscene_30fps setting (on) to %s\n", path);
        }
        if (!mentions(path, "online") && (f = fopen(path, "ab"))) {
            fwrite(ONLINE_SETTINGS, 1, sizeof(ONLINE_SETTINGS) - 1, f);
            fclose(f);
            report("Settings: added the online settings (off) to %s\n", path);
        }
        return 0;
    }
    f = fopen(path, "wb");
    if (!f) {
        report("Settings: %s missing and cannot be written; defaults\n", path);
        return 0;
    }
    fwrite(DEFAULT_CONFIG, 1, sizeof(DEFAULT_CONFIG) - 1, f);
    fclose(f);
    report("Settings: wrote the defaults to %s\n", path);
    return 1;
}
