// SPDX-License-Identifier: GPL-2.0-or-later
// The port's entry: the launcher, then the game prepared, relocated, patched and run.
// Unsupported PS4 imports stop the game with a log line.
#include <switch.h>
#include <cpu/bbcpu.h>

#include "boot_stage.h"
#include "relocate.h"
#include "import_names.h"
#include "patch_apply.h"
#include "bb_user_mods.h"
#include "guest_memory.h"
#include "heap_guest.h"
#include "bb_switch_cpu.h"
#include "bb_switch_thread.h"
#include "bb_leave.h"
#include "bb_switch_hle.h"
#include "sm_switch_hle.h"
#include "bb_nid.h"
#include "bb_switch_file.h"
#include "bb_switch_ps4mem.h"
#include "bb_switch_pad.h"
#include "bb_switch_atrac9.h"
#include "bb_switch_sync.h"
#include "crash_report.h"
#include "../../online/bb_switch_online.h"
extern const char bb_build_label[];
#include "bb_switch_gpu_memory.h"
#include "bb_guest_copy.h"
#include "bb_switch_kernel_sync.h"
#include "bb_switch_audio.h"
#include "bb_switch_avplayer.h"
#include "bb_switch_bbgpu.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <dirent.h>
#include <setjmp.h>
#include <unistd.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/iosupport.h>

// The port's one folder: the NRO, config.ini, the game (its title ID folder), saves and user data (user),
// logs, and the developer's test switches (dev).
#define BB_DIR "sdmc:/switch/sm_ps4"
#define SM_NAND_GAME_DIR "user:/project_spider/sm_ps4"
static bool g_user_nand_mounted = false;
static char game_dir[256] = SM_NAND_GAME_DIR;

static void report(const char *format, ...);

static void sm_mount_user_nand(void)
{
    // STRICT NAND SAFETY: Mount ONLY FsBisPartitionId_User, read ONLY user:/project_spider/sm_ps4.
    FsFileSystem user_fs;
    memset(&user_fs, 0, sizeof(user_fs));
    Result rc = fsOpenBisFileSystem(&user_fs, FsBisPartitionId_User, "");
    if (R_SUCCEEDED(rc)) {
        if (fsdevMountDevice("user", user_fs) != -1) {
            g_user_nand_mounted = true;
            report("NAND: mounted user:/ (FsBisPartitionId_User) for %s\n", SM_NAND_GAME_DIR);
        } else {
            fsFsClose(&user_fs);
            report("NAND: fsdevMountDevice(\"user\") failed\n");
        }
    } else {
        report("NAND: fsOpenBisFileSystem(User) failed: 0x%08x\n", (unsigned)rc);
    }
}

static void sm_unmount_user_nand(void)
{
    if (g_user_nand_mounted) {
        fsdevUnmountDevice("user");
        g_user_nand_mounted = false;
    }
}

static int sm_has_game_at(const char *dir)
{
    char p1[320], p2[320];
    struct stat st;
    snprintf(p1, sizeof(p1), "%s/eboot.bin", dir);
    snprintf(p2, sizeof(p2), "%s/asset_archive/toc", dir);
    return (!stat(p1, &st) && S_ISREG(st.st_mode)) ||
           (!stat(p2, &st) && S_ISREG(st.st_mode));
}

static void find_game_dir(void)
{
    if (g_user_nand_mounted && sm_has_game_at(SM_NAND_GAME_DIR)) {
        snprintf(game_dir, sizeof(game_dir), "%s", SM_NAND_GAME_DIR);
        report("Game root: NAND %s\n", game_dir);
        return;
    }
    const char *fallbacks[] = { BB_DIR, BB_DIR "/CUSA11995" };
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(*fallbacks); ++i) {
        if (sm_has_game_at(fallbacks[i])) {
            snprintf(game_dir, sizeof(game_dir), "%s", fallbacks[i]);
            report("Game root: SD fallback %s\n", game_dir);
            return;
        }
    }
    snprintf(game_dir, sizeof(game_dir), "%s", g_user_nand_mounted ? SM_NAND_GAME_DIR : BB_DIR);
    report("WARN: eboot.bin / asset_archive/toc not found yet; using %s\n", game_dir);
}
#define GAME_DIR game_dir

// A string value of a param.sfo (`out` empty when the file or key is missing or damaged).
static void sfo_string(const char *path, const char *key, char *out, size_t size)
{
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    unsigned char b[16384]; // a param.sfo is a few KiB
    const size_t n = fread(b, 1, sizeof(b), f);
    fclose(f);
    if (n < 20 || memcmp(b, "\0PSF", 4))
        return;
    uint32_t keys, data, count;
    memcpy(&keys, b + 8, 4);
    memcpy(&data, b + 12, 4);
    memcpy(&count, b + 16, 4);
    if (keys < 20 || keys > data || data > n || count > (keys - 20) / 16)
        return;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *e = b + 20 + 16 * i;
        uint16_t name, format;
        uint32_t len, off;
        memcpy(&name, e, 2);
        memcpy(&format, e + 2, 2);
        memcpy(&len, e + 4, 4);
        memcpy(&off, e + 12, 4);
        if (keys + name >= data || !memchr(b + keys + name, 0, data - keys - name) ||
            strcmp((const char *)b + keys + name, key))
            continue;
        if ((format != 0x0204 && format != 0x0004) || off > n - data || len > n - data - off)
            return;
        const size_t copy = len < size ? len : size - 1;
        memcpy(out, b + data + off, copy);
        out[copy] = 0;
        return;
    }
}

// The game's own app parameters, kept from a start whose param.sfo was the game's, for a
// start where extracted DLC files replaced it ("BBGAME01", then sku and user parameters 1-4).
#define GAME_PROFILE_PATH BB_DIR "/user/game-profile.bin"
static int game_profile_io(uint32_t values[5], int write)
{
    FILE *f = fopen(GAME_PROFILE_PATH, write ? "wb" : "rb");
    if (!f)
        return -1;
    unsigned char b[28];
    int ok;
    if (write) {
        memcpy(b, "BBGAME01", 8);
        memcpy(b + 8, values, 20);
        ok = fwrite(b, 1, sizeof(b), f) == sizeof(b);
    } else {
        ok = fread(b, 1, sizeof(b), f) == sizeof(b) && !memcmp(b, "BBGAME01", 8);
        if (ok)
            memcpy(values, b + 8, 20);
    }
    return fclose(f) == 0 && ok ? 0 : -1;
}

// What extracted DLC files did to the game folder. The game never reads files from an
// add-on package: it only asks which add-ons are installed (sceAppContentGetAddcontInfoList),
// and The Old Hunters' data is in the game's own 1.09 files. So DLC files are not needed; the
// harm is an add-on's sce_sys/param.sfo copied over the game's, which takes away the game's app
// parameters. Then the ones saved from an earlier start are used. Other add-on folders are logged.
static void check_dlc_files(uint32_t *sku, uint32_t user_params[4])
{
    char sfo[sizeof(game_dir) + 32], category[8], content[48];
    snprintf(sfo, sizeof(sfo), "%s/sce_sys/param.sfo", GAME_DIR);
    sfo_string(sfo, "CATEGORY", category, sizeof(category));
    uint32_t values[5] = {*sku, user_params[0], user_params[1], user_params[2], user_params[3]};
    if (!strcmp(category, "ac")) {
        sfo_string(sfo, "CONTENT_ID", content, sizeof(content));
        report("DLC: %s/sce_sys/param.sfo belongs to an add-on (%s), not to the game: DLC files "
               "were copied over the game folder. They are not needed (The Old Hunters is in the "
               "game's own files); copy the game's own sce_sys folder back to be safe.\n",
               GAME_DIR, content[0] ? content : "no content id");
        uint32_t saved[5];
        if (!game_profile_io(saved, 0)) {
            *sku = saved[0];
            memcpy(user_params, saved + 1, 16);
            report("DLC: using the game's app parameters saved at an earlier start (1-4: %u %u %u %u)\n",
                   (unsigned)saved[1], (unsigned)saved[2], (unsigned)saved[3], (unsigned)saved[4]);
        } else {
            report("DLC: no saved app parameters from an earlier start; parameters 1-4 read as 0\n");
        }
    } else if (category[0]) {
        uint32_t saved[5];
        if (game_profile_io(saved, 0) || memcmp(saved, values, sizeof(values)))
            game_profile_io(values, 1);
        report("Game: %s category %s, app parameters 1-4: %u %u %u %u\n", GAME_DIR, category,
               (unsigned)values[1], (unsigned)values[2], (unsigned)values[3], (unsigned)values[4]);
    }
    // Add-on folders beside the game (BB_DIR/<folder>) or inside it (<game>/<folder>).
    const char *roots[2] = {BB_DIR, GAME_DIR};
    for (int r = 0; r < 2; ++r) {
        DIR *dir = opendir(roots[r]);
        if (!dir)
            continue;
        for (struct dirent *e; (e = readdir(dir));) {
            if (e->d_name[0] == '.' || !strcmp(e->d_name, "sce_sys"))
                continue;
            char path[768];
            snprintf(path, sizeof(path), "%s/%s/sce_sys/param.sfo", roots[r], e->d_name);
            sfo_string(path, "CATEGORY", category, sizeof(category));
            if (strcmp(category, "ac"))
                continue;
            sfo_string(path, "CONTENT_ID", content, sizeof(content));
            report("DLC: add-on files at %s/%s (%s); not needed, the game reads none of them\n",
                   roots[r], e->d_name, content[0] ? content : "no content id");
        }
        closedir(dir);
    }
}
#define LOGS_DIR BB_DIR "/logs"
#define LOG_PATH "sdmc:/switch/sm_ps4_log.txt"
#define PATCH_XML "romfs:/Bloodborne.xml"
// The player's settings (frame rate, render size, effects), one key = value a line.
#define SETTINGS_PATH BB_DIR "/config.ini"
#define PAGE_SIZE 0x1000u

static FILE *log_file;
static int log_fd = -1;
static const BbBoot *active_boot;
static _Thread_local bool console_thread;
static bool console_released; // the console framebuffer was handed to the renderer or the guest

// One writer for the SD diagnostic log: report(), stdout and every thread's stderr land in the
// same file, and each line lands whole and in order under this lock. Recursive so a fault report
// raised on a thread mid-write cannot self-deadlock.
static RMutex log_lock; // zeroed static storage == rmutexInit()
#define LOG_LOCK() rmutexLock(&log_lock)
#define LOG_UNLOCK() rmutexUnlock(&log_lock)

static void log_fd_write(const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(log_fd, p, n);
        if (w <= 0) break;
        p += w;
        n -= (size_t)w;
    }
}

#include <pthread.h>
// Lines wait in memory and the log thread writes them to SD every 50 ms: an SD write takes 1-4 ms,
// too long to hold the game or GPU threads. Everything that ends the process calls log_sync() first.
enum { LOG_RING = 1u << 19 };
static char log_ring[LOG_RING];
static uint64_t log_head, log_tail; // bytes put in and written out, under log_lock
static RMutex log_io_lock;          // the one writing to SD
static atomic_int log_thread_state; // 1 while the log thread runs
static pthread_t log_thread;

static bool log_drain_held(void)
{
    LOG_LOCK();
    const uint64_t head = log_head, tail = log_tail;
    LOG_UNLOCK();
    if (head == tail) return false;
    const size_t from = (size_t)(tail % LOG_RING), n = (size_t)(head - tail);
    const size_t first = n < LOG_RING - from ? n : LOG_RING - from;
    log_fd_write(log_ring + from, first);
    if (n > first) log_fd_write(log_ring, n - first);
    LOG_LOCK();
    log_tail = head;
    LOG_UNLOCK();
    return true;
}

static void log_sync(void)
{
    if (log_fd < 0) return;
    rmutexLock(&log_io_lock);
    if (log_drain_held()) (void)fsync(log_fd);
    rmutexUnlock(&log_io_lock);
}

static void log_sync_hard(void)
{
    fflush(stdout);
    fflush(stderr);
    if (log_fd < 0) return;
    rmutexLock(&log_io_lock);
    (void)log_drain_held();
    (void)fsync(log_fd);
    rmutexUnlock(&log_io_lock);
}

static void log_write(const char *p, size_t n)
{
    if (log_fd < 0) return;
    if (atomic_load_explicit(&log_thread_state, memory_order_acquire) == 1) {
        LOG_LOCK();
        if (log_head - log_tail + n <= LOG_RING) {
            const size_t at = (size_t)(log_head % LOG_RING);
            const size_t first = n < LOG_RING - at ? n : LOG_RING - at;
            memcpy(log_ring + at, p, first);
            memcpy(log_ring, p + first, n - first);
            log_head += n;
            LOG_UNLOCK();
            return;
        }
        LOG_UNLOCK();
    }
    // No log thread (yet or any more), or the buffer is full: here, after what waits.
    rmutexLock(&log_io_lock);
    log_drain_held();
    log_fd_write(p, n);
    rmutexUnlock(&log_io_lock);
}

static void *log_thread_main(void *arg)
{
    (void)arg;
    while (atomic_load(&log_thread_state) == 1) {
        svcSleepThread(50000000ull);
        log_sync();
    }
    return NULL;
}

static void log_thread_start(void)
{
    if (log_fd < 0) return;
    atomic_store(&log_thread_state, 1);
    if (pthread_create(&log_thread, NULL, log_thread_main, NULL)) atomic_store(&log_thread_state, 0);
    else atexit(log_sync);
}

static void log_thread_stop(void)
{
    if (atomic_exchange(&log_thread_state, 0) != 1) return;
    pthread_join(log_thread, NULL);
    log_sync();
}

// newlib writes an unbuffered stderr printf in several pieces (literal text and
// each conversion separately), so locking each write still let other threads'
// lines land mid-line. Each thread collects its own pieces here and hands the
// log one whole line at a time.
static _Thread_local char line_pending[1024];
static _Thread_local size_t line_pending_len;

// Every log line starts with the seconds since the log opened ("[  12.345] "),
// so a run shows where the load time goes.
static uint64_t log_start_ns;
static uint64_t log_now_ns(void)
{
    return armTicksToNs(armGetSystemTick());
}
static size_t log_stamp(char *out, size_t size)
{
    const uint64_t now = log_now_ns();
    uint64_t start = __atomic_load_n(&log_start_ns, __ATOMIC_RELAXED);
    if (!start) {
        uint64_t expected = 0;
        __atomic_compare_exchange_n(&log_start_ns, &expected, now, false, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED);
        start = __atomic_load_n(&log_start_ns, __ATOMIC_RELAXED);
    }
    const uint64_t ms = (now - start) / 1000000;
    const int n = snprintf(out, size, "[%5llu.%03llu] ", (unsigned long long)(ms / 1000),
                           (unsigned long long)(ms % 1000));
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}

// The GPU driver's first error line starts the renderer's crash report at once
// (vk_breadcrumbs.cpp).
extern void bb_gpu_driver_failed(void) __attribute__((weak));

// Why the GPU stopped the channel. The driver's "completion join failed: status 7" only
// means its health check failed (OunceVK completion_join: the counter reached the target but
// nvkmd_nvgpu_native_channel_health said no); "context failed at ...ctx.c:793" is the same
// channel failing a later submission. The GPU keeps the reason in the channel's error
// notification, which the driver reads (NVGPU_IOCTL_CHANNEL_GET_ERROR_NOTIFICATION, 0xC0104817)
// but never prints. Every nvdrv descriptor is asked; only GPU channels answer it.
static const char *gpu_error_name(uint32_t info32)
{
    switch (info32) {
    case 8: return "FIFO idle timeout (the channel hung)";
    case 12: return "graphics software method error";
    case 13: return "graphics exception (a shader or fixed-function unit faulted)";
    case 24: return "graphics semaphore timeout";
    case 25: return "graphics illegal notify";
    case 31: return "MMU fault (the GPU used an address that is not mapped)";
    case 32: return "PBDMA error (a bad command in the command stream)";
    case 37: return "FECS unimplemented firmware method";
    case 43: return "reset channel verification error";
    case 80: return "pushbuffer CRC mismatch";
    default: return "unknown code";
    }
}
// The driver's descriptors are large numbers, so they are recorded as it opens them (the link wraps
// nvOpen: runner/bootrun/CMakeLists.txt) and each is asked, with the answer or failure logged.
enum { NV_OPENED = 64 };
static struct { uint32_t fd; char path[40]; } nv_opened[NV_OPENED];
static _Atomic unsigned nv_opened_count;
Result __real_nvOpen(u32 *fd, const char *devicepath);
Result __wrap_nvOpen(u32 *fd, const char *devicepath)
{
    const Result rc = __real_nvOpen(fd, devicepath);
    if (R_SUCCEEDED(rc) && fd) {
        const unsigned i = atomic_fetch_add(&nv_opened_count, 1);
        if (i < NV_OPENED) {
            nv_opened[i].fd = *fd;
            snprintf(nv_opened[i].path, sizeof(nv_opened[i].path), "%s",
                     devicepath ? devicepath : "?");
        }
    }
    fprintf(stderr, "GPU device open: %s -> fd %u (result 0x%x)\n", devicepath ? devicepath : "?",
            R_SUCCEEDED(rc) && fd ? *fd : 0u, rc);
    return rc;
}
static void gpu_error_notifications(const char *when)
{
    struct { uint64_t timestamp; uint32_t info32; uint16_t info16; uint16_t status; } note;
    unsigned opened = atomic_load(&nv_opened_count);
    if (opened > NV_OPENED) opened = NV_OPENED;
    printf("GPU channels (%s): asking the %u descriptors the driver opened\n", when, opened);
    for (unsigned i = 0; i < opened; ++i) {
        memset(&note, 0, sizeof(note));
        const Result rc = nvIoctl(nv_opened[i].fd, 0xC0104817, &note);
        if (R_FAILED(rc)) {
            printf("GPU device fd %u (%s): no error notification (result 0x%x)\n", nv_opened[i].fd,
                   nv_opened[i].path, rc);
            continue;
        }
        printf("GPU channel fd %u (%s, %s): error notification status %u, info32 %u = %s, info16 %u "
               "(0x%x), time %llu\n", nv_opened[i].fd, nv_opened[i].path, when, note.status,
               note.info32, note.status || note.info32 ? gpu_error_name(note.info32) : "no error",
               note.info16, note.info16, (unsigned long long)note.timestamp);
    }
}

static void line_flush(void)
{
    bool driver_failed = false;
    if (line_pending_len) {
        static int reported;
        if (!__atomic_load_n(&reported, __ATOMIC_RELAXED) && line_pending_len < sizeof(line_pending)) {
            line_pending[line_pending_len] = 0;
            if (strstr(line_pending, "native: completion join failed") ||
                strstr(line_pending, "primary arena is poisoned") ||
                strstr(line_pending, "native: context failed")) {
                driver_failed = !__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED);
            }
        }
        log_write(line_pending, line_pending_len);
    }
    line_pending_len = 0;
    log_sync(); // diagnostic build: stderr lines (interpreter/GPU) reach SD at once
    if (driver_failed) gpu_error_notifications("at the driver's first error");
    if (driver_failed && bb_gpu_driver_failed) bb_gpu_driver_failed();
}

static void line_write(const char *p, size_t n)
{
    while (n) {
        const char *nl = memchr(p, '\n', n);
        size_t take = nl ? (size_t)(nl - p) + 1 : n;
        if (line_pending_len + take > sizeof(line_pending)) {
            line_flush();
            if (take > sizeof(line_pending)) { // longer than the buffer: emit as-is
                log_write(p, take);
                p += take;
                n -= take;
                continue;
            }
        }
        if (!line_pending_len)
            line_pending_len = log_stamp(line_pending, sizeof(line_pending) - take);
        memcpy(line_pending + line_pending_len, p, take);
        line_pending_len += take;
        p += take;
        n -= take;
        if (nl) line_flush();
    }
}

static ssize_t log_dev_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    (void)r; (void)fd;
    line_write(ptr, len);
    return (ssize_t)len;
}
static int log_dev_fsync(struct _reent *r, void *fd)
{
    (void)r; (void)fd;
    line_flush(); // a fault tracer's partial line must reach SD before it syncs
    if (log_fd < 0) return 0;
    rmutexLock(&log_io_lock);
    log_drain_held();
    int rc = fsync(log_fd);
    rmutexUnlock(&log_io_lock);
    return rc;
}
static const devoptab_t log_dotab = {.name = "bblog", .write_r = log_dev_write,
                                     .fsync_r = log_dev_fsync};
// stdout with no log file and no console (the loading screen shows): written nowhere.
static ssize_t null_dev_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    (void)r; (void)fd; (void)ptr;
    return (ssize_t)len;
}
static const devoptab_t null_dotab = {.name = "bbnull", .write_r = null_dev_write};

// Point STDOUT_FILENO/STDERR_FILENO at the locked writer. The fd 1/2 handles keep their
// STD_OUT/STD_ERR device, so replacing the device entry routes every thread's stream through
// log_write instead of a second raw SD descriptor.
static int log_route(int fd)
{
    if (log_fd < 0) return -1;
    devoptab_list[fd] = &log_dotab;
    return 0;
}

void bb_frame_rate_init(const char *settings, uintptr_t image, void (*report)(const char *format, ...));
void bb_switch_natives_load(uint64_t image, void (*report)(const char *format, ...));
void sm_mem_hooks_load(uint64_t image, void (*report)(const char *format, ...));
int bb_config_ensure(const char *path, void (*report)(const char *format, ...));
// The performance overlay's items (boot/bb_config.c).
unsigned bb_config_overlay(const char *path, int *on);
void bb_config_overlay_text(unsigned items, char *out, size_t size);
int bb_config_get(const char *path, const char *key, char *value, size_t size);
// launcher/bb_launcher_switch.c: the settings launcher at start. 0 when the player closed the app
// from the HOME menu while it showed, or chose Quit.
int bb_launcher_switch(const char *path, void (*report)(const char *format, ...));
// launcher/bb_ingame_switch.c: the in-game menu (+ and - tapped).
void bb_ingame_menu_start(const char *path, void (*report)(const char *format, ...));
void bb_ingame_menu_stop(void);
#include "../../launcher/bb_loading.h"
#include "../../launcher/bb_screen.h" // one screen until the renderer
void bb_switch_prompts_start(void); // renderer/bridge/bb_switch_prompts.cpp
// renderer/bridge/bb_switch_trophy_popup.cpp: the popup for an unlocked trophy.
void bb_switch_trophy_popup(int32_t id, int32_t grade, const char *name, const void *icon,
                            size_t icon_size);
// audio/bb_switch_trophy_sound.c: read the trophy sound (played as a popup appears).
void bb_switch_trophy_sound_prepare(const char *dir);

// config.ini's trophy_key: 32 hex digits (spaces, ':' and '-' between them allowed).
static int parse_trophy_key(const char *text, uint8_t key[16])
{
    unsigned digits = 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text += 2;
    for (; *text; ++text) {
        const char c = *text;
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else if (c == ' ' || c == '\t' || c == ':' || c == '-') continue;
        else return 0;
        if (digits == 32) return 0;
        key[digits / 2] = (uint8_t)(digits % 2 ? key[digits / 2] | v : v << 4);
        ++digits;
    }
    return digits == 32;
}
static void report(const char *format, ...)
{
    va_list args;
    if (log_fd >= 0) {
        char line[1024];
        const size_t stamp = log_stamp(line, 32);
        va_start(args, format);
        int len = vsnprintf(line + stamp, sizeof(line) - stamp, format, args);
        va_end(args);
        if (len >= 0) len += (int)stamp;
        if (len >= (int)sizeof(line)) {
            char *big = malloc((size_t)len + 1);
            if (big) {
                va_start(args, format);
                vsnprintf(big, (size_t)len + 1, format, args);
                va_end(args);
                log_write(big, (size_t)len);
                free(big);
            } else {
                log_write(line, sizeof(line) - 1);
            }
        } else if (len > 0) {
            log_write(line, (size_t)len);
        }
    }
    if (console_thread) {
        va_start(args, format);
        vprintf(format, args);
        va_end(args);
        consoleUpdate(NULL);
    }
    // Diagnostic build: every report() line reaches the SD card before the next step,
    // so a silent early exit still leaves the last line in sm_ps4_log.txt.
    log_sync();
}

// The game's libc operator new and delete only pass the call on to malloc and free, which
// the game replaces with its own (libc's init reads the game's table): their callers call the
// game's recompiled malloc and free instead, past the translator (~3,200 calls a second in play).
static void route_new_delete(const uint8_t *image, uint64_t size)
{
    static const struct { uint64_t stub, own; int kind; } calls[] = {
        {0x2bbe9a8, 0x5fc30, BB_FORWARD_NEW},    {0x2bbe928, 0x5fc60, BB_FORWARD_NEW},
        {0x2bbe588, 0x5fc90, BB_FORWARD_DELETE}, {0x2bbe938, 0x5fcd0, BB_FORWARD_DELETE},
    };
    const uint64_t base = (uint64_t)(uintptr_t)image, game_malloc = base + 0x20809f0, game_free = base + 0x2080b70;
    uint64_t libc = 0;
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i) {
        const uint64_t at = calls[i].stub;
        int32_t disp = 0;
        uint64_t own = 0;
        if (at + 6 <= size && image[at] == 0xff && image[at + 1] == 0x25) {
            memcpy(&disp, image + at + 2, 4);
            const uint64_t pointer = at + 6 + (uint64_t)(int64_t)disp;
            if (pointer + 8 <= size) memcpy(&own, image + pointer, 8);
        }
        if (!i && own >= base + calls[i].own) libc = own - calls[i].own;
        if (!libc || own != libc + calls[i].own) {
            report("Alloc: new and delete left to libc (its imports are not where the game's libc has them)\n");
            return;
        }
    }
    uint64_t hash = 0xcbf29ce484222325ull;
    static const uint64_t ranges[][2] = {{0x5fc30, 0x5fec5}, {0x1f850, 0x1f866}};
    for (size_t r = 0; r < 2; ++r) {
        if (libc - base + ranges[r][1] > size) {
            report("Alloc: new and delete left to libc (its code is outside the image)\n");
            return;
        }
        for (uint64_t a = ranges[r][0]; a < ranges[r][1]; ++a)
            hash = (hash ^ image[libc - base + a]) * 0x100000001b3ull;
    }
    if (hash != 0xf44026ffa332d982ull) {
        report("Alloc: new and delete left to libc (its code is not the game's libc's, hash %016" PRIx64 ")\n", hash);
        return;
    }
    const uint64_t new_guards[][2] = {
        {libc + 0xbe988, libc + 0x5fdb0}, {libc + 0xbe978, libc + 0x5fe80}, {libc + 0xba190, game_malloc}};
    const uint64_t delete_guards[][2] = {
        {libc + 0xbe9a8, libc + 0x5fd30}, {libc + 0xbe998, libc + 0x5fd70}, {libc + 0xba198, game_free}};
    int routed = 0;
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i) {
        const int array = i & 1, is_new = calls[i].kind == BB_FORWARD_NEW;
        routed += bbcpu_recomp_forward(base + calls[i].stub, is_new ? game_malloc : game_free, calls[i].kind,
                                       (is_new ? new_guards : delete_guards) + !array, 3 - !array);
    }
    report("Alloc: %d of 4 new and delete imports call the game's malloc and free\n", routed);
}

// One log line, "<what>; called from <addresses>": this function's return address and up to
// nine callers above it, from the frame records (the log's first lines give the runner's text
// address).
static void report_callers(const char *what)
{
    char line[512];
    int n = snprintf(line, sizeof(line), "%s; called from", what);
    const uintptr_t *fp = (const uintptr_t *)__builtin_frame_address(0);
    for (int i = 0; i < 10 && fp && !((uintptr_t)fp & 15) && n > 0 && n < (int)sizeof(line) - 24; ++i) {
        const uintptr_t *next = (const uintptr_t *)fp[0];
        const uintptr_t lr = fp[1];
        if (!lr) break;
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %#lx", (unsigned long)lr);
        if (next <= fp || (uintptr_t)next - (uintptr_t)fp > 0x100000) break;
        fp = next;
    }
    report("%s\n", line);
    log_sync();
}

// libounce ends the process with diagAbortWithResult (svcBreak) when a system call it
// relies on fails, for one while handling an applet message (appletProcessMessage: a focus,
// operation mode or performance mode change whose state it cannot read). That leaves no crash
// record and no error screen on this console. Its definition is weak: this one says so in the log
// first, then breaks as it does.
void NX_NORETURN diagAbortWithResult(Result res)
{
    char what[160];
    snprintf(what, sizeof(what), "Process end: libounce abort, result 0x%x (module %u, description %u)",
             (unsigned)res, (unsigned)R_MODULE(res), (unsigned)R_DESCRIPTION(res));
    report_callers(what);
    u32 reason = res;
    svcBreak(0, (uintptr_t)&reason, sizeof(reason));
    for (;;) svcSleepThread(1000000000LL);
}

// abort() (newlib raises SIGABRT first; C++'s std::terminate comes here too).
static void report_abort(int signal_number)
{
    (void)signal_number;
    report_callers("Process end: abort()");
}

// The process's memory, for the log at each boot stage (the same two counts the performance
// overlay reads). Its pool's resource limit is not read: reading it ended the process.
static void report_memory(const char *when)
{
    u64 total = 0, used = 0;
    if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)))
        report("Memory (%s): the process uses %llu of %llu MiB\n", when, (unsigned long long)(used >> 20),
               (unsigned long long)(total >> 20));
}

// Clocks: logs the CPU, GPU and memory clocks and the rates the hardware offers, then raises each
// to the highest offered rate (dev/no-cpu-max, no-gpu-max and no-mem-max skip them). If the CPU
// cannot be raised, the boost mode loading screens use (it also lowers the GPU) runs from launch
// to the title screen only.
static bool cpu_boosted;
// The clocks raised at boot, which the clock watchdog keeps there.
typedef struct {
    PcvModuleId id;
    const char *name;
    u32 top;      // Hz: the rate kept
    u32 max;      // Hz: the highest offered
    u32 restores; // how many times the system lowered it
} ClockWatch;
static ClockWatch clock_watch[3];
static int clock_watch_count;

// The system can lower the clocks while the game runs (docking or undocking, a return from the
// HOME menu, sleep). Every 2 s the watchdog reads each raised clock and sets it back to the top
// rate if it is lower, logging the first few times and then every 30th. It stops before the port
// relaunches itself for the launcher.
static atomic_int clock_watch_stop, clock_watch_running;

// What the CPU core this runs on really does, in MHz: a million dependent adds (one a cycle)
// timed, the best of five (~0.6 ms each at 1702 MHz; the best leaves out a moment the thread was
// not running). Below the clock as set: the CPU is held back where the clock service does not say.
static unsigned cpu_check_mhz(void)
{
    uint64_t best = UINT64_MAX;
    for (int run = 0; run < 5; ++run) {
        uint64_t x = 0;
        const uint64_t start = armGetSystemTick();
        for (int i = 0; i < 125000; ++i)
            __asm__ volatile("add %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\t"
                             "add %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1"
                             : "+r"(x));
        const uint64_t ticks = armGetSystemTick() - start;
        if (ticks && ticks < best) best = ticks;
    }
    // 10^6 cycles in `best` ticks: MHz = 10^6 / (best / freq) / 10^6.
    return best != UINT64_MAX ? (unsigned)(armGetSystemTickFreq() / best) : 0;
}

// 1 on the charger, 0 on battery, -1 unknown.
static int charger_state(void)
{
    static int ready;
    if (!ready) ready = R_SUCCEEDED(psmInitialize()) ? 1 : -1;
    PsmChargerType charger = PsmChargerType_Unconnected;
    if (ready < 0 || R_FAILED(psmGetChargerType(&charger))) return -1;
    return charger != PsmChargerType_Unconnected;
}

// Every 10 s, how the console stands: the raised clocks as set, the temperature (the sensor the
// performance overlay shows), the battery, and cpu_check_mhz.
static void console_report(void)
{
    static int ready, sensor_open, battery_open;
    static TsSession sensor;
    if (!ready) {
        ready = 1;
        if (R_SUCCEEDED(tsInitialize()) && hosversionAtLeast(10, 0, 0))
            sensor_open = R_SUCCEEDED(tsOpenSession(&sensor, TsDeviceCode_LocationExternal));
        battery_open = R_SUCCEEDED(psmInitialize());
    }
    char clocks[128] = "";
    size_t at = 0;
    for (int m = 0; m < clock_watch_count && at < sizeof(clocks) - 32; ++m) {
        ClkrstSession session;
        u32 hz = 0;
        if (R_SUCCEEDED(clkrstOpenSession(&session, clock_watch[m].id, 3))) {
            clkrstGetClockRate(&session, &hz);
            clkrstCloseSession(&session);
        }
        at += (size_t)snprintf(clocks + at, sizeof(clocks) - at, "%s%s %u MHz", m ? ", " : "", clock_watch[m].name,
                               hz / 1000000);
    }
    char temperature[32] = "temperature unknown";
    float celsius = 0;
    if (sensor_open && R_SUCCEEDED(tsSessionGetTemperature(&sensor, &celsius)))
        snprintf(temperature, sizeof(temperature), "%.0f °C", celsius);
    char power[48] = "battery unknown";
    u32 percent = 0;
    PsmChargerType charger = PsmChargerType_Unconnected;
    if (battery_open && R_SUCCEEDED(psmGetBatteryChargePercentage(&percent))) {
        psmGetChargerType(&charger);
        snprintf(power, sizeof(power), "battery %u%%%s", percent,
                 charger != PsmChargerType_Unconnected ? ", charging" : "");
    }
    const unsigned mhz = cpu_check_mhz();
    report("Console: %s; %s; %s; CPU check %u MHz (a million dependent adds, best of 5)\n", clocks, temperature,
           power, mhz);
}

static ClockWatch *watch_of(PcvModuleId id)
{
    for (int m = 0; m < clock_watch_count; ++m)
        if (clock_watch[m].id == id) return &clock_watch[m];
    return NULL;
}

static void set_rate(const ClockWatch *w, u32 hz)
{
    ClkrstSession session;
    if (R_FAILED(clkrstOpenSession(&session, w->id, 3))) return;
    clkrstSetClockRate(&session, hz);
    clkrstCloseSession(&session);
}

// Every 2 s the charger is read. Plugged in or pulled out, the clocks go back to the top.
static void clocks_follow(int charging, int *charging_before)
{
    ClockWatch *cpu = watch_of(PcvModuleId_CpuBus), *gpu = watch_of(PcvModuleId_GPU);
    if (!cpu) return;
    if (*charging_before >= 0 && charging >= 0 && charging != *charging_before) {
        cpu->top = cpu->max;
        set_rate(cpu, cpu->max);
        if (gpu) {
            gpu->top = gpu->max;
            set_rate(gpu, gpu->max);
        }
        svcSleepThread(5000000ull);
        report("Clocks: charger %s, the CPU measured %u MHz at %u MHz: kept\n", charging ? "in" : "out",
               cpu_check_mhz(), cpu->max / 1000000u);
    }
    if (charging >= 0) *charging_before = charging;
}

static void *clock_watchdog(void *arg)
{
    (void)arg;
    int charging_before = charger_state();
    for (unsigned round = 1;; ++round) {
        for (int i = 0; i < 20 && !atomic_load(&clock_watch_stop); ++i) svcSleepThread(100000000ull);
        if (atomic_load(&clock_watch_stop)) break;
        if (round % 5 == 0) console_report(); // every 10 s
        clocks_follow(charger_state(), &charging_before);
        for (int m = 0; m < clock_watch_count; ++m) {
            ClockWatch *w = &clock_watch[m];
            ClkrstSession session;
            if (R_FAILED(clkrstOpenSession(&session, w->id, 3))) continue;
            u32 hz = 0;
            clkrstGetClockRate(&session, &hz);
            if (hz && hz < w->top) {
                const Result rc = clkrstSetClockRate(&session, w->top);
                u32 now = 0;
                clkrstGetClockRate(&session, &now);
                ++w->restores;
                if (now && now < w->top) {
                    // The system holds it lower; kept there.
                    report("Clocks: %s was lowered to %u MHz (by the system) and stays there when set back to "
                           "%u MHz: kept at %u MHz\n",
                           w->name, hz / 1000000, w->top / 1000000, now / 1000000);
                    w->top = now;
                } else if (w->restores <= 5 || w->restores % 30 == 0) {
                    report("Clocks: %s was lowered to %u MHz (by the system); set back to %u MHz: %s "
                           "(now %u MHz; %u times so far)\n",
                           w->name, hz / 1000000, w->top / 1000000, R_SUCCEEDED(rc) ? "ok" : "refused",
                           now / 1000000, w->restores);
                }
            }
            clkrstCloseSession(&session);
        }
    }
    atomic_store(&clock_watch_running, 0);
    return NULL;
}

static void perf_clocks_setup(void)
{
    FILE *skip = fopen(BB_DIR "/dev/no-cpu-max", "rb");
    const bool want_max = !skip;
    if (skip) fclose(skip);
    bool raised = false;
    Result rc = clkrstInitialize();
    if (R_FAILED(rc)) {
        report("Clocks: clkrst refused 0x%x\n", (unsigned)rc);
    } else {
        // GPU and memory to their top offered rates too; dev/no-gpu-max and no-mem-max skip those.
        static const struct { PcvModuleId id; const char *name, *skip; } modules[] = {
            {PcvModuleId_CpuBus, "CPU", BB_DIR "/dev/no-cpu-max"},
            {PcvModuleId_GPU, "GPU", BB_DIR "/dev/no-gpu-max"},
            {PcvModuleId_EMC, "memory", BB_DIR "/dev/no-mem-max"}};
        for (size_t m = 0; m < sizeof(modules) / sizeof(modules[0]); ++m) {
            ClkrstSession session;
            rc = clkrstOpenSession(&session, modules[m].id, 3);
            if (R_FAILED(rc)) {
                report("Clocks: %s session refused 0x%x\n", modules[m].name, (unsigned)rc);
                continue;
            }
            u32 hz = 0, rates[32] = {0};
            s32 count = 0;
            PcvClockRatesListType type = PcvClockRatesListType_Invalid;
            clkrstGetClockRate(&session, &hz);
            const Result listed = clkrstGetPossibleClockRates(&session, rates, 32, &type, &count);
            char list[512] = "";
            size_t used = 0;
            u32 top = 0;
            for (s32 k = 0; R_SUCCEEDED(listed) && k < count && k < 32; ++k) {
                if (rates[k] > top) top = rates[k];
                if (used < sizeof(list) - 16)
                    used += (size_t)snprintf(list + used, sizeof(list) - used, " %u", rates[k] / 1000000);
            }
            report("Clocks: %s %u MHz; offered (MHz, %s):%s\n", modules[m].name, hz / 1000000,
                   type == PcvClockRatesListType_Range ? "range" : "list", list[0] ? list : " none");
            FILE *off = fopen(modules[m].skip, "rb");
            if (off) fclose(off);
            if (!off && top > hz) {
                rc = clkrstSetClockRate(&session, top);
                u32 now = 0;
                clkrstGetClockRate(&session, &now);
                if (modules[m].id == PcvModuleId_CpuBus) raised = R_SUCCEEDED(rc) && now > hz;
                report("Clocks: %s to %u MHz: %s (now %u MHz)\n", modules[m].name, top / 1000000,
                       R_SUCCEEDED(rc) ? "ok" : "refused", now / 1000000);
                if (R_SUCCEEDED(rc) && clock_watch_count < 3)
                    clock_watch[clock_watch_count++] = (ClockWatch){modules[m].id, modules[m].name, top, top, 0};
            }
            clkrstCloseSession(&session);
        }
        // The CPU's real speed at the top setting (half of it on battery).
        const ClockWatch *cpu = watch_of(PcvModuleId_CpuBus);
        if (cpu) {
            svcSleepThread(5000000ull);
            report("Clocks: CPU check %u MHz at %u MHz\n", cpu_check_mhz(), cpu->max / 1000000u);
        }
        // dev/no-clock-watch turns the watchdog off.
        FILE *no_watch = fopen(BB_DIR "/dev/no-clock-watch", "rb");
        if (no_watch) fclose(no_watch);
        if (clock_watch_count && !no_watch) {
            // A pthread, as the crash reporter's sampler: threadCreate at priority 0x3F, below the
            // lowest an application may use (0x3B), fails.
            pthread_t watch;
            atomic_store(&clock_watch_running, 1);
            const int e = pthread_create(&watch, NULL, clock_watchdog, NULL);
            if (!e) pthread_detach(watch);
            else atomic_store(&clock_watch_running, 0);
            report("Clocks: watchdog %s (checks every 2 s and sets lowered clocks back; a Console line every 10 s)%s%s\n",
                   e ? "failed" : "on", e ? "; clocks set once only: " : "", e ? strerror(e) : "");
        }
    }
    if (!raised && want_max) {
        rc = appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
        cpu_boosted = R_SUCCEEDED(rc);
        report("Clocks: loading boost mode %s (0x%x); off at the title screen\n",
               cpu_boosted ? "on" : "refused", (unsigned)rc);
    }
}
// Called by the save layer at the first save mount, the title screen.
void bb_switch_boot_done(void)
{
    if (!cpu_boosted) return;
    cpu_boosted = false;
    const Result rc = appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    report("Clocks: loading boost mode off at the title screen (0x%x)\n", (unsigned)rc);
}

static void progress(const char *step, void *context)
{
    (void)context;
    report("STAGE %s\n", step);
    report_memory(step);
    // The boot's stages as the loading screen names them.
    static const char *const shown[][2] = {
        {"content profile", "Reading the game"},
        {"executable preparation", "Reading the game"},
        {"PS4 system module linking", "Preparing the game code"},
        {"game patch compilation", "Applying patches"},
    };
    for (size_t i = 0; i < sizeof(shown) / sizeof(shown[0]); ++i)
        if (!strcmp(step, shown[i][0])) bb_loading_step(shown[i][1]);
}

static void pause_for_exit(void)
{
    report("Press + to exit.\n");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
}

// Waits for + (the loading screen's failure; the console is the renderer's then).
static void wait_for_plus(void)
{
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        svcSleepThread(16000000);
    }
}

static size_t page_round(size_t value)
{
    return (value + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
}

static const char *heap_status_name(BbGuestHeapStatus status)
{
    switch (status) {
    case BB_GUEST_HEAP_OK: return "ready";
    case BB_GUEST_HEAP_NO_OVERRIDE: return "KaiHEN heap override absent";
    case BB_GUEST_HEAP_TOO_SMALL: return "KaiHEN heap override too small";
    case BB_GUEST_HEAP_ADDRESS_RANGE: return "guest arena exceeds 40-bit range";
    case BB_GUEST_HEAP_BAD_OVERRIDE: return "KaiHEN heap override invalid";
    default: return "unknown heap status";
    }
}

static void *cpu_low_alloc(size_t bytes, int prot, void *context)
{
    (void)prot; // The interpreter reads/writes guest stacks, never executes them.
    return bb_guest_low_map((BbGuestSpace *)context, bytes);
}

static void *hle_alloc(size_t bytes, void *context)
{
    return bb_guest_low_map((BbGuestSpace *)context, bytes);
}

static uint64_t hle_guest_call(uintptr_t address, int argc,
                               const uint64_t *args, void *context)
{
    (void)context;
    return bb_switch_cpu_call(address, argc, args);
}

static void hle_log(const char *message, void *context)
{
    (void)context;
    report("HLE: %s", message);
}

// Trophy popups on or off while the game runs (the in-game menu); the unlocks are kept either way.
static atomic_int trophy_popups_on = 1;
void bb_ingame_set_trophy_popups(int on)
{
    atomic_store(&trophy_popups_on, on != 0);
}

// An unlocked trophy to the renderer's popup (which copies what it needs).
static void trophy_popup(const BbSwitchTrophyUnlock *unlock, void *context)
{
    (void)context;
    if (!atomic_load(&trophy_popups_on)) return;
    bb_switch_trophy_sound_prepare(BB_DIR "/user/custom_trophy"); // once, as shadPS4's custom_trophy
    bb_switch_trophy_popup(unlock->id, unlock->grade, unlock->name, unlock->icon,
                           unlock->icon_size);
}

static void hle_written(uintptr_t address, size_t bytes, void *context)
{
    (void)context;
    bbcpu_watch_write(address, bytes);
    // Native writers (HLE memcpy/memset, file reads, sync objects) bypass the
    // interpreter's store hook, so tell the renderer's write-watch directly (stale textures).
    runtime_memory_note_cpu_write(address, bytes);
}

typedef struct {
    BbSwitchHle *hle;
    BbSwitchFile *file;
    BbSwitchPs4Mem *memory;
    BbSwitchThreadState *threads;
    BbSwitchPad *pad;
    BbSwitchSync *sync;
    BbSwitchKernelSync *kernel_sync;
} BbSwitchProviders;

static uint64_t thread_guest_enter(uintptr_t entry, uintptr_t argument,
                                   void *stack, size_t stack_size,
                                   void *context)
{
    (void)context;
    report("THREAD: entering %s at %#" PRIxPTR " guest stack %p size %zu\n",
           bbcpu_get_thread_label(), entry, stack, stack_size);
    const uint64_t args[1] = {argument};
    return bb_switch_cpu_enter(entry, 1, args, stack,
                                stack_size > 64 ? stack_size - 64 : 0);
}

static void thread_set_pointer(uintptr_t tcb, void *context)
{
    (void)context;
    bbcpu_set_thread_pointer(tcb);
}

static void thread_message(const char *message, void *context)
{
    (void)context;
    report("THREAD: %s\n", message);
}

static void thread_set_label(const char *name, void *context)
{
    (void)context;
    bbcpu_set_thread_label(name);
}

static void memory_log(const char *message, void *context)
{
    (void)context;
    report("MEMORY: %s", message);
}

static void missing_data_import(const char *nid, void *context)
{
    (void)context;
    char label[256];
    bb_switch_import_label(label, sizeof(label), nid);
    report("Missing PS4 data import: %s\n", label);
}

// Every function import no provider implements (each links to a stop trap), listed once at boot,
// so a gap is known before the game first calls it.
static char missing_functions[32768];
static size_t missing_function_count, missing_functions_len;
static void missing_function_import(const char *nid, void *context)
{
    (void)context;
    const char *symbol = bb_switch_import_symbol(nid);
    const int n = snprintf(missing_functions + missing_functions_len,
                           sizeof(missing_functions) - missing_functions_len, "%s%s",
                           missing_function_count ? ", " : "", symbol ? symbol : nid);
    if (n > 0 && (size_t)n < sizeof(missing_functions) - missing_functions_len)
        missing_functions_len += (size_t)n;
    ++missing_function_count;
}

static uintptr_t resolve_import(const char *nid, int is_data, void *context)
{
    // Return exactly the counter that the interpreter exposes through guest RDTSC.
    if (!is_data && nid && bb_nid_eq(nid, "-2IRUCO--PM#p#J"))
        return (uintptr_t)bbcpu_tsc;
    const BbSwitchProviders *providers = context;
    const char *symbol = is_data ? NULL : bb_switch_import_symbol(nid);
    // Online (config.ini online = on): the network, HTTP/SSL and NP imports the online
    // module has (bb_switch_online.c); the rest stay with the offline versions below.
    if (symbol) {
        const uintptr_t net = bb_switch_online_resolve(nid, symbol);
        if (net) {
            bb_crash_bind(net, symbol);
            return net;
        }
    }
    // The general renderer owns GNM, VideoOut and the kernel event queues.
    if (symbol) {
        const uintptr_t gpu = bb_switch_bbgpu_resolve(nid, symbol);
        if (gpu) {
            bb_crash_bind(gpu, symbol);
            return gpu;
        }
    }
    uintptr_t value = bb_switch_atrac9_resolve(symbol ? symbol : (is_data ? NULL : nid));
    if (!value) value = bb_switch_hle_resolve(nid, is_data, providers->hle);
    if (!value)
        value = bb_switch_file_resolve(nid, is_data, providers->file);
    if (!value)
        value = bb_switch_ps4mem_resolve(nid, is_data, providers->memory);
    if (!value)
        value = bb_switch_thread_resolve(nid, is_data, providers->threads);
    if (!value)
        value = bb_switch_sync_resolve(nid, is_data, providers->sync);
    if (!value)
        value = bb_switch_kernel_sync_resolve(nid, is_data, providers->kernel_sync);
    if (!value)
        value = bb_switch_pad_resolve(nid, is_data, providers->pad);
    if (!value && !is_data)
        value = bb_switch_audio_resolve(nid);
    if (!value && symbol)
        value = bb_switch_avplayer_resolve(symbol);
    if (!value)
        value = sm_switch_hle_resolve(nid, is_data);
    if (!is_data && value) bb_crash_bind(value, symbol ? symbol : nid);
    return value;
}

static uintptr_t resolve_native(const char *nid, int is_data,
                                uintptr_t native, void *context)
{
    const BbSwitchProviders *providers = context;
    return bb_switch_hle_resolve_native(nid, is_data, native,
                                        providers->hle);
}

// An x86-64 import stub calls this through bbcpu's SysV-to-AArch64 bridge.
// Never invent a successful PS4 return value for an unimplemented service.
static __attribute__((noreturn)) void unresolved_import(uint32_t id,
                                                         uintptr_t first_arg)
{
    const char *name = active_boot && id < active_boot->name_count
        ? active_boot->names[id] : "<invalid import index>";
    char label[256];
    bb_switch_import_label(label, sizeof(label), name);
    report("STOP unsupported PS4 import %u: %s; first argument %#" PRIxPTR "\n",
           id, label, first_arg);
    report("Guest execution reached a service that is not ported yet.\n");
    log_sync_hard();
    exit(20);
}

static int in_load(const BbBoot *boot, uint64_t offset, uint64_t bytes)
{
    for (size_t i = 0; i < boot->load_count; ++i) {
        const BbBootLoad *load = &boot->loads[i];
        if ((load->flags & 1) && offset >= load->vaddr && bytes <= load->memsz &&
            offset - load->vaddr <= load->memsz - bytes)
            return 1;
    }
    return 0;
}


static void guest_exit(void)
{
    report("STOP guest process finalizer called\n");
    log_sync_hard();
    exit(0);
}

static int enter_guest(const BbBoot *boot, uint8_t *image, BbGuestSpace *space,
                       BbSwitchThreadState *threads,
                       uint64_t *guest_result, char *error, size_t cap);
// enter_guest's results when the game left for the launcher (+ and - held).
enum { GUEST_LEFT = 1, GUEST_LEFT_STRAGGLERS = 2 };
static char self_path[512];        // this NRO, from argv[0], for the relaunch
extern int bb_launcher_force_open; // launcher/bb_launcher_switch.c
extern int bb_launcher_skip_once;  // launcher/bb_launcher_switch.c ("game": the restart)
extern int bb_ingame_restart_game; // launcher/bb_ingame_switch.c (Restart chosen in game)

// The game's main thread runs on a host thread of its own with a 16 MiB stack: the runner's main
// thread has the loader's small stack, which recompiled game code (large native frames, nested as
// deep as the game's calls) overflows.
enum { GUEST_MAIN_HOST_STACK = 16u << 20 };
typedef struct {
    const BbBoot *boot;
    uint8_t *image;
    BbGuestSpace *space;
    BbSwitchThreadState *threads;
    uint64_t *guest_result;
    char *error;
    size_t cap;
    int rc;
    atomic_int finished;
} GuestMainCall;
static void *guest_main_thread(void *opaque)
{
    GuestMainCall *c = opaque;
    c->rc = enter_guest(c->boot, c->image, c->space, c->threads, c->guest_result, c->error, c->cap);
    atomic_store(&c->finished, 1);
    return NULL;
}

// + and - held in game returns to the launcher (thread/bb_leave.h). The port relaunches itself
// (envSetNextLoad, then out to the loader), which needs every thread ended first: a thread left
// waiting or paused crashes the relaunch. The game's threads end at their next call into the
// port; their waits give up; then the renderer and the port's own threads stop.
static atomic_int leave_finished, leave_watch_running;

static void *leave_watchdog(void *arg)
{
    (void)arg;
    for (int i = 0; i < 300 && !atomic_load(&leave_finished); ++i) svcSleepThread(100000000ull);
    if (!atomic_load(&leave_finished)) {
        report("Leave: stuck for 30 s; the game closes instead of returning to the launcher\n");
        log_sync();
        svcExitProcess();
    }
    atomic_store(&leave_watch_running, 0);
    return NULL;
}

static unsigned ms_since(uint64_t start)
{
    return (unsigned)((armGetSystemTick() - start) * 1000 / armGetSystemTickFreq());
}

// 0 when every game thread ended, the main one included.
static int leave_game(const atomic_int *main_done)
{
    // + and - held, or Exit to launcher in the in-game menu.
    report("STOP back to the launcher: ending the game's threads\n");
    log_sync();
    pthread_t watch;
    atomic_store(&leave_watch_running, 1);
    if (pthread_create(&watch, NULL, leave_watchdog, NULL) == 0) pthread_detach(watch);
    else atomic_store(&leave_watch_running, 0);
    const uint64_t start = armGetSystemTick();
    // The game's main thread first, while the others still run: ended last, main spins for good in
    // FD4's job wait (+0x21b8798, game code with no call into the port) for work no thread is left
    // to do.
    bb_leave_set_main_only(1);
    atomic_store(&bb_leave_mode, BB_LEAVE_DRAIN);
    for (unsigned waited = 0; !atomic_load(main_done) && waited < 3000; waited += 20) {
        bb_leave_wake_all();
        svcSleepThread(20000000ull);
    }
    if (atomic_load(main_done)) {
        // bb_leave_at_boundary has set every other thread to end at its next call already.
        report("Leave: the game's main thread ended (%u ms); the others end at their next call\n",
               ms_since(start));
    } else {
        report("Leave: the game's main thread still runs after %u ms; ending every thread now\n",
               ms_since(start));
        bb_crash_report_where();
    }
    log_sync();
    bb_leave_set_main_only(0);
    char names[768];
    // With main ended the others are forced from the start: one wait of 5 s. Otherwise 5 s for
    // them to end holding no game lock, then 3 s forced.
    const int forced_now = atomic_load(&bb_leave_mode) == BB_LEAVE_FORCE;
    for (int forced = forced_now; forced < 2; ++forced) {
        const unsigned limit = forced && !forced_now ? 3000 : 5000;
        for (unsigned waited = 0;; waited += 20) {
            bb_leave_wake_all();
            const size_t left = bb_switch_thread_unfinished(NULL, 0) + !atomic_load(main_done);
            if (!left) {
                report("Leave: every game thread ended (%u ms%s)\n", ms_since(start),
                       forced ? ", forced" : "");
                return 0;
            }
            if (waited >= limit) break;
            svcSleepThread(20000000ull);
        }
        const size_t n = bb_switch_thread_unfinished(names, sizeof(names));
        report("Leave: %zu game thread(s) still running after %u ms%s: %s%s\n",
               n + !atomic_load(main_done), ms_since(start),
               forced ? " (forced)" : "; now ending them regardless of the game's locks",
               atomic_load(main_done) ? "" : "main, ", names);
        bb_crash_report_where();
        log_sync();
        if (!forced) atomic_store(&bb_leave_mode, BB_LEAVE_FORCE);
    }
    return -1;
}
static int enter_guest_on_big_stack(const BbBoot *boot, uint8_t *image, BbGuestSpace *space,
                                    BbSwitchThreadState *threads, uint64_t *guest_result,
                                    char *error, size_t cap)
{
    GuestMainCall call = {boot, image, space, threads, guest_result, error, cap, -1, 0};
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, GUEST_MAIN_HOST_STACK) ||
        pthread_create(&thread, &attr, guest_main_thread, &call)) {
        snprintf(error, cap, "cannot start the game's main thread with a %u MiB stack",
                 (unsigned)(GUEST_MAIN_HOST_STACK >> 20));
        return -1;
    }
    pthread_attr_destroy(&attr);
    report("CPU: game main thread on its own %u MiB host stack\n",
           (unsigned)(GUEST_MAIN_HOST_STACK >> 20));
    // The game's main thread ends, or + and - are held (the pad asks for the launcher).
    while (!atomic_load(&call.finished)) {
        if (!bb_leave_wait_request(&call.finished, 1000)) continue;
        if (leave_game(&call.finished)) return GUEST_LEFT_STRAGGLERS; // never joined
        break;
    }
    pthread_join(thread, NULL);
    return call.rc;
}

static int enter_guest(const BbBoot *boot, uint8_t *image, BbGuestSpace *space,
                       BbSwitchThreadState *threads,
                       uint64_t *guest_result, char *error, size_t cap)
{
    if (bb_switch_thread_attach_main(threads)) {
        snprintf(error, cap, "cannot attach main PS4 thread/TLS");
        return -1;
    }
    active_boot = boot;
    if (boot->linked && boot->init_env_is_ret) {
        for (size_t i = 0; i < boot->module_count; ++i) {
            const struct BbBootModule *module = &boot->modules[i];
            if (!in_load(boot, module->init, 1)) {
                snprintf(error, cap, "linked module %zu initializer is not executable", i);
                return -1;
            }
            const uint64_t args[3] = {0, 0, 0};
            report("ENTER linked PS4 module %zu at image +0x%" PRIx64 "\n",
                   i, module->init);
            const int value = (int)bb_switch_cpu_call((uintptr_t)image + module->init,
                                                       3, args);
            report("RETURN linked module %zu = %d\n", i, value);
            if (value) {
                snprintf(error, cap, "linked PS4 module %zu initializer failed", i);
                return -1;
            }
        }
    } else if (boot->module_count) {
        report("SKIP linked PS4 module initializers: native libc disabled "
               "(_init_env is not a verified RET)\n");
    }
    uint8_t *params = bb_guest_low_map(space, PAGE_SIZE);
    uint8_t *stack = bb_guest_low_map(space, 8u << 20);
    if (!params || !stack) {
        snprintf(error, cap, "cannot map guest arguments or 8 MiB stack");
        return -1;
    }
    memset(params, 0, PAGE_SIZE);
    const char *path = "/app0/eboot.bin";
    memcpy(params + 128, path, strlen(path) + 1);
    uint64_t *words = (uint64_t *)params;
    words[0] = 1;
    words[1] = (uintptr_t)(params + 128);
    const uint64_t args[2] = {(uintptr_t)params, (uintptr_t)guest_exit};
    // + and - held: the game's main thread ends here (bb_leave_at_boundary).
    static jmp_buf leave_point;
    if (setjmp(leave_point)) {
        bb_switch_thread_set_leave_point(NULL);
        return GUEST_LEFT;
    }
    bb_switch_thread_set_leave_point(&leave_point);
    report("ENTER game at image +0x%" PRIx64 "\n", boot->entry);
    const uint64_t value = bb_switch_cpu_enter((uintptr_t)image + boot->entry,
                                                2, args, stack, (8u << 20) - 64);
    if (guest_result) *guest_result = value;
    snprintf(error, cap, "game entry unexpectedly returned %#" PRIx64, value);
    return -1;
}


// Every run's log is kept: the last run's log becomes sm_ps4-diagnostic-N.log, N one past the
// highest there; the newest KEEP_RUN_LOGS stay.
enum { KEEP_RUN_LOGS = 10 };
static int run_log_number(const char *name)
{
    static const char prefix[] = "sm_ps4-diagnostic-";
    if (strncmp(name, prefix, sizeof(prefix) - 1)) return 0;
    char *end = NULL;
    const long n = strtol(name + sizeof(prefix) - 1, &end, 10);
    return n > 0 && n < 1000000 && end && !strcmp(end, ".log") ? (int)n : 0;
}
static void keep_run_logs(void)
{
    int highest = 0;
    DIR *dir = opendir(LOGS_DIR);
    if (dir) {
        for (struct dirent *e; (e = readdir(dir));) {
            const int n = run_log_number(e->d_name);
            if (n > highest) highest = n;
        }
        closedir(dir);
    }
    char path[256];
    if (!access(LOG_PATH, F_OK)) {
        snprintf(path, sizeof(path), LOGS_DIR "/sm_ps4-diagnostic-%d.log", ++highest);
        rename(LOG_PATH, path);
    }
    for (int n = highest - KEEP_RUN_LOGS; n > 0; --n) {
        snprintf(path, sizeof(path), LOGS_DIR "/sm_ps4-diagnostic-%d.log", n);
        if (remove(path)) break; // the older ones went before
    }
}

// Every game thread ended (leave_game): sound, rumble, the renderer and the port's own
// threads stop, then the port relaunches itself with the launcher open ("launcher" argument).
static __attribute__((noreturn)) void return_to_launcher(int stragglers)
{
    if (stragglers) {
        report("Leave: the game's threads did not all end; the game closes instead of returning "
               "to the launcher\n");
        log_sync();
        svcExitProcess();
    }
    const uint64_t start = armGetSystemTick();
    report("Leave: the in-game menu\n");
    bb_ingame_menu_stop(); // its thread too (every thread must end before the relaunch)
    report("Leave: sound and rumble\n");
    bb_switch_pad_rumble_off();
    bb_switch_audio_shutdown();
    log_sync();
    bb_switch_bbgpu_shutdown(report);
    report("Leave: the port's own threads\n");
    bb_crash_stop_threads();
    atomic_store(&clock_watch_stop, 1);
    for (int i = 0; i < 300 && atomic_load(&clock_watch_running); ++i) svcSleepThread(10000000ull);
    atomic_store(&leave_finished, 1);
    for (int i = 0; i < 300 && atomic_load(&leave_watch_running); ++i) svcSleepThread(10000000ull);
    log_thread_stop();
    svcSleepThread(20000000ull); // the detached threads' reapers join them
    char names[1024] = "";
    const int live = bb_switch_live_threads(names, sizeof(names));
    report("Leave: stopped in %u ms; %d thread(s) still running%s%s\n", ms_since(start), live,
           live ? " (the relaunch may fail): " : "", names);
    const char *self = self_path[0] ? self_path : BB_DIR "/bloodborne-ounce.nro";
    char args[sizeof(self_path) + 32];
    // "game" after the in-game menu's Restart: the game starts again without the launcher.
    snprintf(args, sizeof(args), "\"%s\" %s", self, bb_ingame_restart_game ? "game" : "launcher");
    const Result rc = envSetNextLoad(self, args);
    report("Leave: relaunching %s %s%s\n", self,
           bb_ingame_restart_game ? "to start the game again" : "with the launcher open",
           R_SUCCEEDED(rc) ? "" : " (refused by the loader: back to it instead)");
    if (log_file) {
        log_sync();
        fclose(log_file);
        log_file = NULL;
        log_fd = -1;
    }
    _exit(0);
}

#ifdef SM_CANARY_BUILD
// Canary diagnostic build (BB_RECOMP=0): two marker files that show how far the boot got
// before main(). Compiled only when SM_CANARY_BUILD is defined.
#include <fcntl.h>
static void sm_canary_mark(const char *path, const char *text, bool raw_fallback)
{
    const size_t len = strlen(text);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(text, 1, len, f);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
        return;
    }
    if (!raw_fallback) return;
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        (void)!write(fd, text, len);
        fsync(fd);
        close(fd);
    }
}

// Earliest user constructor priority (101), right after __appInit and before the C++ constructors.
__attribute__((constructor(101))) static void sm_canary_ctor(void)
{
    sm_canary_mark("sdmc:/switch/sm_ps4_canary_ctor.txt", "canary_ctor ok\n", true);
}
#endif

#if defined(SM_CANARY_V2_BUILD)
// Canary v2 (BB_RECOMP=0): replaces newlib's __libc_init_array (-Wl,--wrap=__libc_init_array)
// and logs every constructor to sdmc:/switch/sm_ps4_ctor_trace.txt right before and after
// calling it, so the last "enter" line names the constructor that crashed.
#include <fcntl.h>
typedef void (*sm_ctor_fn)(void);
extern sm_ctor_fn __preinit_array_start[];
extern sm_ctor_fn __preinit_array_end[];
extern sm_ctor_fn __init_array_start[];
extern sm_ctor_fn __init_array_end[];
extern void _init(void);
extern char __start__[];

static FILE *sm_trace_file;
static int sm_trace_fd = -1;

static void sm_trace_open(void)
{
    const char *path = "sdmc:/switch/sm_ps4_ctor_trace.txt";
    sm_trace_file = fopen(path, "wb");
    if (sm_trace_file) {
        sm_trace_fd = fileno(sm_trace_file);
    } else {
        sm_trace_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }
}

static void sm_trace_line(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    const size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    if (sm_trace_file) {
        fwrite(buf, 1, len, sm_trace_file);
        fflush(sm_trace_file);
    } else if (sm_trace_fd >= 0) {
        (void)!write(sm_trace_fd, buf, len);
    }
    if (sm_trace_fd >= 0) fsync(sm_trace_fd);
}

static void sm_trace_call(const char *kind, size_t i, sm_ctor_fn fn)
{
    const uintptr_t addr = (uintptr_t)fn;
    const uintptr_t base = (uintptr_t)__start__;
    sm_trace_line("[%s%zu] enter fn=%p rel=0x%lx\n", kind, i, (void *)fn,
                  (unsigned long)(addr - base));
    fn();
    sm_trace_line("[%s%zu] ok\n", kind, i);
}

void __wrap___libc_init_array(void)
{
    sm_trace_open();
    sm_trace_line("ctor trace v2 start: base=%p wrap=%p preinit=%zu init=%zu\n",
                  (void *)__start__, (void *)&__wrap___libc_init_array,
                  (size_t)(__preinit_array_end - __preinit_array_start),
                  (size_t)(__init_array_end - __init_array_start));
    for (size_t i = 0; __preinit_array_start + i < __preinit_array_end; ++i)
        sm_trace_call("preinit ", i, __preinit_array_start[i]);
    sm_trace_line("[_init] enter fn=%p rel=0x%lx\n", (void *)&_init,
                  (unsigned long)((uintptr_t)&_init - (uintptr_t)__start__));
    _init();
    sm_trace_line("[_init] ok\n");
    for (size_t i = 0; __init_array_start + i < __init_array_end; ++i)
        sm_trace_call("", i, __init_array_start[i]);
    sm_trace_line("ALL CTORS DONE\n");
    if (sm_trace_file) {
        fclose(sm_trace_file);
        sm_trace_file = NULL;
    } else if (sm_trace_fd >= 0) {
        close(sm_trace_fd);
    }
    sm_trace_fd = -1;
}
#endif

int main(int argc, char **argv)
{
#if defined(SM_CANARY_BUILD) || defined(SM_CANARY_V2_BUILD)
    // Very first line of main(), before consoleInit(NULL) and mkdir(...).
    sm_canary_mark("sdmc:/switch/sm_ps4_canary_main.txt", "canary_main ok\n", false);
#endif
    // This NRO's path, for the relaunch; "launcher" when it relaunched itself from the game
    // (+ and - held), so the launcher shows even with launcher = off.
    if (argc > 0 && argv && argv[0] && strlen(argv[0]) < sizeof(self_path))
        snprintf(self_path, sizeof(self_path), "%s", argv[0]);
    for (int i = 1; i < argc; ++i)
        if (argv[i] && !strcmp(argv[i], "launcher")) bb_launcher_force_open = 1;
        else if (argv[i] && !strcmp(argv[i], "game")) bb_launcher_skip_once = 1; // Restart
    consoleInit(NULL);
    console_thread = true;
    mkdir(BB_DIR, 0777);
    mkdir(LOGS_DIR, 0777);
    keep_run_logs();
    log_file = fopen(LOG_PATH, "w");
    if (log_file) log_fd = fileno(log_file);
    // bbcpu writes instruction failures and register dumps to stderr before
    // exiting. Route them through the same locked writer as the stage log.
    if (log_file && log_route(STDERR_FILENO) < 0)
        report("WARN could not redirect interpreter diagnostics to %s\n", LOG_PATH);
    log_thread_start();
    report("Marvel's Spider-Man (PS4, CUSA11995) Diagnostic Boot, build %s — Port made by CATLANTERN with Grok Bot\n", bb_build_label);
    sm_mount_user_nand();
    find_game_dir();
    report("Reads user-owned game at %s; PS4 imports are partially implemented.\n",
           GAME_DIR);
    if (!log_file) report("WARN cannot open %s\n", LOG_PATH);
    bb_crash_set_log_fd(log_fd); // v6: fault handler also writes sm_ps4_log.txt
    bb_crash_prepare();
    signal(SIGABRT, report_abort);
    report_memory("start");
    {
        const BbGuestHeapInfo *heap = bb_guest_heap_info();
        const unsigned ms = (unsigned)(heap->clear_ticks * 1000 / armGetSystemTickFreq());
        if (heap->stale_held)
            report("Host memory: %zu of %zu samples held an earlier program's data: cleared in %u ms\n",
                   heap->stale_held, heap->stale_samples, ms);
        else if (heap->stale_samples)
            report("Host memory: fresh (%zu samples, all zero)\n", heap->stale_samples);
    }
    perf_clocks_setup();
    Result init_rc = romfsInit();
    if (R_FAILED(init_rc)) {
        report("FAIL romfsInit 0x%08x\n", (unsigned)init_rc);
        pause_for_exit();
        consoleExit(NULL);
        return 1;
    }

    int success = 0;
    char error[512] = {0};
    BbSwitchBootStage stage = {0};
    BbGuestSpace space = {0};
    BbSwitchThreadState threads = {0};
    bool entering_guest = false;
    BbSwitchHle hle = {0};
    BbSwitchFile file = {0};
    BbSwitchPs4Mem *ps4mem = NULL;
    BbSwitchPad pad = {0};
    BbSwitchSync sync = {0};
    BbSwitchKernelSync kernel_sync = {0};
    // config.ini with every setting at its default when the player has none yet.
    bb_config_ensure(SETTINGS_PATH, report);
    // The settings launcher, before any setting is read (launcher = off skips it unless L or R is
    // held). It closes the console while its own screen shows and opens it again after, so report()
    // stays off the screen meanwhile. Closed from the HOME menu while it showed, or Quit chosen in
    // it: no game, and the console stays closed.
    // Stage 1 diagnostic build: bypass Bloodborne launcher UI and boot directly.
    console_thread = true;
    // The loading screen, in place of the boot text, until the game's first frame (taken
    // over from the launcher's screen, or put up now when the launcher was skipped). The boot
    // text comes back only for a failure before the renderer starts (bb_loading_failed).
    if (bb_loading_begin(SETTINGS_PATH) == 0) {
        // The console is closed while the loading screen shows: stdout goes to the log now, as it
        // does from the renderer's start on (a printf to the closed console ends the process).
        fflush(stdout);
        if (log_route(STDOUT_FILENO) < 0) devoptab_list[STDOUT_FILENO] = &null_dotab;
        console_thread = false; // Stage 1 v3: stdout is the log now; vprintf here wrote every line twice
        report("Loading screen: on\n");
    } else {
        console_thread = true;
        report("Loading screen: could not be shown; the boot text stays\n");
    }
    {
        // v31: shader_precache defaults to off for instant boot (skips synchronous WarmUp while
        // Mesa's warm disk cache still serves compiled shaders). Override legacy config.ini=on
        // unless BB_SHADER_PRECACHE=1 is explicitly set in dev/env.txt.
        char precache[16] = "off";
        bb_config_get(SETTINGS_PATH, "shader_precache", precache, sizeof(precache));
        const char *env_precache = getenv("BB_SHADER_PRECACHE");
        if (env_precache && env_precache[0]) {
            report("v31: shader_precache overridden by env BB_SHADER_PRECACHE=%s (config.ini=%s)\n",
                   env_precache, precache);
        } else {
            setenv("BB_SHADER_PRECACHE", "0", 1);
            report("v31: shader_precache=off (instant boot; config.ini=%s; set BB_SHADER_PRECACHE=1 in dev/env.txt to enable)\n",
                   precache);
        }
        // shader_wait = off skips draws whose pipeline is still compiling instead of
        // waiting for it (the renderer's WaitLate).
        char wait[16] = "on";
        bb_config_get(SETTINGS_PATH, "shader_wait", wait, sizeof(wait));
        if (!strcasecmp(wait, "off") || !strcmp(wait, "0")) {
            setenv("BB_SHADER_WAIT", "0", 1);
            report("Shader wait: off (config.ini shader_wait = %s)\n", wait);
        }
        // perf_overlay = on draws the performance overlay, perf_overlay_items what it shows
        // (bb_config.c); the renderer's bb_switch_perf_overlay.cpp reads their names from
        // BB_PERF_OVERLAY_ITEMS.
        int overlay_on = 0;
        char overlay[160] = "";
        const unsigned overlay_items = bb_config_overlay(SETTINGS_PATH, &overlay_on);
        bb_config_overlay_text(overlay_items, overlay, sizeof(overlay));
        if (overlay_on && overlay[0]) {
            setenv("BB_PERF_OVERLAY_ITEMS", overlay, 1);
            report("Performance overlay: %s\n", overlay);
        }
        // shader_overlay = on shows the "Caching shaders" line, with or without the performance
        // overlay (the renderer reads BB_SHADER_OVERLAY). On by default; only off or 0 turn it off.
        char shaders[16] = "on";
        bb_config_get(SETTINGS_PATH, "shader_overlay", shaders, sizeof(shaders));
        const int shaders_on = strcasecmp(shaders, "off") != 0 && strcmp(shaders, "0") != 0;
        setenv("BB_SHADER_OVERLAY", shaders_on ? "1" : "0", 1);
        report("Shader overlay: %s\n", shaders_on ? "on" : "off");
    }
    // Online play is decided before the patches are chosen (bb_switch_online.h). Online wins: no
    // cheats and no user patches then (boot_stage.c), as the launcher holds them off.
    char online_ticked[16] = "";
    const int online_on = bb_config_get(SETTINGS_PATH, "online", online_ticked, sizeof(online_ticked)) &&
                          (!strcasecmp(online_ticked, "on") || !strcmp(online_ticked, "1"));
    {
        char cheats[16] = "";
        const int use = !online_on && !(bb_config_get(SETTINGS_PATH, "cheats", cheats, sizeof(cheats)) && !strcmp(cheats, "off"));
        /* Stage 1 offline: online disabled */ (void)use;
    }
    if (bb_switch_boot_prepare(GAME_DIR, PATCH_XML, SETTINGS_PATH, &stage,
                               progress, NULL, error, sizeof(error))) goto done;
    report("Prepared image %" PRIu64 " bytes, entry +0x%" PRIx64
           ", %zu loads, %zu imports\n", stage.boot.size, stage.boot.entry,
           stage.boot.load_count, stage.boot.name_count);

    const BbGuestHeapInfo *heap = bb_guest_heap_info();
    report("Heap carve: %s (%u), override %#" PRIxPTR " + %zu MiB, "
           "host allocator %zu MiB, guest %#" PRIxPTR " + %zu MiB\n",
           heap_status_name(heap->status), (unsigned)heap->status,
           heap->override_base,
           heap->override_bytes >> 20, heap->allocator_bytes >> 20,
           heap->guest_base, heap->guest_bytes >> 20);
    if (!bb_guest_heap_available()) {
        snprintf(error, sizeof(error),
                 "KaiHEN heap carve unavailable: %s (status %u)",
                 heap_status_name(heap->status), (unsigned)heap->status);
        goto done;
    }
    Result rc = bb_guest_space_init(&space, BB_GUEST_COMPACT_BYTES, BB_GUEST_IOS_BASE);
    if (R_FAILED(rc)) {
        snprintf(error, sizeof(error), "cannot reserve 6 GiB guest VA (Result 0x%08x)",
                 (unsigned)rc);
        goto done;
    }
    report("Guest VA: base %#" PRIxPTR ", span %zu MiB, backend %s\n",
           space.base, space.size >> 20,
           space.heap_backed ? "KaiHEN heap carve" : "sparse test");
    // An earlier run's data cleared first (guest_memory.h).
    {
        const uint64_t start = armGetSystemTick();
        size_t samples = 0;
        const size_t held = bb_guest_space_clear_stale(&space, &samples);
        if (held)
            report("Guest memory: %zu of %zu samples held an earlier run's data: cleared in %u ms\n", held,
                   samples, (unsigned)((armGetSystemTick() - start) * 1000 / armGetSystemTickFreq()));
        else
            report("Guest memory: fresh (%zu samples, all zero)\n", samples);
    }
    bb_guest_copy_bind(space.base, space.size);
    ps4mem = bb_switch_ps4mem_create(space.base, space.size,
                                      memory_log, NULL);
    if (!ps4mem) {
        snprintf(error, sizeof(error), "cannot initialize compact PS4 direct/flexible memory");
        goto done;
    }
    report("PS4 memory: %llu MiB direct, %llu MiB flexible; identity view only\n",
           (unsigned long long)(BB_PS4MEM_DIRECT_BYTES >> 20), (unsigned long long)(BB_PS4MEM_FLEX_BYTES >> 20));

    uint8_t *image = bb_guest_low_map(&space, page_round((size_t)stage.boot.size));
    if (!image) {
        snprintf(error, sizeof(error), "cannot map prepared image into guest VA");
        goto done;
    }
    memcpy(image, stage.boot.image, (size_t)stage.boot.size);
    // The player's enabled cheats (user/cheats, boot/bb_user_mods.c), now, while the original bytes
    // are still here to check them against: before relocation and the patches. config.ini cheats =
    // off turns the whole table off (the launcher's "Use cheats"). Every cheat is read either way and
    // kept for the in-game menu, which switches them while the game runs (bb_user_cheats_sync).
    {
        char cheats[16] = "";
        int use = !(bb_config_get(SETTINGS_PATH, "cheats", cheats, sizeof(cheats)) && !strcmp(cheats, "off"));
        if (!use)
            report("Cheats: off (config.ini cheats = off): none applied now; each cheat's own switch is kept\n");
        else if (online_on) {
            use = 0;
            report("Cheats: off while online play is on: none applied now; each cheat's own switch is kept\n");
        }
        /* Stage 1: Bloodborne cheats disabled */ (void)use;
    }
    free(stage.boot.image);
    stage.boot.image = NULL;
    report("Mapped image at %#" PRIxPTR "\n", (uintptr_t)image);
    bb_switch_cpu_set_low_allocator(cpu_low_alloc, &space);
    // The general renderer's window takes the default VI layer, so the console framebuffer is
    // released now, before import linking asks the renderer for its GNM/VideoOut functions.
    // Or the loading screen's, which the renderer's presenter then carries on drawing.
    console_thread = false;
    fflush(stdout);
    if (bb_loading_showing()) {
        bb_loading_step("Starting the renderer");
        bb_loading_hand_to_renderer();
    } else {
        consoleExit(NULL);
        bb_screen_close(); // the console's screen stays open until here
    }
    console_released = true;
    if (log_file) {
        if (log_route(STDOUT_FILENO) < 0) report("Failed to redirect stdout after closing the console\n");
        if (log_route(STDERR_FILENO) < 0) report("Failed to redirect stderr after closing the console\n");
    }
    {
        const BbSwitchBbgpuConfig gpu_config = {
            .memory = ps4mem, .guest_base = space.base, .guest_bytes = space.size,
            .image = image, .image_size = stage.boot.size, .procparam = stage.boot.procparam,
            .title = "Marvel's Spider-Man", .serial = "CUSA11995", .user_dir = BB_DIR "/user",
        };
        // Stage 1 v15: linear GPU->CPU image readbacks. Spider-Man writes -1.0f into the last
        // float of its "Occlusion Coverage Texture" (+0x13ea31b) and spins at +0x13ea4ad until the
        // GPU's result replaces it. Without this flag the texture cache never copies linear
        // GPU-written images back to guest memory (texture_cache.cpp FindRenderTarget/FindTexture).
        // Set before bb_switch_bbgpu_init: the flag is read once, when the TextureCache is built
        // inside it (emulator_settings.h Flag(): first character '1', 'y' or 't' means on).
        // sdmc:/switch/sm_ps4/dev/env.txt is applied inside bb_switch_bbgpu_init and can override.
        setenv("BB_READBACK_LINEAR", "1", 1);
        {
            const char *rb = getenv("BB_READBACK_LINEAR");
            report("BB_READBACK_LINEAR=%s: linear GPU->CPU image readbacks %s\n", rb ? rb : "(unset)",
                   rb && (rb[0] == '1' || rb[0] == 'y' || rb[0] == 't') ? "enabled" : "off");
        }
        // Stage 1 v24: GPU breadcrumbs on (notes only) so a GPU fault prints the unfinished
        // submission's draws/dispatches and shader hashes via bb_gpu_driver_failed.
        // BB_TEXTURE_COPY back to the default 1 (v21's 2 did not help and cost ~150 MiB).
        // The targeted submit-each trap (vk_breadcrumbs.cpp) arms itself at the first draw with a
        // suspect level shader. dev/env.txt can still override.
        // v24: the trap arms when CompileModule compiles shader 0x2d7dc720 (no draw-time list).
        // v29: breadcrumbs off by default (GPU fault gone since the toaster); dev/env.txt can
        // still turn them on with BB_BREADCRUMBS=1.
        setenv("BB_BREADCRUMBS", "0", 0);
        // v34: disable hot-path telemetry by default (restores InPlaceMemo in BufferCache and removes
        // mutex/hashmap overhead on render-pass breaks). Still opt-in via dev/env.txt.
        setenv("BB_BUFFER_STATS", "0", 0);
        setenv("BB_PASS_BREAKS", "0", 0);
        {
            const char *bc = getenv("BB_BREADCRUMBS"), *tc = getenv("BB_TEXTURE_COPY"),
                       *se = getenv("BB_SUBMIT_EACH");
            const char *hf = getenv("BB_HONEST_FLUSH_US"), *vrs = getenv("BB_VRS"),
                       *vrsm = getenv("BB_VRS_MODE");
            const char *bs = getenv("BB_BUFFER_STATS"), *pb = getenv("BB_PASS_BREAKS");
            const char *fsr1 = getenv("BB_FSR1");
            report("v35: BB_BREADCRUMBS=%s BB_TEXTURE_COPY=%s BB_SUBMIT_EACH=%s BB_HONEST_FLUSH_US=%s BB_VRS=%s BB_VRS_MODE=%s BB_FSR1=%s BB_BUFFER_STATS=%s BB_PASS_BREAKS=%s\n",
                   bc ? bc : "(unset)", tc ? tc : "(unset)", se ? se : "0",
                   hf ? hf : "2000(default)", vrs ? vrs : "off(default)", vrsm ? vrsm : "all(default)",
                   fsr1 ? fsr1 : "off(default)", bs ? bs : "0", pb ? pb : "0");
        }
        report("STAGE general renderer start\n");
        if (bb_switch_bbgpu_init(&gpu_config, error, sizeof(error))) goto done;
    }

    const uint64_t tls_offset = stage.boot.main_tls[0];
    const uint64_t tls_filesz = stage.boot.main_tls[1];
    if (tls_offset > stage.boot.size ||
        tls_filesz > stage.boot.size - tls_offset) {
        snprintf(error, sizeof(error), "main PS4 TLS template is outside the image");
        goto done;
    }
    const BbSwitchThreadCallbacks thread_callbacks = {
        .alloc_guest = hle_alloc,
        .enter_guest = thread_guest_enter,
        .set_pointer = thread_set_pointer,
        .set_label = thread_set_label,
        .written = hle_written,
        .log = thread_message,
        .opaque = &space,
    };
    if (bb_switch_thread_init(&threads, &thread_callbacks,
                              image + tls_offset, tls_filesz,
                              stage.boot.main_tls[2],
                              stage.boot.main_tls[3])) {
        snprintf(error, sizeof(error), "cannot initialize PS4 thread/TLS bridge");
        goto done;
    }
    threads.guest_base = space.base;
    threads.guest_size = space.size;
    if (bb_switch_hle_init(&hle, hle_alloc, hle_guest_call, hle_log,
                           hle_written, &space, stage.boot.init_env_is_ret)) {
        snprintf(error, sizeof(error), "cannot initialize PS4 import context");
        goto done;
    }
    hle.errno_slot = bb_switch_thread_errno_slot;
    sm_switch_hle_init(report, bb_switch_thread_errno_slot);
    static char playgo_path[sizeof(game_dir) + 32], trophy_root[sizeof(game_dir) + 16];
    snprintf(playgo_path, sizeof(playgo_path), "%s/sce_sys/playgo-chunk.dat", GAME_DIR);
    snprintf(trophy_root, sizeof(trophy_root), "%s/sce_sys", GAME_DIR);
    hle.playgo_path = playgo_path;
    hle.trophy_root = trophy_root;
    {
        // Unlocked trophies are kept in user/trophies and shown in a popup; with the
        // player's own trophy key, with their names and grades, and the platinum follows.
        hle.trophy_save_dir = BB_DIR "/user/trophies";
        char key[96] = "";
        if (bb_config_get(SETTINGS_PATH, "trophy_key", key, sizeof(key)) && key[0]) {
            if (parse_trophy_key(key, hle.trophy_key)) {
                hle.trophy_key_set = 1;
                report("Trophy key: set in config.ini\n"); // never the key itself
            } else {
                report("Trophy key: config.ini's trophy_key is not 32 hex digits; ignored\n");
            }
            memset(key, 0, sizeof(key));
        }
        char popups[16] = "on";
        bb_config_get(SETTINGS_PATH, "trophy_popups", popups, sizeof(popups));
        const int popups_off = !strcasecmp(popups, "off") || !strcmp(popups, "0");
        if (popups_off) report("Trophy popups: off (config.ini trophy_popups = %s)\n", popups);
        // Always handed to the HLE, so the in-game menu can switch popups on or off.
        bb_ingame_set_trophy_popups(!popups_off);
        hle.trophy_unlocked = trophy_popup;
        // The grade icons (<grade>.png) for the popup and the in-game Trophies page: shadPS4's,
        // shipped in the RomFS (bootrun/CMakeLists.txt).
        setenv("BB_TROPHY_ICON_DIR", "romfs:/trophy-icons", 1);
    }
    hle.guest_base = space.base;
    hle.guest_size = space.size;
    if (bb_switch_file_init(&file, GAME_DIR,
                            BB_DIR "/user",
                            hle_written, NULL)) {
        snprintf(error, sizeof(error), "cannot initialize game file provider");
        goto done;
    }
    file.guest_base = space.base;
    file.guest_size = space.size;
    file.errno_slot = bb_switch_thread_errno_slot;
    {
        // Mods (BB_DIR/mods/<mod>/dvdroot_ps4), as config.ini's mods says (on when unset), less the
        // folders in mods_off (the launcher's Mods page); none while online play is on, as cheats
        // and patches.
        char mods[256] = "on", mods_off[1024] = "", online[16] = "";
        bb_config_get(SETTINGS_PATH, "mods", mods, sizeof(mods));
        bb_config_get(SETTINGS_PATH, "mods_off", mods_off, sizeof(mods_off));
        if (bb_config_get(SETTINGS_PATH, "online", online, sizeof(online)) &&
            (!strcasecmp(online, "on") || !strcmp(online, "1")))
            report("Mods: off while online play is on\n");
        else
            bb_switch_file_mods(BB_DIR "/mods", mods, mods_off, report);
    }
    {
        // Key guide icons. switch (default): the Switch 2 buttons; playstation: the game's.
        char prompts[32] = "switch";
        bb_config_get(SETTINGS_PATH, "button_prompts", prompts, sizeof(prompts));
        if (!strncasecmp(prompts, "playstation", 4) || !strcmp(prompts, "0") || !strcasecmp(prompts, "off")) {
            setenv("BB_BUTTON_PROMPTS", "0", 1);
            report("Button prompts: the game's own (config.ini button_prompts = %s)\n", prompts);
        } else {
            bb_switch_prompts_start();
        }
    }
    {
        // swap_ab_xy. on: A confirms and B goes back, X and Y traded; the icons follow.
        char swap[16] = "off";
        bb_config_get(SETTINGS_PATH, "swap_ab_xy", swap, sizeof(swap));
        const int on = !strcasecmp(swap, "on") || !strcmp(swap, "1");
        bb_switch_pad_set_swap_faces(on);
        if (on) {
            setenv("BB_SWAP_BUTTONS", "1", 1);
            report("Buttons: A and B, and X and Y, swapped (config.ini swap_ab_xy = %s)\n", swap);
        }
    }
    if (bb_switch_pad_init_switch(&pad)) {
        snprintf(error, sizeof(error), "cannot initialize Switch controller input");
        goto done;
    }
    if (bb_switch_sync_init(&sync, hle_alloc, hle_written, &space) ||
        bb_switch_kernel_sync_init(&kernel_sync, hle_alloc, hle_written, &space)) {
        snprintf(error, sizeof(error), "cannot initialize PS4 synchronization services");
        goto done;
    }
    BbSwitchGpuMemory gpu_memory = {&space, ps4mem, (uintptr_t)image, &stage.boot};
    bb_switch_atrac9_bind(&gpu_memory);
    int old_hunters_addon = 0;
    {
        // The Old Hunters. Its data ships in the game's 1.09 files; the game turns it on when app
        // parameter 1 (USER_DEFINED_PARAM_1, read at start) has a non-zero tens digit, as the
        // editions that include it have. The game's own debug switch for it sets that digit to 1; so does this,
        // without touching the game's code. config.ini old_hunters = off leaves it as it is.
        check_dlc_files(&stage.content.sku, stage.content.user_params);
        /* Stage 1 v3 Spider-Man: Bloodborne's Old Hunters switch is not applied (it would add 10 to
         * app parameter 1 and report BB's add-on SPEXPANSIONDLC03). */
        char dlc[16] = "off";
        (void)bb_config_get; /* config.ini old_hunters (default on) ignored for Spider-Man */
        const uint32_t was = stage.content.user_params[0];
        if (!strcasecmp(dlc, "off") || !strcmp(dlc, "0")) {
            report("DLC: The Old Hunters off (config.ini old_hunters = %s); app parameter 1 = %u\n",
                   dlc, (unsigned)was);
        } else if ((was / 10) % 10) {
            report("DLC: The Old Hunters on (app parameter 1 = %u already includes it)\n", (unsigned)was);
            old_hunters_addon = 1;
        } else {
            stage.content.user_params[0] = was + 10;
            report("DLC: The Old Hunters on (app parameter 1: %u -> %u)\n", (unsigned)was,
                   (unsigned)stage.content.user_params[0]);
            old_hunters_addon = 1;
        }
    }
    const uint32_t content_values[5] = {
        stage.content.sku,
        stage.content.user_params[0], stage.content.user_params[1],
        stage.content.user_params[2], stage.content.user_params[3],
    };
    if (bb_switch_hle_set_content_profile(&hle, content_values)) {
        snprintf(error, sizeof(error), "cannot install game content profile");
        goto done;
    }
    // Also the add-on a PS4 that bought The Old Hunters reports
    // (UP9000-CUSA00900_00-SPEXPANSIONDLC03, an unlock key with no data), so both of the game's
    // DLC checks see it: the edition digit above and the add-on list.
    if (old_hunters_addon)
        report("DLC: add-on SPEXPANSIONDLC03 reported as owned: %s\n",
               bb_switch_hle_set_addon(&hle, "SPEXPANSIONDLC03") ? "failed" : "ok");
    if (stage.boot.procparam && stage.boot.procparam >= stage.boot.size) {
        snprintf(error, sizeof(error), "process parameter is outside the image");
        goto done;
    }
    bb_switch_hle_set_procparam(&hle, stage.boot.procparam
                               ? image + stage.boot.procparam : NULL);
    for (size_t i = 0; i < stage.boot.module_count; ++i) {
        const struct BbBootModule *module = &stage.boot.modules[i];
        if (!module->tls_module) continue;
        if (module->tls_address >= stage.boot.size ||
            module->tls_filesz > stage.boot.size - module->tls_address ||
            bb_switch_hle_set_module_tls(&hle, (unsigned)module->tls_module,
                                         image + module->tls_address,
                                         module->tls_filesz,
                                         module->tls_memsz)) {
            snprintf(error, sizeof(error), "invalid linked module %zu TLS", i);
            goto done;
        }
    }

    if (stage.boot.name_count > UINT32_MAX ||
        stage.boot.name_count > (SIZE_MAX / PAGE_SIZE) - 1) {
        snprintf(error, sizeof(error), "too many imports");
        goto done;
    }
    const size_t trap_bytes = page_round((stage.boot.name_count + 1) * 32);
    uint8_t *traps = bb_guest_low_map(&space, trap_bytes);
    if (!traps) {
        snprintf(error, sizeof(error), "cannot map function import traps");
        goto done;
    }
    if (bb_switch_make_function_traps(&stage.boot, traps, trap_bytes,
                                      unresolved_import, error, sizeof(error)))
        goto done;
    active_boot = &stage.boot;
    const BbSwitchProviders providers = {
        .hle = &hle, .file = &file, .memory = ps4mem,
        .threads = &threads, .pad = &pad,
        .sync = &sync, .kernel_sync = &kernel_sync,
    };
    const BbSwitchRelocOptions reloc_options = {
        .resolve_import = resolve_import,
        .missing_data = missing_data_import,
        .missing_function = missing_function_import,
        .resolve_native = resolve_native,
        .context = (void *)&providers,
        .function_traps = traps,
        .function_traps_size = trap_bytes,
        .tls_displacement = 0,
        .use_native_bindings = 1,
    };
    BbSwitchRelocStats reloc_stats = {0};
    // Online play, when bb_switch_online_decide chose it (after the renderer read dev/env.txt).
    /* Stage 1 offline */
    report("STAGE import linking and relocation\n");
    bb_loading_step("Linking the game");
    if (bb_switch_relocate(&stage.boot, image, (size_t)stage.boot.size,
                           &reloc_options, &reloc_stats, error, sizeof(error)))
        goto done;
    report("Relocations: %zu relative, %zu linked native, %zu function traps, "
           "%zu TLS slots\n", reloc_stats.base_relative,
           reloc_stats.native_bindings, reloc_stats.function_traps,
           reloc_stats.tls_slots);
    if (missing_function_count)
        report("Unsupported PS4 functions (%zu; the port stops if the game calls one): %s\n",
               missing_function_count, missing_functions);
    if (reloc_stats.first_unresolved_function[0]) {
        char label[256];
        bb_switch_import_label(label, sizeof(label),
                               reloc_stats.first_unresolved_function);
        report("First unsupported function import: %s\n", label);
    }
    /* Stage 1 offline */
    BbSwitchPatchStats patches = {0};
    if (bb_switch_apply_patches(&stage, image, (size_t)stage.boot.size,
                                &patches, error, sizeof(error))) goto done;
    report("Patches: %" PRIu64 " writes, %" PRIu64 " bytes; %" PRIu64
           " pointers rebased\n", patches.writes, patches.bytes,
           patches.pointers_rebased);

    if (bb_switch_cpu_register(&stage.boot, image, traps, trap_bytes,
                               error, sizeof(error))) goto done;
    // The game's functions compiled ahead of time (bloodborne-recomp, from the
    // player's own eboot), linked in when built; each one whose bytes the patches changed stays
    // with the interpreter (bbcpu's hash check). Without the library this only logs.
    setenv("BB_RECOMP_TARGETS", "0", 0); // v34: off by default (avoids hot-path atomic step_counts); opt-in via dev/env.txt
    // The frame rate hooks' values (boot/bb_frame_rate.c; the recompiled code reads them).
    /* Stage 1: Bloodborne frame rate hooks disabled */
    // Host versions of hot game functions, set before the library so it leaves them out.
    /* Stage 1: Bloodborne native inflate_fast disabled */
    sm_mem_hooks_load((uint64_t)(uintptr_t)image, report);
    bbcpu_recomp_load((uint64_t)(uintptr_t)image);
    route_new_delete(image, stage.boot.size);
    report("CPU: interpreter registered; entering PS4 startup\n");
    uint64_t guest_result = 0;
    bb_crash_guest((uintptr_t)image);
    bb_loading_step("Starting the game"); // until its first frame (the renderer ends it)
    bb_ingame_menu_start(SETTINGS_PATH, report); // + and - tapped in game
    /* Stage 1 offline */
    entering_guest = true;
    {
        const int entered = enter_guest_on_big_stack(&stage.boot, image, &space, &threads,
                                                     &guest_result, error, sizeof(error));
        if (entered == GUEST_LEFT || entered == GUEST_LEFT_STRAGGLERS)
            return_to_launcher(entered == GUEST_LEFT_STRAGGLERS); // does not return
        if (entered) goto done;
    }
    success = 1;

done:
    // A failure while the loading screen shows. Before the renderer, the boot text comes
    // back to show it (below); after, the loading screen shows it until + is pressed.
    bool wait_on_loading_screen = false;
    if (!success && !entering_guest && bb_loading_showing()) {
        const int shown = bb_loading_failed(error[0] ? error : "unknown boot failure");
        if (shown == 1) console_thread = true; // the boot text is back: FAIL shows there
        wait_on_loading_screen = shown == 0;
    }
    if (!success) report("FAIL %s\n", error[0] ? error : "unknown boot failure");
    else report("STOP guest execution returned or finalized\n");
    if (wait_on_loading_screen) wait_for_plus();
    // Module initializers can already have spawned guest threads. Terminate
    // with the providers and their stack contexts alive on a startup failure.
    if (entering_guest) { log_sync_hard(); exit(success ? 0 : 1); }
    bb_switch_kernel_sync_shutdown(&kernel_sync);
    bb_switch_sync_shutdown(&sync);
    bb_switch_file_exit(&file);
    bb_switch_ps4mem_destroy(ps4mem);
    bb_switch_audio_shutdown();
    bb_switch_boot_free(&stage);
    sm_unmount_user_nand();
    romfsExit();
    // After the console was handed over (renderer or guest), there is no console to show or exit.
    if (!console_released) pause_for_exit();
    if (log_file) fclose(log_file);
    if (!console_released) {
        consoleExit(NULL);
        bb_screen_close();
    }
    return success ? 0 : 1;
}
