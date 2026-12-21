// Switch 2 (Horizon OS / libounce) POSIX & glslang OSDependent shims
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <sys/types.h>
#include <pwd.h>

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

#include <unistd.h>
namespace {
// BUILD_V41: per-fd striped locks instead of one global mutex, so reads of different
// files (archives, video) no longer serialize behind each other.
constexpr size_t kFdLocks = 64;
std::mutex g_pread_pwrite_locks[kFdLocks];
std::mutex& FdLock(int fd) {
  return g_pread_pwrite_locks[static_cast<unsigned>(fd) % kFdLocks];
}
}
extern "C" {
ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
  std::lock_guard<std::mutex> lock(FdLock(fd));
  const off_t cur = lseek(fd, 0, SEEK_CUR);
  if (cur == static_cast<off_t>(-1)) return -1;
  if (lseek(fd, offset, SEEK_SET) == static_cast<off_t>(-1)) return -1;
  const ssize_t n = read(fd, buf, count);
  const int saved = errno;
  lseek(fd, cur, SEEK_SET);
  errno = saved;
  return n;
}
ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
  std::lock_guard<std::mutex> lock(FdLock(fd));
  const off_t cur = lseek(fd, 0, SEEK_CUR);
  if (cur == static_cast<off_t>(-1)) return -1;
  if (lseek(fd, offset, SEEK_SET) == static_cast<off_t>(-1)) return -1;
  const ssize_t n = write(fd, buf, count);
  const int saved = errno;
  lseek(fd, cur, SEEK_SET);
  errno = saved;
  return n;
}
}

#include <cstdio>
#include <string_view>
#include <rex/platform/exception_handler.h>

namespace rex::platform {
void ExceptionHandler::Install(Handler, void*) {}
void ExceptionHandler::Uninstall(Handler, void*) {}
}  // namespace rex::platform

// BUILD_V11: libounce's pthread_detach returns ENOSYS (88). std::thread::detach() and
// rexglue thread teardown then throw std::system_error. Treat detach as success.
extern "C" int __wrap_pthread_detach(pthread_t) { return 0; }
