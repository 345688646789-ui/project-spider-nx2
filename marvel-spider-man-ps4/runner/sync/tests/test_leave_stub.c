// SPDX-License-Identifier: GPL-2.0-or-later
// The leave hooks (thread/bb_leave.h) for the host tests: never leaving.
#include "bb_leave.h"

atomic_int bb_leave_mode;
int bb_leave_active(void) { return 0; }
void bb_leave_lock_held(void (*release)(void *key), void *key) { (void)release; (void)key; }
void bb_leave_lock_let_go(void *key) { (void)key; }
int bb_leave_skip_wait(int may_hold) { (void)may_hold; return 0; }
void bb_leave_add_waker(void (*waker)(void)) { (void)waker; }
