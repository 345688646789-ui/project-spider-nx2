// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: helper thread sizing. Counts follow the cores this process may run on (its core mask),
// and speculative helpers run at the lowest priority the process may use, on cores the game
// leaves idle.

#pragma once

#include <algorithm>
#include <cstdlib>
#include <sched.h>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>

extern "C" unsigned bb_switch_available_cores(void);
extern "C" void bb_switch_background_thread(void);

namespace BbThreads {

/// Hardware threads available to the process.
inline unsigned Available() {
    return bb_switch_available_cores();
}

/// The calling thread only runs on otherwise idle cores (falls back to the lowest nice level).
inline void MakeBackground() {
    bb_switch_background_thread();
}

/// The calling thread is on the frame's critical path (the GPU command processor, the recorders).
/// Nothing changes on Switch.
inline void MakeCritical(const char* name = "renderer") {
    (void)name;
}

} // namespace BbThreads
