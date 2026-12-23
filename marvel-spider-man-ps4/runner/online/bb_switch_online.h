// SPDX-License-Identifier: GPL-2.0-or-later
// Online play through The Hunter's Dream (bb_switch_online.c).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../launcher/bb_launcher_online.h" // BbOnlineLink

// Once, before the patches are chosen: config.ini online, online_name and online_token, and
// CHEATS_WANTED, the cheats switched on (any: offline). Online: sets BB_ONLINE=1 (the patch build
// then keeps the title's PLAY ONLINE / PLAY OFFLINE choice) and the account for the module.
void bb_switch_online_decide(const char *settings_path, size_t cheats_wanted,
                             void (*report)(const char *format, ...));

// Once, after the renderer starts (dev/env.txt is read then) and before the game's imports are
// linked, when bb_switch_online_decide chose online: starts the sockets and the online module.
void bb_switch_online_configure(const char *game_dir, const char *round_label,
                                void (*report)(const char *format, ...));

// 1 while this run is online (the in-game menu keeps cheats off then).
int bb_switch_online_active(void);

// The online version of a network, HTTP/SSL or NP import (NID "name#lib#module", SYMBOL its
// name), or 0: offline, not one of those, or one the module lacks (the offline one stays).
uintptr_t bb_switch_online_resolve(const char *nid, const char *symbol);

// After linking, before the patches: the module reads the game's own bytes (1.09 checks).
void bb_switch_online_image_mapped(uint8_t *image, uint64_t size);

// Right before the game starts: the account signs in and the session starts.
void bb_switch_online_start(void);

// The launcher's Online page's network calls (Link account, Unlink account): the online
// module's thd_link.cpp, with csrng and the sockets up only while each runs. `round_label` names
// this build in the User-Agent.
const BbOnlineLink *bb_switch_online_link(const char *round_label);
