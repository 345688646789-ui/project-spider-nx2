extern "C" void Switch2LogHeapShrink(void);
// Ultra-early raw boot trace & stall diagnostics for Switch 2.
// Writes sdmc:/switch/spidermansd/logs/boot_trace.log (and fallback sdmc:/boot_trace_spidermansd.log)
// using thread-safe C stdio so concurrent threads never drop messages.
#include <pthread.h>
#include <sys/stat.h>

extern "C" void Switch2BlackboxRecord(const char* fmt, ...);
extern "C" void Switch2DumpBlackbox(const char* reason);
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <switch.h>

// BUILD_V43_LSFG: Overlay Menu + LSFG 3.1 + FPS HUD + FPS Cap live controls.
// Defaults at boot: Frame Gen = OFF, FG Mode = PERF, Flow Scale = 50% (idx=1),
// FPS Cap = 30 FPS (1), FPS HUD = OFF (0), Menu = CLOSED (0).
namespace {
std::atomic<int> g_fps_hud_visible{0}; // 0 = OFF (default)
std::atomic<int> g_menu_open{0};
std::atomic<int> g_menu_cursor{0};
std::atomic<int> g_fg_enabled{1};      // 0 = OFF, 1 = 2X (default ON)
std::atomic<int> g_fg_perf_mode{1};    // 1 = PERF (default), 0 = NORMAL
std::atomic<int> g_fg_flow_idx{2};     // 0 = 25%, 1 = 50%, 2 = 75% (default)
std::atomic<int> g_fsr_enabled{1};     // 0 = OFF, 1 = ON (default AMD FSR 1.0 EASU+RCAS)
std::atomic<int> g_fsr_sharp_idx{2};   // 0 = LOW, 1 = MED, 2 = HIGH (default)
std::atomic<int> g_fps_cap_mode{0};    // 0 = 30 FPS (default), 1 = UNCAPPED
std::atomic<int> g_fg_status{0};       // 0=OK/IDLE, 1=LOADING, 2=NO DLL, 3=NO VK FEAT, 4=INIT ERR
std::atomic<uint32_t> g_fg_last_us{0}; // last LSFG compute time in microseconds
std::atomic<int> g_fg_active{0};       // 1 if LSFG generated a frame recently
}
extern "C" void BootTrace(const char* fmt, ...);

extern "C" int Switch2FpsHudVisible(void) {
  return g_fps_hud_visible.load(std::memory_order_relaxed);
}
extern "C" int Switch2ToggleFpsHud(void) {
  const int now = g_fps_hud_visible.load(std::memory_order_relaxed) ? 0 : 1;
  g_fps_hud_visible.store(now, std::memory_order_relaxed);
  return now;
}
extern "C" int Switch2MenuIsOpen(void) {
  return g_menu_open.load(std::memory_order_relaxed);
}
extern "C" int Switch2MenuToggle(void) {
  const int now = g_menu_open.load(std::memory_order_relaxed) ? 0 : 1;
  g_menu_open.store(now, std::memory_order_relaxed);
  return now;
}
extern "C" int Switch2MenuGetCursor(void) {
  return g_menu_cursor.load(std::memory_order_relaxed);
}
extern "C" int Switch2GetFrameGenEnabled(void) {
  return g_fg_enabled.load(std::memory_order_relaxed);
}
extern "C" int Switch2GetFgPerfMode(void) {
  return g_fg_perf_mode.load(std::memory_order_relaxed);
}
extern "C" int Switch2GetFgFlowScaleIdx(void) {
  return g_fg_flow_idx.load(std::memory_order_relaxed);
}
extern "C" int Switch2GetFsrEnabled(void) {
  return g_fsr_enabled.load(std::memory_order_relaxed);
}
extern "C" int Switch2GetFsrSharpnessIdx(void) {
  return g_fsr_sharp_idx.load(std::memory_order_relaxed);
}
extern "C" int Switch2GetFpsCapMode(void) {
  return g_fps_cap_mode.load(std::memory_order_relaxed);
}
extern "C" int Switch2GetFpsCapEnabled(void) {
  return g_fps_cap_mode.load(std::memory_order_relaxed) == 0;
}
extern "C" int Switch2GetFgStatus(void) {
  return g_fg_status.load(std::memory_order_relaxed);
}
extern "C" void Switch2SetFgStatus(int status) {
  g_fg_status.store(status, std::memory_order_relaxed);
}
extern "C" void Switch2ReportFgStats(float fg_ms, int active) {
  const uint32_t us = fg_ms > 0.0f ? static_cast<uint32_t>(fg_ms * 1000.0f) : 0u;
  g_fg_last_us.store(us, std::memory_order_relaxed);
  g_fg_active.store(active ? 1 : 0, std::memory_order_relaxed);
}
extern "C" float Switch2GetFgLastMs(void) {
  return static_cast<float>(g_fg_last_us.load(std::memory_order_relaxed)) * 0.001f;
}
extern "C" int Switch2GetFgActive(void) {
  return g_fg_active.load(std::memory_order_relaxed);
}
// dir: bit0=UP, bit1=DOWN, bit2=LEFT, bit3=RIGHT, bit4=CONFIRM(A/B)
extern "C" void Switch2MenuHandleInput(uint32_t pressed_mask) {
  if (!g_menu_open.load(std::memory_order_relaxed)) return;
  constexpr int kNumItems = 7;
  int cur = g_menu_cursor.load(std::memory_order_relaxed);
  if (pressed_mask & 0x01u) {
    cur = (cur + kNumItems - 1) % kNumItems;
    g_menu_cursor.store(cur, std::memory_order_relaxed);
  }
  if (pressed_mask & 0x02u) {
    cur = (cur + 1) % kNumItems;
    g_menu_cursor.store(cur, std::memory_order_relaxed);
  }
  const int delta = (pressed_mask & 0x08u) ? 1 : ((pressed_mask & 0x04u) ? -1 : ((pressed_mask & 0x10u) ? 1 : 0));
  if (delta != 0) {
    switch (cur) {
      case 0: {
        const int v = g_fg_enabled.load(std::memory_order_relaxed) ? 0 : 1;
        g_fg_enabled.store(v, std::memory_order_relaxed);
        if (!v) g_fg_active.store(0, std::memory_order_relaxed);
        BootTrace("[LSFG] Menu: FRAME GEN -> %s", v ? "2X" : "OFF");
        break;
      }
      case 1: {
        const int v = g_fg_perf_mode.load(std::memory_order_relaxed) ? 0 : 1;
        g_fg_perf_mode.store(v, std::memory_order_relaxed);
        BootTrace("[LSFG] Menu: FG MODE -> %s", v ? "PERF" : "NORMAL");
        break;
      }
      case 2: {
        int idx = g_fg_flow_idx.load(std::memory_order_relaxed);
        idx = (idx + delta + 3) % 3;
        g_fg_flow_idx.store(idx, std::memory_order_relaxed);
        static const char* kLabels[3] = {"25%", "50%", "75%"};
        BootTrace("[LSFG] Menu: FLOW SCALE -> %s", kLabels[idx]);
        break;
      }
      case 3: {
        const int v = g_fsr_enabled.load(std::memory_order_relaxed) ? 0 : 1;
        g_fsr_enabled.store(v, std::memory_order_relaxed);
        BootTrace("[FSR1] Menu: FSR 1.0 -> %s", v ? "ON" : "OFF");
        break;
      }
      case 4: {
        int idx = g_fsr_sharp_idx.load(std::memory_order_relaxed);
        idx = (idx + delta + 3) % 3;
        g_fsr_sharp_idx.store(idx, std::memory_order_relaxed);
        static const char* kSharp[3] = {"LOW", "MED", "HIGH"};
        BootTrace("[FSR1] Menu: FSR SHARP -> %s", kSharp[idx]);
        break;
      }
      case 5: {
        const int v = g_fps_cap_mode.load(std::memory_order_relaxed) ? 0 : 1;
        g_fps_cap_mode.store(v, std::memory_order_relaxed);
        static const char* kCap[2] = {"30 FPS", "UNCAPPED"};
        BootTrace("[LSFG] Menu: FPS CAP -> %s", kCap[v]);
        break;
      }
      case 6: {
        const int v = Switch2ToggleFpsHud();
        BootTrace("[LSFG] Menu: FPS HUD -> %s", v ? "ON" : "OFF");
        break;
      }
    }
  }
}


namespace {
constexpr const char* kDir1 = "sdmc:/switch/spidermansd";
constexpr const char* kDir2 = "sdmc:/switch/spidermansd/logs";
constexpr const char* kTrace = "sdmc:/switch/spidermansd/logs/boot_trace.log";
constexpr const char* kFallback = "sdmc:/boot_trace_spidermansd.log";

volatile bool g_sd_ready = false;
pthread_mutex_t g_trace_mutex = PTHREAD_MUTEX_INITIALIZER;
thread_local bool t_in_trace = false;
uint32_t g_trace_lines = 0;

// BUILD_V42: keep the trace files open instead of fopen/fflush/fclose per line, and
// commit the SD card at most once per second for routine lines (crashes still commit).
FILE* g_trace_fp = nullptr;
FILE* g_fallback_fp = nullptr;
uint64_t g_last_commit_ms = 0;

void WriteRaw(FILE*& fp, const char* path, const char* text) {
  if (!fp) fp = std::fopen(path, "a");
  if (!fp) return;
  std::fputs(text, fp);
  std::fflush(fp);
}

uint64_t NowMs() {
  const uint64_t freq = armGetSystemTickFreq();
  return freq ? (armGetSystemTick() * 1000ULL) / freq : 0ULL;
}

// Per-guest-thread live state table (64 slots) for the 5-second stall watchdog.
struct ThreadWaitSlot {
  uint32_t tid = 0;
  char name[32] = {};
  char state[48] = {};
  char obj_type[16] = {};
  uint32_t arg0 = 0;
  uint32_t arg1 = 0;
  uint32_t lr = 0;
  uint32_t start_addr = 0;
  uint64_t since_ms = 0;
  uint32_t wait_count = 0;
};

pthread_mutex_t g_diag_mutex = PTHREAD_MUTEX_INITIALIZER;
ThreadWaitSlot g_thread_slots[64];

std::atomic<uint32_t> g_vdswap_count{0};
std::atomic<uint32_t> g_audio_audout_ready{0};
std::atomic<uint32_t> g_audio_fill_calls{0};
std::atomic<uint32_t> g_audio_xaudio_clients{0};
std::atomic<uint32_t> g_audio_xaudio_submits{0};
std::atomic<uint32_t> g_fs_open_total{0};
std::atomic<uint32_t> g_fs_open_fail{0};
std::atomic<uint32_t> g_xam_ui_calls{0};
std::atomic<uint32_t> g_ovl_total{0};
std::atomic<uint32_t> g_ovl_deferred{0};
std::atomic<uint64_t> g_disp_hb{0};
std::atomic<int32_t> g_disp_pending{0};
std::atomic<uint32_t> g_xma_ok{0};
std::atomic<uint32_t> g_xma_err{0};
std::atomic<uint64_t> g_prof_ticks[6]{};  // 0=draw(excl wait), 1=res, 2=upl, 3=sub, 4=wait
std::atomic<uint64_t> g_frame_wait_ticks{0};
std::atomic<uint64_t> g_frame_draw_ticks{0};
std::atomic<uint32_t> g_prof_ph_skip{0};
std::atomic<uint32_t> g_prof_inv_fetch{0};
thread_local uint64_t t_nested_wait_ticks = 0;

// BUILD_V42: Zero-overhead static RAM black-box ring buffer (2048 x 128 B = 256 KB).
constexpr uint32_t kBlackboxSlots = 2048;
constexpr size_t kBlackboxLineBytes = 128;
char g_bb_ring[kBlackboxSlots][kBlackboxLineBytes];
std::atomic<uint32_t> g_bb_write_seq{0};
std::atomic<uint32_t> g_bb_dump_seq{0};
std::atomic<bool> g_bb_dumping{false};

void BlackboxPushRaw(const char* line) {
  const uint32_t seq = g_bb_write_seq.fetch_add(1, std::memory_order_relaxed);
  char* dst = g_bb_ring[seq & (kBlackboxSlots - 1)];
  std::strncpy(dst, line, kBlackboxLineBytes - 1);
  dst[kBlackboxLineBytes - 1] = '\0';
}
uint32_t g_cpu_target_hz = 0;
bool g_clkrst_ready = false;

uint32_t ReadClockMHz(PcvModuleId mod) {
  if (!g_clkrst_ready) return 0;
  ClkrstSession ses{};
  if (R_FAILED(clkrstOpenSession(&ses, mod, 3))) return 0;
  u32 hz = 0;
  clkrstGetClockRate(&ses, &hz);
  clkrstCloseSession(&ses);
  return hz / 1000000u;
}

}  // namespace

extern "C" void BootTraceFlush(void) {
  if (t_in_trace) return;
  t_in_trace = true;
  pthread_mutex_lock(&g_trace_mutex);
  if (g_trace_fp) std::fflush(g_trace_fp);
  if (g_fallback_fp) std::fflush(g_fallback_fp);
  fsdevCommitDevice("sdmc");
  pthread_mutex_unlock(&g_trace_mutex);
  t_in_trace = false;
}

extern "C" void BootTrace(const char* fmt, ...) {
  if (t_in_trace) return;
  t_in_trace = true;
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
  va_end(ap);
  std::strcat(buf, "\n");

  // BUILD_V42: drop routine per-event spam (it costs SD writes during gameplay).
  if (std::strstr(buf, "Thread: pthread_create ok") || std::strstr(buf, "aligned_alloc large:") ||
      std::strstr(buf, "large allocation:") || std::strstr(buf, "GPU: IssueSwap #") ||
      std::strstr(buf, "Present #")) {
    t_in_trace = false;
    return;
  }
  if (std::strstr(buf, "KThread #")) {
    static std::atomic<uint32_t> s_kthread_lines{0};
    if (s_kthread_lines.fetch_add(1, std::memory_order_relaxed) >= 24) {
      t_in_trace = false;
      return;
    }
  }

  pthread_mutex_lock(&g_trace_mutex);
  if (!g_trace_fp) {
    ::mkdir(kDir1, 0777);
    ::mkdir(kDir2, 0777);
    std::rename(kTrace, "sdmc:/switch/spidermansd/logs/boot_trace_prev.log");
    std::rename(kFallback, "sdmc:/boot_trace_spidermansd_prev.log");
  }
  WriteRaw(g_trace_fp, kTrace, buf);
  WriteRaw(g_fallback_fp, kFallback, buf);
  ++g_trace_lines;
  const uint64_t now_ms = NowMs();
  const bool important = std::strstr(buf, "abort") || std::strstr(buf, "FAILED") ||
                         std::strstr(buf, "WATCHDOG") || std::strstr(buf, "crash");
  if (important || now_ms - g_last_commit_ms >= 10000) {
    g_last_commit_ms = now_ms;
    fsdevCommitDevice("sdmc");
  }
  pthread_mutex_unlock(&g_trace_mutex);
  t_in_trace = false;
}

extern "C" void Switch2NoteThreadWait(uint32_t tid, const char* name, const char* state,
                                      uint32_t arg0, uint32_t arg1, const char* obj_type,
                                      uint32_t lr, uint32_t start_addr) {
  if (tid == 0) return;
  pthread_mutex_lock(&g_diag_mutex);
  int slot = -1;
  int free_slot = -1;
  for (int i = 0; i < 64; ++i) {
    if (g_thread_slots[i].tid == tid) {
      slot = i;
      break;
    }
    if (free_slot < 0 && g_thread_slots[i].tid == 0) {
      free_slot = i;
    }
  }
  if (slot < 0) slot = (free_slot >= 0) ? free_slot : static_cast<int>(tid & 63u);
  ThreadWaitSlot& s = g_thread_slots[slot];
  s.tid = tid;
  if (name && name[0]) {
    std::snprintf(s.name, sizeof(s.name), "%s", name);
  }
  std::snprintf(s.state, sizeof(s.state), "%s", state ? state : "running");
  std::snprintf(s.obj_type, sizeof(s.obj_type), "%s", (obj_type && obj_type[0]) ? obj_type : "-");
  s.arg0 = arg0;
  s.arg1 = arg1;
  s.lr = lr;
  if (start_addr) s.start_addr = start_addr;
  s.since_ms = NowMs();
  if (state && std::strcmp(state, "running") != 0) {
    ++s.wait_count;
  }
  pthread_mutex_unlock(&g_diag_mutex);
}

extern "C" void Switch2NoteVdSwap(void) {
  g_vdswap_count.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteAudio(int event_type, uint32_t val) {
  switch (event_type) {
    case 0:
      g_audio_audout_ready.store(val, std::memory_order_relaxed);
      break;
    case 1:
      g_audio_fill_calls.fetch_add(1, std::memory_order_relaxed);
      break;
    case 2:
      g_audio_xaudio_clients.fetch_add(1, std::memory_order_relaxed);
      BootTrace("[boot] BUILD_V42 AUDIO: XAudioRegisterRenderDriverClient cb=0x%08X", val);
      break;
    case 3:
      g_audio_xaudio_submits.fetch_add(1, std::memory_order_relaxed);
      break;
    default:
      break;
  }
}

extern "C" void Switch2NoteFileOpen(const char* path, uint32_t status) {
  const uint32_t idx = g_fs_open_total.fetch_add(1, std::memory_order_relaxed) + 1;
  const bool failed = (status & 0x80000000u) != 0;
  if (failed) {
    const uint32_t fidx = g_fs_open_fail.fetch_add(1, std::memory_order_relaxed) + 1;
    if (fidx <= 60) {
      BootTrace("[boot] BUILD_V42 FS FAIL #%u (open #%u): '%s' -> 0x%08X", fidx, idx,
                path ? path : "(null)", status);
    }
  } else if (idx <= 60 || (path && (std::strstr(path, ".usm") || std::strstr(path, ".USM")))) {
    BootTrace("[boot] BUILD_V42 FS #%u: '%s' -> 0x%08X", idx, path ? path : "(null)", status);
    if (path && (std::strstr(path, ".usm") || std::strstr(path, ".USM"))) {
      Switch2BlackboxRecord("USM open #%u '%s' st=0x%08X", idx, path, status);
    }
  }
}

extern "C" void Switch2NoteXamUi(const char* api, const char* detail) {
  const uint32_t n = g_xam_ui_calls.fetch_add(1, std::memory_order_relaxed) + 1;
  BootTrace("[boot] BUILD_V42 XAM_UI #%u: %s (%s)", n, api ? api : "?", detail ? detail : "");
}

extern "C" void Switch2NoteOverlapped(const char* kind, uint32_t overlapped,
                                      uint32_t event_handle, uint32_t result) {
  const uint32_t n = g_ovl_total.fetch_add(1, std::memory_order_relaxed) + 1;
  if (kind && std::strcmp(kind, "DeferredQueue") == 0) {
    g_ovl_deferred.fetch_add(1, std::memory_order_relaxed);
  }
  if (n <= 40) {
    BootTrace("[boot] BUILD_V42 OVL #%u: %s ovl=0x%08X ev=0x%08X res=0x%08X",
              n, kind ? kind : "?", overlapped, event_handle, result);
  }
}

extern "C" void Switch2NoteDispatch(int event_type) {
  if (event_type == 0) {
    g_disp_hb.fetch_add(1, std::memory_order_relaxed);
  } else if (event_type == 1) {
    g_disp_pending.fetch_add(1, std::memory_order_relaxed);
  } else if (event_type == 2) {
    g_disp_pending.fetch_sub(1, std::memory_order_relaxed);
  }
}

extern "C" void Switch2DumpStallWatchdog(uint32_t swaps, uint64_t draws, uint64_t resolves,
                                         uint32_t rptr, uint32_t wptr, uint32_t ring_ptr,
                                         uint32_t ring_size) {
  const uint64_t now = NowMs();
  Switch2BlackboxRecord("WATCHDOG swaps=%u draws=%llu resolves=%llu", swaps, static_cast<unsigned long long>(draws), static_cast<unsigned long long>(resolves));
  Switch2DumpBlackbox("watchdog");
  BootTrace("[boot] BUILD_V42 STALL WATCHDOG (5s no new draws): swaps=%u vdswap=%u draws=%llu resolves=%llu ring=0x%08X+0x%X rptr=0x%X wptr=0x%X",
            swaps, g_vdswap_count.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(draws), static_cast<unsigned long long>(resolves),
            ring_ptr, ring_size, rptr, wptr);
  BootTrace("[boot] BUILD_V42 STALL AUDIO/FS/XAM: audout=%u fills=%u xaudio_clients=%u xaudio_submits=%u fs_opens=%u fs_fails=%u xam_ui=%u ovl=%u def=%u disp_hb=%llu disp_pend=%d",
            g_audio_audout_ready.load(std::memory_order_relaxed),
            g_audio_fill_calls.load(std::memory_order_relaxed),
            g_audio_xaudio_clients.load(std::memory_order_relaxed),
            g_audio_xaudio_submits.load(std::memory_order_relaxed),
            g_fs_open_total.load(std::memory_order_relaxed),
            g_fs_open_fail.load(std::memory_order_relaxed),
            g_xam_ui_calls.load(std::memory_order_relaxed),
            g_ovl_total.load(std::memory_order_relaxed),
            g_ovl_deferred.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(g_disp_hb.load(std::memory_order_relaxed)),
            g_disp_pending.load(std::memory_order_relaxed));

  ThreadWaitSlot snapshot[64];
  pthread_mutex_lock(&g_diag_mutex);
  std::memcpy(snapshot, g_thread_slots, sizeof(snapshot));
  pthread_mutex_unlock(&g_diag_mutex);

  for (int i = 0; i < 64; ++i) {
    if (snapshot[i].tid == 0) continue;
    const uint64_t age_ms = (now >= snapshot[i].since_ms) ? (now - snapshot[i].since_ms) : 0;
    BootTrace("[boot] BUILD_V42 THR tid=%u name='%s' state=%s obj=%s arg0=0x%08X arg1=0x%08X lr=0x%08X start=0x%08X age=%llums waits=%u",
              snapshot[i].tid, snapshot[i].name[0] ? snapshot[i].name : "?",
              snapshot[i].state, snapshot[i].obj_type[0] ? snapshot[i].obj_type : "-",
              snapshot[i].arg0, snapshot[i].arg1, snapshot[i].lr, snapshot[i].start_addr,
              static_cast<unsigned long long>(age_ms), snapshot[i].wait_count);
  }
  BootTraceFlush();
}

extern "C" void* __real_malloc(size_t size);
extern "C" void* __real_calloc(size_t n, size_t size);
extern "C" void* __real_realloc(void* ptr, size_t size);
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;

namespace {
volatile size_t g_last_alloc = 0;
volatile size_t g_last_fail = 0;
volatile uintptr_t g_last_fail_caller = 0;
volatile size_t g_large_alloc = 0;
}

extern "C" void BootTraceMemory(const char* where) {
  unsigned long total = 0, used = 0, heap = 0;
  svcGetInfo(&total, 6, 0xFFFF8001, 0);
  svcGetInfo(&used, 7, 0xFFFF8001, 0);
  svcGetInfo(&heap, 5, 0xFFFF8001, 0);
  const unsigned long span = (fake_heap_end && fake_heap_start)
                                 ? static_cast<unsigned long>(fake_heap_end - fake_heap_start)
                                 : 0;
  BootTrace("[boot] mem %s: total=%lu used=%lu heap_region=%lu newlib_heap=%lu last_alloc=%zu last_fail=%zu fail_caller=%p large=%zu",
            where, total, used, heap, span,
            static_cast<size_t>(g_last_alloc), static_cast<size_t>(g_last_fail),
            reinterpret_cast<void*>(static_cast<uintptr_t>(g_last_fail_caller)),
            static_cast<size_t>(g_large_alloc));
}

static void NoteAlloc(size_t size, void* result, void* caller) {
  g_last_alloc = size;
  if (size >= 8u * 1024u * 1024u) g_large_alloc = size;
  if (!result) {
    g_last_fail = size;
    g_last_fail_caller = reinterpret_cast<uintptr_t>(caller);
    if (g_sd_ready && !t_in_trace) {
      BootTrace("[boot] allocation failed: %zu bytes, caller %p", size, caller);
    }
  } else if (size >= 8u * 1024u * 1024u && g_sd_ready && !t_in_trace) {
    BootTrace("[boot] large allocation: %zu bytes, caller %p", size, caller);
  }
}

extern "C" void* __wrap_malloc(size_t size) {
  void* p = __real_malloc(size);
  NoteAlloc(size, p, __builtin_return_address(0));
  return p;
}

extern "C" void* __wrap_calloc(size_t n, size_t size) {
  void* p = __real_calloc(n, size);
  NoteAlloc(n * size, p, __builtin_return_address(0));
  return p;
}

extern "C" void* __wrap_realloc(void* ptr, size_t size) {
  void* p = __real_realloc(ptr, size);
  NoteAlloc(size, p, __builtin_return_address(0));
  return p;
}

extern "C" void __real_abort(void);
extern "C" void __real___assert_func(const char*, int, const char*, const char*);

extern "C" void __wrap_abort(void) {
  if (g_sd_ready) {
    BootTrace("[boot] abort() called, return address %p", __builtin_return_address(0));
    Switch2BlackboxRecord("ABORT lr=%p", __builtin_return_address(0));
    Switch2DumpBlackbox("abort");
    BootTraceFlush();
  }
  __real_abort();
  __builtin_unreachable();
}

extern "C" void __wrap___assert_func(const char* file, int line, const char* func, const char* expr) {
  if (g_sd_ready) {
    BootTrace("[boot] assertion failed: %s (%s:%d, %s)", expr ? expr : "?", file ? file : "?", line,
              func ? func : "?");
    BootTraceFlush();
  }
  __real___assert_func(file, line, func, expr);
  __builtin_unreachable();
}

// Strong override of libounce's weak fatal handler. Records the result code when SD is usable.
extern "C" void diagAbortWithResult(unsigned res) {
  if (g_sd_ready) {
    BootTrace("[boot] diagAbortWithResult(0x%08x) from %p", res, __builtin_return_address(0));
    BootTraceFlush();
  }
  svcBreak(0, reinterpret_cast<unsigned long>(&res), sizeof(res));
  for (;;) {
  }
}

namespace {
void OnTerminate() {
  const char* what = "unknown";
  if (auto e = std::current_exception()) {
    try {
      std::rethrow_exception(e);
    } catch (const std::exception& ex) {
      what = ex.what();
    } catch (...) {
      what = "non-std exception";
    }
  }
  if (g_sd_ready) {
    BootTrace("[boot] std::terminate called: %s", what);
    BootTraceMemory("terminate");
    BootTraceFlush();
  }
  std::abort();
}

// Priority 101 is the earliest priority allowed for user constructors.
__attribute__((constructor(101))) void BootTraceEarlyCtor() {
  g_sd_ready = true;
  std::set_terminate(OnTerminate);
  BootTrace("[boot] BUILD_V42 ctor(101): static constructors starting (XAM bodies=230, XBDM bodies=255)");
  Switch2LogHeapShrink();
}

__attribute__((constructor(65535))) void BootTraceLateCtor() {
  BootTrace("[boot] BUILD_V42 ctor(65535): reached (runtime constructors such as mimalloc are done; module registrars follow)");
}
}  // namespace

extern "C" void* __real_aligned_alloc(size_t alignment, size_t size);
extern "C" void* __wrap_aligned_alloc(size_t alignment, size_t size) {
  void* p = __real_aligned_alloc(alignment, size);
  if (!p && g_sd_ready && !t_in_trace) {
    BootTrace("[boot] aligned_alloc failed: align=%zu size=%zu caller %p", alignment, size,
              __builtin_return_address(0));
  } else if (p && size >= 1024u * 1024u && g_sd_ready && !t_in_trace) {
    BootTrace("[boot] aligned_alloc large: size=%zu -> %p", size, p);
  }
  return p;
}

extern "C" void Switch2NoteXma(int ok) {
  if (ok) {
    g_xma_ok.fetch_add(1, std::memory_order_relaxed);
  } else {
    const uint32_t e = g_xma_err.fetch_add(1, std::memory_order_relaxed) + 1;
    if (e <= 32 || (e & 63u) == 0) Switch2BlackboxRecord("XMA err #%u", e);
  }
}

extern "C" uint64_t Switch2ProfBegin(void) {
  return armGetSystemTick();
}

extern "C" void Switch2BlackboxRecord(const char* fmt, ...) {
  char buf[kBlackboxLineBytes];
  const uint64_t ms = NowMs();
  int n = std::snprintf(buf, sizeof(buf), "[%llu] ", static_cast<unsigned long long>(ms));
  if (n < 0) n = 0;
  if (static_cast<size_t>(n) < sizeof(buf) - 1) {
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf + n, sizeof(buf) - static_cast<size_t>(n), fmt, ap);
    va_end(ap);
  }
  BlackboxPushRaw(buf);
}

extern "C" void Switch2DumpBlackbox(const char* reason) {
  if (g_bb_dumping.exchange(true, std::memory_order_acq_rel)) return;
  const uint32_t dump_id = g_bb_dump_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  char path[160];
  std::snprintf(path, sizeof(path), "sdmc:/switch/spidermansd/logs/blackbox_%u.log", dump_id);
  ::mkdir(kDir1, 0777);
  ::mkdir(kDir2, 0777);
  FILE* fp = std::fopen(path, "w");
  uint32_t written = 0;
  if (fp) {
    const uint32_t total = g_bb_write_seq.load(std::memory_order_acquire);
    const uint32_t count = total < kBlackboxSlots ? total : kBlackboxSlots;
    const uint32_t start = total - count;
    std::fprintf(fp, "# BUILD_V42 BLACKBOX dump #%u reason=%s total_events=%u showing=%u now_ms=%llu\n",
                 dump_id, reason ? reason : "manual", total, count,
                 static_cast<unsigned long long>(NowMs()));
    for (uint32_t i = 0; i < count; ++i) {
      const char* line = g_bb_ring[(start + i) & (kBlackboxSlots - 1)];
      if (line[0]) {
        std::fputs(line, fp);
        std::fputc('\n', fp);
        ++written;
      }
    }
    std::fflush(fp);
    std::fclose(fp);
    fsdevCommitDevice("sdmc");
  }
  BootTrace("[boot] BUILD_V42 BLACKBOX dumped #%u (%s): %s (%u lines)",
            dump_id, reason ? reason : "manual", path, written);
  g_bb_dumping.store(false, std::memory_order_release);
}

extern "C" void Switch2ProfEnd(int stage, uint64_t t0) {
  uint64_t dt = armGetSystemTick() - t0;
  if (stage == 4) {
    t_nested_wait_ticks += dt;
    g_prof_ticks[4].fetch_add(dt, std::memory_order_relaxed);
    g_frame_wait_ticks.fetch_add(dt, std::memory_order_relaxed);
    return;
  }
  if (stage == 5) {
    g_prof_ticks[5].fetch_add(dt, std::memory_order_relaxed);
    return;
  }
  if (stage == 0) {
    const uint64_t nested = t_nested_wait_ticks;
    t_nested_wait_ticks = 0;
    dt = (dt > nested) ? (dt - nested) : 0ULL;
    g_frame_draw_ticks.fetch_add(dt, std::memory_order_relaxed);
  }
  if (stage >= 0 && stage < 4) {
    g_prof_ticks[stage].fetch_add(dt, std::memory_order_relaxed);
  }
}

extern "C" void Switch2NotePlaceholderSkip(void) {
  g_prof_ph_skip.fetch_add(1, std::memory_order_relaxed);
}

static std::atomic<uint32_t> g_prof_xfer_kept{0};
static std::atomic<uint32_t> g_prof_xfer_skip{0};
static std::atomic<uint32_t> g_prof_rclr{0};
static std::atomic<uint32_t> g_prof_dr_ok{0};
static std::atomic<uint32_t> g_prof_dr_fb{0};
static std::atomic<uint32_t> g_prof_dclr{0};
static std::atomic<uint32_t> g_prof_dops{0};
static std::atomic<uint64_t> g_gpu_bkt_ns[7] = {};
static std::atomic<uint32_t> g_gpu_bkt_ovf{0};
static std::atomic<uint32_t> g_gpu_bkt_frames{0};
static std::atomic<uint64_t> g_gpu_busy_ns{0};
static std::atomic<uint32_t> g_gpu_busy_subs{0};

// BUILD_V47: honest swap_id, queue/submit/presenter timings, MSAA 2x/4x & Resolve bytes/readbacks
static std::atomic<uint64_t> g_swap_id{0};
static std::atomic<uint64_t> g_qlock_wait_ticks{0};
static std::atomic<uint32_t> g_qlock_acqs{0};
static std::atomic<uint64_t> g_vk_submit_ticks{0};
static std::atomic<uint32_t> g_vk_submits{0};
static std::atomic<uint64_t> g_pres_acq_ticks{0};
static std::atomic<uint64_t> g_pres_fsr_ticks{0};
static std::atomic<uint64_t> g_pres_prs_ticks{0};
static std::atomic<uint32_t> g_pres_phys_frames{0};
static std::atomic<uint32_t> g_pres_total_presents{0};
static std::atomic<uint32_t> g_msaa_rt_1x{0};
static std::atomic<uint32_t> g_msaa_rt_2x_ok{0};
static std::atomic<uint32_t> g_msaa_rt_2x_fb4{0};
static std::atomic<uint32_t> g_msaa_rt_4x{0};
static std::atomic<uint64_t> g_res_fast_bytes{0};
static std::atomic<uint64_t> g_res_fb_bytes{0};
static std::atomic<uint32_t> g_res_cpu_rb{0};

extern "C" void Switch2GetIoCacheStats(uint64_t* hits, uint64_t* misses,
                                       uint64_t* hit_bytes, uint64_t* miss_bytes,
                                       uint64_t* direct_reads);
extern "C" void Switch2GetPthreadDetachStats(uint64_t* req, uint64_t* reaped);

extern "C" void Switch2BeginSwap(uint64_t swap_id) {
  g_swap_id.store(swap_id, std::memory_order_relaxed);
}
extern "C" uint64_t Switch2GetCurrentSwapId(void) {
  return g_swap_id.load(std::memory_order_relaxed);
}
extern "C" void Switch2NoteQueueLockWait(uint64_t ticks) {
  g_qlock_wait_ticks.fetch_add(ticks, std::memory_order_relaxed);
  g_qlock_acqs.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void Switch2NoteVkSubmit(uint64_t ticks) {
  g_vk_submit_ticks.fetch_add(ticks, std::memory_order_relaxed);
  g_vk_submits.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void Switch2NotePresenterTiming(uint64_t acq_ticks, uint64_t fsr_ticks,
                                           uint64_t prs_ticks, int physical_frame) {
  g_pres_acq_ticks.fetch_add(acq_ticks, std::memory_order_relaxed);
  g_pres_fsr_ticks.fetch_add(fsr_ticks, std::memory_order_relaxed);
  g_pres_prs_ticks.fetch_add(prs_ticks, std::memory_order_relaxed);
  g_pres_total_presents.fetch_add(1, std::memory_order_relaxed);
  if (physical_frame) {
    g_pres_phys_frames.fetch_add(1, std::memory_order_relaxed);
  }
}
extern "C" void Switch2NoteMsaaRt(uint32_t req_samples, uint32_t created_samples) {
  if (req_samples == 1) {
    g_msaa_rt_1x.fetch_add(1, std::memory_order_relaxed);
  } else if (req_samples == 2) {
    if (created_samples == 2) g_msaa_rt_2x_ok.fetch_add(1, std::memory_order_relaxed);
    else g_msaa_rt_2x_fb4.fetch_add(1, std::memory_order_relaxed);
  } else if (req_samples >= 4) {
    g_msaa_rt_4x.fetch_add(1, std::memory_order_relaxed);
  }
}
extern "C" void Switch2NoteResolveBytes(int is_fast, uint64_t bytes, int cpu_readback) {
  if (is_fast) g_res_fast_bytes.fetch_add(bytes, std::memory_order_relaxed);
  else g_res_fb_bytes.fetch_add(bytes, std::memory_order_relaxed);
  if (cpu_readback) g_res_cpu_rb.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteGpuBusyNs(uint64_t ns) {
  g_gpu_busy_ns.fetch_add(ns, std::memory_order_relaxed);
  g_gpu_busy_subs.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteDepthOnlySkip(void) {
  g_prof_dops.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteGpuBuckets7(uint64_t drw_ns, uint64_t xfr_ns, uint64_t rf_ns,
                                       uint64_t rfb_ns, uint64_t clr_ns, uint64_t rcopy_ns,
                                       uint64_t tex_ns, uint32_t ovf) {
  g_gpu_bkt_ns[0].fetch_add(drw_ns, std::memory_order_relaxed);
  g_gpu_bkt_ns[1].fetch_add(xfr_ns, std::memory_order_relaxed);
  g_gpu_bkt_ns[2].fetch_add(rf_ns, std::memory_order_relaxed);
  g_gpu_bkt_ns[3].fetch_add(rfb_ns, std::memory_order_relaxed);
  g_gpu_bkt_ns[4].fetch_add(clr_ns, std::memory_order_relaxed);
  g_gpu_bkt_ns[5].fetch_add(rcopy_ns, std::memory_order_relaxed);
  g_gpu_bkt_ns[6].fetch_add(tex_ns, std::memory_order_relaxed);
  if (ovf) g_gpu_bkt_ovf.fetch_add(ovf, std::memory_order_relaxed);
  g_gpu_bkt_frames.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteGpuBuckets(uint64_t drw_ns, uint64_t xfr_ns, uint64_t rf_ns,
                                      uint64_t rfb_ns, uint64_t clr_ns) {
  Switch2NoteGpuBuckets7(drw_ns, xfr_ns, rf_ns, rfb_ns, clr_ns, 0, 0, 0);
}

extern "C" void Switch2NoteInvalidFetch(void) {
  g_prof_inv_fetch.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteRtTransfer(uint32_t kept, uint32_t skipped) {
  if (kept) g_prof_xfer_kept.fetch_add(kept, std::memory_order_relaxed);
  if (skipped) g_prof_xfer_skip.fetch_add(skipped, std::memory_order_relaxed);
}

extern "C" void Switch2NoteResolveClear(void) {
  g_prof_rclr.fetch_add(1, std::memory_order_relaxed);
}

std::atomic<uint32_t> g_prof_r2t_frag{0};
std::atomic<uint32_t> g_prof_r2t_copy{0};
std::atomic<uint32_t> g_prof_r2t_flush{0};
std::atomic<uint32_t> g_prof_r2t_miss[6]{{0}, {0}, {0}, {0}, {0}, {0}};
std::atomic<uint32_t> g_prof_bar_orig{0};
std::atomic<uint32_t> g_prof_bar_emit{0};

extern "C" void Switch2NoteDirectResolve(int ok) {
  if (ok) g_prof_dr_ok.fetch_add(1, std::memory_order_relaxed);
  else g_prof_dr_fb.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteResolveToTexture(int kind) {
  if (kind == 0) g_prof_r2t_frag.fetch_add(1, std::memory_order_relaxed);
  else if (kind == 1) g_prof_r2t_copy.fetch_add(1, std::memory_order_relaxed);
  else g_prof_r2t_flush.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2NoteResolveToTextureMiss(int reason) {
  if (reason >= 0 && reason < 6) {
    g_prof_r2t_miss[reason].fetch_add(1, std::memory_order_relaxed);
  }
}

extern "C" void Switch2NoteBarriers(uint32_t orig, uint32_t emitted) {
  g_prof_bar_orig.fetch_add(orig, std::memory_order_relaxed);
  g_prof_bar_emit.fetch_add(emitted, std::memory_order_relaxed);
}

extern "C" void Switch2NoteDeferredClear(void) {
  g_prof_dclr.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Switch2InitClocks(void) {
  const Result init_rc = clkrstInitialize();
  if (R_FAILED(init_rc)) {
    BootTrace("[boot] BUILD_V42 CLOCKS: clkrstInitialize FAILED rc=0x%X", init_rc);
    return;
  }
  g_clkrst_ready = true;
  ClkrstSession cpu_ses{};
  const Result open_rc = clkrstOpenSession(&cpu_ses, PcvModuleId_CpuBus, 3);
  if (R_FAILED(open_rc)) {
    BootTrace("[boot] BUILD_V42 CLOCKS: clkrstOpenSession(CpuBus) FAILED rc=0x%X", open_rc);
    return;
  }
  u32 cur_hz = 0;
  clkrstGetClockRate(&cpu_ses, &cur_hz);
  u32 rates[32] = {};
  PcvClockRatesListType list_type{};
  s32 count = 0;
  clkrstGetPossibleClockRates(&cpu_ses, rates, 32, &list_type, &count);
  u32 max_hz = cur_hz;
  for (s32 i = 0; i < count && i < 32; ++i) {
    if (rates[i] > max_hz) max_hz = rates[i];
  }
  g_cpu_target_hz = max_hz;
  Result set_rc = 0;
  u32 now_hz = cur_hz;
  if (max_hz > cur_hz) {
    set_rc = clkrstSetClockRate(&cpu_ses, max_hz);
    clkrstGetClockRate(&cpu_ses, &now_hz);
  }
  clkrstCloseSession(&cpu_ses);
  const uint32_t gpu_mhz = ReadClockMHz(PcvModuleId_GPU);
  BootTrace("[boot] BUILD_V42 CLOCKS: CPU %u->%u MHz (max=%u MHz, rates=%d, rc=0x%X), GPU %u MHz (unchanged)",
            cur_hz / 1000000u, now_hz / 1000000u, max_hz / 1000000u, count, set_rc, gpu_mhz);
}

extern "C" void Switch2ReportPerfFrame(uint64_t gpu_refresh_us, uint64_t draws, uint64_t resolves,
                                       uint64_t reval_pages, uint64_t uploads, uint64_t pipes_ok,
                                       uint64_t pipes_fail, uint64_t vtx_unpoison) {
  static uint64_t s_win_start_ms = 0;
  static uint64_t s_prev_frame_us = 0;
  static uint32_t s_frame_us[512];
  static uint32_t s_frames = 0;
  static uint64_t s_gpu_us_sum = 0;
  static uint64_t s_prev_draws = 0, s_prev_resolves = 0, s_prev_reval = 0, s_prev_uploads = 0;
  static uint64_t s_prev_pipes = 0;
  static uint32_t s_prev_xma_ok = 0, s_prev_xma_err = 0;

  const uint64_t freq = armGetSystemTickFreq();
  const uint64_t tick = armGetSystemTick();
  const uint64_t now_us = freq ? (tick * 1000000ULL) / freq : 0ULL;
  const uint64_t now_ms = now_us / 1000ULL;

  if (s_win_start_ms == 0) {
    s_win_start_ms = now_ms;
    s_prev_frame_us = now_us;
    s_prev_draws = draws;
    s_prev_resolves = resolves;
    s_prev_reval = reval_pages;
    s_prev_uploads = uploads;
    s_prev_pipes = pipes_ok;
    s_prev_xma_ok = g_xma_ok.load(std::memory_order_relaxed);
    s_prev_xma_err = g_xma_err.load(std::memory_order_relaxed);
    return;
  }

  static uint64_t s_frame_num = 0;
  static uint64_t s_f_draws = 0, s_f_res = 0, s_f_upl = 0, s_f_reval = 0;
  const uint64_t dt_us = (now_us >= s_prev_frame_us) ? (now_us - s_prev_frame_us) : 0ULL;
  s_prev_frame_us = now_us;
  ++s_frame_num;
  const uint64_t fw_t = g_frame_wait_ticks.exchange(0, std::memory_order_relaxed);
  const uint64_t fd_t = g_frame_draw_ticks.exchange(0, std::memory_order_relaxed);
  const double fw_ms = freq ? (static_cast<double>(fw_t) * 1000.0 / static_cast<double>(freq)) : 0.0;
  const double fd_ms = freq ? (static_cast<double>(fd_t) * 1000.0 / static_cast<double>(freq)) : 0.0;
  const double dt_ms = static_cast<double>(dt_us) / 1000.0;
  Switch2BlackboxRecord("%sF#%llu dt=%.1f wait=%.1f draw=%.1f d=%llu r=%llu u=%llu rv=%llu",
                        (dt_ms >= 90.0 || fw_ms >= 55.0) ? "STALL " : "",
                        static_cast<unsigned long long>(s_frame_num), dt_ms, fw_ms, fd_ms,
                        static_cast<unsigned long long>(draws - s_f_draws),
                        static_cast<unsigned long long>(resolves - s_f_res),
                        static_cast<unsigned long long>(uploads - s_f_upl),
                        static_cast<unsigned long long>(reval_pages - s_f_reval));
  s_f_draws = draws;
  s_f_res = resolves;
  s_f_upl = uploads;
  s_f_reval = reval_pages;
  if (s_frames < 512) {
    s_frame_us[s_frames] = static_cast<uint32_t>(dt_us > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : dt_us);
  }
  ++s_frames;
  s_gpu_us_sum += gpu_refresh_us;

  const uint64_t win_ms = now_ms - s_win_start_ms;
  if (win_ms < 5000ULL) return;

  // Re-apply CPU clock if Horizon reset it (HOME menu / dock / sleep)
  uint32_t cpu_mhz = 0;
  if (g_clkrst_ready && g_cpu_target_hz) {
    ClkrstSession ses{};
    if (R_SUCCEEDED(clkrstOpenSession(&ses, PcvModuleId_CpuBus, 3))) {
      u32 cur = 0;
      clkrstGetClockRate(&ses, &cur);
      if (cur != g_cpu_target_hz) {
        clkrstSetClockRate(&ses, g_cpu_target_hz);
        clkrstGetClockRate(&ses, &cur);
      }
      cpu_mhz = cur / 1000000u;
      clkrstCloseSession(&ses);
    }
  }
  const uint32_t gpu_mhz = ReadClockMHz(PcvModuleId_GPU);

  const uint32_t n = s_frames < 512 ? s_frames : 512;
  // Simple insertion sort for p95 (n <= 512, runs once every 5s)
  for (uint32_t i = 1; i < n; ++i) {
    uint32_t key = s_frame_us[i];
    uint32_t j = i;
    while (j > 0 && s_frame_us[j - 1] > key) {
      s_frame_us[j] = s_frame_us[j - 1];
      --j;
    }
    s_frame_us[j] = key;
  }
  const double fps = win_ms ? (static_cast<double>(s_frames) * 1000.0 / static_cast<double>(win_ms)) : 0.0;
  const double avg_ms = s_frames ? (static_cast<double>(win_ms) / static_cast<double>(s_frames)) : 0.0;
  const double p95_ms = n ? (static_cast<double>(s_frame_us[(n * 95u) / 100u]) / 1000.0) : 0.0;
  const double gpu_ms = s_frames ? (static_cast<double>(s_gpu_us_sum) / (static_cast<double>(s_frames) * 1000.0)) : 0.0;

  const uint32_t cur_xma_ok = g_xma_ok.load(std::memory_order_relaxed);
  const uint32_t cur_xma_err = g_xma_err.load(std::memory_order_relaxed);
  const uint64_t t_draw = g_prof_ticks[0].exchange(0, std::memory_order_relaxed);
  const uint64_t t_res  = g_prof_ticks[1].exchange(0, std::memory_order_relaxed);
  const uint64_t t_upl  = g_prof_ticks[2].exchange(0, std::memory_order_relaxed);
  const uint64_t t_sub  = g_prof_ticks[3].exchange(0, std::memory_order_relaxed);
  const uint64_t t_fwait = g_prof_ticks[4].exchange(0, std::memory_order_relaxed);
  const uint64_t t_rwait = g_prof_ticks[5].exchange(0, std::memory_order_relaxed);
  const uint32_t ph_skip   = g_prof_ph_skip.exchange(0, std::memory_order_relaxed);
  const uint32_t inv_fetch = g_prof_inv_fetch.exchange(0, std::memory_order_relaxed);
  const uint32_t xfer_kept = g_prof_xfer_kept.exchange(0, std::memory_order_relaxed);
  const uint32_t xfer_skip = g_prof_xfer_skip.exchange(0, std::memory_order_relaxed);
  const uint32_t rclr_cnt  = g_prof_rclr.exchange(0, std::memory_order_relaxed);
  const uint32_t dr_ok     = g_prof_dr_ok.exchange(0, std::memory_order_relaxed);
  const uint32_t dr_fb     = g_prof_dr_fb.exchange(0, std::memory_order_relaxed);
  const uint32_t dclr_cnt  = g_prof_dclr.exchange(0, std::memory_order_relaxed);
  const uint32_t dops_cnt  = g_prof_dops.exchange(0, std::memory_order_relaxed);
  const uint64_t gbusy_ns  = g_gpu_busy_ns.exchange(0, std::memory_order_relaxed);
  const uint32_t gbusy_sub = g_gpu_busy_subs.exchange(0, std::memory_order_relaxed);
  const double gframe_ms   = s_frames ? (static_cast<double>(gbusy_ns) / (1000000.0 * static_cast<double>(s_frames))) : 0.0;
  const uint32_t bkt_n     = g_gpu_bkt_frames.exchange(0, std::memory_order_relaxed);
  const double bkt_scale   = s_frames ? (1.0 / (1000000.0 * static_cast<double>(s_frames))) : 0.0;
  const double g_drw   = static_cast<double>(g_gpu_bkt_ns[0].exchange(0, std::memory_order_relaxed)) * bkt_scale;
  const double g_xfr   = static_cast<double>(g_gpu_bkt_ns[1].exchange(0, std::memory_order_relaxed)) * bkt_scale;
  const double g_rf    = static_cast<double>(g_gpu_bkt_ns[2].exchange(0, std::memory_order_relaxed)) * bkt_scale;
  const double g_rfb   = static_cast<double>(g_gpu_bkt_ns[3].exchange(0, std::memory_order_relaxed)) * bkt_scale;
  const double g_clr   = static_cast<double>(g_gpu_bkt_ns[4].exchange(0, std::memory_order_relaxed)) * bkt_scale;
  const double g_rcopy = static_cast<double>(g_gpu_bkt_ns[5].exchange(0, std::memory_order_relaxed)) * bkt_scale;
  const double g_tex   = static_cast<double>(g_gpu_bkt_ns[6].exchange(0, std::memory_order_relaxed)) * bkt_scale;
  const uint32_t g_ovf = g_gpu_bkt_ovf.exchange(0, std::memory_order_relaxed);
  char gput_buf[224];
  if (bkt_n || gbusy_sub) {
    std::snprintf(gput_buf, sizeof(gput_buf),
                  "gpu_ts=%.1fms(%us) bkt7=%.1f(drw=%.1f xfr=%.1f rfast=%.1f rfb=%.1f clr=%.1f rcopy=%.1f tex=%.1f ovf=%u)",
                  gframe_ms, gbusy_sub, g_drw + g_xfr + g_rf + g_rfb + g_clr + g_rcopy + g_tex,
                  g_drw, g_xfr, g_rf, g_rfb, g_clr, g_rcopy, g_tex, g_ovf);
  } else {
    std::snprintf(gput_buf, sizeof(gput_buf), "na");
  }
  const double to_ms_per_frame = (freq && s_frames) ? (1000.0 / (static_cast<double>(freq) * static_cast<double>(s_frames))) : 0.0;

  const uint32_t r2t_frag = g_prof_r2t_frag.exchange(0, std::memory_order_relaxed);
  const uint32_t r2t_copy = g_prof_r2t_copy.exchange(0, std::memory_order_relaxed);
  const uint32_t r2t_flush = g_prof_r2t_flush.exchange(0, std::memory_order_relaxed);
  const uint32_t r2tm0 = g_prof_r2t_miss[0].exchange(0, std::memory_order_relaxed);
  const uint32_t r2tm1 = g_prof_r2t_miss[1].exchange(0, std::memory_order_relaxed);
  const uint32_t r2tm2 = g_prof_r2t_miss[2].exchange(0, std::memory_order_relaxed);
  const uint32_t r2tm3 = g_prof_r2t_miss[3].exchange(0, std::memory_order_relaxed);
  const uint32_t r2tm4 = g_prof_r2t_miss[4].exchange(0, std::memory_order_relaxed);
  const uint32_t bar_orig = g_prof_bar_orig.exchange(0, std::memory_order_relaxed);
  const uint32_t bar_emit = g_prof_bar_emit.exchange(0, std::memory_order_relaxed);
  BootTrace("[boot] BUILD_V47 PERF: fps=%.1f avg=%.1fms p95=%.1fms fg=%d/%.1fms fsr=%d cap=%d fwait=%.1f rwait=%.1f draw=%.1f res=%.1f upl=%.1f sub=%.1f cpu_swap=%.1f cpu=%uMHz gpumhz=%uMHz draws=%llu resolves=%llu reval=%llu uploads=%llu vtx_unpoison=%llu pipes=%llu(+%llu/fail=%llu) ph=%u inv=%u xfers=%u/%u dr=%u/%u r2t=%u/%u/%u r2tm=%u/%u/%u/%u/%u bar=%u/%u rclr=%u/%u dops=%u %s xma=%u/%u",
            fps, avg_ms, p95_ms, g_fg_active.load(std::memory_order_relaxed), static_cast<double>(g_fg_last_us.load(std::memory_order_relaxed)) * 0.001, g_fsr_enabled.load(std::memory_order_relaxed), g_fps_cap_mode.load(std::memory_order_relaxed),
            static_cast<double>(t_fwait) * to_ms_per_frame,
            static_cast<double>(t_rwait) * to_ms_per_frame,
            static_cast<double>(t_draw) * to_ms_per_frame,
            static_cast<double>(t_res) * to_ms_per_frame,
            static_cast<double>(t_upl) * to_ms_per_frame,
            static_cast<double>(t_sub) * to_ms_per_frame,
            gpu_ms, cpu_mhz, gpu_mhz,
            static_cast<unsigned long long>(draws - s_prev_draws),
            static_cast<unsigned long long>(resolves - s_prev_resolves),
            static_cast<unsigned long long>(reval_pages - s_prev_reval),
            static_cast<unsigned long long>(uploads - s_prev_uploads),
            static_cast<unsigned long long>(vtx_unpoison),
            static_cast<unsigned long long>(pipes_ok),
            static_cast<unsigned long long>(pipes_ok - s_prev_pipes),
            static_cast<unsigned long long>(pipes_fail),
            ph_skip, inv_fetch, xfer_kept, xfer_skip, dr_ok, dr_fb, r2t_frag, r2t_copy, r2t_flush, r2tm0, r2tm1, r2tm2, r2tm3, r2tm4, bar_orig, bar_emit, rclr_cnt, dclr_cnt, dops_cnt, gput_buf,
            cur_xma_ok - s_prev_xma_ok,
            cur_xma_err - s_prev_xma_err);

  {
    const uint64_t ql_ticks = g_qlock_wait_ticks.exchange(0, std::memory_order_relaxed);
    const uint32_t ql_acqs  = g_qlock_acqs.exchange(0, std::memory_order_relaxed);
    const uint64_t vk_sub_t = g_vk_submit_ticks.exchange(0, std::memory_order_relaxed);
    const uint32_t vk_sub_n = g_vk_submits.exchange(0, std::memory_order_relaxed);
    const uint64_t p_acq_t  = g_pres_acq_ticks.exchange(0, std::memory_order_relaxed);
    const uint64_t p_fsr_t  = g_pres_fsr_ticks.exchange(0, std::memory_order_relaxed);
    const uint64_t p_prs_t  = g_pres_prs_ticks.exchange(0, std::memory_order_relaxed);
    const uint32_t p_phys   = g_pres_phys_frames.exchange(0, std::memory_order_relaxed);
    const uint32_t p_tot    = g_pres_total_presents.exchange(0, std::memory_order_relaxed);
    const uint64_t res_fb   = g_res_fast_bytes.exchange(0, std::memory_order_relaxed);
    const uint64_t res_fbb  = g_res_fb_bytes.exchange(0, std::memory_order_relaxed);
    const uint32_t res_rb   = g_res_cpu_rb.exchange(0, std::memory_order_relaxed);
    uint64_t io_hits = 0, io_misses = 0, io_hb = 0, io_mb = 0, io_dir = 0;
    Switch2GetIoCacheStats(&io_hits, &io_misses, &io_hb, &io_mb, &io_dir);
    uint64_t pth_req = 0, pth_reap = 0;
    Switch2GetPthreadDetachStats(&pth_req, &pth_reap);
    BootTrace("[boot] BUILD_V47 AUDIT: swap_id=%llu pres=%u/%u(acq=%.2f fsr=%.2f prs=%.2f) qlock=%.2fms(%u) vksub=%.2fms(%u) msaa_rt(1x=%u 2x_ok=%u 2x_fb4=%u 4x=%u) res_kb(fast=%llu fb=%llu rb=%u) io(hit=%llu/%lluKB miss=%llu/%lluKB dir=%llu) pth_det=%llu/%llu",
              static_cast<unsigned long long>(g_swap_id.load(std::memory_order_relaxed)),
              p_phys, p_tot,
              static_cast<double>(p_acq_t) * to_ms_per_frame,
              static_cast<double>(p_fsr_t) * to_ms_per_frame,
              static_cast<double>(p_prs_t) * to_ms_per_frame,
              static_cast<double>(ql_ticks) * to_ms_per_frame, ql_acqs,
              static_cast<double>(vk_sub_t) * to_ms_per_frame, vk_sub_n,
              g_msaa_rt_1x.load(std::memory_order_relaxed),
              g_msaa_rt_2x_ok.load(std::memory_order_relaxed),
              g_msaa_rt_2x_fb4.load(std::memory_order_relaxed),
              g_msaa_rt_4x.load(std::memory_order_relaxed),
              static_cast<unsigned long long>(res_fb / 1024ull),
              static_cast<unsigned long long>(res_fbb / 1024ull),
              res_rb,
              static_cast<unsigned long long>(io_hits),
              static_cast<unsigned long long>(io_hb / 1024ull),
              static_cast<unsigned long long>(io_misses),
              static_cast<unsigned long long>(io_mb / 1024ull),
              static_cast<unsigned long long>(io_dir),
              static_cast<unsigned long long>(pth_req),
              static_cast<unsigned long long>(pth_reap));
  }
  s_win_start_ms = now_ms;
  s_frames = 0;
  s_gpu_us_sum = 0;
  s_prev_draws = draws;
  s_prev_resolves = resolves;
  s_prev_reval = reval_pages;
  s_prev_uploads = uploads;
  s_prev_pipes = pipes_ok;
  s_prev_xma_ok = cur_xma_ok;
  s_prev_xma_err = cur_xma_err;
}
