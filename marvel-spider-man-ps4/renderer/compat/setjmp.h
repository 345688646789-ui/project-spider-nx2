// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: newlib's setjmp plus the sig* variants (no signal masks on Switch).
#pragma once
#include_next <setjmp.h>
#ifndef sigsetjmp
typedef jmp_buf sigjmp_buf;
#define sigsetjmp(env, savemask) setjmp(env)
#define siglongjmp(env, val) longjmp(env, val)
#endif
