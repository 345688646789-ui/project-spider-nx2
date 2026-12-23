// SPDX-License-Identifier: GPL-2.0-or-later
// macOS has no pthread_condattr_setclock: the callers fall back to CLOCK_REALTIME.
#pragma once
#ifdef __APPLE__
#include <errno.h>
#include <pthread.h>
#define pthread_condattr_setclock(attr, clock) ((void)(attr), (void)(clock), ENOTSUP)
#endif
