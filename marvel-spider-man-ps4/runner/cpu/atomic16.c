// SPDX-License-Identifier: GPL-2.0-or-later
// The devkitA64 toolchain has no libatomic 16-byte helper. A process-wide lock
// serializes bbcpu's emulated CMPXCHG16B operations.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static pthread_mutex_t cas_lock = PTHREAD_MUTEX_INITIALIZER;

bool bb_switch_compare_exchange_16(volatile void *address, void *expected,
                                    unsigned __int128 desired, int success_order,
                                    int failure_order)
    __asm__("__atomic_compare_exchange_16");

bool bb_switch_compare_exchange_16(volatile void *address, void *expected,
                                    unsigned __int128 desired, int success_order,
                                    int failure_order) {
    (void)success_order;
    (void)failure_order;
    unsigned __int128 actual, want;
    pthread_mutex_lock(&cas_lock);
    memcpy(&actual, (const void *)address, sizeof actual);
    memcpy(&want, expected, sizeof want);
    const bool matched = actual == want;
    if (matched) memcpy((void *)address, &desired, sizeof desired);
    else memcpy(expected, &actual, sizeof actual);
    pthread_mutex_unlock(&cas_lock);
    return matched;
}
