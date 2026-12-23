// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: breadcrumbs for paths that run every frame: only the first `n` passes are
// logged, each flushed to the SD log before the next step can end the process.
#pragma once
#include <atomic>
#include <cstdio>
#include <unistd.h>
#define BB_SWITCH_STEP_FIRST(n, what)                                                             \
    do {                                                                                          \
        static std::atomic<int> bb_step_count{0};                                                 \
        if (bb_step_count.fetch_add(1, std::memory_order_relaxed) < (n)) {                        \
            std::fprintf(stderr, "bbgpu step: %s\n", what);                                       \
            std::fflush(stderr);                                                                  \
            (void)fsync(2);                                                                       \
        }                                                                                         \
    } while (0)
