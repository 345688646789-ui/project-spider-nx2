// Switch 2 (Horizon OS / libounce) POSIX & glslang OSDependent shims
// BUILD_V47:
// - Per-fd lock table (1024 direct slots, zero fd % 64 collisions)
// - Safe 128 KiB read-ahead cache for read-only (O_RDONLY) regular files
//   with close()/pwrite() invalidation, exact EOF/short-read/EBADF/SEEK_CUR semantics
// - Real background reaper thread for __wrap_pthread_detach() calling pthread_join()
//   so detached threads release Horizon OS handles, stacks, and TLS instead of leaking.

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// 1. glslang OSDependent (thread-safe via std::mutex + pthread_key_t)
namespace glslang {
namespace {
std::mutex g_glslang_lock;
}
void InitGlobalLock() {}
void GetGlobalLock() { g_glslang_lock.lock(); }
void ReleaseGlobalLock() { g_glslang_lock.unlock(); }

using OS_TLSIndex = void*;
OS_TLSIndex OS_AllocTLSIndex() {
  auto* key = new pthread_key_t{};
  if (pthread_key_create(key, nullptr) != 0) {
    delete key;
    return nullptr;
  }
  return static_cast<void*>(key);
}
void* OS_GetTLSValue(OS_TLSIndex index) {
  if (!index) return nullptr;
  return pthread_getspecific(*static_cast<pthread_key_t*>(index));
}
bool OS_SetTLSValue(OS_TLSIndex index, void* value) {
  if (!index) return false;
  return pthread_setspecific(*static_cast<pthread_key_t*>(index), value) == 0;
}
}  // namespace glslang

// 2. POSIX stubs for functions not provided by newlib/libounce
extern "C" {

int flock(int, int) { return 0; }
int pipe(int[2]) { errno = ENOSYS; return -1; }
pid_t setsid(void) { errno = ENOSYS; return -1; }
pid_t waitpid(pid_t, int*, int) { errno = ENOSYS; return -1; }
int execv(const char*, char* const[]) { errno = ENOSYS; return -1; }
int execvp(const char*, char* const[]) { errno = ENOSYS; return -1; }
int pthread_kill(pthread_t, int) { return 0; }
int pthread_setname_np(pthread_t, const char*) { return 0; }

int getpwuid_r(uid_t, struct passwd*, char*, size_t, struct passwd** result) {
  if (result) *result = nullptr;
  return ENOENT;
}

// Minimal iconv stub (FFmpeg links iconv optionally for subtitle charsets)
using iconv_t = void*;
iconv_t iconv_open(const char*, const char*) {
  errno = EINVAL;
  return reinterpret_cast<iconv_t>(-1);
}
size_t iconv(iconv_t, char**, size_t*, char**, size_t*) {
  errno = EINVAL;
  return static_cast<size_t>(-1);
}
int iconv_close(iconv_t) { return 0; }

}  // extern "C"

// 3. Per-fd lock table + 128 KiB read-ahead cache for O_RDONLY regular files
namespace {

constexpr size_t kMaxDirectFds = 1024;
constexpr size_t kFallbackLocks = 64;
constexpr size_t kReadAheadBytes = 128u * 1024u;
constexpr size_t kMaxCachedSlots = 16;  // Cap total cache RAM at 2 MiB (16 * 128 KiB)

struct FdCacheSlot {
  std::mutex mtx;
  uint8_t* buf = nullptr;
  off_t buf_off = 0;
  size_t buf_len = 0;
  int8_t cacheable = 0;  // 0 = unknown, 1 = O_RDONLY regular file, -1 = non-cacheable
};

FdCacheSlot g_fd_slots[kMaxDirectFds];
std::mutex g_fallback_locks[kFallbackLocks];
std::atomic<uint32_t> g_active_buf_count{0};

std::atomic<uint64_t> g_io_cache_hits{0};
std::atomic<uint64_t> g_io_cache_misses{0};
std::atomic<uint64_t> g_io_cache_hit_bytes{0};
std::atomic<uint64_t> g_io_cache_miss_bytes{0};
std::atomic<uint64_t> g_io_direct_reads{0};

void InvalidateSlotLocked(FdCacheSlot& slot, bool reset_cacheable) {
  slot.buf_off = 0;
  slot.buf_len = 0;
  if (reset_cacheable) {
    slot.cacheable = 0;
  }
}

bool CheckCacheableLocked(int fd, FdCacheSlot& slot) {
  if (slot.cacheable != 0) {
    return slot.cacheable > 0;
  }
  const int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY) {
    slot.cacheable = -1;
    return false;
  }
  struct stat st{};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    slot.cacheable = -1;
    return false;
  }
  slot.cacheable = 1;
  return true;
}

ssize_t RawPreadUnlocked(int fd, void* buf, size_t count, off_t offset) {
  const off_t cur = lseek(fd, 0, SEEK_CUR);
  if (cur == static_cast<off_t>(-1)) return -1;
  if (lseek(fd, offset, SEEK_SET) == static_cast<off_t>(-1)) return -1;
  const ssize_t n = read(fd, buf, count);
  const int saved = errno;
  lseek(fd, cur, SEEK_SET);
  errno = saved;
  return n;
}

}  // namespace

extern "C" {

int __real_close(int fd);

int __wrap_close(int fd) {
  if (fd >= 0 && static_cast<size_t>(fd) < kMaxDirectFds) {
    FdCacheSlot& slot = g_fd_slots[fd];
    std::lock_guard<std::mutex> lock(slot.mtx);
    InvalidateSlotLocked(slot, /*reset_cacheable=*/true);
  }
  return __real_close(fd);
}

ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
  if (fd < 0 || offset < 0) {
    errno = (fd < 0) ? EBADF : EINVAL;
    return -1;
  }
  if (static_cast<size_t>(fd) >= kMaxDirectFds) {
    std::lock_guard<std::mutex> lock(g_fallback_locks[static_cast<unsigned>(fd) % kFallbackLocks]);
    g_io_direct_reads.fetch_add(1, std::memory_order_relaxed);
    return RawPreadUnlocked(fd, buf, count, offset);
  }

  FdCacheSlot& slot = g_fd_slots[fd];
  std::lock_guard<std::mutex> lock(slot.mtx);

  if (count == 0) {
    // Preserve exact EBADF / ESPIPE validation for zero-byte pread.
    const off_t cur = lseek(fd, 0, SEEK_CUR);
    return (cur == static_cast<off_t>(-1)) ? -1 : 0;
  }

  // Large reads (> 128 KiB) already coalesce well; bypass cache directly.
  if (count > kReadAheadBytes || !CheckCacheableLocked(fd, slot)) {
    g_io_direct_reads.fetch_add(1, std::memory_order_relaxed);
    return RawPreadUnlocked(fd, buf, count, offset);
  }

  // Fast path: full hit inside the 128 KiB window (zero syscalls, file offset untouched).
  if (slot.buf && slot.buf_len > 0 && offset >= slot.buf_off &&
      static_cast<uint64_t>(offset - slot.buf_off) + count <= slot.buf_len) {
    const size_t rel = static_cast<size_t>(offset - slot.buf_off);
    std::memcpy(buf, slot.buf + rel, count);
    g_io_cache_hits.fetch_add(1, std::memory_order_relaxed);
    g_io_cache_hit_bytes.fetch_add(count, std::memory_order_relaxed);
    return static_cast<ssize_t>(count);
  }

  // Ensure a 128 KiB buffer is allocated for this slot (respecting 2 MiB global budget).
  if (!slot.buf) {
    uint32_t cur_cnt = g_active_buf_count.load(std::memory_order_relaxed);
    while (cur_cnt < kMaxCachedSlots &&
           !g_active_buf_count.compare_exchange_weak(cur_cnt, cur_cnt + 1, std::memory_order_relaxed)) {
    }
    if (cur_cnt < kMaxCachedSlots) {
      slot.buf = static_cast<uint8_t*>(std::malloc(kReadAheadBytes));
      if (!slot.buf) {
        g_active_buf_count.fetch_sub(1, std::memory_order_relaxed);
      }
    }
  }

  if (!slot.buf) {
    g_io_direct_reads.fetch_add(1, std::memory_order_relaxed);
    return RawPreadUnlocked(fd, buf, count, offset);
  }

  // Cache miss: refill 128 KiB starting at 4 KiB-aligned offset <= offset (or offset if aligned
  // window would not cover count).
  off_t aligned_off = offset & ~static_cast<off_t>(4095);
  if (static_cast<uint64_t>(offset - aligned_off) + count > kReadAheadBytes) {
    aligned_off = offset;
  }

  const off_t cur = lseek(fd, 0, SEEK_CUR);
  if (cur == static_cast<off_t>(-1)) return -1;
  if (lseek(fd, aligned_off, SEEK_SET) == static_cast<off_t>(-1)) {
    const int saved = errno;
    lseek(fd, cur, SEEK_SET);
    errno = saved;
    return -1;
  }

  size_t total_read = 0;
  int read_err = 0;
  while (total_read < kReadAheadBytes) {
    const ssize_t n = read(fd, slot.buf + total_read, kReadAheadBytes - total_read);
    if (n > 0) {
      total_read += static_cast<size_t>(n);
      // One full syscall read that already covers the caller's request is enough if short.
      if (total_read >= static_cast<size_t>(offset - aligned_off) + count && n < 4096) {
        break;
      }
    } else if (n == 0) {
      break;  // EOF
    } else {
      if (errno == EINTR) continue;
      read_err = errno;
      break;
    }
  }
  lseek(fd, cur, SEEK_SET);

  if (total_read == 0 && read_err != 0) {
    slot.buf_off = 0;
    slot.buf_len = 0;
    errno = read_err;
    return -1;
  }

  slot.buf_off = aligned_off;
  slot.buf_len = total_read;
  g_io_cache_misses.fetch_add(1, std::memory_order_relaxed);
  g_io_cache_miss_bytes.fetch_add(total_read, std::memory_order_relaxed);

  const size_t rel = static_cast<size_t>(offset - aligned_off);
  if (rel >= total_read) {
    return 0;  // Exact EOF
  }
  const size_t avail = total_read - rel;
  const size_t to_copy = (count < avail) ? count : avail;
  std::memcpy(buf, slot.buf + rel, to_copy);
  return static_cast<ssize_t>(to_copy);
}

ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
  if (fd < 0 || offset < 0) {
    errno = (fd < 0) ? EBADF : EINVAL;
    return -1;
  }
  if (static_cast<size_t>(fd) < kMaxDirectFds) {
    FdCacheSlot& slot = g_fd_slots[fd];
    std::lock_guard<std::mutex> lock(slot.mtx);
    InvalidateSlotLocked(slot, /*reset_cacheable=*/false);
    slot.cacheable = -1;
    const off_t cur = lseek(fd, 0, SEEK_CUR);
    if (cur == static_cast<off_t>(-1)) return -1;
    if (lseek(fd, offset, SEEK_SET) == static_cast<off_t>(-1)) return -1;
    const ssize_t n = write(fd, buf, count);
    const int saved = errno;
    lseek(fd, cur, SEEK_SET);
    errno = saved;
    return n;
  }
  std::lock_guard<std::mutex> lock(g_fallback_locks[static_cast<unsigned>(fd) % kFallbackLocks]);
  const off_t cur = lseek(fd, 0, SEEK_CUR);
  if (cur == static_cast<off_t>(-1)) return -1;
  if (lseek(fd, offset, SEEK_SET) == static_cast<off_t>(-1)) return -1;
  const ssize_t n = write(fd, buf, count);
  const int saved = errno;
  lseek(fd, cur, SEEK_SET);
  errno = saved;
  return n;
}

void Switch2GetIoCacheStats(uint64_t* hits, uint64_t* misses,
                            uint64_t* hit_bytes, uint64_t* miss_bytes,
                            uint64_t* direct_reads) {
  if (hits) *hits = g_io_cache_hits.exchange(0, std::memory_order_relaxed);
  if (misses) *misses = g_io_cache_misses.exchange(0, std::memory_order_relaxed);
  if (hit_bytes) *hit_bytes = g_io_cache_hit_bytes.exchange(0, std::memory_order_relaxed);
  if (miss_bytes) *miss_bytes = g_io_cache_miss_bytes.exchange(0, std::memory_order_relaxed);
  if (direct_reads) *direct_reads = g_io_direct_reads.exchange(0, std::memory_order_relaxed);
}

}  // extern "C"

#include <cstdio>
#include <string_view>
#include <rex/platform/exception_handler.h>

namespace rex::platform {
void ExceptionHandler::Install(Handler, void*) {}
void ExceptionHandler::Uninstall(Handler, void*) {}
}  // namespace rex::platform

// 4. Real pthread_detach reaper for libounce (which lacks __syscall_thread_detach).
// Instead of returning 0 while leaking joinable Horizon OS threads & stacks,
// enqueue detached pthread_t handles to a single persistent lightweight reaper
// thread that calls pthread_join() to cleanly release each exited thread.
namespace {
std::mutex g_reaper_mtx;
std::condition_variable g_reaper_cv;
std::deque<pthread_t> g_reaper_queue;
bool g_reaper_started = false;
std::atomic<uint64_t> g_pthread_detach_req{0};
std::atomic<uint64_t> g_pthread_detach_reaped{0};

void* PthreadReaperMain(void*) {
  for (;;) {
    pthread_t tid{};
    {
      std::unique_lock<std::mutex> lock(g_reaper_mtx);
      g_reaper_cv.wait(lock, [] { return !g_reaper_queue.empty(); });
      tid = g_reaper_queue.front();
      g_reaper_queue.pop_front();
    }
    pthread_join(tid, nullptr);
    g_pthread_detach_reaped.fetch_add(1, std::memory_order_relaxed);
  }
  return nullptr;
}
}  // namespace

extern "C" int __wrap_pthread_detach(pthread_t tid) {
  g_pthread_detach_req.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(g_reaper_mtx);
  if (!g_reaper_started) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u * 1024u);
    pthread_t reaper_tid{};
    if (pthread_create(&reaper_tid, &attr, PthreadReaperMain, nullptr) == 0) {
      g_reaper_started = true;
    }
    pthread_attr_destroy(&attr);
  }
  // Avoid duplicate queueing of the same pthread_t
  for (const pthread_t& queued : g_reaper_queue) {
    if (pthread_equal(queued, tid)) {
      return 0;
    }
  }
  g_reaper_queue.push_back(tid);
  g_reaper_cv.notify_one();
  return 0;
}

extern "C" void Switch2GetPthreadDetachStats(uint64_t* req, uint64_t* reaped) {
  if (req) *req = g_pthread_detach_req.load(std::memory_order_relaxed);
  if (reaped) *reaped = g_pthread_detach_reaped.load(std::memory_order_relaxed);
}
