// SPDX-License-Identifier: GPL-2.0-or-later
// The in-game menu, opened by tapping + and - together while the game runs
// (pad/bb_switch_pad_switch.c; holding them for 2 s still returns to the launcher). It is the
// launcher's own menu (bb_launcher.c, bb_launcher_set_ingame) in a still panel at the right of the
// game: Settings, Online, Cheats, Patches, Mods, Trophies and Exit to launcher (B resumes). The
// renderer copies the panel over each frame (renderer/bridge/bb_switch_perf_overlay.cpp,
// BbIngamePanel) and hides the performance overlay and trophy popups meanwhile; the game keeps
// running behind it and gets no input while it shows.
//
// The menu's own thread reads the controller, draws the panel and saves each change half a second
// after the last (as the launcher does). The performance overlay, trophy popups, the frame rate
// between its unlocked values and the cheats change at once; the other rows at the next start,
// which the menu says. Trophies lists the game's trophies, unlocked and not yet unlocked
// (hle/bb_switch_trophy.inc, bb_switch_trophy_view); a hidden one keeps its name to itself until it
// is unlocked, as on a PS4. Exit to launcher asks the port to leave the game (thread/bb_leave.h),
// as holding + and - does.
//
// The Online page shows Online play and the account; linking is only from the launcher. Resuming
// after a change that waits for the next start offers a restart (bb_launcher.c): the game is left
// as for Exit to launcher, and the port relaunches itself with "game" instead of "launcher"
// (main.c), so it starts again straight away.
#include <switch.h>

#include "bb_launcher.h"
#include "bb_launcher_online.h"
#include "bb_trophy_rows.h"
#include "../hle/bb_switch_hle.h"
#include "../thread/bb_leave.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// renderer/bridge/bb_switch_shared_font.c: the console's font of this PlSharedFontType, or NULL
// (weak: the menu draws in its own fonts without it).
const void *bb_switch_shared_font(int type, size_t *size) __attribute__((weak));
extern const char bb_build_label[];
void bb_launcher_extend(BbLauncher *menu, int offline) __attribute__((weak)); // the Cheats, Patches and Mods pages
// What changes at once (weak: a build without one changes it at the next start only).
void bb_switch_perf_overlay_set_items(const char *items) __attribute__((weak));
void bb_switch_perf_overlay_set_shaders(int on) __attribute__((weak)); // the renderer
void bb_switch_renderer_set_vrs(const char *mode) __attribute__((weak));
void bb_switch_renderer_set_flush_us(unsigned long long us) __attribute__((weak));
void bb_switch_renderer_set_fsr1(int on) __attribute__((weak));
void bb_ingame_set_trophy_popups(int on) __attribute__((weak));               // main.c
int bb_frame_rate_unlocked(void);                                              // boot/bb_frame_rate.c
int bb_frame_rate_set_live(const char *fps);
void bb_frame_rate_set_cutscene_hold(int on);
// Cheats in or out while the game runs (boot/bb_user_mods.c).
size_t bb_user_cheats_sync(const char *folder, int use, void (*report)(const char *format, ...))
    __attribute__((weak));
int bb_switch_online_active(void) __attribute__((weak)); // runner/online

#ifndef BB_LAUNCHER_FOLDER
#define BB_LAUNCHER_FOLDER "sdmc:/switch/sm_ps4"
#endif

enum { PANEL_OF_720 = 500, SAVE_AFTER_MS = 500, MAX_TROPHIES = 128 };

// 1 when the game is being left to start again (Restart), not for the launcher: main.c's
// return_to_launcher relaunches with "game" then.
int bb_ingame_restart_game;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t thread;
static int started, requested, stopping; // under lock
static atomic_int shown;                 // the menu is up: the game gets no input
static atomic_uint screen_lines = 1080;  // the renderer's screen height, for the panel's size
// The picture the renderer copies (under lock): `front`, and a serial that changes with it.
static uint32_t *front;
static int front_width, front_height;
static uint64_t serial;
static char settings_path[512];
static void (*report)(const char *format, ...);

static uint64_t now_ms(void)
{
    return armTicksToNs(armGetSystemTick()) / 1000000;
}

// ---- the Trophies page ----

// The page itself is bb_trophy_rows.c's (one list with icons and cups); here the trophies,
// their unlock times and icons are gathered. The rows point into these for as long as the menu
// lives (one menu at a time).
static BbSwitchTrophyView trophies[MAX_TROPHIES];
static BbTrophyEntry entries[MAX_TROPHIES];
static char unlock_times[MAX_TROPHIES][48];

// The icons, decoded once each by the renderer's PNG decoder (weak: none without it) and
// kept: the game's trophy file does not change while it runs.
enum { ICON_SIZE = 96 };
int bb_switch_png_shrink(const void *png, size_t png_size, uint32_t *out, int size) __attribute__((weak));
static uint32_t *icons[MAX_TROPHIES];
static uint8_t icon_tried[MAX_TROPHIES];

static const uint32_t *trophy_icon(int id)
{
    if (id < 0 || id >= MAX_TROPHIES || !bb_switch_png_shrink) return NULL;
    if (!icon_tried[id]) {
        icon_tried[id] = 1;
        size_t size = 0;
        unsigned char *png = bb_switch_trophy_icon(id, &size);
        uint32_t *pixels = png ? malloc((size_t)ICON_SIZE * ICON_SIZE * sizeof(uint32_t)) : NULL;
        if (pixels && bb_switch_png_shrink(png, size, pixels, ICON_SIZE)) icons[id] = pixels;
        else free(pixels);
        free(png);
    }
    return icons[id];
}

// The grade icons (platinum.png, gold.png, silver.png, bronze.png in BB_TROPHY_ICON_DIR,
// which main.c names for the trophy popup too): shadPS4's, shipped in the NRO's RomFS
// (romfs:/trophy-icons). A grade whose icon cannot be read shows no cup. Loaded once.
enum { GRADE_ICON_SIZE = 64 };
static uint32_t *grade_icons[5];
static int grade_icons_tried;

static unsigned char *read_small_file(const char *path, size_t *size, size_t max)
{
    *size = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char *data = NULL;
    long length = -1;
    if (!fseek(f, 0, SEEK_END)) length = ftell(f);
    if (length > 0 && (size_t)length <= max && !fseek(f, 0, SEEK_SET) && (data = malloc((size_t)length)) &&
        fread(data, 1, (size_t)length, f) == (size_t)length) {
        *size = (size_t)length;
    } else {
        free(data);
        data = NULL;
    }
    fclose(f);
    return data;
}

static void load_grade_icons(void)
{
    if (grade_icons_tried || !bb_switch_png_shrink) return;
    grade_icons_tried = 1;
    const char *dir = getenv("BB_TROPHY_ICON_DIR");
    if (!dir || !*dir) return;
    static const char *const names[5] = {NULL, "platinum", "gold", "silver", "bronze"};
    int found = 0;
    for (int g = 1; g <= 4; ++g) {
        char path[640];
        snprintf(path, sizeof(path), "%s/%s.png", dir, names[g]);
        size_t size = 0;
        unsigned char *png = read_small_file(path, &size, 4u << 20);
        uint32_t *pixels = png ? malloc((size_t)GRADE_ICON_SIZE * GRADE_ICON_SIZE * sizeof(uint32_t)) : NULL;
        if (pixels && bb_switch_png_shrink(png, size, pixels, GRADE_ICON_SIZE)) {
            grade_icons[g] = pixels;
            ++found;
        } else {
            free(pixels);
        }
        free(png);
    }
    report("In-game menu: %d of 4 grade icons from %s%s\n", found, dir,
           found == 4 ? "" : " (no cup for the others)");
}

// "3 December 2026, 21:14" in the console's own time zone, or "" when not known.
static void unlock_time(char *out, size_t size, int64_t when)
{
    static const char *const months[] = {"January", "February", "March", "April", "May", "June", "July",
                                         "August", "September", "October", "November", "December"};
    TimeCalendarTime at;
    TimeCalendarAdditionalInfo info;
    out[0] = 0;
    if (when > 0 && R_SUCCEEDED(timeToCalendarTimeWithMyRule((u64)when, &at, &info)) && at.month >= 1 &&
        at.month <= 12)
        snprintf(out, size, "%d %s %d, %02d:%02d", at.day, months[at.month - 1], at.year, at.hour,
                 at.minute);
}

static void add_trophies(BbLauncher *menu)
{
    int named = 0;
    const size_t count = bb_switch_trophy_view(trophies, MAX_TROPHIES, &named);
    const uint64_t start = now_ms();
    load_grade_icons();
    int with_icons = 0;
    for (size_t i = 0; i < count; ++i) {
        const BbSwitchTrophyView *t = &trophies[i];
        if (t->unlocked) unlock_time(unlock_times[i], sizeof(unlock_times[i]), t->time);
        else unlock_times[i][0] = 0;
        const uint32_t *icon = trophy_icon(t->id);
        with_icons += icon != NULL;
        entries[i] = (BbTrophyEntry){
            .id = t->id,
            .grade = t->grade,
            .hidden = t->hidden,
            .unlocked = t->unlocked,
            .name = t->name,
            .detail = t->detail,
            .when = unlock_times[i],
            .icon = icon,
            .icon_size = icon ? ICON_SIZE : 0,
            .grade_icon = t->grade >= 1 && t->grade <= 4 ? grade_icons[t->grade] : NULL,
            .grade_icon_size = GRADE_ICON_SIZE,
        };
    }
    if (count)
        report("In-game menu: %zu trophies, %d with icons (%llu ms)\n", count, with_icons,
               (unsigned long long)(now_ms() - start));
    bb_trophy_rows_add(menu, entries, count, named);
}

// ---- what changes at once ----

static void apply_live(void)
{
    char value[32];
    {
        // Its items by name ("framerate,frametime,..."), or off (bb_config.c).
        int on = 0;
        char items[160];
        const unsigned chosen = bb_config_overlay(settings_path, &on);
        bb_config_overlay_text(chosen, items, sizeof(items));
        if (bb_switch_perf_overlay_set_items) bb_switch_perf_overlay_set_items(on && items[0] ? items : "off");
    }
    if (bb_switch_perf_overlay_set_shaders) {
        strcpy(value, "on"); // on unless off or 0
        bb_config_get(settings_path, "shader_overlay", value, sizeof(value));
        bb_switch_perf_overlay_set_shaders(strcasecmp(value, "off") != 0 && strcmp(value, "0") != 0);
    }
    if (bb_switch_renderer_set_vrs) {
        strcpy(value, "off");
        bb_config_get(settings_path, "vrs_mode", value, sizeof(value));
        bb_switch_renderer_set_vrs(value);
    }
    if (bb_switch_renderer_set_flush_us) {
        strcpy(value, "2000");
        bb_config_get(settings_path, "honest_flush_us", value, sizeof(value));
        unsigned long long us = strtoull(value, NULL, 10);
        if (us < 100 || us > 50000) us = 2000;
        bb_switch_renderer_set_flush_us(us);
    }
    if (bb_switch_renderer_set_fsr1) {
        strcpy(value, "off");
        bb_config_get(settings_path, "fsr1_mode", value, sizeof(value));
        bb_switch_renderer_set_fsr1(strcasecmp(value, "on") == 0 || strcmp(value, "1") == 0);
    }
    if (bb_ingame_set_trophy_popups) {
        strcpy(value, "on");
        bb_config_get(settings_path, "trophy_popups", value, sizeof(value));
        bb_ingame_set_trophy_popups(!(strcasecmp(value, "off") == 0 || strcmp(value, "0") == 0));
    }
    strcpy(value, "60"); // the default (bb_frame_rate.c)
    bb_config_get(settings_path, "fps", value, sizeof(value));
    if (bb_frame_rate_set_live(value)) report("In-game menu: frame rate now fps = %s\n", value);
    strcpy(value, "on");
    bb_config_get(settings_path, "cutscene_30fps", value, sizeof(value));
    bb_frame_rate_set_cutscene_hold(strcasecmp(value, "off") != 0 && strcmp(value, "0") != 0);
    // The cheats as the Cheats page now has them ("Use cheats", config.ini cheats, and each
    // cheat's own switch, user/cheats/enabled.json).
    if (bb_user_cheats_sync) {
        strcpy(value, "on");
        bb_config_get(settings_path, "cheats", value, sizeof(value));
        // Never while online: the switches are kept for the next offline start.
        const int online = bb_switch_online_active && bb_switch_online_active();
        if (online && strcmp(value, "off") != 0)
            report("In-game menu: cheats stay off while online (they apply at the next offline start)\n");
        bb_user_cheats_sync(BB_LAUNCHER_FOLDER, !online && strcmp(value, "off") != 0, report);
    }
}

static void save(BbLauncher *menu)
{
    if (!bb_launcher_unsaved(menu)) return;
    char summary[1024];
    bb_launcher_save(menu, summary, sizeof(summary));
    report("In-game menu: %s\n", summary);
    apply_live();
}

// ---- the panel ----

// Draws the menu for the renderer's screen and hands it over (a new picture and serial).
static void publish(BbLauncher *menu, uint32_t **back, int *back_width, int *back_height, int force)
{
    const int height = (int)atomic_load(&screen_lines);
    const int width = (height * PANEL_OF_720 + 360) / 720;
    if (width != *back_width || height != *back_height) {
        free(*back);
        *back = malloc((size_t)width * height * sizeof(uint32_t));
        *back_width = *back ? width : 0;
        *back_height = *back ? height : 0;
        force = 1;
    }
    if (!*back || (!force && !bb_launcher_dirty(menu))) return;
    bb_launcher_draw(menu, *back, width, height, width);
    pthread_mutex_lock(&lock);
    uint32_t *old = front;
    const int old_width = front_width, old_height = front_height;
    front = *back;
    front_width = width;
    front_height = height;
    ++serial;
    pthread_mutex_unlock(&lock);
    // The renderer copies under the lock, so the old picture is free to draw into again (at its
    // own size; a different one is reallocated above).
    *back = old;
    *back_width = old ? old_width : 0;
    *back_height = old ? old_height : 0;
}

// The menu, until it is left (B or + resumes; Exit to launcher; the game is being left).
static void run_menu(PadState *pad)
{
    size_t font_size = 0;
    const void *font = bb_switch_shared_font ? bb_switch_shared_font(PlSharedFontType_Standard, &font_size) : NULL;
    BbLauncher *menu = bb_launcher_create(settings_path, font, font_size, bb_build_label);
    if (!menu) {
        report("In-game menu: not shown (out of memory)\n");
        return;
    }
    bb_launcher_online_add(menu, settings_path, NULL, 1, report); // after Settings
    if (bb_launcher_extend) bb_launcher_extend(menu, !(bb_switch_online_active && bb_switch_online_active()));
    add_trophies(menu);
    bb_launcher_set_ingame(menu, 1);
    bb_launcher_set_live_fps(menu, bb_frame_rate_unlocked());
    uint32_t *back = NULL;
    int back_width = 0, back_height = 0;
    publish(menu, &back, &back_width, &back_height, 1);
    atomic_store(&shown, 1);
    report("In-game menu: open\n");

    static const struct {
        uint64_t buttons;
        BbLauncherAction action;
    } pressed[] = {
        {HidNpadButton_A, BB_LAUNCHER_ACCEPT},
        {HidNpadButton_B, BB_LAUNCHER_BACK},
        {HidNpadButton_Minus, BB_LAUNCHER_DEFAULT},
        {HidNpadButton_Plus, BB_LAUNCHER_START},
        {HidNpadButton_L | HidNpadButton_ZL, BB_LAUNCHER_PAGE_PREVIOUS},
        {HidNpadButton_R | HidNpadButton_ZR, BB_LAUNCHER_PAGE_NEXT},
    };
    static const struct {
        uint64_t buttons;
        BbLauncherAction action;
    } directions[] = {
        {HidNpadButton_AnyUp, BB_LAUNCHER_UP},
        {HidNpadButton_AnyDown, BB_LAUNCHER_DOWN},
        {HidNpadButton_AnyLeft, BB_LAUNCHER_LEFT},
        {HidNpadButton_AnyRight, BB_LAUNCHER_RIGHT},
    };
    const uint64_t both = HidNpadButton_Plus | HidNpadButton_Minus;
    uint64_t repeat_at[4] = {0}, changed_at = 0;
    // Buttons held as the menu opens count only once let go and pressed again.
    padUpdate(pad);
    uint64_t ignored = padGetButtons(pad);
    int result = BB_LAUNCHER_RESULT_NONE;
    while (!result && !bb_leave_requested()) {
        pthread_mutex_lock(&lock);
        const int stop = stopping;
        pthread_mutex_unlock(&lock);
        if (stop) break;
        padUpdate(pad);
        const uint64_t time = now_ms();
        uint64_t held = padGetButtons(pad);
        ignored &= held;
        // + and - together are the open and leave combination, not a row's default or Resume.
        if ((held & both) == both) ignored |= both;
        held &= ~ignored;
        const uint64_t down = padGetButtonsDown(pad) & ~ignored;
        for (size_t i = 0; i < sizeof(pressed) / sizeof(pressed[0]) && !result; ++i)
            if (down & pressed[i].buttons) result = bb_launcher_act(menu, pressed[i].action);
        for (size_t i = 0; i < sizeof(directions) / sizeof(directions[0]) && !result; ++i) {
            if (!(held & directions[i].buttons)) {
                repeat_at[i] = 0;
            } else if (!repeat_at[i] || time >= repeat_at[i]) {
                bb_launcher_act(menu, directions[i].action);
                repeat_at[i] = time + (repeat_at[i] ? 90 : 400);
            }
        }
        if (bb_launcher_unsaved(menu)) {
            if (!changed_at || down || held) changed_at = time;
            if (time - changed_at >= SAVE_AFTER_MS) {
                save(menu);
                changed_at = 0;
            }
        } else {
            changed_at = 0;
        }
        publish(menu, &back, &back_width, &back_height, 0);
        svcSleepThread(16000000ull);
    }
    save(menu);
    bb_launcher_online_end(); // no thread in game; the page's state is let go
    atomic_store(&shown, 0);
    pthread_mutex_lock(&lock);
    free(front);
    front = NULL;
    front_width = front_height = 0;
    pthread_mutex_unlock(&lock);
    free(back);
    bb_launcher_destroy(menu);
    report("In-game menu: closed (%s)\n", result == BB_LAUNCHER_RESULT_CLOSE     ? "back to the launcher"
                                          : result == BB_LAUNCHER_RESULT_RESTART ? "restart: the game starts again"
                                          : result                               ? "resumed"
                                                                                 : "the game is being left");
    if (result == BB_LAUNCHER_RESULT_RESTART) bb_ingame_restart_game = 1;
    if (result == BB_LAUNCHER_RESULT_CLOSE || result == BB_LAUNCHER_RESULT_RESTART) bb_leave_request();
}

static void *menu_thread(void *arg)
{
    (void)arg;
    PadState pad;
    padInitializeDefault(&pad);
    for (;;) {
        pthread_mutex_lock(&lock);
        while (!requested && !stopping) pthread_cond_wait(&wake, &lock);
        const int stop = stopping;
        requested = 0;
        pthread_mutex_unlock(&lock);
        if (stop) break;
        if (!bb_leave_requested()) run_menu(&pad);
    }
    return NULL;
}

// ---- for main.c, the pad and the renderer ----

void bb_ingame_menu_start(const char *path, void (*log)(const char *format, ...))
{
    snprintf(settings_path, sizeof(settings_path), "%s", path);
    report = log;
    bb_launcher_game_started();
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) return;
    pthread_attr_setstacksize(&attr, 256 * 1024);
    started = pthread_create(&thread, &attr, menu_thread, NULL) == 0;
    pthread_attr_destroy(&attr);
    if (!started) report("In-game menu: no thread; + and - tapped do nothing\n");
}

// The menu's thread ends (before the port relaunches itself: every thread must have ended).
void bb_ingame_menu_stop(void)
{
    if (!started) return;
    pthread_mutex_lock(&lock);
    stopping = 1;
    pthread_cond_broadcast(&wake);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, NULL);
    started = 0;
}

// The pad (+ and - tapped): opens the menu unless it is up.
void bb_ingame_menu_request(void)
{
    if (!started || atomic_load(&shown)) return;
    pthread_mutex_lock(&lock);
    requested = 1;
    pthread_cond_broadcast(&wake);
    pthread_mutex_unlock(&lock);
}

// The pad: 1 while the menu is up (the game gets no input).
int bb_ingame_menu_shown(void)
{
    return atomic_load(&shown);
}

// The renderer, each frame: 0 while no menu is up. Else 1, and when the picture changed since
// *seen, `copy` gets it (under the menu's lock) and *seen becomes its serial. `screen_height`: the
// screen's lines; the panel is drawn for it (500 of every 720 lines wide).
int bb_ingame_menu_frame(uint32_t screen_height, uint64_t *seen,
                         void (*copy)(const uint32_t *pixels, int width, int height, void *context),
                         void *context)
{
    if (!atomic_load(&shown)) return 0;
    if (screen_height >= 360 && screen_height <= 4320) atomic_store(&screen_lines, screen_height);
    pthread_mutex_lock(&lock);
    const int have = front != NULL;
    if (have && *seen != serial) {
        copy(front, front_width, front_height, context);
        *seen = serial;
    }
    pthread_mutex_unlock(&lock);
    return have;
}
