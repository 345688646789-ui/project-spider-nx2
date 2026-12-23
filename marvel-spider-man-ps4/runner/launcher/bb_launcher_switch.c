// SPDX-License-Identifier: GPL-2.0-or-later
// The settings launcher on the console (bb_launcher.h has the core). main.c calls
// bb_launcher_switch once config.ini exists and before any setting is read. With launcher = on
// (the default) it shows the menu; with launcher = off it starts the game at once, unless L or R
// (or ZL/ZR) is pressed as the game starts. The menu draws on the boot text's 1280x720 screen
// (bb_screen.h) while the console is closed. The controller is read as the boot log's "Press + to
// exit" reads it (main.c), handheld or docked. The menu has its own fonts; the console's system
// font (pl's shared Standard font) stands in only for a character they lack. Quit, on its title
// screen, leaves as closing the app from the HOME menu does: no game.
//
// The Online page (bb_launcher_online.c) links through runner/online/bb_switch_online.c; its
// thread is joined before the menu ends, however it ends. "game" as the app's argument (the
// in-game menu's restart, main.c) skips the launcher once. A run that ended with the menu up
// skips it once at the next start (OPEN_MARK).
#include <switch.h>
#include <sys/iosupport.h>

#include "bb_launcher.h"
#include "bb_launcher_online.h"
#include "bb_loading.h"
#include "bb_screen.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

// renderer/bridge/bb_switch_shared_font.c (in the renderer's library): the console's font of
// this PlSharedFontType, or NULL.
const void *bb_switch_shared_font(int type, size_t *size);

// The build's version, shown beside the title: runner/bootrun/CMakeLists.txt writes it from
// BB_MENU_LABEL (build.sh's BB_LABEL); "" when there is none.
extern const char bb_build_label[];

// Other code's pages and rows (bb_launcher_add_page, bb_launcher_add_row), added after
// config.ini's: it defines this function. Weak, so the launcher is complete without it.
void bb_launcher_extend(BbLauncher *menu, int offline) __attribute__((weak));
// The Online page's network calls (runner/online/bb_switch_online.c; weak: a build without the
// online module shows the page without linking).
const BbOnlineLink *bb_switch_online_link(const char *round_label) __attribute__((weak));

// stdout while the console is closed for the menu: a printf on the closed console ends the
// process, and linking reaches code that prints (the online module's root certificates), so it is
// written nowhere meanwhile. main.c routes stdout to the log after the launcher.
static ssize_t quiet_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    (void)r;
    (void)fd;
    (void)ptr;
    return (ssize_t)len;
}
static const devoptab_t quiet_dotab = {.name = "bbquiet", .write_r = quiet_write};

// There while the menu shows. Still there at the next start means that run ended inside
// the menu (a crash), and the menu is skipped once, so a crash in it cannot repeat on every launch.
#define OPEN_MARK "sdmc:/switch/sm_ps4/logs/launcher-open.txt"
// The mark goes once the menu has shown this long, so closing the app from the HOME menu (which
// ends the process at once) does not leave it behind.
enum { OPEN_MARK_MS = 5000 };

enum { WIDTH = 1280, HEIGHT = 720 };
#define HOLD_TO_OPEN (HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR)

static const void *system_font(size_t *size)
{
    return bb_switch_shared_font(PlSharedFontType_Standard, size);
}

static uint64_t now_ms(void)
{
    return armTicksToNs(armGetSystemTick()) / 1000000;
}

// Saves what has changed and logs it (only to the log file: the console is closed while the
// menu shows). The player's choices are kept however the menu is left.
static int save_changes(BbLauncher *menu, void (*report)(const char *format, ...))
{
    if (!bb_launcher_unsaved(menu)) return 0;
    char summary[1024];
    const int failed = bb_launcher_save(menu, summary, sizeof(summary));
    report("Launcher: %s\n", summary);
    return failed;
}

// The menu until the game is to start (BB_LAUNCHER_RESULT_GAME), the player chooses Quit
// (BB_LAUNCHER_RESULT_QUIT) or closes the app from the HOME menu (BB_LAUNCHER_RESULT_NONE).
// A change is saved half a second after the last one (so holding left or right does not
// write the SD card each step), and before leaving.
static int run(BbLauncher *menu, Framebuffer *fb, PadState *pad, uint32_t *canvas,
               void (*report)(const char *format, ...))
{
    uint64_t changed_at = 0;
    int retry_blocked = 0; // a save failed: tried again after the next press, not every 500 ms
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
    // The d-pad and both sticks; held, they repeat (after 400 ms, every 90 ms).
    static const struct {
        uint64_t buttons;
        BbLauncherAction action;
    } directions[] = {
        {HidNpadButton_AnyUp, BB_LAUNCHER_UP},
        {HidNpadButton_AnyDown, BB_LAUNCHER_DOWN},
        {HidNpadButton_AnyLeft, BB_LAUNCHER_LEFT},
        {HidNpadButton_AnyRight, BB_LAUNCHER_RIGHT},
    };
    uint64_t repeat_at[4] = {0};
    // Buttons already held as the menu opens (A from the homebrew menu, the L or R that opened
    // it) count only once they are let go and pressed again. The controller's state can arrive
    // a little late, so for the first 300 ms whatever is held joins them.
    const uint64_t opened = now_ms();
    uint64_t ignored = 0;
    bool mark_kept = true;     // OPEN_MARK still there
    for (;;) {
        if (!appletMainLoop()) break;
        padUpdate(pad);
        const uint64_t time = now_ms();
        if (mark_kept && time - opened >= OPEN_MARK_MS) {
            remove(OPEN_MARK);
            mark_kept = false;
        }
        uint64_t held = padGetButtons(pad);
        const uint64_t raw_down = padGetButtonsDown(pad);
        if (time - opened < 300) ignored |= held;
        ignored &= held;
        held &= ~ignored;
        const uint64_t down = raw_down & ~ignored;
        int result = BB_LAUNCHER_RESULT_NONE;
        for (size_t i = 0; i < sizeof(pressed) / sizeof(pressed[0]) && !result; ++i)
            if (down & pressed[i].buttons) result = bb_launcher_act(menu, pressed[i].action);
        for (size_t i = 0; i < sizeof(directions) / sizeof(directions[0]); ++i) {
            if (!(held & directions[i].buttons)) {
                repeat_at[i] = 0;
            } else if (!repeat_at[i] || time >= repeat_at[i]) {
                bb_launcher_act(menu, directions[i].action);
                repeat_at[i] = time + (repeat_at[i] ? 90 : 400);
            }
        }
        if (result) {
            save_changes(menu, report);
            return result;
        }
        if (down) retry_blocked = 0;
        if (bb_launcher_unsaved(menu) && !retry_blocked) {
            if (!changed_at) changed_at = time;
            if (down || held) changed_at = time; // still changing
            if (time - changed_at >= 500) {
                retry_blocked = save_changes(menu, report);
                changed_at = 0;
            }
        } else {
            changed_at = 0;
        }
        bb_launcher_online_tick(menu); // the link's progress
        if (bb_launcher_dirty(menu)) {
            bb_launcher_draw(menu, canvas, WIDTH, HEIGHT, WIDTH);
        }
        u32 stride = 0;
        uint8_t *screen = framebufferBegin(fb, &stride);
        if (!screen) {
            svcSleepThread(16000000);
            continue;
        }
        for (int y = 0; y < HEIGHT; ++y)
            memcpy(screen + (size_t)y * stride, canvas + (size_t)y * WIDTH, WIDTH * sizeof(uint32_t));
        framebufferEnd(fb);
    }
    save_changes(menu, report); // closed from the HOME menu
    return BB_LAUNCHER_RESULT_NONE;
}

// Set by main.c when the game relaunched itself to come back here (+ and - held in game):
// the launcher then shows even with launcher = off.
int bb_launcher_force_open;
// Set by main.c when the game relaunched itself to restart (the in-game menu's Restart):
// the game starts at once, even with launcher = on.
int bb_launcher_skip_once;

// L, R, ZL or ZR held or pressed as the game starts (launcher = off), read from the controllers'
// own states for HOLD_WATCH_MS: every state since the last read (up to HOLD_STATES), not only the
// newest, as the first readings can come before HID has sampled the controller. A button held
// since before the game started stays hidden from it, so the boot text asks for a press.
// appletMainLoop is not pumped here: libounce's appletProcessMessage ends the process when it
// cannot read a changed focus, operation or performance mode this early.
enum { HOLD_WATCH_MS = 1000, HOLD_STATES = 16 };

static size_t npad_states(HidNpadIdType id, HidNpadCommonState *states, size_t count, u32 *style_out)
{
    const u32 style = hidGetNpadStyleSet(id);
    size_t n = 0;
    if (style & HidNpadStyleTag_NpadFullKey) n = hidGetNpadStatesFullKey(id, states, count);
    else if (style & HidNpadStyleTag_NpadHandheld) n = hidGetNpadStatesHandheld(id, states, count);
    else if (style & HidNpadStyleTag_NpadJoyDual) n = hidGetNpadStatesJoyDual(id, states, count);
    else if (style & HidNpadStyleTag_NpadJoyLeft) n = hidGetNpadStatesJoyLeft(id, states, count);
    else if (style & HidNpadStyleTag_NpadJoyRight) n = hidGetNpadStatesJoyRight(id, states, count);
    *style_out = style;
    return n;
}

// 1 when L, R, ZL or ZR is held or pressed; `detail` says what was read (for the log).
static int held_to_open(PadState *pad, char *detail, size_t size)
{
    static const HidNpadIdType ids[2] = {HidNpadIdType_No1, HidNpadIdType_Handheld};
    uint64_t last[2] = {0, 0}, fresh[2] = {0, 0};
    bool seen[2] = {false, false};
    u32 styles[2] = {0, 0};
    uint64_t buttons = 0;
    const uint64_t start = now_ms();
    uint64_t elapsed = 0;
    for (;;) {
        elapsed = now_ms() - start;
        padUpdate(pad);
        buttons |= padGetButtons(pad);
        for (int i = 0; i < 2; ++i) {
            HidNpadCommonState states[HOLD_STATES];
            const size_t n = npad_states(ids[i], states, HOLD_STATES, &styles[i]);
            uint64_t newest = last[i];
            bool any = false;
            for (size_t k = 0; k < n; ++k) {
                if (!(states[k].attributes & HidNpadAttribute_IsConnected)) continue;
                if (seen[i] && states[k].sampling_number <= last[i]) continue;
                buttons |= states[k].buttons;
                if (!any || states[k].sampling_number > newest) newest = states[k].sampling_number;
                any = true;
            }
            if (!any) continue;
            if (seen[i]) fresh[i] += newest - last[i];
            seen[i] = true;
            last[i] = newest;
        }
        if (buttons & HOLD_TO_OPEN) break;
        if (elapsed >= HOLD_WATCH_MS) break;
        svcSleepThread(5000000);
    }
    snprintf(detail, size,
             "%llu ms; player 1: %s, style 0x%x, %llu new states; handheld: %s, style 0x%x, %llu new "
             "states; buttons 0x%llx",
             (unsigned long long)elapsed, seen[0] ? "connected" : "none", (unsigned)styles[0],
             (unsigned long long)fresh[0], seen[1] ? "connected" : "none", (unsigned)styles[1],
             (unsigned long long)fresh[1], (unsigned long long)buttons);
    return (buttons & HOLD_TO_OPEN) != 0;
}

int bb_launcher_switch(const char *path, void (*report)(const char *format, ...))
{
    if (bb_launcher_skip_once && !bb_launcher_force_open) {
        report("Launcher: skipped (the game restarted from its menu)\n");
        return 1;
    }
    char setting[32] = "on";
    bb_config_get(path, "launcher", setting, sizeof(setting));
    const bool off = !bb_launcher_force_open && (!strcasecmp(setting, "off") || !strcmp(setting, "0"));
    if (bb_launcher_force_open) report("Launcher: back from the game (+ and - held)\n");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    padUpdate(&pad);
    if (off) {
        // L or R pressed now opens it anyway (a hold from before the game started is hidden).
        report("Launcher: press L or R now to open it\n");
        fflush(stdout);
        char detail[384];
        if (!held_to_open(&pad, detail, sizeof(detail))) {
            report("Launcher: skipped (config.ini launcher = %s; press L or R during the boot text to open it; %s)\n",
                   setting, detail);
            return 1;
        }
        report("Launcher: L or R pressed at start (%s)\n", detail);
    }
    // The last run ended with the menu showing: the game starts without it this time, unless L or
    // R (or + and - in game) asked for it.
    FILE *open_mark = fopen(OPEN_MARK, "rb");
    if (open_mark) {
        fclose(open_mark);
        remove(OPEN_MARK);
        if (!off && !bb_launcher_force_open) {
            report("Launcher: skipped once (the last run ended while it showed); it shows again next time\n");
            return 1;
        }
    }
    size_t font_size = 0;
    const void *font = system_font(&font_size); // NULL: the menu's own fonts alone
    BbLauncher *menu = bb_launcher_create(path, font, font_size, bb_build_label);
    uint32_t *canvas = menu ? malloc((size_t)WIDTH * HEIGHT * sizeof(uint32_t)) : NULL;
    if (!canvas) {
        bb_launcher_destroy(menu);
        report("Launcher: skipped (out of memory)\n");
        return 1;
    }
    // Online, after Settings and before the Cheats and Patches pages.
    bb_launcher_online_add(menu, path, bb_switch_online_link ? bb_switch_online_link(bb_build_label) : NULL, 0,
                           report);
    if (bb_launcher_extend) bb_launcher_extend(menu, 1);

    // The console leaves the screen to the menu, and takes it back after (the same screen).
    fflush(stdout);
    consoleExit(NULL);
    const devoptab_t *console_stdout = devoptab_list[STDOUT_FILENO];
    devoptab_list[STDOUT_FILENO] = &quiet_dotab;
    Framebuffer *fb = bb_screen_open();
    if (!fb) {
        devoptab_list[STDOUT_FILENO] = console_stdout;
        consoleInit(NULL);
        bb_launcher_online_end();
        free(canvas);
        bb_launcher_destroy(menu);
        report("Launcher: skipped (no screen)\n");
        return 1;
    }
    open_mark = fopen(OPEN_MARK, "wb");
    if (open_mark) fclose(open_mark);
    const int result = run(menu, fb, &pad, canvas, report);
    remove(OPEN_MARK);
    bb_launcher_online_end(); // the link's thread ends before anything else
    free(canvas);
    const char *why = off ? "launcher = off, opened by holding L or R" : "launcher = on";
    if (result != BB_LAUNCHER_RESULT_GAME) bb_screen_close(); // the app ends: nothing follows
    if (result != BB_LAUNCHER_RESULT_GAME) {
        // Quit, or closed from the HOME menu: the game does not start (the changes were saved in
        // run). The console stays closed; main.c exits (back to the homebrew menu after Quit).
        bb_launcher_destroy(menu);
        report("Launcher: shown (%s); %s: no game\n", why,
               result == BB_LAUNCHER_RESULT_QUIT ? "Quit chosen" : "the app was closed from the HOME menu");
        return 0;
    }
    char summary[1024];
    bb_launcher_save(menu, summary, sizeof(summary));
    report("Launcher: shown (%s); %s\n", why, summary);
    // The loading screen follows on this screen with this menu (its fonts), no blink.
    if (bb_loading_take(fb, menu)) return 1;
    devoptab_list[STDOUT_FILENO] = console_stdout; // the boot text comes back on the same screen
    consoleInit(NULL);
    bb_launcher_destroy(menu);
    return 1;
}
