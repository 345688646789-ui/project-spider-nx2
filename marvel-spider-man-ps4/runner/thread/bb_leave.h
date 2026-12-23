// SPDX-License-Identifier: GPL-2.0-or-later
// Leaving the game for the launcher (+ and - held). Every game thread has to end before the
// port can hand the process back to the loader (a thread left waiting or paused crashes the
// relaunch). A game thread ends at its next call into the port
// (the import boundary, crash_report.c leave()) once it holds none of the game's locks; a call
// that would block (a lock, a condition, a semaphore, an event queue) returns at once instead and
// the thread ends at that same boundary, so the game never sees the result.
#pragma once

#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    BB_LEAVE_NONE = 0,
    BB_LEAVE_DRAIN = 1, // threads end when they hold no game locks
    BB_LEAVE_FORCE = 2, // the drain took too long: they end at their next call regardless
};

extern atomic_int bb_leave_mode;

static inline int bb_leaving(void)
{
    return atomic_load_explicit(&bb_leave_mode, memory_order_relaxed);
}

// bb_leaving() for C++ (no <stdatomic.h> there).
int bb_leave_active(void);

// The game's locks (mutexes, rwlocks) this thread holds, each named (`key`, its token) with
// how to let it go (`release(key)`, on this thread). A game thread ended while it still holds
// locks (forced, or a fatal stop during a leave) lets them all go first, so no other thread waits
// for good on a lock whose holder has ended.
void bb_leave_lock_held(void (*release)(void *key), void *key);
// The lock bb_leave_lock_held named, let go.
void bb_leave_lock_let_go(void *key);

// A port call that would block: 1 when the calling game thread should return at once and end at
// the boundary (leaving, and it holds no more than `may_hold` game locks or the drain is forced).
// It then marks the thread to end there.
int bb_leave_skip_wait(int may_hold);

// crash_report.c, at the import boundary (outermost port call returned): ends the thread when it
// should. Returns only when it stays.
void bb_leave_at_boundary(void);

// 1 while only the game's main thread is to end (the others keep running), 0 for every game
// thread. The main thread goes first: it waits on the other threads' work (FD4's job wait spins in
// game code without a call into the port), so with the others ended first it would spin for good.
void bb_leave_set_main_only(int main_only);

// The pad thread: + and - held. Wakes main.c, which runs the stop.
void bb_leave_request(void);
int bb_leave_requested(void);
// main.c: waits up to `ms` for a request or for `done` to become nonzero; 1 when requested.
int bb_leave_wait_request(const atomic_int *done, unsigned ms);

// Blocked waits are woken by these while the game threads drain (each sync layer adds its own).
void bb_leave_add_waker(void (*wake)(void));
void bb_leave_wake_all(void);

#ifdef __cplusplus
}
#endif
