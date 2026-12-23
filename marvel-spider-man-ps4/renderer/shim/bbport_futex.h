// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: sleep while a 32-bit word holds a value, and wake one sleeper, through the kernel's
// address-arbiter calls (svcWaitForAddress / svcSignalToAddress). The C++ library here has no
// futex: std::atomic::wait/notify go through a shared table of mutexes and condition variables,
// so every wake takes a mutex and wakes every sleeper of its table slot.
#pragma once

#include <atomic>
#include <cstdint>

extern "C" {
uint32_t svcWaitForAddress(void* address, uint32_t arb_type, int64_t value, int64_t timeout);
uint32_t svcSignalToAddress(void* address, uint32_t signal_type, int32_t value, int32_t count);
}

namespace BbFutex {

/// Sleeps while `word` holds `expected`. Returns at once if it does not, and may return early:
/// callers check their condition again.
inline void Wait(std::atomic<uint32_t>& word, uint32_t expected) {
    // ArbitrationType_WaitIfEqual, no time limit.
    svcWaitForAddress(&word, 2, static_cast<int32_t>(expected), -1);
}

/// As Wait(), for at most `nanoseconds` (a sleeper that must not hang on a missed wake).
inline void WaitFor(std::atomic<uint32_t>& word, uint32_t expected, int64_t nanoseconds) {
    svcWaitForAddress(&word, 2, static_cast<int32_t>(expected), nanoseconds);
}

/// Wakes one thread sleeping in Wait() on `word`; the caller changes `word` first.
inline void WakeOne(std::atomic<uint32_t>& word) {
    // SignalType_Signal, one thread.
    svcSignalToAddress(&word, 0, 0, 1);
}

} // namespace BbFutex
