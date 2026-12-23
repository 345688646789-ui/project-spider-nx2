// SPDX-License-Identifier: GPL-2.0-or-later
// The in-game menu's Trophies page: every trophy in one list, in the game's order, each with its
// icon, its name and what it asks for; an unlocked one is bright with its grade's icon at its
// right, one not yet unlocked dimmer. The line under the list says when the focused one was
// unlocked. The console's side is bb_ingame_switch.c.
#pragma once

#include "bb_launcher.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int id;               // the game's trophy id (0 based)
    int grade;            // 1 platinum, 2 gold, 3 silver, 4 bronze; 0 not known (no trophy key)
    int hidden, unlocked;
    const char *name;     // "" without the trophy key
    const char *detail;   // what it asks for; "" without the trophy key
    const char *when;     // when it was unlocked ("3 December 2026, 21:14"), or ""
    const uint32_t *icon; // its icon, icon_size x icon_size RGBA (outliving the menu), or NULL
    int icon_size;
    // The icon for its grade (shadPS4's, from romfs:/trophy-icons), square RGBA, or NULL:
    // shown at the row's right once it is unlocked.
    const uint32_t *grade_icon;
    int grade_icon_size;
} BbTrophyEntry;

// Adds the Trophies page. `named`: the names, grades and descriptions are known (the player's own
// trophy key). A hidden trophy not yet unlocked shows neither its icon nor what it asks for.
void bb_trophy_rows_add(BbLauncher *menu, const BbTrophyEntry *trophies, size_t count, int named);
