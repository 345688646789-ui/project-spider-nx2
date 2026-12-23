// SPDX-License-Identifier: GPL-2.0-or-later
// The settings launcher, a menu shown at start (config.ini launcher = on) to change the settings
// before the game reads them. The core is plain C with no console calls: bb_launcher.c holds the
// rows, the menu and its drawing into an RGBA8 buffer, bb_launcher_config.c rewrites config.ini.
// bb_launcher_switch.c is the console's side: the screen (a libnx framebuffer), the controller and
// the system font.
//
// The menu is pages of rows. Page 0 holds config.ini's settings. Other code can add pages and
// rows (bb_launcher_add_page, bb_launcher_add_row), each row saved by its own callback; on Switch
// it does so in bb_launcher_extend (bb_launcher_switch.c), a weak hook.
//
// Three screens. The title screen lists Start and each page (Settings first; B quits). A page
// with more than one category (its rows' sections) lists them; a category shows its rows in one
// column. B goes back a screen, + starts the game from any of them.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct BbLauncher BbLauncher;

typedef enum {
    BB_LAUNCHER_UP,
    BB_LAUNCHER_DOWN,
    BB_LAUNCHER_LEFT,          // the focused row's previous value (none past the first)
    BB_LAUNCHER_RIGHT,         // its next value (none past the last)
    BB_LAUNCHER_ACCEPT,        // A: the focused item (Start, a page, a category), or a
                               // row's next value
    BB_LAUNCHER_BACK,          // B: back a screen
    BB_LAUNCHER_DEFAULT,       // -: the focused row's default
    BB_LAUNCHER_START,         // +: starts from anywhere
    BB_LAUNCHER_PAGE_PREVIOUS, // L / ZL: in a category, the page's previous category
    BB_LAUNCHER_PAGE_NEXT,     // R / ZR: its next
} BbLauncherAction;

// What bb_launcher_act asks of its caller.
enum {
    BB_LAUNCHER_RESULT_NONE, // stay in the menu
    BB_LAUNCHER_RESULT_GAME, // save, then start the game (Start, or +)
    BB_LAUNCHER_RESULT_QUIT, // Quit: no game; back to where the app came from (changes are saved
                             // first)
    BB_LAUNCHER_RESULT_CLOSE, // in game: Exit to launcher, confirmed
    // In game: restart the game now (the restart offered on resuming after a change that
    // waits for the next start): the game closes and starts again without the launcher.
    BB_LAUNCHER_RESULT_RESTART,
};

enum { BB_LAUNCHER_MAX_VALUES = 10 };

// One row: a setting with a few values that left/right step through.
typedef struct {
    const char *key;     // config.ini's key; with `save`, the name the log shows
    const char *label;   // the row's name
    const char *section; // starts a category of the page: its name, and anything from " (" on
                         // is left out ("Cheats (user/cheats)" shows as "Cheats"); or NULL
    const char *help;    // one line about it, shown while it is focused
    int count;           // values, 1 to BB_LAUNCHER_MAX_VALUES
    const char *values[BB_LAUNCHER_MAX_VALUES]; // what is saved
    const char *shown[BB_LAUNCHER_MAX_VALUES];  // what the menu shows; NULL: the value
    const char *notes[BB_LAUNCHER_MAX_VALUES];  // a line about each value, or NULL
    int index;           // the value it has now
    int fallback;        // its default (the - button)
    int read_only;       // shown, never changed
    // Drawn heavier, with a thin line under it: a row that decides whether the rows after it are used ("Use cheats"). While it is at its
    // first value (No), the rest of its category is drawn dimmed. Their own values stay.
    int emphasis;
    // In the in-game menu, a change takes effect at once (the cheats); else at the next
    // start, which the menu says, unless the menu knows the row (bb_launcher.c, row_live).
    int live;
    // Saves a changed value (bb_launcher_save; the console's side saves soon after each
    // change, and on leaving). NULL: config.ini's `key` = the value. 0 on success, else -1 with
    // `error` filled.
    int (*save)(void *context, const char *key, const char *value, int index, char *error,
                size_t error_size);
    void *context;
    // A tall row (the in-game menu's Trophies page): a picture at its left, `detail` under
    // the label (two lines at most), a cup (cup_image) at its right; no value is shown. A category whose
    // first row is tall shows fewer, taller rows.
    int tall;
    const uint32_t *image; // image_size x image_size RGBA (red in the low byte, straight alpha),
    int image_size;        // outliving the menu; NULL: an empty slot with a "?"
    const char *detail;
    int cup;               // 0 none; 1 platinum, 2 gold, 3 silver, 4 bronze, 5 grade unknown
    int faded;             // drawn dimmer (a trophy not yet unlocked)
    // The cup drawn at the row's right: the icon for `cup`'s grade (shadPS4's, from the
    // RomFS, as the trophy popup draws), cup_image_size square RGBA; NULL draws none.
    const uint32_t *cup_image;
    int cup_image_size;
    // An action row (the Online page's Link account): A calls this instead of stepping the
    // values (left, right and - do nothing; its value, shown[index], may be ""). With `context`.
    // A BB_LAUNCHER_RESULT_*. Its label, help and shown strings may be the caller's own buffers,
    // changed later (then bb_launcher_redraw).
    int (*activate)(void *context, BbLauncher *menu);
    // While this returns a line (Online play while a cheat is on), the row stays at its first
    // value, dimmed, and the line shows in place of the value's note. NULL: the row is free.
    const char *(*held)(void *context, const BbLauncher *menu);
} BbLauncherRow;

// A screen of its own over the menu, until closed: a heading, a large code (the link code)
// or none, a line of text and smaller detail under it, all centred. A and B call on_accept and
// on_back (each a BB_LAUNCHER_RESULT_*); on_back NULL closes it. + still starts (or resumes).
typedef struct {
    const char *heading;
    const char *code;   // drawn large, or NULL
    const char *text;   // drawn at the menu's size, or NULL
    const char *detail; // drawn small, or NULL
    const char *accept; // A's word in the hints ("New code"); NULL: A does nothing
    const char *back;   // B's word ("Cancel"); NULL: "Back"
    int (*on_accept)(void *context, BbLauncher *menu);
    int (*on_back)(void *context, BbLauncher *menu);
    void *context;
} BbLauncherNotice;
// Shows `notice` (copied; its strings must last while it shows, and may change: then
// bb_launcher_redraw), or with NULL closes the one showing, back to the screen under it.
void bb_launcher_notice(BbLauncher *menu, const BbLauncherNotice *notice);
// Draw again (a row's or a notice's text changed outside the menu).
void bb_launcher_redraw(BbLauncher *menu);

// The menu for `config_path`'s settings (read now; a missing file means every default). It draws
// in its own two fonts; `font` (TrueType bytes that outlive the menu, such as the console's system
// font), or NULL, stands in for a character they lack. `label`: the build's version (shown beside
// the title) or NULL. NULL when out of memory.
BbLauncher *bb_launcher_create(const char *config_path, const void *font, size_t font_size,
                               const char *label);
void bb_launcher_destroy(BbLauncher *menu);

// Another page, after the settings page: the title screen lists it, by `title`.
// Its number, or -1 (8 pages already).
int bb_launcher_add_page(BbLauncher *menu, const char *title);
// The page shown dimmed on the title screen, where it can't be chosen.
void bb_launcher_page_off(BbLauncher *menu, int page);
// The value index of the row with `key` now, or -1.
int bb_launcher_value(const BbLauncher *menu, const char *key);
// A row at the end of `page`. A row with a section starts a new category (16 at most; more
// sections add to the last), and rows before the first section form one named after the page.
// The row is copied, its strings are not: they must outlive the menu. A category longer than the
// screen scrolls. 0, or -1 (out of memory, or the row is not valid).
int bb_launcher_add_row(BbLauncher *menu, int page, const BbLauncherRow *row);

// A BB_LAUNCHER_RESULT_*.
int bb_launcher_act(BbLauncher *menu, BbLauncherAction action);
// The in-game menu. The same screens, drawn into a panel at the right of the game (any width;
// 720 lines scaled to its height): its first screen has the pages and Exit to launcher (B or +
// resumes: BB_LAUNCHER_RESULT_GAME; Exit to launcher asks first, then BB_LAUNCHER_RESULT_CLOSE),
// and a row that changes only when the game next starts says so. 0: the launcher again.
// Resuming after such a change (render resolution, ...) first offers a restart:
// BB_LAUNCHER_RESULT_RESTART, or BB_LAUNCHER_RESULT_GAME for Later.
void bb_launcher_set_ingame(BbLauncher *menu, int ingame);
// In game, whether a frame rate change between the unlocked values takes effect at once (the
// game started unlocked); 30, or any change when it started at 30, waits for the next start.
void bb_launcher_set_live_fps(BbLauncher *menu, int live);
// A new game session: the next in-game menu records the values it started with, and says a
// row changes at the next start only once its value differs from those.
void bb_launcher_game_started(void);
// 1 when the screen has changed since the last bb_launcher_draw.
int bb_launcher_dirty(const BbLauncher *menu);
// The whole screen into `pixels` (laid out for 1280x720 and scaled to `height`): RGBA8 packed
// as libnx's RGBA8 macro (red in the low byte), `stride` pixels from one row to the next.
void bb_launcher_draw(BbLauncher *menu, uint32_t *pixels, int width, int height, int stride);

// The loading screen, from the launcher to the game's first frame, in the title screen's
// look: the step centred under the title, a bar and a count while it has progress, and the steps
// before it beneath, fading.
typedef struct {
    const char *step;          // what is happening now ("Preparing shaders")
    int done, total;           // its progress ("1,234 of 5,120" and a bar) when total > 0
    const char *const *recent; // the steps before it, oldest first; NULL for none
    int recent_count;
} BbLauncherLoading;
// Still pictures: drawn again only when the step or the count changes.
void bb_launcher_draw_loading(BbLauncher *menu, const BbLauncherLoading *loading, uint32_t *pixels,
                              int width, int height, int stride);
// Saves the rows changed in the menu: config.ini's in one rewrite, the others through their own
// callbacks. `summary`: what was done, for the log ("no settings changed", "saved fps = 30,
// effect_ssao = 1", and what could not be saved, and why). Never the trophy key, which the menu
// only shows as set or not. 0 when everything changed was saved.
int bb_launcher_save(BbLauncher *menu, char *summary, size_t summary_size);
// 1 when a row's value has changed since it was last saved (bb_launcher_save has work).
int bb_launcher_unsaved(const BbLauncher *menu);

// bb_launcher_config.c: `path` rewritten with keys[i] = values[i]. Every other line stays as it
// was, byte for byte. A key's last uncommented "key = value" line is replaced; a key with only a
// commented "# key = value" line gets that line uncommented; any other key is added at the end.
// Written to `path`.tmp, then renamed over `path`, and only when the text changes. trophy_key is
// refused. 0 on success (written or already so), -1 with `error` filled.
int bb_launcher_config_write(const char *path, const char *const *keys, const char *const *values,
                             size_t count, char *error, size_t error_size);
// The online account (the Online page's link and unlink): online_name and online_token
// written as bb_launcher_config_write writes, the only way the token is ever written ("" for
// both: unlinked). Neither is ever logged.
int bb_launcher_config_write_account(const char *path, const char *name, const char *token, char *error,
                                     size_t error_size);

// bb_config.c (runner/boot): `key`'s value (later lines win); 0 if it has none.
int bb_config_get(const char *path, const char *key, char *value, size_t size);

// The performance overlay's items (bb_config.c): config.ini perf_overlay switches it on or
// off (off, on; fps and full also work), perf_overlay_items lists what it shows by name
// (framerate, frametime, graph, clocks, temperature, memory, battery), the renderer's
// BB_PERF_OVERLAY too. Without perf_overlay_items: fps shows the frame rate and frame time, full
// everything, on the frame rate and frame time.
enum {
    BB_OVERLAY_FRAMERATE = 1 << 0,
    BB_OVERLAY_FRAMETIME = 1 << 1,
    BB_OVERLAY_GRAPH = 1 << 2,
    BB_OVERLAY_CLOCKS = 1 << 3,
    BB_OVERLAY_TEMPERATURE = 1 << 4,
    BB_OVERLAY_MEMORY = 1 << 5,
    BB_OVERLAY_BATTERY = 1 << 6,
    BB_OVERLAY_ALL = (1 << 7) - 1,
    BB_OVERLAY_DEFAULT = BB_OVERLAY_FRAMERATE | BB_OVERLAY_FRAMETIME,
};
// The items config.ini asks for (shown or not); *on: whether the overlay is on.
unsigned bb_config_overlay(const char *path, int *on);
// Items from names ("framerate,graph"; "fps" and "full" as above).
unsigned bb_config_overlay_parse(const char *names);
// Their names, comma separated ("" for none).
void bb_config_overlay_text(unsigned items, char *out, size_t size);
