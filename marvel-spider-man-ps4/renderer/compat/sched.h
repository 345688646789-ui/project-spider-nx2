// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: POSIX priority range queries; libnx threads use their own priorities.
#pragma once
#include_next <sched.h>
#ifdef __cplusplus
extern "C" {
#endif
static inline int sched_get_priority_min(int policy) { (void)policy; return 0; }
static inline int sched_get_priority_max(int policy) { (void)policy; return 0; }
#ifdef __cplusplus
}
#endif
