// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests on macOS only (no timed rwlock calls there): test_sync_futex.c defines these.
#pragma once
#include <pthread.h>
#include <time.h>
int bb_test_rwlock_timedrdlock(pthread_rwlock_t *r, const struct timespec *end);
int bb_test_rwlock_timedwrlock(pthread_rwlock_t *r, const struct timespec *end);
#define pthread_rwlock_timedrdlock bb_test_rwlock_timedrdlock
#define pthread_rwlock_timedwrlock bb_test_rwlock_timedwrlock
