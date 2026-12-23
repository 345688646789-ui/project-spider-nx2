// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1 HLE additions for PS4 Marvel's Spider-Man (CUSA11995) on Switch 2.
// Port made by CATLANTERN with Grok Bot
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void (*SmHleLogFn)(const char *format, ...);

void sm_switch_hle_init(SmHleLogFn log_fn, int32_t *(*errno_slot)(void));
uintptr_t sm_switch_hle_resolve(const char *nid, int is_data);
