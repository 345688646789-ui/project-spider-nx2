// BUILD_V9: kaiHEN/hbmenu hands the NRO a heap override that already covers almost all
// application memory, and libounce's __libnx_initheap then ignores __nx_heap_size.
// That left ~3.8 MiB free, so svcMapPhysicalMemory failed with 0x10801 for commits
// larger than that. Override the weak __libnx_initheap, which runs before malloc
// initialization and before C++ static constructors, and shrink the heap to 3 GiB.
#include <switch.h>

#include <cstdint>

extern "C" void BootTrace(const char* fmt, ...);
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;

namespace {
constexpr u64 kTargetHeap = 3ull * 1024 * 1024 * 1024;
constexpr u64 kHeapAlign = 0x200000ull;

struct HeapShrinkLog {
  int has_override = 0;
  u64 heap_region_base = 0;
  u64 heap_region_size = 0;
  u64 override_addr = 0;
  u64 override_size = 0;
  u64 heap_start = 0;
  u64 orig_total_heap = 0;
  u64 new_total_heap = 0;
  u64 usable_heap = 0;
  u32 set_rc = 0xFFFFFFFFu;
  int shrunk = 0;
  u64 pool_free_before = 0;
  u64 pool_free_after = 0;
  u32 restore_rc = 0xFFFFFFFFu;
  int restored = 0;
};
HeapShrinkLog g_log;

u64 PoolFree() {
  u64 total = 0, used = 0;
  svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
  return total > used ? total - used : 0;
}
}  // namespace

extern "C" void __libnx_initheap(void) {
  g_log.has_override = envHasHeapOverride() ? 1 : 0;
  svcGetInfo(&g_log.heap_region_base, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&g_log.heap_region_size, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
  g_log.pool_free_before = PoolFree();

  u64 start = 0;
  u64 size = 0;
  if (g_log.has_override) {
    g_log.override_addr = reinterpret_cast<u64>(envGetHeapOverrideAddr());
    g_log.override_size = envGetHeapOverrideSize();
    start = g_log.override_addr;
    size = g_log.override_size;
  } else {
    // Same policy as libounce when no override is present, but capped below.
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    size = 0x20000000ull;
    if (used + 0x200000ull < total) {
      const u64 avail = (total - 0x200000ull - used) & ~(kHeapAlign - 1);
      if (avail) size = avail;
    }
  }

  // svcSetHeapSize sizes the mapping from the heap region base.
  u64 prefix = 0;
  if (g_log.heap_region_base && start >= g_log.heap_region_base) {
    prefix = start - g_log.heap_region_base;
  } else if (!g_log.has_override) {
    start = g_log.heap_region_base;
  }
  g_log.heap_start = start;
  g_log.orig_total_heap = prefix + size;

  u64 usable = size;
  // BUILD_V11: the guest memory is a flat arena from the C heap, so the 3 GiB shrink is gone
  // and the whole kaiHEN heap override stays available.
  constexpr bool kShrinkHeap = false;
  if (kShrinkHeap && usable > kTargetHeap) usable = kTargetHeap;
  usable &= ~(kHeapAlign - 1);
  u64 new_total = (prefix + usable + kHeapAlign - 1) & ~(kHeapAlign - 1);

  const bool need_set = !g_log.has_override || new_total < g_log.orig_total_heap;
  if (need_set) {
    void* addr = nullptr;
    g_log.set_rc = svcSetHeapSize(&addr, new_total);
    if (R_SUCCEEDED(g_log.set_rc)) {
      if (!g_log.has_override) {
        start = reinterpret_cast<u64>(addr);
        g_log.heap_start = start;
      }
      g_log.new_total_heap = new_total;
      g_log.shrunk = g_log.has_override ? 1 : 0;
      size = usable;
    } else {
      g_log.new_total_heap = g_log.orig_total_heap;
    }
  } else {
    g_log.new_total_heap = g_log.orig_total_heap;
  }

  fake_heap_start = reinterpret_cast<char*>(start);
  fake_heap_end = reinterpret_cast<char*>(start + size);
  g_log.usable_heap = size;
  g_log.pool_free_after = PoolFree();
}

extern "C" void Switch2RestoreHeap(void) {
  if (!g_log.shrunk || g_log.restored) return;
  void* addr = nullptr;
  g_log.restore_rc = svcSetHeapSize(&addr, g_log.orig_total_heap);
  g_log.restored = R_SUCCEEDED(g_log.restore_rc) ? 1 : 0;
}

extern "C" void Switch2LogHeapShrink(void) {
  BootTrace("[boot] Heap: override=%d heap_region=%p+0x%llX override_addr=%p override_size=0x%llX",
            g_log.has_override, reinterpret_cast<void*>(g_log.heap_region_base),
            static_cast<unsigned long long>(g_log.heap_region_size),
            reinterpret_cast<void*>(g_log.override_addr),
            static_cast<unsigned long long>(g_log.override_size));
  BootTrace("[boot] Heap: start=%p orig_total=0x%llX new_total=0x%llX usable=0x%llX set_rc=0x%X shrunk=%d pool_free before=%llu after=%llu",
            reinterpret_cast<void*>(g_log.heap_start),
            static_cast<unsigned long long>(g_log.orig_total_heap),
            static_cast<unsigned long long>(g_log.new_total_heap),
            static_cast<unsigned long long>(g_log.usable_heap), g_log.set_rc, g_log.shrunk,
            static_cast<unsigned long long>(g_log.pool_free_before),
            static_cast<unsigned long long>(g_log.pool_free_after));
}

extern "C" void Switch2LogHeapRestore(void) {
  BootTrace("[boot] Heap: restore orig_total=0x%llX rc=0x%X restored=%d",
            static_cast<unsigned long long>(g_log.orig_total_heap), g_log.restore_rc,
            g_log.restored);
}
