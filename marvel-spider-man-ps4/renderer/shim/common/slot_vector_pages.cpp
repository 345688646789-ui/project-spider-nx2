// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from Supermedo/bloodborne_pc 3a7cde8 (João Pedro Valadares), after
// shadPS4's stable SlotVector. Reservations keep entries fixed as the pool grows.

#include <cstddef>
#include <cstdio>
#include <cstdlib>

#include <sys/mman.h>
#include <unistd.h>

namespace Common {

namespace {
[[noreturn]] void PageFailure(const char* operation) noexcept {
    std::fprintf(stderr, "SlotVector: %s failed\n", operation);
    std::abort();
}
} // namespace

void* SlotVectorReservePages(std::size_t size) noexcept {
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || size % static_cast<std::size_t>(page_size) != 0) {
        PageFailure("reservation alignment");
    }
    void* const base = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        PageFailure("address-space reservation");
    }
    return base;
}

void SlotVectorCommitPages(void* address, std::size_t size) noexcept {
    // Keep the owned reservation; no fixed-address replacement mapping is needed.
    if (mprotect(address, size, PROT_READ | PROT_WRITE) != 0) {
        PageFailure("page commit");
    }
}

void SlotVectorReleasePages(void* base, [[maybe_unused]] std::size_t size) noexcept {
    if (!base) {
        return;
    }
    if (munmap(base, size) != 0) {
        PageFailure("page release");
    }
}

} // namespace Common
