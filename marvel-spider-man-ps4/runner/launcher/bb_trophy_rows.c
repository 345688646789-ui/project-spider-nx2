// SPDX-License-Identifier: GPL-2.0-or-later
// The in-game menu's Trophies page (bb_trophy_rows.h).
#include "bb_trophy_rows.h"

#include <stdio.h>
#include <string.h>

enum { MAX_ROWS = 128 };

// The rows point into these for as long as the menu lives (one menu at a time).
static char keys[MAX_ROWS][16], labels[MAX_ROWS][48], notes[MAX_ROWS][96], heading[64];

void bb_trophy_rows_add(BbLauncher *menu, const BbTrophyEntry *trophies, size_t count, int named)
{
    const int page = bb_launcher_add_page(menu, "Trophies");
    if (page < 0) return;
    if (!count) {
        const BbLauncherRow none = {
            .key = "trophy_none",
            .label = "No trophies yet",
            .help = "The game has not opened its trophies yet.",
            .count = 1,
            .values = {"none"},
            .shown = {"-"},
            .read_only = 1,
        };
        bb_launcher_add_row(menu, page, &none);
        return;
    }
    if (count > MAX_ROWS) count = MAX_ROWS;
    size_t unlocked = 0;
    for (size_t i = 0; i < count; ++i) unlocked += trophies[i].unlocked != 0;
    // One category, so the page opens straight on the list; its name is the heading.
    snprintf(heading, sizeof(heading), "%zu of %zu unlocked", unlocked, count);
    for (size_t i = 0; i < count; ++i) {
        const BbTrophyEntry *t = &trophies[i];
        const int secret = named && t->hidden && !t->unlocked;
        snprintf(keys[i], sizeof(keys[i]), "trophy_%d", t->id);
        const char *label = labels[i];
        if (secret) snprintf(labels[i], sizeof(labels[i]), "Hidden trophy");
        else if (named && t->name && t->name[0]) label = t->name;
        else snprintf(labels[i], sizeof(labels[i]), "Trophy %d", t->id + 1);
        const char *detail = secret ? "A hidden trophy: what it asks for shows once it is unlocked."
                             : !named ? "Its name and description need your PS4's trophy key."
                             : t->detail;
        // The line under the list: when it was unlocked, and nothing more.
        if (!t->unlocked) snprintf(notes[i], sizeof(notes[i]), "Not yet unlocked.");
        else if (t->when && t->when[0]) snprintf(notes[i], sizeof(notes[i]), "Unlocked on %s.", t->when);
        else snprintf(notes[i], sizeof(notes[i]), "Unlocked.");
        const BbLauncherRow row = {
            .key = keys[i],
            .label = label,
            .section = i == 0 ? heading : NULL,
            .count = 1,
            .values = {"-"},
            .shown = {"-"},
            .notes = {notes[i]},
            .read_only = 1,
            .tall = 1,
            .image = secret ? NULL : t->icon,
            .image_size = secret ? 0 : t->icon_size,
            .detail = detail,
            .cup = !t->unlocked ? 0 : t->grade >= 1 && t->grade <= 4 ? t->grade : 5,
            .faded = !t->unlocked,
            .cup_image = t->unlocked ? t->grade_icon : NULL,
            .cup_image_size = t->unlocked && t->grade_icon ? t->grade_icon_size : 0,
        };
        bb_launcher_add_row(menu, page, &row);
    }
}
