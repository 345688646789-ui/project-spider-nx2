// SPDX-License-Identifier: GPL-2.0-or-later
// The settings launcher's core (bb_launcher.h): its pages of rows (the first one config.ini's
// settings), the menu's moves, and the whole screen drawn into an RGBA8 buffer.
//
// Three plain screens, centred on a flat near-black:
//   the title screen  "bloodborne-ounce" and the build's version, then Start and each page
//                     (Settings first); B quits (its hint shows it);
//   a page            its categories (the rows' sections: Display, Effects, ...);
//   a category        its rows in one column, label left and value right, and the focused row's
//                     description beneath.
// Focus is the brighter colour and a short line to the left. The text is set in two fonts built
// in (bb_launcher_fonts.inc): IM FELL English for the text, Cinzel for digits and the link code;
// the caller's font (the console's system font) only stands in for a character neither
// has. The hints row's button icons are Zacksly's Switch 2 icons (bb_launcher_icons.inc,
// CC BY 3.0, credited in the release's licences folder). make_launcher_assets.py writes both
// files. Nothing comes from the game's files.
#include "bb_launcher.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// stb_truetype, static to this file (the trophy popup has its own copy). Its unused functions
// and its own loose ends would each warn.
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include "../../third_party/stb/stb_truetype.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "bb_launcher_fonts.inc"
#include "bb_launcher_icons.inc"

// ---------------------------------------------------------------------------------------------
// config.ini's settings, page 0, in the menu's order (bb_config.c's DEFAULT_CONFIG explains each;
// the help lines are its comments, shortened). Each section starts one of the page's categories.

enum { MAX_VALUES = 6 }; // a setting's own; config.ini can add one more (BB_LAUNCHER_MAX_VALUES)
enum { ORDER_END, ORDER_NUMBER, ORDER_WIDTH }; // where config.ini's own value goes among the rest

typedef struct {
    const char *key, *label;
    const char *section; // the category this row starts, or NULL
    const char *help;    // the setting, one line
    int fallback;        // the default's index in values
    int order;           // a value of the player's own: ORDER_*
    int read_only;       // shown, never changed (the trophy key)
    const char *values[MAX_VALUES];  // config.ini's spellings, in the order left/right steps
    const char *shown[MAX_VALUES];   // what the menu shows for each
    const char *notes[MAX_VALUES];   // a line about each, or NULL
    const char *aliases[MAX_VALUES]; // other spellings that mean values[i], or NULL
    const char *custom_note;         // about a value of the player's own
} Setting;

#define OFF_ON_01 {"0", "1"}, {"Off", "On"}
#define OFF_ON {"off", "on"}, {"Off", "On"}
#define NOT_01 "Not 0 or 1: the game takes it as off."
#define NOT_ON_OFF "Not on or off: the game takes it as on."

static const Setting SETTINGS[] = {
    {"fps", "Frame rate", "Display", "The most frames a second.", 2, ORDER_NUMBER, 0,
     {"30", "40", "60", "uncap"}, {"30", "40", "60", "Uncapped"}, {NULL}, {NULL}, "Your own value from config.ini."},
    {"cutscene_30fps", "30 FPS cutscenes", NULL, "Plays cutscenes at 30 FPS.", 1, ORDER_END, 0, OFF_ON,
     {NULL}, {"0", "1"}, NOT_ON_OFF},
    {"render_res", "Render resolution", NULL, "The size the 3D scene is drawn at. Lower is faster.", 2,
     // Low to high, as every graded option.
     ORDER_WIDTH, 0, {"800x450", "960x540", "1280x720", "1440x810", "1600x900", "native"},
     {"800x450", "960x540", "1280x720", "1440x810", "1600x900", "Native"},
     {NULL, NULL, NULL, NULL, NULL, "Native: 1920x1080."}, {NULL}, "Your own size from config.ini."},
    {"model_lod", "Model detail", NULL, "How much detail models keep at a distance.", 2,
     ORDER_END, 0, {"2", "1", "0", "-2"}, {"Lowest", "Lower", "Game's own", "Highest"}, {NULL}, {NULL},
     "Your own value from config.ini."},
    {"anisotropy", "Texture filtering", NULL, "How sharp textures look at an angle.", 0,
     ORDER_END, 0, {"game", "2", "4", "8", "16"}, {"Game's own", "2x", "4x", "8x", "16x"}, {NULL}, {NULL},
     "Your own value from config.ini."},
    {"effect_motion_blur", "Motion blur", "Effects", "The game's motion blur.", 0, ORDER_END, 0,
     OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"effect_ssao", "Ambient occlusion", NULL, "Soft shadows where surfaces meet (SSAO).", 0,
     ORDER_END, 0, OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"effect_dynamic_shadows", "Dynamic shadows", NULL, "Shadows cast by moving lights.", 0,
     ORDER_END, 0, OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"effect_dof", "Depth of field", NULL, "Blur on what is out of focus.", 1, ORDER_END, 0,
     OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"effect_bloom", "Bloom", NULL, "The glow around bright lights.", 1, ORDER_END, 0, OFF_ON_01,
     {NULL}, {NULL}, NOT_01},
    {"effect_chromatic_aberration", "Chromatic aberration", NULL,
     "Colour fringes near the edges of the screen.", 1, ORDER_END, 0, OFF_ON_01, {NULL}, {NULL},
     NOT_01},
    {"effect_game_aa", "Anti-aliasing", NULL, "The game's own anti-aliasing.", 1, ORDER_END, 0,
     OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"effect_ssr", "Screen-space reflections", NULL, "Reflections the original game never used.", 0,
     ORDER_END, 0, OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"vrs_mode", "VRS shading rate", "Performance",
     "Variable Rate Shading on large 3D passes (live, no restart).", 0, ORDER_END, 0,
     {"off", "2x2", "4x4"}, {"Off", "2x2", "4x4"},
     {"Full 1x1 native shading (baseline).", "Coarse 2x2 shading (~540p fragment rate).",
      "Coarse 4x4 shading (aggressive GPU save)."},
     {NULL}, "Your own VRS mode from config.ini."},
    {"honest_flush_us", "GPU flush interval", NULL,
     "Submission batch window in microseconds (live, no restart).", 0, ORDER_END, 0,
     {"2000", "5000", "10000"}, {"2000 us", "5000 us", "10000 us"},
     {"2000 us (v30 baseline).", "5000 us (more batching).", "10000 us (aggressive batching)."},
     {NULL}, "Your own flush interval from config.ini."},
    {"fsr1_mode", "FSR 1.0 upscaler", NULL,
     "AMD FSR 1.0 (EASU + RCAS) post-upscale when input < output (live, no restart).", 0, ORDER_END, 0,
     OFF_ON, {NULL}, {"0", "1"}, NOT_ON_OFF},
    {"light_grid_1080p", "1080p light grid", NULL,
     "Sizes the game's light grid for 1080p, for fewer light draws.", 0, ORDER_END, 0, OFF_ON_01,
     {NULL}, {NULL}, NOT_01},
    {"lower_corpse_physics", "Lighter corpse physics", NULL,
     "Corpses and loose objects are harder to push around, for less physics work.", 0, ORDER_END,
     0, OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"shader_precache", "Shader pre-cache", NULL, "Builds saved shaders at start, so they don't hitch in play.",
     1, ORDER_END, 0, OFF_ON, {NULL}, {"0", "1"}, NOT_ON_OFF},
    {"shader_wait", "Wait for shaders", NULL,
     "Waits for a shader still being built, instead of skipping that draw for a moment.", 1,
     ORDER_END, 0, OFF_ON, {NULL}, {"0", "1"}, NOT_ON_OFF},
    // One Overlay category: the shader overlay first (it works with the performance overlay off, so it comes before the row that dims
    // the rest), then the performance overlay and what it shows.
    {"shader_overlay", "Shader overlay", "Overlay",
     "Shows \"Caching shaders\" at the top right while shaders are being built.", 1, ORDER_END, 0,
     OFF_ON, {NULL}, {"0", "1"}, NOT_ON_OFF},
    // The performance overlay: this row switches it on or off, and the rows after it
    // (OVERLAY_ITEMS, overlay_rows) choose what it shows. config.ini perf_overlay and
    // perf_overlay_items, both written by any of them (bb_config.c reads them).
    {"perf_overlay", "Performance overlay", NULL, "What is switched on below, at the top right while you play.",
     0, ORDER_END, 0, OFF_ON, {NULL}, {NULL}, NULL},
    {"skip_intro", "Skip intro videos", "Game", "Skips the logo videos at start.", 0, ORDER_END, 0,
     OFF_ON_01, {NULL}, {NULL}, NOT_01},
    {"button_prompts", "Button prompts", NULL, "The button icons in the game.", 0, ORDER_END, 0,
     {"switch", "playstation"}, {"Switch 2", "PlayStation"}, {NULL}, {NULL}, "Your own value from config.ini."},
    {"swap_ab_xy", "Swap A/B and X/Y", NULL, "Swaps A with B and X with Y.", 0, ORDER_END, 0, OFF_ON,
     {"Off: by position, like the PS4 (B is cross).", "On: A is cross, B is circle."}, {"0", "1"},
     "Not on or off: the game takes it as off."},
    {"trophy_popups", "Trophy popups", NULL, "Shows a popup when a trophy unlocks.", 1, ORDER_END, 0,
     OFF_ON, {NULL}, {"0", "1"}, NOT_ON_OFF},
    {"trophy_key", "Trophy key", NULL, "Your PS4's trophy key, for trophy names, grades and the platinum. Set it in config.ini.",
     0, ORDER_END, 1, {"", "set"}, {"Not set", "Set"}, {NULL}, {NULL}, NULL},
    {"launcher", "Launcher at start", "Launcher", "Shows this menu before the game starts.", 1, ORDER_END,
     0, OFF_ON, {"Off: hold L or R at start to open it.", NULL}, {"0", "1"},
     "Not on or off: the launcher takes it as on."},
};
enum { SETTING_COUNT = sizeof(SETTINGS) / sizeof(SETTINGS[0]) };

// What the performance overlay can show, each a row under Performance overlay (config.ini
// perf_overlay_items; the renderer's bb_switch_perf_overlay.cpp draws them).
static const struct {
    const char *key, *label, *help;
    unsigned item;
} OVERLAY_ITEMS[] = {
    {"perf_overlay_framerate", "Frame rate", "Frames drawn each second.", BB_OVERLAY_FRAMERATE},
    {"perf_overlay_frametime", "Frame time", "How long each frame takes, in milliseconds.",
     BB_OVERLAY_FRAMETIME},
    {"perf_overlay_graph", "Frame-time graph", "The last 120 frames as bars.", BB_OVERLAY_GRAPH},
    {"perf_overlay_clocks", "Clocks", "The CPU, GPU and memory clock speeds.", BB_OVERLAY_CLOCKS},
    {"perf_overlay_temperature", "Temperature", "The console's temperature.", BB_OVERLAY_TEMPERATURE},
    {"perf_overlay_memory", "Memory", "The memory in use, of what the game can use.", BB_OVERLAY_MEMORY},
    {"perf_overlay_battery", "Battery", "The battery's charge, and whether it is charging.",
     BB_OVERLAY_BATTERY},
};
enum { OVERLAY_ITEM_COUNT = sizeof(OVERLAY_ITEMS) / sizeof(OVERLAY_ITEMS[0]) };

enum { MAX_PAGES = 8, MAX_CATEGORIES = 16 };
enum { SCREEN_TITLE, SCREEN_CATEGORIES, SCREEN_ROWS, SCREEN_CONFIRM, SCREEN_NOTICE }; // CONFIRM: in game only
enum { FONT_TITLE, FONT_TEXT, FONT_FALLBACK, FONT_COUNT }; // Cinzel, IM FELL English, the caller's

typedef struct {
    BbLauncherRow r; // its values can point at custom: rows are never moved
    int page;
    int category; // its place among the page's categories
    int saved;    // the value as saved
    int opened;   // the value when the menu opened (in game: a change since, for the restart offer)
    int started;  // in game: the value the running game started with, or -1 (bb_launcher_game_started)
    char custom[128];
} Row;

struct BbLauncher {
    char path[512];
    char label[32];
    stbtt_fontinfo fonts[FONT_COUNT];
    int has_font[FONT_COUNT];
    Row **rows;
    int *order; // scratch: one category's rows, as many as rows
    int row_count, row_capacity;
    const char *pages[MAX_PAGES];
    int page_count;
    unsigned char page_off[MAX_PAGES]; // bb_launcher_page_off
    // Each page's categories: the section that starts each one ("Name (detail)"), or NULL for
    // rows before any section (shown under the page's title).
    const char *categories[MAX_PAGES][MAX_CATEGORIES];
    int category_count[MAX_PAGES];
    int last_category[MAX_PAGES];               // the category last open on each page
    int last_focus[MAX_PAGES][MAX_CATEGORIES];  // the row last focused in each category, or -1
    int screen;
    int item;     // the title screen's focus: 0 Start, 1 + a page (Quit is B only)
    int page;     // the page open (or last open)
    int category; // the category open, or focused on the page's list
    int focus;    // the focused row (SCREEN_ROWS), or -1 when the category has none
    int scroll;   // the open category's first row shown
    int dirty;
    uint32_t *background; // the empty screen: ground and mist (drawn once)
    uint32_t *title_screen; // the background with the title
    int bg_width, bg_height;
    unsigned char *glyph; // one glyph's coverage
    int ingame;           // the in-game menu (bb_launcher_set_ingame)
    int fps_live;         // in game, the frame rate changes at once (bb_launcher_set_live_fps)
    // The notice showing (SCREEN_NOTICE) and the screen under it.
    BbLauncherNotice notice;
    int notice_under;
    int restart_asked;      // in game: the restart was offered (once each time the menu opens)
    char restart_text[320]; // its text
    // The performance overlay as saved (overlay_save writes both of its keys from these).
    int overlay_on;
    unsigned overlay_items;
};

enum { GLYPH_SCRATCH = 512 * 512 };

// A value's number for ORDER_NUMBER (fps; "uncap" above any) and ORDER_WIDTH (render_res:
// narrowest first, native after any width of the player's own up to its 1920).
static double order_key(int order, const char *value, int *ok)
{
    char *end = NULL;
    *ok = 1;
    if (order == ORDER_NUMBER) {
        if (!strcasecmp(value, "uncap")) return 1e9;
        const double n = strtod(value, &end);
        if (end != value && !*end) return n;
    } else if (order == ORDER_WIDTH) {
        if (!strcasecmp(value, "native")) return 1920.5;
        const double w = strtod(value, &end);
        if (end != value && (*end == 'x' || *end == 'X')) return w;
    }
    *ok = 0;
    return 0;
}

// A new row at the end of `page` (`section`: one that starts a category), or NULL.
static Row *row_new(BbLauncher *m, int page, const char *section)
{
    if (m->row_count == m->row_capacity) {
        const int capacity = m->row_capacity ? m->row_capacity * 2 : 32;
        Row **grown = realloc(m->rows, (size_t)capacity * sizeof(*grown));
        if (!grown) return NULL;
        m->rows = grown;
        int *order = realloc(m->order, (size_t)capacity * sizeof(*order));
        if (!order) return NULL;
        m->order = order;
        m->row_capacity = capacity;
    }
    Row *row = calloc(1, sizeof(*row));
    if (!row) return NULL;
    m->rows[m->row_count++] = row;
    row->page = page;
    int *count = &m->category_count[page];
    if (!*count || (section && *count < MAX_CATEGORIES)) {
        m->categories[page][*count] = section;
        m->last_focus[page][*count] = -1;
        ++*count;
    }
    row->category = *count - 1;
    return row;
}

// A config.ini setting's row, with the value config.ini has now.
static int config_row(BbLauncher *m, const Setting *d)
{
    Row *row = row_new(m, 0, d->section);
    if (!row) return -1;
    BbLauncherRow *r = &row->r;
    r->key = d->key;
    r->label = d->label;
    r->section = d->section;
    r->help = d->help;
    r->fallback = d->fallback;
    r->read_only = d->read_only;
    int n = 0;
    while (n < MAX_VALUES && d->values[n]) {
        r->values[n] = d->values[n];
        r->shown[n] = d->shown[n];
        r->notes[n] = d->notes[n];
        ++n;
    }
    r->count = n;
    char value[128] = "";
    const int set = bb_config_get(m->path, d->key, value, sizeof(value));
    if (d->read_only) {
        // The trophy key: only whether there is one. Its value is cleared at once.
        const int has = set && value[0];
        memset(value, 0, sizeof(value));
        r->index = row->saved = row->opened = has ? 1 : 0;
        return 0;
    }
    int found = d->fallback;
    if (set) {
        found = -1;
        for (int i = 0; i < n && found < 0; ++i)
            if (!strcasecmp(value, d->values[i]) || (d->aliases[i] && !strcmp(value, d->aliases[i])))
                found = i;
    }
    if (found < 0) {
        // The player's own value: kept as one more choice, where it sorts among the others.
        snprintf(row->custom, sizeof(row->custom), "%s", value);
        int at = n, ok = 0;
        const double mine = order_key(d->order, value, &ok);
        for (int i = 0; ok && i < n; ++i) {
            int theirs_ok = 0;
            const double theirs = order_key(d->order, d->values[i], &theirs_ok);
            if (theirs_ok && theirs > mine) {
                at = i;
                break;
            }
        }
        for (int i = n; i > at; --i) {
            r->values[i] = r->values[i - 1];
            r->shown[i] = r->shown[i - 1];
            r->notes[i] = r->notes[i - 1];
        }
        r->values[at] = row->custom;
        r->shown[at] = row->custom[0] ? row->custom : "(empty)";
        r->notes[at] = d->custom_note;
        r->count = n + 1;
        if (r->fallback >= at) ++r->fallback;
        found = at;
    }
    r->index = row->saved = row->opened = found;
    return 0;
}

// A performance overlay row saved: both of its keys from the rows as saved, in one rewrite
// (perf_overlay on or off, perf_overlay_items the names), so an older fps or full becomes on with
// the same items.
static int overlay_save(void *context, const char *key, const char *value, int index, char *error,
                        size_t error_size)
{
    (void)value;
    BbLauncher *m = context;
    if (!strcmp(key, "perf_overlay")) m->overlay_on = index != 0;
    for (int i = 0; i < OVERLAY_ITEM_COUNT; ++i)
        if (!strcmp(key, OVERLAY_ITEMS[i].key))
            m->overlay_items = index ? m->overlay_items | OVERLAY_ITEMS[i].item : m->overlay_items & ~OVERLAY_ITEMS[i].item;
    char items[160];
    bb_config_overlay_text(m->overlay_items, items, sizeof(items));
    const char *const keys[2] = {"perf_overlay", "perf_overlay_items"};
    const char *const values[2] = {m->overlay_on ? "on" : "off", items};
    return bb_launcher_config_write(m->path, keys, values, 2, error, error_size);
}

// The performance overlay's category: `d` (emphasised: Off dims the rest),
// then a row for each thing it can show.
static int overlay_rows(BbLauncher *m, const Setting *d)
{
    int on = 0;
    m->overlay_items = bb_config_overlay(m->path, &on);
    m->overlay_on = on;
    for (int i = -1; i < OVERLAY_ITEM_COUNT; ++i) {
        Row *row = row_new(m, 0, i < 0 ? d->section : NULL);
        if (!row) return -1;
        BbLauncherRow *r = &row->r;
        r->key = i < 0 ? d->key : OVERLAY_ITEMS[i].key;
        r->label = i < 0 ? d->label : OVERLAY_ITEMS[i].label;
        r->section = i < 0 ? d->section : NULL;
        r->help = i < 0 ? d->help : OVERLAY_ITEMS[i].help;
        r->count = 2;
        r->values[0] = "off", r->values[1] = "on";
        r->shown[0] = "Off", r->shown[1] = "On";
        if (i < 0) r->notes[0] = d->notes[0], r->notes[1] = d->notes[1];
        r->fallback = i < 0 ? d->fallback : (BB_OVERLAY_DEFAULT & OVERLAY_ITEMS[i].item) != 0;
        r->index = row->saved = row->opened = i < 0 ? on : (m->overlay_items & OVERLAY_ITEMS[i].item) != 0;
        r->emphasis = i < 0;
        r->save = overlay_save;
        r->context = m;
    }
    return 0;
}

static int font_init(stbtt_fontinfo *info, const void *data, size_t size)
{
    const unsigned char *bytes = data;
    if (!bytes || size < 12) return 0;
    const int offset = stbtt_GetFontOffsetForIndex(bytes, 0);
    return offset >= 0 && stbtt_InitFont(info, bytes, offset);
}

BbLauncher *bb_launcher_create(const char *config_path, const void *font, size_t font_size,
                               const char *label)
{
    BbLauncher *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->glyph = malloc(GLYPH_SCRATCH);
    m->has_font[FONT_TITLE] = font_init(&m->fonts[FONT_TITLE], FONT_CINZEL, sizeof(FONT_CINZEL));
    m->has_font[FONT_TEXT] = font_init(&m->fonts[FONT_TEXT], FONT_IM_FELL, sizeof(FONT_IM_FELL));
    m->has_font[FONT_FALLBACK] = font_init(&m->fonts[FONT_FALLBACK], font, font_size);
    if (!m->glyph || !m->has_font[FONT_TITLE] || !m->has_font[FONT_TEXT]) {
        bb_launcher_destroy(m);
        return NULL;
    }
    snprintf(m->path, sizeof(m->path), "%s", config_path ? config_path : "");
    snprintf(m->label, sizeof(m->label), "%s", label ? label : "");
    m->pages[0] = "Settings";
    m->page_count = 1;
    m->screen = SCREEN_TITLE;
    m->focus = -1;
    for (int i = 0; i < SETTING_COUNT; ++i) {
        if (!strcmp(SETTINGS[i].key, "perf_overlay") ? overlay_rows(m, &SETTINGS[i]) : config_row(m, &SETTINGS[i])) {
            bb_launcher_destroy(m);
            return NULL;
        }
    }
    m->dirty = 1;
    return m;
}

void bb_launcher_destroy(BbLauncher *m)
{
    if (!m) return;
    for (int i = 0; i < m->row_count; ++i) free(m->rows[i]);
    free(m->rows);
    free(m->order);
    free(m->background);
    free(m->title_screen);
    free(m->glyph);
    free(m);
}

int bb_launcher_add_page(BbLauncher *m, const char *title)
{
    if (!title || m->page_count == MAX_PAGES) return -1;
    m->pages[m->page_count] = title;
    m->dirty = 1;
    return m->page_count++;
}

void bb_launcher_page_off(BbLauncher *m, int page)
{
    if (page >= 0 && page < m->page_count) m->page_off[page] = 1;
    m->dirty = 1;
}

int bb_launcher_value(const BbLauncher *m, const char *key)
{
    for (int i = 0; i < m->row_count; ++i)
        if (!strcmp(m->rows[i]->r.key, key)) return m->rows[i]->r.index;
    return -1;
}

int bb_launcher_add_row(BbLauncher *m, int page, const BbLauncherRow *r)
{
    if (!r || page < 0 || page >= m->page_count || !r->key || !r->label || r->count < 1 ||
        r->count > BB_LAUNCHER_MAX_VALUES || r->index < 0 || r->index >= r->count ||
        r->fallback < 0 || r->fallback >= r->count)
        return -1;
    for (int i = 0; i < r->count; ++i)
        if (!r->values[i]) return -1;
    Row *row = row_new(m, page, r->section);
    if (!row) return -1;
    row->r = *r;
    for (int i = 0; i < r->count; ++i)
        if (!row->r.shown[i]) row->r.shown[i] = row->r.values[i];
    row->saved = row->opened = r->index;
    m->dirty = 1;
    return 0;
}

void bb_launcher_redraw(BbLauncher *m)
{
    m->dirty = 1;
}

int bb_launcher_dirty(const BbLauncher *m)
{
    return m->dirty;
}

// The rows of `page`'s `category` into m->order, in order; their count.
static int category_rows(const BbLauncher *m, int page, int category)
{
    int n = 0;
    for (int i = 0; i < m->row_count; ++i)
        if (m->rows[i]->page == page && m->rows[i]->category == category) m->order[n++] = i;
    return n;
}

// Scrolls the open category so the focused row shows, with one more row past it when there is one.
// A category of tall rows (its first row says) shows TALL_ROWS_SHOWN of them; in game
// INGAME_ROWS_SHOWN, so the narrow panel has room under the list for a whole description and note.
enum { ROWS_SHOWN = 8, INGAME_ROWS_SHOWN = 6, TALL_ROWS_SHOWN = 5 };
static int rows_shown(const BbLauncher *m, int n)
{
    return n > 0 && m->rows[m->order[0]]->r.tall ? TALL_ROWS_SHOWN : m->ingame ? INGAME_ROWS_SHOWN : ROWS_SHOWN;
}

static void keep_in_view(BbLauncher *m)
{
    const int n = category_rows(m, m->page, m->category);
    const int per = rows_shown(m, n);
    int at = 0;
    for (int i = 0; i < n; ++i)
        if (m->order[i] == m->focus) at = i;
    if (n <= per) {
        m->scroll = 0;
        return;
    }
    if (at - 1 < m->scroll) m->scroll = at - 1;
    if (at + 2 > m->scroll + per) m->scroll = at + 2 - per;
    if (m->scroll > n - per) m->scroll = n - per;
    if (m->scroll < 0) m->scroll = 0;
}

static void open_category(BbLauncher *m, int category)
{
    m->screen = SCREEN_ROWS;
    m->category = m->last_category[m->page] = category;
    const int n = category_rows(m, m->page, category);
    const int last = m->last_focus[m->page][category];
    m->focus = n ? m->order[0] : -1;
    for (int i = 0; i < n; ++i)
        if (m->order[i] == last) m->focus = last;
    m->scroll = 0;
    keep_in_view(m);
}

static void open_page(BbLauncher *m, int page)
{
    m->page = page;
    if (m->category_count[page] > 1) {
        m->screen = SCREEN_CATEGORIES;
        m->category = m->last_category[page];
    } else {
        open_category(m, 0);
    }
}

// The title screen's item for page 0: after Start in the launcher; in game the pages come first.
static int first_page_item(const BbLauncher *m) { return m->ingame ? 0 : 1; }

static void to_title(BbLauncher *m)
{
    m->screen = SCREEN_TITLE;
    m->item = m->page + first_page_item(m);
}

// The values the running game started with, recorded at its first in-game menu.
typedef struct {
    char *key, *value;
} StartedValue;
static StartedValue *started_values;
static int started_count = -1;

void bb_launcher_game_started(void)
{
    for (int i = 0; i < started_count; ++i) {
        free(started_values[i].key);
        free(started_values[i].value);
    }
    free(started_values);
    started_values = NULL;
    started_count = -1;
}

static void note_started(BbLauncher *m)
{
    if (started_count < 0 && (started_values = calloc(m->row_count ? m->row_count : 1, sizeof(*started_values)))) {
        started_count = 0;
        for (int i = 0; i < m->row_count; ++i) {
            const BbLauncherRow *r = &m->rows[i]->r;
            if (r->read_only || r->activate || !r->key || r->index < 0 || r->index >= r->count || !r->values[r->index])
                continue;
            StartedValue *v = &started_values[started_count];
            if (!(v->key = strdup(r->key)) || !(v->value = strdup(r->values[r->index]))) {
                free(v->key);
                v->key = NULL;
                continue;
            }
            ++started_count;
        }
    }
    for (int i = 0; i < m->row_count; ++i) {
        Row *row = m->rows[i];
        row->started = row->opened;
        for (int k = 0; k < started_count; ++k) {
            if (strcmp(started_values[k].key, row->r.key ? row->r.key : "")) continue;
            row->started = -1;
            for (int j = 0; j < row->r.count; ++j)
                if (row->r.values[j] && !strcmp(row->r.values[j], started_values[k].value)) row->started = j;
            break;
        }
    }
}

void bb_launcher_set_ingame(BbLauncher *m, int ingame)
{
    m->ingame = ingame != 0;
    if (m->ingame) note_started(m);
    m->screen = SCREEN_TITLE;
    m->item = 0;
    m->dirty = 1;
}

void bb_launcher_set_live_fps(BbLauncher *m, int live)
{
    m->fps_live = live != 0;
}

// In game, whether a change to the row takes effect at once or at the next start: the overlays,
// trophy popups and cutscene hold at once; the frame rate at once between its unlocked values when
// the game started unlocked (bb_launcher_set_live_fps), since 30 is the game's own pacing; rows
// marked BbLauncherRow.live (the cheats: boot/bb_user_mods.c, bb_user_cheats_sync) at once.
static int row_live(const BbLauncher *m, const Row *row)
{
    const char *key = row->r.key;
    if (row->r.live) return 1;
    // perf_overlay and its items (perf_overlay_*).
    if (!strncmp(key, "perf_overlay", 12) || !strcmp(key, "shader_overlay") || !strcmp(key, "trophy_popups") ||
        !strcmp(key, "cutscene_30fps") || !strcmp(key, "vrs_mode") || !strcmp(key, "honest_flush_us") ||
        !strcmp(key, "fsr1_mode"))
        return 1;
    if (!strcmp(key, "fps")) return m->fps_live && strcmp(row->r.values[row->r.index], "30") != 0;
    return 0;
}

// A held row's line (BbLauncherRow.held), or NULL.
static const char *row_held(const BbLauncher *m, const BbLauncherRow *r)
{
    return r->held ? r->held(r->context, m) : NULL;
}

static void hold_rows(BbLauncher *m)
{
    for (int i = 0; i < m->row_count; ++i) {
        BbLauncherRow *r = &m->rows[i]->r;
        if (r->index && row_held(m, r)) r->index = 0, m->dirty = 1;
    }
}

static int item_off(const BbLauncher *m, int item)
{
    const int page = item - first_page_item(m);
    return page >= 0 && page < m->page_count && m->page_off[page];
}

static int title_act(BbLauncher *m, BbLauncherAction action)
{
    // Start and the pages (Quit is the B button only); in game the pages and Exit to launcher
    // (B resumes, so no Resume item).
    const int items = m->page_count + 1;
    switch (action) {
    case BB_LAUNCHER_UP:
        do m->item = (m->item + items - 1) % items; while (item_off(m, m->item));
        break;
    case BB_LAUNCHER_DOWN:
        do m->item = (m->item + 1) % items; while (item_off(m, m->item));
        break;
    case BB_LAUNCHER_ACCEPT:
        if (item_off(m, m->item)) return BB_LAUNCHER_RESULT_NONE;
        if (!m->ingame && m->item == 0) return BB_LAUNCHER_RESULT_GAME;
        if (m->ingame && m->item == items - 1) m->screen = SCREEN_CONFIRM;
        else open_page(m, m->item - first_page_item(m));
        break;
    case BB_LAUNCHER_BACK: // B on the title screen quits (the only way; its hint says so)
        return m->ingame ? BB_LAUNCHER_RESULT_GAME : BB_LAUNCHER_RESULT_QUIT; // in game, resumes
    default:
        return BB_LAUNCHER_RESULT_NONE;
    }
    m->dirty = 1;
    return BB_LAUNCHER_RESULT_NONE;
}

static void categories_act(BbLauncher *m, BbLauncherAction action)
{
    const int n = m->category_count[m->page];
    switch (action) {
    case BB_LAUNCHER_UP:
        m->category = (m->category + n - 1) % n;
        break;
    case BB_LAUNCHER_DOWN:
        m->category = (m->category + 1) % n;
        break;
    case BB_LAUNCHER_ACCEPT:
        open_category(m, m->category);
        break;
    case BB_LAUNCHER_BACK:
        m->last_category[m->page] = m->category;
        to_title(m);
        break;
    default:
        return;
    }
    m->dirty = 1;
}

static int rows_act(BbLauncher *m, BbLauncherAction action)
{
    BbLauncherRow *r = m->focus >= 0 ? &m->rows[m->focus]->r : NULL;
    const int fixed = !r || r->read_only || r->activate || row_held(m, r); // an action row's value never steps
    const int categories = m->category_count[m->page];
    switch (action) {
    case BB_LAUNCHER_UP:
    case BB_LAUNCHER_DOWN: {
        const int n = category_rows(m, m->page, m->category);
        if (n < 2) return BB_LAUNCHER_RESULT_NONE;
        int at = 0;
        for (int i = 0; i < n; ++i)
            if (m->order[i] == m->focus) at = i;
        m->focus = m->order[(at + (action == BB_LAUNCHER_UP ? n - 1 : 1)) % n];
        m->last_focus[m->page][m->category] = m->focus;
        keep_in_view(m);
        break;
    }
    case BB_LAUNCHER_PAGE_PREVIOUS:
    case BB_LAUNCHER_PAGE_NEXT:
        if (categories < 2) return BB_LAUNCHER_RESULT_NONE;
        open_category(m, (m->category + (action == BB_LAUNCHER_PAGE_NEXT ? 1 : categories - 1)) %
                             categories);
        break;
    case BB_LAUNCHER_LEFT:
        // Left and right stop at the ends (no wrap from highest to lowest).
        if (fixed || r->index <= 0) return BB_LAUNCHER_RESULT_NONE;
        --r->index;
        break;
    case BB_LAUNCHER_ACCEPT:
        if (r && r->activate && !r->read_only) { // an action row
            m->dirty = 1;
            return r->activate(r->context, m);
        }
        if (fixed) return BB_LAUNCHER_RESULT_NONE;
        r->index = (r->index + 1) % r->count; // a row's next value, as right
        break;
    case BB_LAUNCHER_RIGHT:
        if (fixed || r->index >= r->count - 1) return BB_LAUNCHER_RESULT_NONE;
        ++r->index;
        break;
    case BB_LAUNCHER_DEFAULT:
        if (fixed || r->index == r->fallback) return BB_LAUNCHER_RESULT_NONE;
        r->index = r->fallback;
        break;
    case BB_LAUNCHER_BACK:
        if (categories > 1) m->screen = SCREEN_CATEGORIES;
        else to_title(m);
        break;
    case BB_LAUNCHER_START:
        return BB_LAUNCHER_RESULT_NONE;
    }
    m->dirty = 1;
    return BB_LAUNCHER_RESULT_NONE;
}

// Notices (bb_launcher_notice) ------------------------------------------------------------------

void bb_launcher_notice(BbLauncher *m, const BbLauncherNotice *notice)
{
    if (notice) {
        if (m->screen != SCREEN_NOTICE) m->notice_under = m->screen;
        m->notice = *notice;
        m->screen = SCREEN_NOTICE;
    } else if (m->screen == SCREEN_NOTICE) {
        m->screen = m->notice_under;
    }
    m->dirty = 1;
}

static int notice_act(BbLauncher *m, BbLauncherAction action)
{
    const BbLauncherNotice n = m->notice; // its callbacks may show another
    if (action == BB_LAUNCHER_ACCEPT && n.accept && n.on_accept) return n.on_accept(n.context, m);
    if (action != BB_LAUNCHER_BACK) return BB_LAUNCHER_RESULT_NONE;
    if (n.on_back) return n.on_back(n.context, m);
    bb_launcher_notice(m, NULL);
    return BB_LAUNCHER_RESULT_NONE;
}

// In game: the restart offered on resuming. Restart closes the game, which starts again
// without the launcher (bb_ingame_switch.c); Later resumes.
static int restart_now(void *context, BbLauncher *m)
{
    (void)context;
    bb_launcher_notice(m, NULL);
    return BB_LAUNCHER_RESULT_RESTART;
}

static int restart_later(void *context, BbLauncher *m)
{
    (void)context;
    bb_launcher_notice(m, NULL);
    return BB_LAUNCHER_RESULT_GAME;
}

// 1 when a row changed since the menu opened that waits for the next start: the offer shows.
// (Launcher at start is left out: it changes nothing in the running game.)
static int offer_restart(BbLauncher *m)
{
    const char *names[2] = {NULL, NULL};
    int count = 0;
    for (int i = 0; i < m->row_count; ++i) {
        const Row *row = m->rows[i];
        if (row->r.read_only || row->r.activate || row->r.index == row->opened || row->r.index == row->started ||
            row_live(m, row) ||
            !strcmp(row->r.key, "launcher") || row_held(m, &row->r))
            continue;
        if (count < 2) names[count] = row->r.label;
        ++count;
    }
    if (!count) return 0;
    if (count == 1)
        snprintf(m->restart_text, sizeof(m->restart_text), "%s changes when the game starts again.", names[0]);
    else if (count == 2)
        snprintf(m->restart_text, sizeof(m->restart_text), "%s and %s change when the game starts again.", names[0],
                 names[1]);
    else
        snprintf(m->restart_text, sizeof(m->restart_text), "%s, %s and %d more change when the game starts again.",
                 names[0], names[1], count - 2);
    const BbLauncherNotice notice = {
        .heading = "Restart the game?",
        .text = m->restart_text,
        .detail = "Restart now: the game closes and starts again, without the launcher. What it has "
                  "saved is kept. Later: it carries on as it is.",
        .accept = "Restart",
        .back = "Later",
        .on_accept = restart_now,
        .on_back = restart_later,
    };
    m->restart_asked = 1;
    bb_launcher_notice(m, &notice);
    return 1;
}

int bb_launcher_act(BbLauncher *m, BbLauncherAction action)
{
    int result = BB_LAUNCHER_RESULT_NONE;
    if (action == BB_LAUNCHER_START) {
        result = BB_LAUNCHER_RESULT_GAME;
    } else if (m->screen == SCREEN_NOTICE) {
        result = notice_act(m, action);
    } else if (m->screen == SCREEN_TITLE) {
        result = title_act(m, action);
    } else if (m->screen == SCREEN_CONFIRM) { // Exit to launcher?
        if (action == BB_LAUNCHER_ACCEPT) return BB_LAUNCHER_RESULT_CLOSE;
        if (action == BB_LAUNCHER_BACK) m->screen = SCREEN_TITLE, m->dirty = 1;
        return BB_LAUNCHER_RESULT_NONE;
    } else if (m->screen == SCREEN_CATEGORIES) {
        categories_act(m, action);
    } else {
        result = rows_act(m, action);
    }
    hold_rows(m);
    // In game, resuming (B on the first screen, or +) after a change that waits for the next
    // start (render resolution, the frame rate between 30 and unlocked, ...) first offers a restart.
    if (result == BB_LAUNCHER_RESULT_GAME && m->ingame && !m->restart_asked && offer_restart(m))
        return BB_LAUNCHER_RESULT_NONE;
    return result;
}

// Whether any row has a value not yet saved.
int bb_launcher_unsaved(const BbLauncher *m)
{
    for (int i = 0; i < m->row_count; ++i)
        if (!m->rows[i]->r.read_only && m->rows[i]->r.index != m->rows[i]->saved) return 1;
    return 0;
}

int bb_launcher_save(BbLauncher *m, char *summary, size_t size)
{
    hold_rows(m);
    const char **keys = malloc((size_t)(m->row_count ? m->row_count : 1) * sizeof(*keys));
    const char **values = malloc((size_t)(m->row_count ? m->row_count : 1) * sizeof(*values));
    if (!keys || !values) {
        free(keys);
        free(values);
        snprintf(summary, size, "not saved: out of memory");
        return -1;
    }
    // config.ini's rows, in one rewrite.
    size_t count = 0;
    for (int i = 0; i < m->row_count; ++i) {
        const Row *row = m->rows[i];
        if (row->r.save || row->r.read_only || row->r.index == row->saved) continue;
        keys[count] = row->r.key;
        values[count] = row->r.values[row->r.index];
        ++count;
    }
    char error[256] = "";
    const int config_failed =
        count && bb_launcher_config_write(m->path, keys, values, count, error, sizeof(error));
    size_t used = 0;
    int saved = 0, failed = 0;
#define SUMMARY(...) \
    do { \
        if (used < size) used += (size_t)snprintf(summary + used, size - used, __VA_ARGS__); \
    } while (0)
    for (size_t i = 0; i < count; ++i) {
        if (config_failed) continue;
        SUMMARY("%s%s = %s", saved++ ? ", " : "saved ", keys[i], values[i]);
    }
    if (config_failed) {
        SUMMARY("%snot saved to config.ini (%s):", used ? "; " : "", error);
        for (size_t i = 0; i < count; ++i) SUMMARY(" %s = %s", keys[i], values[i]);
        failed = 1;
    } else {
        for (int i = 0; i < m->row_count; ++i)
            if (!m->rows[i]->r.save) m->rows[i]->saved = m->rows[i]->r.index;
    }
    // The other rows, each through its own callback.
    for (int i = 0; i < m->row_count; ++i) {
        Row *row = m->rows[i];
        const BbLauncherRow *r = &row->r;
        if (!r->save || r->read_only || r->index == row->saved) continue;
        const char *value = r->values[r->index];
        error[0] = 0;
        if (r->save(r->context, r->key, value, r->index, error, sizeof(error))) {
            SUMMARY("%snot saved: %s = %s (%s)", used ? "; " : "", r->key, value,
                    error[0] ? error : "failed");
            failed = 1;
        } else {
            SUMMARY("%s%s = %s", saved++ ? ", " : used ? "; saved " : "saved ", r->key, value);
            row->saved = r->index;
        }
    }
#undef SUMMARY
    if (!used) snprintf(summary, size, "no settings changed");
    free(keys);
    free(values);
    return failed ? -1 : 0;
}

// ---------------------------------------------------------------------------------------------
// Drawing. Everything is laid out for a 720-line screen and scaled to the one given (s).

typedef struct {
    uint32_t *p;
    int w, h, stride;
} Canvas;

typedef struct {
    int r, g, b;
} Rgb;

// The palette: a flat near-black, bone for what is focused, a grey-tan for everything else, and
// one dark oxblood for the focus mark.
static const Rgb INK = {10, 10, 11};
static const Rgb BONE = {216, 208, 192};
static const Rgb TAN = {122, 116, 106};
static const Rgb OXBLOOD = {122, 30, 34};

// The type: three sizes (the title, the menus and rows, everything small).
enum { TITLE_PX = 64, MENU_PX = 28, SMALL_PX = 18 };

static inline uint32_t pack(int r, int g, int b)
{
    return (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | 0xff000000u;
}

// `colour` over the pixel at `a`/255.
static inline void blend(const Canvas *c, int x, int y, Rgb colour, int a)
{
    if (a <= 0 || x < 0 || y < 0 || x >= c->w || y >= c->h) return;
    if (a > 255) a = 255;
    uint32_t *d = &c->p[(size_t)y * (size_t)c->stride + (size_t)x];
    const uint32_t v = *d;
    const int r = (int)(v & 255), g = (int)(v >> 8 & 255), b = (int)(v >> 16 & 255);
    *d = pack((r * (255 - a) + colour.r * a + 127) / 255, (g * (255 - a) + colour.g * a + 127) / 255,
              (b * (255 - a) + colour.b * a + 127) / 255);
}

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

// A line `width` wide with round ends.
static void segment(const Canvas *c, float x0, float y0, float x1, float y1, float width, Rgb colour,
                    int a)
{
    const float pad = width + 1;
    const float dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
    for (int y = (int)floorf(fminf(y0, y1) - pad); y <= (int)ceilf(fmaxf(y0, y1) + pad); ++y)
        for (int x = (int)floorf(fminf(x0, x1) - pad); x <= (int)ceilf(fmaxf(x0, x1) + pad); ++x) {
            const float px = (float)x + 0.5f - x0, py = (float)y + 0.5f - y0;
            const float t = len2 > 0 ? clampf((px * dx + py * dy) / len2, 0, 1) : 0;
            const float ex = px - t * dx, ey = py - t * dy;
            const float d = sqrtf(ex * ex + ey * ey);
            blend(c, x, y, colour, (int)((float)a * clampf(width * 0.5f + 0.5f - d, 0, 1)));
        }
}

// The focus mark: a short thin line ending a little left of `x`, `y` its middle.
static void focus_mark(const Canvas *c, float x, float y, float s)
{
    segment(c, x - 34 * s, y, x - 16 * s, y, 2.0f * s, OXBLOOD, 255);
}

// A thin chevron pointing up (dir -1) or down (+1), its point at (x, y): more rows that way.
static void chevron(const Canvas *c, float x, float y, int dir, float s, Rgb colour, int a)
{
    const float back = y - (float)dir * 4.0f * s, half = 6.0f * s;
    segment(c, x - half, back, x, y, 1.3f * s, colour, a);
    segment(c, x + half, back, x, y, 1.3f * s, colour, a);
}

// A button icon (bb_launcher_icons.inc), its left edge at x and its middle at cy, `s` times its
// size. Its width.
static float icon(const Canvas *c, int id, float x, float cy, float s)
{
    const int n = LAUNCHER_ICONS[id].size;
    const unsigned char *src = LAUNCHER_ICONS[id].rgba;
    const int side = (int)lrintf((float)n * s);
    const int x0 = (int)lrintf(x), y0 = (int)lrintf(cy - (float)side * 0.5f);
    for (int y = 0; y < side; ++y)
        for (int xx = 0; xx < side; ++xx) {
            float p[4];
            if (side == n) {
                const unsigned char *q = src + ((size_t)y * (size_t)n + (size_t)xx) * 4;
                for (int k = 0; k < 4; ++k) p[k] = q[k];
            } else {
                // Another size: bilinear, the icons being premultiplied.
                const float u = clampf(((float)xx + 0.5f) * (float)n / (float)side - 0.5f, 0, (float)n - 1);
                const float v = clampf(((float)y + 0.5f) * (float)n / (float)side - 0.5f, 0, (float)n - 1);
                const int u0 = (int)u, v0 = (int)v;
                const int u1 = u0 + 1 < n ? u0 + 1 : u0, v1 = v0 + 1 < n ? v0 + 1 : v0;
                const float fu = u - (float)u0, fv = v - (float)v0;
                for (int k = 0; k < 4; ++k) {
                    const float a = src[((size_t)v0 * (size_t)n + (size_t)u0) * 4 + (size_t)k];
                    const float b = src[((size_t)v0 * (size_t)n + (size_t)u1) * 4 + (size_t)k];
                    const float d = src[((size_t)v1 * (size_t)n + (size_t)u0) * 4 + (size_t)k];
                    const float e = src[((size_t)v1 * (size_t)n + (size_t)u1) * 4 + (size_t)k];
                    p[k] = (a * (1 - fu) + b * fu) * (1 - fv) + (d * (1 - fu) + e * fu) * fv;
                }
            }
            const int px = x0 + xx, py = y0 + y;
            if (p[3] <= 0 || px < 0 || py < 0 || px >= c->w || py >= c->h) continue;
            uint32_t *dst = &c->p[(size_t)py * (size_t)c->stride + (size_t)px];
            const float keep = 1 - p[3] / 255.0f;
            const uint32_t v = *dst;
            *dst = pack((int)clampf(p[0] + (float)(v & 255) * keep + 0.5f, 0, 255),
                        (int)clampf(p[1] + (float)(v >> 8 & 255) * keep + 0.5f, 0, 255),
                        (int)clampf(p[2] + (float)(v >> 16 & 255) * keep + 0.5f, 0, 255));
        }
    return (float)side;
}

// Text --------------------------------------------------------------------------------------

static int utf8_next(const char **text)
{
    const unsigned char *s = (const unsigned char *)*text;
    int code = s[0], extra = 0;
    if (code >= 0xf0) code &= 0x07, extra = 3;
    else if (code >= 0xe0) code &= 0x0f, extra = 2;
    else if (code >= 0xc0) code &= 0x1f, extra = 1;
    ++s;
    while (extra-- && (*s & 0xc0) == 0x80) code = code << 6 | (*s++ & 0x3f);
    *text = (const char *)s;
    return code;
}

// Light text on a dark ground looks thinner than its coverage says: a little more.
static int lift(int coverage)
{
    static unsigned char table[256];
    static int ready;
    if (!ready) {
        for (int i = 0; i < 256; ++i)
            table[i] = (unsigned char)lrintf(255.0f * powf((float)i / 255.0f, 0.8f));
        ready = 1;
    }
    return table[coverage];
}

typedef struct {
    int font;       // FONT_TITLE or FONT_TEXT
    float px;       // the em size in pixels
    float tracking; // extra pixels after each letter
    float bold;     // pixels each letter is thickened by to the right (0: as the font draws it)
} Style;

// A character's glyph: from the style's font, else the other built-in one, else the caller's.
// Digits always come from Cinzel: IM FELL's own are old-style, whose 0 reads as an o ("3o fps",
// "CC BY 3.o") and which sink below the line next to values such as "45" or "1600x900".
typedef struct {
    const stbtt_fontinfo *font;
    int glyph;
} Glyph;

static Glyph find_glyph(const BbLauncher *m, Style st, int code)
{
    const int font = code >= '0' && code <= '9' ? FONT_TITLE : st.font;
    const int order[3] = {font, font == FONT_TITLE ? FONT_TEXT : FONT_TITLE, FONT_FALLBACK};
    for (int i = 0; i < 3; ++i) {
        if (!m->has_font[order[i]]) continue;
        const int glyph = stbtt_FindGlyphIndex(&m->fonts[order[i]], code);
        if (glyph) return (Glyph){&m->fonts[order[i]], glyph};
    }
    return (Glyph){&m->fonts[font], 0};
}

// Straight quotes as the typographic ones the fonts have (IM FELL's own " leans both marks the
// same way): an opening one at the start or after a space or an opening bracket, else a closing
// one; ' becomes an apostrophe (Can't) the same way.
static int typographic(int code, int previous)
{
    if (code != '"' && code != '\'') return code;
    const int opening = !previous || previous == ' ' || previous == '(' || previous == '[' ||
                        previous == 0x201C || previous == 0x2018 || previous == '\n';
    if (code == '"') return opening ? 0x201C : 0x201D;
    return opening ? 0x2018 : 0x2019;
}

static float text_width(const BbLauncher *m, Style st, const char *text)
{
    float x = 0;
    Glyph previous = {NULL, 0};
    int any = 0, last = 0;
    for (const char *p = text; *p;) {
        last = typographic(utf8_next(&p), last);
        const Glyph g = find_glyph(m, st, last);
        const float scale = stbtt_ScaleForMappingEmToPixels(g.font, st.px);
        if (previous.font == g.font) x += scale * (float)stbtt_GetGlyphKernAdvance(g.font, previous.glyph, g.glyph);
        int advance = 0, bearing = 0;
        stbtt_GetGlyphHMetrics(g.font, g.glyph, &advance, &bearing);
        x += (float)advance * scale + st.tracking + st.bold;
        previous = g;
        any = 1;
    }
    return any ? x - st.tracking : 0;
}

// The height of a letter of the style's font above the baseline ('x' for the x-height, 'H' for
// capitals), in pixels.
static float letter_height(const BbLauncher *m, Style st, int letter)
{
    const stbtt_fontinfo *font = &m->fonts[st.font];
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!stbtt_GetCodepointBox(font, letter, &x0, &y0, &x1, &y1)) return st.px * 0.5f;
    return (float)y1 * stbtt_ScaleForMappingEmToPixels(font, st.px);
}

// The pixel rows a text's letters are drawn on, from the baseline, as text_draw_into places
// them: `top` the first row (above the baseline: negative), else one past the last. Each letter
// counts: in the built-in Cinzel 'o' ends on the baseline row while 's', 'e', 'c' and 'h' go one
// lower, so one letter can be a row out.
static int text_rows(BbLauncher *m, Style st, const char *text, int top)
{
    int edge = 0, last = 0;
    for (const char *p = text; *p;) {
        last = typographic(utf8_next(&p), last);
        const Glyph g = find_glyph(m, st, last);
        const float scale = stbtt_ScaleForMappingEmToPixels(g.font, st.px);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetGlyphBitmapBoxSubpixel(g.font, g.glyph, scale, scale, 0, 0, &x0, &y0, &x1, &y1);
        if (x1 <= x0 || y1 <= y0) continue;
        if (top ? y0 < edge : y1 > edge) edge = top ? y0 : y1;
    }
    return edge;
}

// A glyph bitmap's coverage at (row, col), thickened `bold` pixels to the right: the most of
// the pixels up to `bold` to its left (the last one only in part). Faux bold, as the built-in Cinzel
// is the variable font's regular weight to stb_truetype.
static int bold_coverage(const unsigned char *glyph, int w, int row, int col, float bold)
{
    const unsigned char *line = glyph + (size_t)row * (size_t)w;
    const int whole = (int)bold;
    const float part = bold - (float)whole;
    int k = 0;
    for (int j = 0; j <= whole; ++j) {
        const int at = col - j;
        if (at >= 0 && at < w && line[at] > k) k = line[at];
    }
    const int at = col - whole - 1;
    if (part > 0 && at >= 0 && at < w) {
        const int v = (int)((float)line[at] * part + 0.5f);
        if (v > k) k = v;
    }
    return k;
}

// The text with its left end at x on the baseline; the x after it. `mask`, when not NULL, takes
// the coverage instead of the canvas (one byte a pixel, the canvas's size).
static float text_draw_into(BbLauncher *m, const Canvas *c, unsigned char *mask, Style st, float x,
                            int baseline, const char *text, Rgb colour, int a)
{
    Glyph previous = {NULL, 0};
    int last = 0;
    for (const char *p = text; *p;) {
        last = typographic(utf8_next(&p), last);
        const Glyph g = find_glyph(m, st, last);
        const float scale = stbtt_ScaleForMappingEmToPixels(g.font, st.px);
        if (previous.font == g.font) x += scale * (float)stbtt_GetGlyphKernAdvance(g.font, previous.glyph, g.glyph);
        const float shift = x - floorf(x);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetGlyphBitmapBoxSubpixel(g.font, g.glyph, scale, scale, shift, 0, &x0, &y0, &x1, &y1);
        const int w = x1 - x0, h = y1 - y0;
        if (w > 0 && h > 0 && w * h <= GLYPH_SCRATCH) {
            stbtt_MakeGlyphBitmapSubpixel(g.font, m->glyph, w, h, w, scale, scale, shift, 0, g.glyph);
            const int left = (int)floorf(x) + x0, top = baseline + y0;
            const int extra = (int)ceilf(st.bold);
            for (int row = 0; row < h; ++row)
                for (int col = 0; col < w + extra; ++col) {
                    const int k = bold_coverage(m->glyph, w, row, col, st.bold);
                    if (!k) continue;
                    const int px = left + col, py = top + row;
                    if (mask) {
                        if (px >= 0 && py >= 0 && px < c->w && py < c->h) {
                            unsigned char *d = &mask[(size_t)py * (size_t)c->w + (size_t)px];
                            if (k > *d) *d = (unsigned char)k;
                        }
                    } else {
                        blend(c, px, py, colour, lift(k) * a / 255);
                    }
                }
        }
        int advance = 0, bearing = 0;
        stbtt_GetGlyphHMetrics(g.font, g.glyph, &advance, &bearing);
        x += (float)advance * scale + st.tracking + st.bold;
        previous = g;
    }
    return x - st.tracking;
}

static float text_draw(BbLauncher *m, const Canvas *c, Style st, float x, int baseline,
                       const char *text, Rgb colour, int a)
{
    return text_draw_into(m, c, NULL, st, x, baseline, text, colour, a);
}

enum { ALIGN_LEFT, ALIGN_CENTRE, ALIGN_RIGHT };

// Aligned at x; the text's left end.
static float text_at(BbLauncher *m, const Canvas *c, Style st, float x, int baseline, int align,
                     const char *text, Rgb colour, int a)
{
    const float w = text_width(m, st, text);
    const float left = align == ALIGN_CENTRE ? x - w * 0.5f : align == ALIGN_RIGHT ? x - w : x;
    text_draw(m, c, st, left, baseline, text, colour, a);
    return left;
}

// `text` cut to `max` pixels wide, with "..." when it had to be cut.
static void text_fit(const BbLauncher *m, Style st, const char *text, float max, char *out, size_t size)
{
    snprintf(out, size, "%s", text);
    if (text_width(m, st, out) <= max) return;
    size_t n = strlen(out);
    while (n > 0) {
        --n;
        while (n > 0 && ((unsigned char)out[n] & 0xc0) == 0x80) --n; // whole UTF-8 characters
        while (n > 0 && out[n - 1] == ' ') --n;
        if (n + 4 > size) continue;
        memcpy(out + n, "...", 4);
        if (text_width(m, st, out) <= max) return;
    }
}

// Lines of at most `max` pixels, broken between words, each placed by `align` at x; at most
// `lines` of them, the last one cut short when the text goes on. The baseline after the last.

static int text_wrapped_aligned(BbLauncher *m, const Canvas *c, Style st, float x, int baseline,
                                int leading, float max, int lines, const char *text, Rgb colour, int a,
                                int align)
{
    char line[256];
    const char *p = text;
    while (*p && lines-- > 0) {
        size_t take = 0, fits = 0;
        for (;;) {
            size_t next = take;
            while (p[next] == ' ') ++next;
            while (p[next] && p[next] != ' ') ++next;
            if (next == take || next >= sizeof(line)) break;
            memcpy(line, p, next);
            line[next] = 0;
            if (fits && text_width(m, st, line) > max) break;
            fits = take = next;
            if (!p[next]) break;
        }
        if (!fits) break;
        memcpy(line, p, fits);
        line[fits] = 0;
        if (!lines && p[fits]) {
            text_fit(m, st, p, max, line, sizeof(line)); // the last one cut
        }
        if (c) text_at(m, c, st, x, baseline, align, line, colour, a); // no canvas: measures
        baseline += leading;
        p += fits;
        while (*p == ' ') ++p;
    }
    return baseline;
}

static int text_wrapped(BbLauncher *m, const Canvas *c, Style st, float x, int baseline, int leading,
                        float max, int lines, const char *text, Rgb colour, int a)
{
    return text_wrapped_aligned(m, c, st, x, baseline, leading, max, lines, text, colour, a, ALIGN_CENTRE);
}

// A category's name: its section up to any " (" (the rest, such as "(user/patches)", says where
// its rows come from, which the rows' own help tells), or the page's title.
static void category_name(const BbLauncher *m, int page, int category, char *name, size_t size)
{
    const char *section = m->categories[page][category];
    if (!section) section = m->pages[page];
    const char *open = strstr(section, " (");
    snprintf(name, size, "%.*s", (int)(open ? (size_t)(open - section) : strlen(section)), section);
}

// The background ---------------------------------------------------------------------------

static uint32_t hash2(int x, int y, uint32_t seed)
{
    uint32_t h = (uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

static float value_noise(float x, float y, uint32_t seed)
{
    const int ix = (int)floorf(x), iy = (int)floorf(y);
    float fx = x - (float)ix, fy = y - (float)iy;
    fx = fx * fx * (3 - 2 * fx);
    fy = fy * fy * (3 - 2 * fy);
    const float a = (float)(hash2(ix, iy, seed) & 0xffff) / 65535.0f;
    const float b = (float)(hash2(ix + 1, iy, seed) & 0xffff) / 65535.0f;
    const float c = (float)(hash2(ix, iy + 1, seed) & 0xffff) / 65535.0f;
    const float d = (float)(hash2(ix + 1, iy + 1, seed) & 0xffff) / 65535.0f;
    return a + (b - a) * fx + (c - a) * fy + (a - b - c + d) * fx * fy;
}

static float fbm(float x, float y, uint32_t seed)
{
    float sum = 0, amp = 0.5f, total = 0;
    for (int o = 0; o < 4; ++o) {
        sum += value_noise(x, y, seed + (uint32_t)o) * amp;
        total += amp;
        x = x * 2.03f + 17.1f;
        y = y * 2.03f + 5.3f;
        amp *= 0.5f;
    }
    return sum / total;
}

static float smooth(float e0, float e1, float v)
{
    const float t = clampf((v - e0) / (e1 - e0), 0, 1);
    return t * t * (3 - 2 * t);
}

// The layout, in lines of a 720-line screen.
enum {
    TITLE_Y = 266,                 // the title's baseline (37% of the way down)
    MENU_Y = 360, MENU_STEP = 48,  // the title screen's first item, and from one to the next
    HEADING_Y = 118,               // a page's or category's heading
    LIST_TOP = 168, ROW_STEP = 44, // a category's first row's top, and from one to the next
    TALL_STEP = 74, PICTURE = 56,  // a tall row's step, and its picture's size
    COLUMN_HALF = 370,             // half the rows' column
    DESC_Y = 572,                  // the lowest the description starts
    DESC_LAST = 636,               // the lowest baseline of the description and its note
    HINTS_Y = 664,                 // the middle of the hints row's icons
};

// The ground: flat near-black and a very soft dark mist low on the screen.
static void paint_background(const Canvas *c)
{
    const int w = c->w, h = c->h;
    const float s = (float)h / 720.0f;
    // The mist: noise on a quarter-size grid, smoothed up to the screen.
    const int nw = w / 4 + 2, nh = h / 4 + 2;
    float *mist = malloc((size_t)nw * (size_t)nh * sizeof(*mist));
    if (mist)
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x)
                mist[(size_t)y * (size_t)nw + (size_t)x] =
                    fbm((float)x / (90.0f * s), (float)y / (16.0f * s), 7u);
    for (int y = 0; y < h; ++y) {
        const float low = smooth(0.62f, 1.0f, (float)y / (float)h);
        for (int x = 0; x < w; ++x) {
            float k = 0;
            if (mist && low > 0) {
                const float gx = (float)x / 4.0f, gy = (float)y / 4.0f;
                const int ix = (int)gx, iy = (int)gy;
                const float tx = gx - (float)ix, ty = gy - (float)iy;
                const float *row0 = mist + (size_t)iy * (size_t)nw, *row1 = row0 + nw;
                const float n = (row0[ix] * (1 - tx) + row0[ix + 1] * tx) * (1 - ty) +
                                (row1[ix] * (1 - tx) + row1[ix + 1] * tx) * ty;
                // A little dither too, so the few levels it spans do not band.
                const float dither = (float)(hash2(x, y, 3u) & 0xff) / 255.0f - 0.5f;
                k = smooth(0.35f, 0.75f, n) * low * 2.4f + dither * 0.8f * low;
            }
            c->p[(size_t)y * (size_t)c->stride + (size_t)x] =
                pack((int)lrintf((float)INK.r + k), (int)lrintf((float)INK.g + k),
                     (int)lrintf((float)INK.b + k * 1.15f));
        }
    }
    free(mist);
}

// The title screen's own ground: "bloodborne-ounce", the build's version small beside it.
static void paint_title(BbLauncher *m, const Canvas *c)
{
    const float s = (float)c->h / 720.0f;
    // In IM FELL English, lowercase: Cinzel has capitals only (its lowercase
    // are small capitals), so it would set "BLOODBORNE-OUNCE".
    const Style title = {FONT_TEXT, TITLE_PX * s, 0, 0};
    const char *name = "bloodborne-ounce";
    const float left = ((float)c->w - text_width(m, title, name)) * 0.5f;
    const int baseline = (int)lrintf(TITLE_Y * s);
    const float end = text_draw(m, c, title, left, baseline, name, BONE, 255);
    if (m->label[0]) {
        const Style round = {FONT_TEXT, SMALL_PX * s, 0, 0};
        text_draw(m, c, round, end + 14 * s, baseline, m->label, TAN, 170);
    }
}

// The menu ----------------------------------------------------------------------------------

static Style menu_style(float s)
{
    return (Style){FONT_TEXT, MENU_PX * s, 0, 0};
}

static Style small_style(float s)
{
    return (Style){FONT_TEXT, SMALL_PX * s, 0, 0};
}

// One item of a centred menu (the title screen's, a page's categories).
static void menu_item(BbLauncher *m, const Canvas *c, int baseline, const char *text, int focused, int off)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    const Style st = menu_style(s);
    const float left = text_at(m, c, st, cx, baseline, ALIGN_CENTRE, text, focused ? BONE : TAN, off ? 90 : 255);
    if (focused) focus_mark(c, left, (float)baseline - letter_height(m, st, 'x') * 0.5f, s);
}

// A page's or category's heading.
static void heading(BbLauncher *m, const Canvas *c, const char *text)
{
    const float s = (float)c->h / 720.0f;
    // In the text face and its own case, like the in-game menu's "bloodborne-ounce", not Cinzel's
    // all capitals.
    const Style st = {FONT_TEXT, 38 * s, 0, 0};
    text_at(m, c, st, (float)c->w * 0.5f, (int)lrintf((float)(HEADING_Y + 4) * s), ALIGN_CENTRE, text, BONE, 255);
}

// Half the rows' column: the launcher's, or narrower to fit a narrower canvas (in game).
static float column_half(const Canvas *c, float s)
{
    return fminf(COLUMN_HALF * s, (float)c->w * 0.5f - 52 * s); // room for the focus mark
}

// A small outlined button centred on cx.
static void small_button(BbLauncher *m, const Canvas *c, int baseline, const char *text, int focused)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    const Style st = small_style(s);
    const float half = text_width(m, st, text) * 0.5f + 14 * s;
    const float top = (float)baseline - letter_height(m, st, 'L') - 8 * s, bottom = (float)baseline + 8 * s;
    const Rgb colour = focused ? BONE : TAN;
    const int a = focused ? 220 : 120;
    segment(c, cx - half, top, cx + half, top, 1.2f * s, colour, a);
    segment(c, cx - half, bottom, cx + half, bottom, 1.2f * s, colour, a);
    segment(c, cx - half, top, cx - half, bottom, 1.2f * s, colour, a);
    segment(c, cx + half, top, cx + half, bottom, 1.2f * s, colour, a);
    text_at(m, c, st, cx, baseline, ALIGN_CENTRE, text, colour, 255);
    if (focused) focus_mark(c, cx - half, (top + bottom) * 0.5f, s);
}

// The in-game menu's first screen: the heading and the pages; Exit to launcher is the last item,
// a small button just above the hints.
static void draw_ingame_title(BbLauncher *m, const Canvas *c)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    // The title screen's name, smaller, in its own face and case.
    const Style name_style = {FONT_TEXT, 44 * s, 0, 0};
    text_at(m, c, name_style, cx, (int)lrintf((float)(HEADING_Y + 4) * s), ALIGN_CENTRE, "bloodborne-ounce", BONE, 255);
    if (m->label[0])
        text_at(m, c, small_style(s), cx, (int)lrintf((float)(HEADING_Y + 40) * s), ALIGN_CENTRE, m->label, TAN, 200);
    for (int i = 0; i < m->page_count; ++i)
        menu_item(m, c, (int)lrintf((float)(LIST_TOP + 60 + i * MENU_STEP) * s), m->pages[i], i == m->item, m->page_off[i]);
    small_button(m, c, (int)lrintf((float)(HINTS_Y - 52) * s), "Exit to launcher", m->item == m->page_count);
}

static void draw_confirm(BbLauncher *m, const Canvas *c)
{
    const float s = (float)c->h / 720.0f;
    heading(m, c, "Are you sure?");
    text_wrapped(m, c, small_style(s), (float)c->w * 0.5f, (int)lrintf((float)(HEADING_Y + 48) * s),
                 (int)lrintf(25 * s), 2 * column_half(c, s), 4,
                 "The game closes and anything since your last save is lost. To be safe, quit to the "
                 "title screen from the game's own menu first, then come back here.",
                 TAN, 220);
}

static void draw_title_menu(BbLauncher *m, const Canvas *c)
{
    if (m->ingame) {
        draw_ingame_title(m, c);
        return;
    }
    const float s = (float)c->h / 720.0f;
    const int items = m->page_count + 1; // Start and the pages; Quit is the B hint
    char name[96];
    for (int i = 0; i < items; ++i) {
        if (i == 0) snprintf(name, sizeof(name), "Start");
        else snprintf(name, sizeof(name), "%s", m->pages[i - 1]);
        menu_item(m, c, (int)lrintf((float)(MENU_Y + i * MENU_STEP) * s), name, i == m->item, item_off(m, i));
    }
    // No warning on quitting: every change is saved as it is made (bb_launcher_switch.c).
}

static void draw_categories(BbLauncher *m, const Canvas *c)
{
    const float s = (float)c->h / 720.0f;
    heading(m, c, m->pages[m->page]);
    const int n = m->category_count[m->page];
    char name[96];
    for (int i = 0; i < n; ++i) {
        category_name(m, m->page, i, name, sizeof(name));
        menu_item(m, c, (int)lrintf((float)(LIST_TOP + 30 + i * MENU_STEP) * s), name, i == m->category, 0);
    }
}

// An emphasised row (BbLauncherRow.emphasis): the rows' own face and case, made bold, with a thin
// line under it.
static Style emphasis_style(float s)
{
    return (Style){FONT_TEXT, MENU_PX * s, 0, 0.7f * s};
}

// An RGBA picture (red in the low byte, straight alpha), `src` x `src`, drawn `size` x
// `size` at (left, top), box-filtered, at `a`/255; `faded` greys and darkens it (a trophy not yet
// unlocked).
static void draw_picture(const Canvas *c, const uint32_t *image, int src, int left, int top, int size,
                         int a, int faded)
{
    for (int dy = 0; dy < size; ++dy) {
        const int sy0 = dy * src / size, sy1 = (dy + 1) * src / size > sy0 ? (dy + 1) * src / size : sy0 + 1;
        for (int dx = 0; dx < size; ++dx) {
            const int sx0 = dx * src / size, sx1 = (dx + 1) * src / size > sx0 ? (dx + 1) * src / size : sx0 + 1;
            uint64_t r = 0, g = 0, b = 0, al = 0, n = 0;
            for (int sy = sy0; sy < sy1 && sy < src; ++sy)
                for (int sx = sx0; sx < sx1 && sx < src; ++sx) {
                    const uint32_t v = image[(size_t)sy * (size_t)src + (size_t)sx];
                    const uint32_t pa = v >> 24;
                    r += (v & 255) * pa, g += (v >> 8 & 255) * pa, b += (v >> 16 & 255) * pa;
                    al += pa, ++n;
                }
            if (!al || !n) continue;
            Rgb colour = {(int)(r / al), (int)(g / al), (int)(b / al)};
            if (faded) {
                const int grey = (colour.r * 77 + colour.g * 150 + colour.b * 29) >> 8;
                colour.r = (colour.r + 3 * grey) / 4 * 3 / 5;
                colour.g = (colour.g + 3 * grey) / 4 * 3 / 5;
                colour.b = (colour.b + 3 * grey) / 4 * 3 / 5;
            }
            blend(c, left + dx, top + dy, colour, (int)(al / n) * a / 255);
        }
    }
}

// Where a picture is not shown (a hidden trophy not yet unlocked, or no icon): a dark slot
// with a thin frame and a "?".
static void empty_slot(BbLauncher *m, const Canvas *c, int left, int top, int size, float s, int a)
{
    static const Rgb SLOT = {24, 23, 22};
    for (int y = top; y < top + size; ++y)
        for (int x = left; x < left + size; ++x) blend(c, x, y, SLOT, a);
    const float l = (float)left + 0.5f, t = (float)top + 0.5f, r = (float)(left + size) - 0.5f,
                b = (float)(top + size) - 0.5f;
    const int frame = a * 70 / 255;
    segment(c, l, t, r, t, 1.0f * s, TAN, frame);
    segment(c, r, t, r, b, 1.0f * s, TAN, frame);
    segment(c, r, b, l, b, 1.0f * s, TAN, frame);
    segment(c, l, b, l, t, 1.0f * s, TAN, frame);
    const Style st = {FONT_TEXT, 30 * s, 0, 0};
    text_at(m, c, st, (float)left + (float)size * 0.5f,
            top + (int)lrintf((float)size * 0.5f + letter_height(m, st, '?') * 0.5f), ALIGN_CENTRE, "?", TAN,
            a * 200 / 255);
}

// A tall row: its picture at the left; its label, and a cup at the right when it has one;
// its detail under the label in two lines at most. A faded row (a trophy not yet unlocked) is
// dimmer and its picture greyed.
static void draw_tall_row(BbLauncher *m, const Canvas *c, const Row *row, int top, int focused)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    const float x0 = cx - column_half(c, s), x1 = cx + column_half(c, s);
    const BbLauncherRow *r = &row->r;
    const int size = (int)lrintf(PICTURE * s), left = (int)lrintf(x0);
    if (r->image && r->image_size > 0)
        draw_picture(c, r->image, r->image_size, left, top, size, r->faded ? 150 : 255, r->faded);
    else
        empty_slot(m, c, left, top, size, s, r->faded ? 170 : 255);
    const float tx = x0 + (float)size + 16 * s, middle = (float)top + (float)size * 0.5f;
    const Style name = {FONT_TEXT, 24 * s, 0, 0}, small = {FONT_TEXT, 16 * s, 0, 0};
    float right = x1;
    if (r->cup_image && r->cup_image_size > 0) { // the grade's cup, its middle on the picture's
        // shadPS4's grade icons, from the RomFS.
        const int w = (int)lrintf(30 * s);
        draw_picture(c, r->cup_image, r->cup_image_size, (int)lrintf(x1) - w,
                     (int)lrintf(middle - (float)w * 0.5f), w, 255, 0);
        right = x1 - (float)w - 12 * s;
    }
    // The label and its detail as one block, its middle on the picture's: from the label's capitals
    // to the detail's last baseline.
    const int gap = (int)lrintf(20 * s), leading = (int)lrintf(18 * s);
    const int has_detail = r->detail && r->detail[0];
    const int lines = has_detail ? (text_wrapped_aligned(m, NULL, small, tx, 0, leading, right - tx, 2, r->detail,
                                                         TAN, 0, ALIGN_LEFT) / leading) : 0;
    const float caps = letter_height(m, name, 'H');
    const float below = lines ? (float)(gap + (lines - 1) * leading) : 0; // to the last line's baseline
    const int baseline = (int)lrintf(middle + (caps - below) * 0.5f);
    char label[160];
    text_fit(m, name, r->label, right - tx, label, sizeof(label));
    const int a = r->faded ? (focused ? 215 : 170) : (focused ? 255 : 225);
    text_draw(m, c, name, tx, baseline, label, focused || !r->faded ? BONE : TAN, a);
    if (lines)
        text_wrapped_aligned(m, c, small, tx, baseline + gap, leading, right - tx, 2, r->detail, TAN,
                             r->faded ? 160 : 235, ALIGN_LEFT);
    if (focused) focus_mark(c, x0, middle, s);
}

// A row's label and value as draw_row sets them (both cut to fit the column).
static Style row_texts(BbLauncher *m, const Canvas *c, const BbLauncherRow *r, char label[160], char value[96])
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    const float x0 = cx - column_half(c, s), x1 = cx + column_half(c, s);
    const Style st = r->emphasis ? emphasis_style(s) : menu_style(s);
    text_fit(m, st, r->shown[r->index], fminf(280 * s, column_half(c, s)), value, 96);
    text_fit(m, st, r->label, x1 - x0 - text_width(m, st, value) - 48 * s, label, 160);
    return st;
}

// `next`: the baseline of the row under this one; `under`: that row, NULL when none is shown.
// `dim`: a row its category's emphasised row has switched off (drawn fainter).
static void draw_row(BbLauncher *m, const Canvas *c, const Row *row, int baseline, int next, const Row *under,
                     int focused, int dim)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    const float x0 = cx - column_half(c, s), x1 = cx + column_half(c, s);
    const BbLauncherRow *r = &row->r;
    const int held = row_held(m, r) != NULL;
    const int a = dim || held ? (focused ? 190 : 105) : 255;
    char value[96], label[160];
    const Style st = row_texts(m, c, r, label, value);
    const float vw = text_width(m, st, value);
    text_draw(m, c, st, x0, baseline, label, focused ? BONE : TAN, a);
    text_draw(m, c, st, x1 - vw, baseline, value, focused && !r->read_only && !held ? BONE : TAN, a);
    if (r->emphasis) {
        // As many empty pixel rows above the line as under it, from under this row's letters to the
        // tallest letters of the row under it (`next`, its baseline). The line is 1 or 2 whole rows,
        // whichever leaves an even gap, the same ink either way (its alpha shared out), so it stays
        // sharp: no half-covered rows.
        const int below_text = baseline + (text_rows(m, st, label, 0) > text_rows(m, st, value, 0)
                                               ? text_rows(m, st, label, 0) : text_rows(m, st, value, 0));
        // The row under's own letters when there is one, else an 'l' (ascenders stand above capitals).
        int above_next = next + text_rows(m, menu_style(s), "l", 1);
        if (under) {
            char under_label[160], under_value[96];
            const Style ust = row_texts(m, c, &under->r, under_label, under_value);
            const int tl = text_rows(m, ust, under_label, 1), tv = text_rows(m, ust, under_value, 1);
            above_next = next + (tl < tv ? tl : tv);
        }
        int thick = (int)lrintf(s) > 1 ? (int)lrintf(s) : 1;
        if ((above_next - below_text - thick) & 1) thick += thick > 1 ? -1 : 1;
        const int first = below_text + (above_next - below_text - thick) / 2;
        segment(c, x0, (float)first + (float)thick * 0.5f, x1, (float)first + (float)thick * 0.5f,
                (float)thick, TAN, (int)lrintf(90.0f * s / (float)thick));
    }
    if (focused) focus_mark(c, x0, (float)baseline - letter_height(m, st, 'x') * 0.5f, s);
}

static void draw_rows(BbLauncher *m, const Canvas *c)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    char name[96];
    category_name(m, m->page, m->category, name, sizeof(name));
    heading(m, c, name);
    const int n = category_rows(m, m->page, m->category);
    const int per = rows_shown(m, n), tall = per == TALL_ROWS_SHOWN;
    const int step = tall ? TALL_STEP : ROW_STEP;
    const int shown = n - m->scroll < per ? n - m->scroll : per;
    // An emphasised row at its first value (Use cheats: No) dims only the rows after it: the
    // Overlay category's Shader overlay, before Performance overlay, works with it off.
    int off_after = n;
    for (int j = 0; j < n && off_after == n; ++j) {
        const BbLauncherRow *r = &m->rows[m->order[j]]->r;
        if (r->emphasis && !r->read_only && r->index == 0) off_after = j;
    }
    for (int j = 0; j < shown; ++j) {
        const int i = m->order[m->scroll + j];
        if (tall) {
            draw_tall_row(m, c, m->rows[i], (int)lrintf((float)(LIST_TOP + 8 + j * TALL_STEP) * s), i == m->focus);
            continue;
        }
        draw_row(m, c, m->rows[i], (int)lrintf((float)(LIST_TOP + 30 + j * ROW_STEP) * s),
                 (int)lrintf((float)(LIST_TOP + 30 + (j + 1) * ROW_STEP) * s),
                 j + 1 < shown ? m->rows[m->order[m->scroll + j + 1]] : NULL, i == m->focus,
                 m->scroll + j > off_after);
    }
    // More rows above or below.
    if (m->scroll > 0) chevron(c, cx, (float)(LIST_TOP - 6) * s, -1, s, TAN, 255);
    if (m->scroll + shown < n)
        chevron(c, cx, (float)(LIST_TOP + shown * step + (tall ? 2 : 10)) * s, 1, s, TAN, 255);
    if (!n) return;
    // The focused row's description, and a line about its value.
    const Style small = small_style(s);
    const int leading = (int)lrintf(25 * s);
    int y = (int)lrintf(fminf((float)(LIST_TOP + shown * step + 44), DESC_Y) * s);
    const BbLauncherRow *r = &m->rows[m->focus]->r;
    const float wide = 2 * column_half(c, s);
    // The description and the value's note take the lines they need, down to just above the hints
    // row. In game, a row that changes only at the next start keeps a line to say so. Only when the room runs out is the
    // longer of the two shortened, and its last line cut.
    const char *held = row_held(m, r);
    const char *note = held ? held : r->notes[r->index];
    // Only once the value differs from the one the game started with.
    const int takes_effect = m->ingame && !r->read_only && !r->activate && !held &&
                             r->index != m->rows[m->focus]->started && !row_live(m, m->rows[m->focus]);
    const char *effect = !strcmp(r->key, "launcher") ? "Takes effect the next time the game starts."
                                                     : "Takes effect when the game starts again: resuming offers a restart.";
    const int effect_lines = takes_effect ? text_wrapped(m, NULL, small, 0, 0, 1, wide, 3, effect, TAN, 255) : 0;
    const int last = (int)lrintf((float)DESC_LAST * s);
    int room = y > last ? 1 : (last - y) / leading + 1;
    room = room > effect_lines + 1 ? room - effect_lines : 1;
    int help_lines = r->help ? text_wrapped(m, NULL, small, 0, 0, 1, wide, 16, r->help, TAN, 255) : 0;
    int note_lines = note ? text_wrapped(m, NULL, small, 0, 0, 1, wide, 16, note, TAN, 255) : 0;
    while (help_lines + note_lines > room && help_lines + note_lines > 2) {
        if (help_lines >= note_lines && help_lines > 1) --help_lines;
        else if (note_lines > 1) --note_lines;
        else break;
    }
    if (help_lines) y = text_wrapped(m, c, small, cx, y, leading, wide, help_lines, r->help, TAN, 255);
    if (note_lines) y = text_wrapped(m, c, small, cx, y, leading, wide, note_lines, note, TAN, 255);
    if (takes_effect) text_wrapped(m, c, small, cx, y, leading, wide, effect_lines, effect, BONE, 170);
}

// A notice (bb_launcher_notice): its heading, the code large, its text, and the detail small.
static void draw_notice(BbLauncher *m, const Canvas *c)
{
    const BbLauncherNotice *n = &m->notice;
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f, wide = 2 * column_half(c, s);
    heading(m, c, n->heading ? n->heading : "");
    int y = (int)lrintf((float)(LIST_TOP + 40) * s);
    if (n->code && n->code[0]) {
        // In Cinzel (capitals and its own digits), spaced out: easy to copy from across the room.
        const Style big = {FONT_TITLE, 76 * s, 9 * s, 0.6f * s};
        text_at(m, c, big, cx, (int)lrintf(306 * s), ALIGN_CENTRE, n->code, BONE, 255);
        y = (int)lrintf(380 * s);
    }
    if (n->text && n->text[0])
        y = text_wrapped(m, c, menu_style(s), cx, y, (int)lrintf(36 * s), wide, 4, n->text, BONE, 255) +
            (int)lrintf(6 * s);
    if (n->detail && n->detail[0])
        text_wrapped(m, c, small_style(s), cx, y, (int)lrintf(25 * s), wide, 6, n->detail, TAN, 255);
}

// The buttons that do something on this screen, centred at the bottom: an icon and a word.
static void draw_hints(BbLauncher *m, const Canvas *c)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    typedef struct {
        int icon;
        const char *text;
    } Hint;
    Hint hints[4];
    int n = 0;
    if (m->screen == SCREEN_CONFIRM) {
        hints[n++] = (Hint){ICON_A, "Confirm"};
        hints[n++] = (Hint){ICON_B, "Back"};
    } else if (m->screen == SCREEN_NOTICE) { // its own words
        if (m->notice.accept) hints[n++] = (Hint){ICON_A, m->notice.accept};
        hints[n++] = (Hint){ICON_B, m->notice.back ? m->notice.back : "Back"};
    } else if (m->screen == SCREEN_ROWS) {
        // A and - only for a row they change (not the trophy key's); A selects an action row.
        const BbLauncherRow *r = m->focus >= 0 ? &m->rows[m->focus]->r : NULL;
        const int fixed = !r || r->read_only || r->activate || row_held(m, r);
        if (r && r->activate && !r->read_only) hints[n++] = (Hint){ICON_A, "Select"};
        if (!fixed) hints[n++] = (Hint){ICON_A, "Change"};
        hints[n++] = (Hint){ICON_B, "Back"};
        if (!fixed) hints[n++] = (Hint){ICON_MINUS, "Default"};
    } else {
        hints[n++] = (Hint){ICON_A, "Select"};
        hints[n++] = (Hint){ICON_B, m->screen == SCREEN_CATEGORIES ? "Back" : m->ingame ? "Resume" : "Quit"};
    }
    // + starts the game from anywhere; the title screen has Start itself. In game, B and + resume;
    // the first screen's hint says so.
    if (m->screen != SCREEN_TITLE && !m->ingame) hints[n++] = (Hint){ICON_PLUS, "Start"};
    const Style st = small_style(s);
    const float gap = 5 * s, between = 30 * s;
    float width = 0;
    for (int i = 0; i < n; ++i)
        width += roundf((float)LAUNCHER_ICONS[hints[i].icon].size * s) + gap +
                 text_width(m, st, hints[i].text) + (i ? between : 0);
    const float middle = HINTS_Y * s;
    // The words' capitals centred on the icons, as the icons' own capital letters are.
    const int baseline = (int)lrintf(middle + letter_height(m, st, 'H') * 0.5f);
    float x = roundf(cx - width * 0.5f);
    for (int i = 0; i < n; ++i) {
        if (i) x = roundf(x + between);
        x += icon(c, hints[i].icon, x, middle, s);
        x = text_draw(m, c, st, x + gap, baseline, hints[i].text, TAN, 255);
    }
    // Credit footer (Project Spider signature)
    const Style credit = {FONT_TEXT, 14.0f * s, 0, 0};
    text_at(m, c, credit, cx, (int)lrintf(708.0f * s), ALIGN_CENTRE,
            "Port made by CATLANTERN with Grok Bot", TAN, 150);
}

// The two grounds (plain, and with the title), made once per screen size.
static void prepare_grounds(BbLauncher *m, int width, int height)
{
    if (!m->background || m->bg_width != width || m->bg_height != height) {
        free(m->background);
        free(m->title_screen);
        const size_t bytes = (size_t)width * (size_t)height * sizeof(uint32_t);
        m->background = malloc(bytes);
        m->title_screen = malloc(bytes);
        m->bg_width = width, m->bg_height = height;
        if (m->background) {
            const Canvas bg = {m->background, width, height, width};
            paint_background(&bg);
        }
        if (m->background && m->title_screen) {
            memcpy(m->title_screen, m->background, bytes);
            const Canvas title = {m->title_screen, width, height, width};
            paint_title(m, &title);
        }
    }
}

// `ground` (or flat ink) into the canvas.
static void copy_ground(const Canvas *c, const uint32_t *ground)
{
    for (int y = 0; y < c->h; ++y) {
        uint32_t *row = c->p + (size_t)y * (size_t)c->stride;
        if (ground) memcpy(row, ground + (size_t)y * (size_t)c->w, (size_t)c->w * 4);
        else
            for (int x = 0; x < c->w; ++x) row[x] = pack(INK.r, INK.g, INK.b);
    }
}

void bb_launcher_draw(BbLauncher *m, uint32_t *pixels, int width, int height, int stride)
{
    hold_rows(m);
    prepare_grounds(m, width, height);
    const Canvas c = {pixels, width, height, stride};
    copy_ground(&c, m->screen == SCREEN_TITLE && !m->ingame ? m->title_screen : m->background);
    // In game, a thin line down the panel's left edge, between it and the game.
    if (m->ingame) segment(&c, 0.5f, 0, 0.5f, (float)height, 1.5f * (float)height / 720.0f, TAN, 80);
    if (m->screen == SCREEN_CONFIRM) draw_confirm(m, &c);
    else if (m->screen == SCREEN_NOTICE) draw_notice(m, &c);
    else if (m->screen == SCREEN_TITLE) draw_title_menu(m, &c);
    else if (m->screen == SCREEN_CATEGORIES) draw_categories(m, &c);
    else draw_rows(m, &c);
    draw_hints(m, &c);
    m->dirty = 0;
}

// The loading screen ------------------------------------------------------------------------

// "1,234 of 5,120".
static void progress_text(char *out, size_t size, int done, int total)
{
    char a[16], b[16];
    const int values[2] = {done, total};
    char *outs[2] = {a, b};
    for (int k = 0; k < 2; ++k) {
        const int v = values[k] < 0 ? 0 : values[k];
        if (v >= 1000000)
            snprintf(outs[k], 16, "%d,%03d,%03d", v / 1000000, v / 1000 % 1000, v % 1000);
        else if (v >= 1000)
            snprintf(outs[k], 16, "%d,%03d", v / 1000, v % 1000);
        else
            snprintf(outs[k], 16, "%d", v);
    }
    snprintf(out, size, "%s of %s", a, b);
}

// A thin bar `width` wide centred on `cx`, filled to `part` (0 to 1).
static void progress_bar(const Canvas *c, float cx, float y, float width, float part, float s)
{
    const float left = cx - width * 0.5f, right = cx + width * 0.5f;
    part = clampf(part, 0, 1);
    segment(c, left, y, right, y, 2.0f * s, TAN, 70);
    if (part > 0) segment(c, left, y, left + (right - left) * part, y, 2.0f * s, BONE, 230);
}

// The title screen's ground; the step under the title, a bar with its count beneath it while
// there is a count, and the steps before it under that, newest first, fading.
static void loading_title(BbLauncher *m, const Canvas *c, const BbLauncherLoading *l)
{
    const float s = (float)c->h / 720.0f, cx = (float)c->w * 0.5f;
    copy_ground(c, m->title_screen);
    const Style big = menu_style(s), small = small_style(s);
    int y = MENU_Y;
    text_at(m, c, big, cx, (int)lrintf((float)y * s), ALIGN_CENTRE, l->step ? l->step : "", BONE, 255);
    if (l->total > 0) {
        char count[48];
        progress_text(count, sizeof(count), l->done, l->total);
        progress_bar(c, cx, (float)(y + 30) * s, 320 * s, (float)l->done / (float)l->total, s);
        text_at(m, c, small, cx, (int)lrintf((float)(y + 60) * s), ALIGN_CENTRE, count, TAN, 255);
        y += 60;
    }
    static const int fade[] = {170, 120, 80, 50};
    y += 64;
    for (int i = 0; i < 4 && i < l->recent_count; ++i, y += 28)
        text_at(m, c, small, cx, (int)lrintf((float)y * s), ALIGN_CENTRE, l->recent[l->recent_count - 1 - i],
                TAN, fade[i]);
}

void bb_launcher_draw_loading(BbLauncher *m, const BbLauncherLoading *l, uint32_t *pixels,
                              int width, int height, int stride)
{
    prepare_grounds(m, width, height);
    const Canvas c = {pixels, width, height, stride};
    loading_title(m, &c, l);
}
