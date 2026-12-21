// Spider-Man: Shattered Dimensions: game-specific host code.
//
// Every address belongs to default.xex 0.0.0.1 (title 41560881, media 06AAF6AB),
// as pinned in disc-manifest.json.

#include "spidermansd_pch.h"

#include <sched.h>
#include <time.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>

#include <rex/logging/log_category.h>

namespace {

uint32_t LoadWord(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, sizeof(value));
  return __builtin_bswap32(value);
}

}  // namespace

// The XDK Direct3D library waits for the GPU (ring buffer space, fences) in loops that call
// sub_82208818 with a wait record its callers set up (+0 device, +4 reason, +20 start timebase).
// It pauses with 32 db16cyc instructions, checks for a GPU hang, and returns 1 to keep waiting.
// The pause translates to nothing, so a waiting thread would spin a whole core. A check that says
// "keep waiting" yields during the first millisecond of a wait, so short waits end as soon as the
// GPU catches up, and sleeps 0.1 ms at a time after that.
REX_EXTERN(__imp__sub_82208818);
REX_HOOK_RAW(sub_82208818) {
  using Clock = std::chrono::steady_clock;
  thread_local uint32_t wait_record = 0;
  thread_local uint32_t wait_started_tb = 0;
  thread_local Clock::time_point wait_started;
  const uint32_t record = ctx.r3.u32;
  __imp__sub_82208818(ctx, base);
  if (ctx.r3.u32 == 0) {
    return;
  }
  const uint32_t started_tb = LoadWord(base, record + 20);
  const auto now = Clock::now();
  if (record != wait_record || started_tb != wait_started_tb) {
    wait_record = record;
    wait_started_tb = started_tb;
    wait_started = now;
  }
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    const timespec pause = {0, 100000};
    nanosleep(&pause, nullptr);
  }
}

// Opens a save or add-on under a drive name: XContentCreate(user index, root name, content data,
// flags, disposition, license mask, overlapped).
//
// With an overlapped, the runtime finishes the call about 100 ms later and reads the root name
// from guest memory only then. A caller that built the name on its own stack has returned by that
// time, and the content is mounted under whatever the stack holds (Batman: Arkham City lost its
// add-ons this way). So the wrapper returns only once the call has finished.
REX_EXTERN(__imp__sub_82220C60);
REX_HOOK_RAW(sub_82220C60) {
  constexpr uint32_t kIoPending = 997;
  const uint32_t root = ctx.r4.u32;
  const uint32_t overlapped = ctx.r9.u32;
  const std::string name =
      root ? std::string(reinterpret_cast<const char*>(base + root),
                         strnlen(reinterpret_cast<const char*>(base + root), 64))
           : std::string();
  __imp__sub_82220C60(ctx, base);
  if (overlapped && ctx.r3.u32 == kIoPending) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (LoadWord(base, overlapped) == kIoPending && std::chrono::steady_clock::now() < limit) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  REXLOG_INFO("XContentCreate '{}' returned {}, overlapped {}", name, ctx.r3.u32,
              overlapped ? LoadWord(base, overlapped) : 0);
}
