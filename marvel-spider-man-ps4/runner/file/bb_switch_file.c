#include "bb_nid.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Switch 2 adaptation of the read-only game-file contracts in
// bloodborne-runtime/src/runtime_file.c (bloodborne-native, GPL-2.0-or-later).
// Writable scratch storage is separate from the read-only game mount.
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#include "bb_switch_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#define MAX_FILES 1024
#define MAX_GUEST_PATH 4096
#define ERR(n) ((int32_t)(UINT32_C(0x80020000) | (n)))

typedef struct { int64_t sec, nsec; } GuestTimespec;
typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink;
    uint32_t uid, gid, rdev;
    GuestTimespec atime, mtime, ctime;
    int64_t size, blocks;
    uint32_t blksize, flags, gen;
    int32_t lspare;
    GuestTimespec birthtime;
} GuestStat;
_Static_assert(sizeof(GuestStat) == 120, "PS4 stat layout");

typedef struct {
    char name[256];
    uint8_t type;
} DirEntry;
typedef struct {
    DirEntry *entries;
    size_t count;
} Listing;
typedef struct {
    int used;
    int host;
    Listing *dir;
    size_t position;
    int refs;
    int closing;
    int track_pos;
    off_t guest_pos;
    off_t host_pos;
#ifdef __SWITCH__
    char *save_temp;
    unsigned char save_slot, dirty, write_failed;
#endif
    char path[1024];
} FileSlot;

static BbSwitchFile *active;
static FileSlot slots[MAX_FILES];
static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t slot_locks[MAX_FILES];
static pthread_once_t slot_locks_once = PTHREAD_ONCE_INIT;

// v36: lightweight periodic IO counters (reported every 10 s via crash_report.c, zero per-call logging).
static _Atomic uint64_t v35_pread_calls, v35_pread_bytes, v35_pread_ticks;
static _Atomic uint64_t v35_read_calls, v35_read_bytes, v36_read_ticks;

void bb_switch_file_io_report(void)
{
    const uint64_t pc = atomic_exchange_explicit(&v35_pread_calls, 0, memory_order_relaxed);
    const uint64_t pb = atomic_exchange_explicit(&v35_pread_bytes, 0, memory_order_relaxed);
    const uint64_t pt = atomic_exchange_explicit(&v35_pread_ticks, 0, memory_order_relaxed);
    const uint64_t rc = atomic_exchange_explicit(&v35_read_calls, 0, memory_order_relaxed);
    const uint64_t rb = atomic_exchange_explicit(&v35_read_bytes, 0, memory_order_relaxed);
    const uint64_t rt = atomic_exchange_explicit(&v36_read_ticks, 0, memory_order_relaxed);
    if (!pc && !rc) return;
#ifdef __SWITCH__
    const double freq = (double)armGetSystemTickFreq();
    const double pms = (double)pt * 1000.0 / freq;
    const double rms = (double)rt * 1000.0 / freq;
#else
    const double pms = 0.0, rms = 0.0;
#endif
    const double avg_kib = rc ? ((double)rb / (double)rc / 1024.0) : 0.0;
    fprintf(stderr, "v36 IO (10s): pread %llu calls, %.2f MiB, %.1f ms | read %llu calls, %.2f MiB, %.1f ms (avg %.1f KiB)\n",
            (unsigned long long)pc, (double)pb / (1024.0 * 1024.0), pms,
            (unsigned long long)rc, (double)rb / (1024.0 * 1024.0), rms, avg_kib);
}

static void init_slot_locks(void)
{
    for (int i = 0; i < MAX_FILES; ++i)
        pthread_mutex_init(&slot_locks[i], NULL);
}

static FileSlot *slot_acquire_io(int fd, int *out_host, int *out_track)
{
    pthread_once(&slot_locks_once, init_slot_locks);
    pthread_mutex_lock(&file_lock);
    FileSlot *slot = (fd >= 3 && fd < MAX_FILES && slots[fd].used) ? &slots[fd] : NULL;
    if (!slot || slot->host < 0) {
        pthread_mutex_unlock(&file_lock);
        return NULL;
    }
    slot->refs++;
    *out_host = slot->host;
    *out_track = slot->track_pos;
    pthread_mutex_unlock(&file_lock);
    pthread_mutex_lock(&slot_locks[fd]);
    return slot;
}

static void free_listing(Listing *listing);

static void slot_release_io(int fd, FileSlot *slot)
{
    pthread_mutex_unlock(&slot_locks[fd]);
    pthread_mutex_lock(&file_lock);
    if (--slot->refs == 0 && slot->closing) {
        FileSlot copy = *slot;
        memset(slot, 0, sizeof(*slot));
        pthread_mutex_unlock(&file_lock);
        if (copy.host >= 0) close(copy.host);
        free_listing(copy.dir);
        return;
    }
    pthread_mutex_unlock(&file_lock);
}
#ifdef __SWITCH__
static int save_translate(const char *, char *, size_t);
static void save_reset(void);
static int save_close(FileSlot *, int);
#endif


static void written(void *address, size_t bytes)
{
    if (bytes && active && active->written)
        active->written((uintptr_t)address, bytes, active->opaque);
}

static int guest_errno(int error)
{
    switch (error) {
    case 0: return 0;
    case EPERM: return 1; case ENOENT: return 2; case ESRCH: return 3;
    case EINTR: return 4; case EIO: return 5; case ENXIO: return 6;
    case E2BIG: return 7; case ENOEXEC: return 8; case EBADF: return 9;
    case ECHILD: return 10; case EDEADLK: return 11; case ENOMEM: return 12;
    case EACCES: return 13; case EFAULT: return 14; case EBUSY: return 16;
    case EEXIST: return 17; case EXDEV: return 18; case ENODEV: return 19;
    case ENOTDIR: return 20; case EISDIR: return 21; case EINVAL: return 22;
    case ENFILE: return 23; case EMFILE: return 24; case ENOTTY: return 25;
    case EFBIG: return 27; case ENOSPC: return 28; case ESPIPE: return 29;
    case EROFS: return 30; case EMLINK: return 31; case EPIPE: return 32;
    case ERANGE: return 34; case EAGAIN: return 35; case ENAMETOOLONG: return 63;
    case ENOTEMPTY: return 66; case ETIMEDOUT: return 60; case ELOOP: return 62;
    case ENOSYS: return 78; case EOVERFLOW: return 84; case ECANCELED: return 85;
    default: return 5;
    }
}

static int64_t sce_result(int64_t value)
{
    return value < 0 ? ERR(guest_errno((int)-value)) : value;
}

static int starts_mount(const char *guest, const char *mount)
{
    const size_t n = strlen(mount);
    return !strncmp(guest, mount, n) && (!guest[n] || guest[n] == '/');
}

static int safe_components(const char *path)
{
    for (const char *p = path; *p;) {
        while (*p == '/') ++p;
        const char *end = p;
        while (*end && *end != '/') ++end;
        if (end - p == 2 && p[0] == '.' && p[1] == '.') return 0;
        p = end;
    }
    return 1;
}

// Mods (bb_switch_file_mods). Built before the game's threads start, read-only after.
#define MAX_MODS 16
typedef struct {
    char *path;            // "/dvdroot_ps4/..." as in the mod
    unsigned char mod;     // index in mod_roots; lower wins
} ModFile;
static ModFile *mod_files;
static size_t mod_count, mod_capacity;
static char mod_roots[MAX_MODS][512];
static size_t mod_root_count;
static char mods_prefix[512];

static int mod_compare(const void *a, const void *b)
{
    const ModFile *x = a, *y = b;
    const int c = strcasecmp(x->path, y->path);
    return c ? c : (int)x->mod - (int)y->mod;
}

static int mod_key_compare(const void *key, const void *entry)
{
    return strcasecmp((const char *)key, ((const ModFile *)entry)->path);
}

// Every file under root + rel (rel: "/dvdroot_ps4..."), recursively.
static void mod_walk(const char *root, char *rel, size_t rel_len, unsigned char mod)
{
    char dir_path[1024];
    if (snprintf(dir_path, sizeof(dir_path), "%s%s", root, rel) >= (int)sizeof(dir_path)) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        const char *name = entry->d_name;
        if (name[0] == '.') continue;
        const size_t n = strlen(name);
        if (rel_len + 1 + n >= 512) continue;
        rel[rel_len] = '/';
        memcpy(rel + rel_len + 1, name, n + 1);
        int is_dir = -1;
#ifdef DT_DIR
        if (entry->d_type == DT_DIR) is_dir = 1;
        else if (entry->d_type == DT_REG) is_dir = 0;
#endif
        if (is_dir < 0) {
            char full[1024];
            struct stat st;
            if (snprintf(full, sizeof(full), "%s%s", root, rel) >= (int)sizeof(full) || stat(full, &st)) {
                rel[rel_len] = 0;
                continue;
            }
            is_dir = S_ISDIR(st.st_mode) ? 1 : S_ISREG(st.st_mode) ? 0 : -1;
        }
        if (is_dir == 1) {
            mod_walk(root, rel, rel_len + 1 + n, mod);
        } else if (is_dir == 0) {
            if (mod_count == mod_capacity) {
                const size_t next = mod_capacity ? mod_capacity * 2 : 1024;
                ModFile *grown = realloc(mod_files, next * sizeof(*grown));
                if (!grown) { rel[rel_len] = 0; break; }
                mod_files = grown;
                mod_capacity = next;
            }
            char *copy = strdup(rel);
            if (copy) mod_files[mod_count++] = (ModFile){copy, mod};
        }
        rel[rel_len] = 0;
    }
    closedir(dir);
}

// 1 when `name` is in a comma list (its place in *rank), else 0.
static int mod_listed(const char *list, const char *name, size_t *rank)
{
    size_t index = 0;
    for (const char *p = list; *p;) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        const char *end = p;
        while (*end && *end != ',') ++end;
        const char *last = end;
        while (last > p && (last[-1] == ' ' || last[-1] == '\t')) --last;
        if (last > p && (size_t)(last - p) == strlen(name) && !strncasecmp(p, name, (size_t)(last - p))) {
            *rank = index;
            return 1;
        }
        if (last > p) ++index;
        p = end;
    }
    return 0;
}

static int mod_chosen(const char *choice, const char *name, size_t *rank)
{
    return !strcasecmp(choice, "on") || mod_listed(choice, name, rank);
}

static int mod_name_compare(const void *a, const void *b)
{
    return strcasecmp(*(const char *const *)a, *(const char *const *)b);
}

size_t bb_switch_file_mods(const char *mods_dir, const char *choice, const char *skip,
                           void (*report)(const char *format, ...))
{
    if (!mods_dir || !*mods_dir || mod_count) return mod_count;
    if (!choice || !*choice || !strcmp(choice, "1")) choice = "on";
    if (!strcasecmp(choice, "off") || !strcmp(choice, "0")) {
        report("Mods: off (config.ini mods = off)\n");
        return 0;
    }
    DIR *dir = opendir(mods_dir);
    if (!dir) {
        report("Mods: none (no %s)\n", mods_dir);
        return 0;
    }
    // The chosen folders that hold a dvdroot_ps4, in priority order.
    char *names[64];
    size_t ranks[64], count = 0, switched_off = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) && count < 64) {
        if (entry->d_name[0] == '.') continue;
        size_t rank = 0, unused = 0;
        if (!mod_chosen(choice, entry->d_name, &rank)) continue;
        if (skip && mod_listed(skip, entry->d_name, &unused)) {
            report("Mods: %s switched off\n", entry->d_name);
            ++switched_off;
            continue;
        }
        char probe[1024];
        struct stat st;
        if (snprintf(probe, sizeof(probe), "%s/%s/dvdroot_ps4", mods_dir, entry->d_name) >= (int)sizeof(probe) ||
            stat(probe, &st) || !S_ISDIR(st.st_mode)) {
            report("Mods: %s/%s has no dvdroot_ps4 folder; skipped\n", mods_dir, entry->d_name);
            continue;
        }
        names[count] = strdup(entry->d_name);
        ranks[count] = rank;
        if (names[count]) ++count;
    }
    closedir(dir);
    if (strcasecmp(choice, "on")) {
        // A list: its order.
        for (size_t i = 1; i < count; ++i)
            for (size_t j = i; j > 0 && ranks[j - 1] > ranks[j]; --j) {
                char *n = names[j]; names[j] = names[j - 1]; names[j - 1] = n;
                size_t r = ranks[j]; ranks[j] = ranks[j - 1]; ranks[j - 1] = r;
            }
    } else {
        qsort(names, count, sizeof(names[0]), mod_name_compare);
    }
    for (size_t i = 0; i < count && mod_root_count < MAX_MODS; ++i) {
        char *root = mod_roots[mod_root_count];
        if (snprintf(root, sizeof(mod_roots[0]), "%s/%s", mods_dir, names[i]) < (int)sizeof(mod_roots[0])) {
            char rel[512] = "/dvdroot_ps4";
            const size_t before = mod_count;
            mod_walk(root, rel, strlen(rel), (unsigned char)mod_root_count);
            report("Mods: %s, %zu files\n", names[i], mod_count - before);
            ++mod_root_count;
        }
    }
    for (size_t i = 0; i < count; ++i) free(names[i]);
    if (!mod_count) {
        if (switched_off) report("Mods: every mod switched off\n");
        else report("Mods: on, none found in %s\n", mods_dir);
        return 0;
    }
    qsort(mod_files, mod_count, sizeof(*mod_files), mod_compare);
    // One entry a path: the winning mod's.
    size_t kept = 0, shadowed = 0;
    for (size_t i = 0; i < mod_count; ++i) {
        if (kept && !strcasecmp(mod_files[kept - 1].path, mod_files[i].path)) {
            free(mod_files[i].path);
            ++shadowed;
            continue;
        }
        mod_files[kept++] = mod_files[i];
    }
    mod_count = kept;
    snprintf(mods_prefix, sizeof(mods_prefix), "%s/", mods_dir);
    report("Mods: %zu game files replaced%s\n", mod_count,
           shadowed ? " (some in more than one mod: the first one's used)" : "");
    return mod_count;
}

int bb_switch_file_translate(const BbSwitchFile *file, const char *guest,
                             char *out, size_t out_size)
{
    if (!file || !file->initialized || !guest || !out || !out_size ||
        !*guest) return EINVAL;
    const size_t n = strnlen(guest, MAX_GUEST_PATH);
    if (n == MAX_GUEST_PATH) return ENAMETOOLONG;
    if (strchr(guest, '\\') || !safe_components(guest)) return EACCES;

#ifdef __SWITCH__
    if (!strncmp(guest, "/savedata", 9)) return save_translate(guest, out, out_size);
#endif
    const char *root = NULL, *suffix = NULL;
    char relative[MAX_GUEST_PATH + 7];
    if (guest[0] != '/') {
        if (snprintf(relative, sizeof(relative), "/app0/%s", guest) >=
            (int)sizeof(relative)) return ENAMETOOLONG;
        guest = relative;
    }
    if (starts_mount(guest, "/app0")) {
        root = file->app0; suffix = guest + 5;
    } else if (starts_mount(guest, "/hostapp")) {
        root = file->app0; suffix = guest + 8;
    } else {
        static const char *const user_mounts[] =
            {"/temp0", "/download0", "/data"};
        for (size_t i = 0; i < sizeof(user_mounts) / sizeof(user_mounts[0]); ++i) {
            if (!starts_mount(guest, user_mounts[i])) continue;
            root = file->user_root; suffix = guest;
            break;
        }
    }
    if (!root) return ENOENT;
    // A mod's file of the same path instead of the game's.
    if (root == file->app0 && mod_count) {
        const ModFile *hit = bsearch(suffix, mod_files, mod_count, sizeof(*mod_files), mod_key_compare);
        if (hit) root = mod_roots[hit->mod];
    }
    if (snprintf(out, out_size, "%s%s", root, suffix) >= (int)out_size)
        return ENAMETOOLONG;
    return 0;
}

int bb_switch_file_translate_guest(const char *guest, char *out, size_t out_size)
{
    BbSwitchFile *file = active;
    if (!file) {
        return ENOENT;
    }
    return bb_switch_file_translate(file, guest, out, out_size);
}

int bb_switch_file_init(BbSwitchFile *file, const char *app0,
                        const char *user_root, BbSwitchFileWritten on_write,
                        void *opaque)
{
    if (!file || !app0 || !*app0 || !user_root || !*user_root || active)
        return -1;
    memset(file, 0, sizeof(*file));
    if (strlen(app0) >= sizeof(file->app0) ||
        strlen(user_root) >= sizeof(file->user_root)) return -1;
    strcpy(file->app0, app0);
    strcpy(file->user_root, user_root);
    file->written = on_write;
    file->opaque = opaque;
    file->initialized = 1;
    active = file;
    return 0;
}

static void free_listing(Listing *listing)
{
    if (!listing) return;
    free(listing->entries);
    free(listing);
}

void bb_switch_file_exit(BbSwitchFile *file)
{
    if (file != active) return;
    pthread_mutex_lock(&file_lock);
    for (int i = 3; i < MAX_FILES; ++i) {
        if (!slots[i].used) continue;
#ifdef __SWITCH__
        if (slots[i].save_temp) save_close(&slots[i], 0);
        else
#endif
        if (slots[i].host >= 0) close(slots[i].host);
        free_listing(slots[i].dir);
        memset(&slots[i], 0, sizeof(slots[i]));
    }
    pthread_mutex_unlock(&file_lock);
#ifdef __SWITCH__
    save_reset();
#endif
    active = NULL;
    file->initialized = 0;
}

static Listing *list_directory(const char *path, int save_mount)
{
    (void)save_mount;
    DIR *dir = opendir(path);
    if (!dir) return NULL;
    Listing *listing = calloc(1, sizeof(*listing));
    size_t capacity = 0;
    if (!listing) { closedir(dir); errno = ENOMEM; return NULL; }
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        const char *name = entry->d_name;
#ifdef __SWITCH__
        // Expose the previous committed name after an interrupted FAT rename.
        if (save_mount && !strncmp(name, ".bb-save-old-", 13)) {
            const char *old = name + 13;
            struct stat st;
            char original[1024];
            if (!*old || snprintf(original, sizeof(original), "%s/%s", path, old) >=
                    (int)sizeof(original) || !stat(original, &st) || errno != ENOENT) continue;
            name = old;
        }
#endif
        const size_t name_len = strlen(name);
        if (name_len >= sizeof(listing->entries[0].name)) continue;
#ifdef __SWITCH__
        if (save_mount && !strncmp(name, ".bb-save-", 9)) continue;
#endif
        if (name_len >= 6 &&
            !strcmp(name + name_len - 6, ".bbtmp")) continue;
        if (listing->count == capacity) {
            const size_t next = capacity ? capacity * 2 : 64;
            if (next > SIZE_MAX / sizeof(DirEntry)) { errno = ENOMEM; goto fail; }
            DirEntry *entries = realloc(listing->entries, next * sizeof(*entries));
            if (!entries) { errno = ENOMEM; goto fail; }
            listing->entries = entries;
            capacity = next;
        }
        DirEntry *out = &listing->entries[listing->count++];
        strcpy(out->name, name);
        char subpath[1024];
        struct stat st;
        if (snprintf(subpath, sizeof(subpath), "%s/%s", path, entry->d_name) >=
                (int)sizeof(subpath) || stat(subpath, &st))
            out->type = 0;
        else
            out->type = S_ISDIR(st.st_mode) ? 4 : S_ISREG(st.st_mode) ? 8 : 0;
    }
    closedir(dir);
    return listing;
fail:
    { const int saved = errno; closedir(dir); free_listing(listing); errno = saved; }
    return NULL;
}

static FileSlot *get_slot(int fd)
{
    return fd >= 3 && fd < MAX_FILES && slots[fd].used ? &slots[fd] : NULL;
}

static size_t guest_available(const void *ptr)
{
    uintptr_t at = (uintptr_t)ptr;
    if (!ptr || at < active->guest_base || at - active->guest_base >= active->guest_size)
        return 0;
    return active->guest_size - (at - active->guest_base);
}

static int guest_path_error(const char *path)
{
    size_t room = guest_available(path);
    if (!room) return EFAULT;
    size_t limit = room < MAX_GUEST_PATH ? room : MAX_GUEST_PATH;
    if (memchr(path, 0, limit)) return 0;
    return room < MAX_GUEST_PATH ? EFAULT : ENAMETOOLONG;
}

#include "bb_switch_cache.inc"

static int free_descriptor(void)
{
    for (int i = 3; i < MAX_FILES; ++i) if (!slots[i].used && slots[i].refs == 0) return i;
    return -1;
}

#ifdef __SWITCH__
#include "bb_switch_savedata.inc"
#endif

static int64_t do_open_inner(const char *guest, int flags, int mode);
// Every game file the loader opens (the first 3000) and every failed open (the first 500), to
// find what a load that stops waits on: "FILE open <path> -> fd|-errno [thread]".
const char *bbcpu_get_thread_label(void);
// Some dumps lack equipment models the game asks for (parts/wp_a_6010, lg_a_9700 and its _l)
// while their neighbours exist, and the area load then stops. A missing
// parts/<kind>_<NNNN>[_l].partsbnd.dcx opens the nearest existing number of the same kind
// instead (a wrong-looking piece of equipment, not a load waiting on a model that never comes).
static int64_t open_nearest_part(const char *guest, int flags, int mode)
{
    static const char dir[] = "/app0/dvdroot_ps4/parts/";
    const size_t dir_len = sizeof(dir) - 1, len = strlen(guest);
    static const char tail[] = ".partsbnd.dcx";
    const size_t tail_len = sizeof(tail) - 1;
    if (len <= dir_len + tail_len || strncmp(guest, dir, dir_len) || strcmp(guest + len - tail_len, tail))
        return -ENOENT;
    char name[96];
    const size_t name_len = len - dir_len - tail_len;
    if (name_len >= sizeof(name)) return -ENOENT;
    memcpy(name, guest + dir_len, name_len);
    name[name_len] = 0;
    // <kind>_<NNNN> or <kind>_<NNNN>_l: find the 4 digits after the second '_'.
    char *digits = strchr(name, '_');
    if (digits) digits = strchr(digits + 1, '_');
    if (!digits || strlen(digits + 1) < 4) return -ENOENT;
    ++digits;
    for (int i = 0; i < 4; ++i) if (digits[i] < '0' || digits[i] > '9') return -ENOENT;
    const int number = (digits[0] - '0') * 1000 + (digits[1] - '0') * 100 + (digits[2] - '0') * 10 + (digits[3] - '0');
    const char *suffix = digits + 4;
    for (int step = 1; step <= 99; ++step) {
        for (int sign = -1; sign <= 1; sign += 2) {
            const int n = number + sign * step;
            if (n < 0 || n > 9999) continue;
            char candidate[256];
            snprintf(candidate, sizeof(candidate), "%s%.*s%04d%s%s", dir, (int)(digits - name), name, n, suffix, tail);
            const int64_t fd = do_open_inner(candidate, flags, mode);
            if (fd >= 0) {
                printf("FILE alias %s -> %s\n", guest, candidate);
                return fd;
            }
        }
    }
    return -ENOENT;
}

static int64_t do_open(const char *guest, int flags, int mode)
{
    int64_t result = do_open_inner(guest, flags, mode);
    if (result == -ENOENT && guest) {
        const int64_t alias = open_nearest_part(guest, flags, mode);
        if (alias >= 0) result = alias;
    }
    static _Atomic unsigned opens, failures;
    static int log_opens = -1;
    if (log_opens < 0) {
        const char *e = getenv("BB_LOG_FILE_OPEN");
        log_opens = (e && e[0] == '1') ? 1 : 0;
    }
    if (log_opens && guest && strncmp(guest, "/savedata", 9)) {
        const int show = result < 0 ? atomic_fetch_add(&failures, 1) < 500 : atomic_fetch_add(&opens, 1) < 3000;
        const char *host = result >= 0 && result < MAX_FILES ? slots[result].path : "";
        const int from_mod = *mods_prefix && !strncmp(host, mods_prefix, strlen(mods_prefix));
        if (show)
            printf("FILE open %.200s -> %lld [%s]%s%.200s\n", guest, (long long)result, bbcpu_get_thread_label(),
                   from_mod ? " from mod " : "", from_mod ? host + strlen(mods_prefix) : "");
    }
    return result;
}

static int64_t do_open_inner(const char *guest, int flags, int mode)
{
    if (!active || !guest) return -EFAULT;
#ifdef __SWITCH__
    if (active->guest_size && guest_path_error(guest)) return -EFAULT;
    if (!strncmp(guest, "/savedata", 9)) return save_open(guest, flags, mode);
#endif
    int modifying = flags & (3 | 0x8 | 0x200 | 0x400 | 0x800);
    int cache = !strcmp(guest, "/data/cache.bin");
    if (modifying && !cache)
        return starts_mount(guest, "/app0") ||
               starts_mount(guest, "/hostapp") || guest[0] != '/' ?
               -EROFS : -ENOSYS;
    char path[1024];
    int err = bb_switch_file_translate(active, guest, path, sizeof(path));
    if (err) return -err;

    if (cache) pthread_mutex_lock(&file_lock);
    int fd = -1;
    if (cache) {
        fd = free_descriptor();
        if (fd < 0) { pthread_mutex_unlock(&file_lock); return -EMFILE; }
    }
    Listing *listing = NULL;
    int host = -1;
    if (cache) {
        host = open_title_cache(path, flags, mode);
        if (host < 0) {
            int error = errno;
            pthread_mutex_unlock(&file_lock);
            return -error;
        }
    } else {
        struct stat st;
        if (stat(path, &st)) return -errno;
        if ((flags & 0x20000) && !S_ISDIR(st.st_mode)) return -ENOTDIR;
        if (S_ISDIR(st.st_mode)) {
            listing = list_directory(path,0);
            if (!listing) return -errno;
        } else {
            host = open(path, O_RDONLY);
            if (host < 0) return -errno;
        }
    }
    if (!cache) {
        pthread_mutex_lock(&file_lock);
        fd = free_descriptor();
    }
    if (fd >= 0) {
        FileSlot *slot = &slots[fd];
        slot->used = 1;
        slot->host = host;
        slot->dir = listing;
        slot->position = 0;
        slot->refs = 0;
        slot->closing = 0;
        slot->track_pos = (!cache && !listing && host >= 0) ? 1 : 0;
        slot->guest_pos = 0;
        slot->host_pos = 0;
        strcpy(slot->path, path);
    }
    pthread_mutex_unlock(&file_lock);
    if (fd < 0) {
        if (host >= 0) close(host);
        free_listing(listing);
        return -EMFILE;
    }
    return fd;
}

static int64_t do_close(int fd)
{
    if (fd >= 0 && fd < 3) return 0;
    pthread_mutex_lock(&file_lock);
    FileSlot *slot = get_slot(fd);
    if (!slot) { pthread_mutex_unlock(&file_lock); return -EBADF; }
#ifdef __SWITCH__
    if (slot->save_temp) {
        char path[sizeof(slot->path)];
        memcpy(path, slot->path, sizeof(path));
        int error = save_close(slot, 1);
        memset(slot, 0, sizeof(*slot));
        pthread_mutex_unlock(&file_lock);
        printf("BBBOOT: SaveData close fd %d %s: %s\n", fd, path, error ? strerror(error) : "published");
        return -error;
    }
#endif
    if (slot->refs > 0) {
        slot->used = 0;
        slot->closing = 1;
        pthread_mutex_unlock(&file_lock);
        return 0;
    }
    FileSlot copy = *slot;
    memset(slot, 0, sizeof(*slot));
    pthread_mutex_unlock(&file_lock);
    if (copy.host >= 0) close(copy.host);
    free_listing(copy.dir);
    return 0;
}

static int64_t do_read(int fd, void *buffer, uint64_t size)
{
#ifdef __SWITCH__
    if (active->guest_size && ((size && !save_span(buffer, size)))) return -EFAULT;
#endif
    if ((!buffer && size) || size > (uint64_t)PTRDIFF_MAX) return -EINVAL;
    if (fd >= 0 && fd < 3) {
        ssize_t count = read(fd, buffer, (size_t)size);
        if (count < 0) return -errno;
        written(buffer, (size_t)count);
        return count;
    }
    int host = -1, track = 0;
    FileSlot *slot = slot_acquire_io(fd, &host, &track);
    if (!slot) return -EBADF;
#ifdef __SWITCH__
    const uint64_t t0 = armGetSystemTick();
#endif
    int err = 0;
    ssize_t count = -1;
    if (track) {
        if (slot->host_pos != slot->guest_pos) {
            if (lseek(host, slot->guest_pos, SEEK_SET) < 0) {
                err = errno;
                slot->host_pos = -1;
            } else {
                slot->host_pos = slot->guest_pos;
            }
        }
        if (!err) {
            count = read(host, buffer, (size_t)size);
            if (count < 0) { err = errno; slot->host_pos = -1; }
            else { slot->guest_pos += count; slot->host_pos = slot->guest_pos; }
        }
    } else {
        count = read(host, buffer, (size_t)size);
        if (count < 0) err = errno;
    }
    slot_release_io(fd, slot);
    if (err) return -err;
    atomic_fetch_add_explicit(&v35_read_calls, 1, memory_order_relaxed);
    if (count > 0) atomic_fetch_add_explicit(&v35_read_bytes, (uint64_t)count, memory_order_relaxed);
#ifdef __SWITCH__
    atomic_fetch_add_explicit(&v36_read_ticks, armGetSystemTick() - t0, memory_order_relaxed);
#endif
    written(buffer, (size_t)count);
    return count;
}

static int64_t do_pread(int fd, void *buffer, uint64_t size, int64_t offset)
{
#ifdef __SWITCH__
    if (active->guest_size && ((size && !save_span(buffer, size)))) return -EFAULT;
#endif
    if ((!buffer && size) || size > (uint64_t)PTRDIFF_MAX ||
        offset < 0) return -EINVAL;
    int host = -1, track = 0;
    FileSlot *slot = slot_acquire_io(fd, &host, &track);
    if (!slot) return -EBADF;
#ifdef __SWITCH__
    const uint64_t t0 = armGetSystemTick();
#endif
    int err = 0;
    ssize_t count = -1;
    if (track) {
        // v34: per-fd lock + tracked host offset -> concurrent archive reads across fds
        // and 0-1 lseek calls instead of 3 lseeks under a global mutex.
        if (slot->host_pos != (off_t)offset) {
            if (lseek(host, (off_t)offset, SEEK_SET) < 0) {
                err = errno;
                slot->host_pos = -1;
            } else {
                slot->host_pos = (off_t)offset;
            }
        }
        if (!err) {
            count = read(host, buffer, (size_t)size);
            if (count < 0) { err = errno; slot->host_pos = -1; }
            else { slot->host_pos = (off_t)offset + count; }
        }
    } else {
        off_t original = lseek(host, 0, SEEK_CUR);
        if (original < 0) {
            err = errno;
        } else if (lseek(host, (off_t)offset, SEEK_SET) < 0) {
            err = errno;
        } else {
            count = read(host, buffer, (size_t)size);
            err = count < 0 ? errno : 0;
            if (lseek(host, original, SEEK_SET) < 0 && !err) err = errno;
        }
    }
    slot_release_io(fd, slot);
#ifdef __SWITCH__
    atomic_fetch_add_explicit(&v35_pread_ticks, armGetSystemTick() - t0, memory_order_relaxed);
#endif
    if (err) return -err;
    atomic_fetch_add_explicit(&v35_pread_calls, 1, memory_order_relaxed);
    if (count > 0) atomic_fetch_add_explicit(&v35_pread_bytes, (uint64_t)count, memory_order_relaxed);
    written(buffer, (size_t)count);
    return count;
}

static int64_t do_lseek(int fd, int64_t offset, int whence)
{
    if (whence < SEEK_SET || whence > SEEK_END) return -EINVAL;
    pthread_mutex_lock(&file_lock);
    FileSlot *slot = get_slot(fd);
    if (!slot) { pthread_mutex_unlock(&file_lock); return -EBADF; }
    if (slot->dir) {
        int64_t result;
        if (whence != SEEK_SET || offset < 0) result = -EINVAL;
        else { slot->position = (size_t)offset; result = offset; }
        pthread_mutex_unlock(&file_lock);
        return result;
    }
    pthread_mutex_unlock(&file_lock);
    int host = -1, track = 0;
    slot = slot_acquire_io(fd, &host, &track);
    if (!slot) return -EBADF;
    off_t next;
    if (track && whence == SEEK_CUR) {
        next = lseek(host, slot->guest_pos + (off_t)offset, SEEK_SET);
    } else {
        next = lseek(host, (off_t)offset, whence);
    }
    int err = next < 0 ? errno : 0;
    if (track) {
        if (next >= 0) { slot->guest_pos = next; slot->host_pos = next; }
        else { slot->host_pos = -1; }
    }
    slot_release_io(fd, slot);
    return next < 0 ? -err : (int64_t)next;
}

static void convert_stat(const struct stat *st, GuestStat *out)
{
    memset(out, 0, sizeof(*out));
    out->dev = (uint32_t)st->st_dev;
    out->ino = (uint32_t)st->st_ino;
    out->mode = (uint16_t)st->st_mode;
    out->nlink = (uint16_t)st->st_nlink;
    out->size = st->st_size;
    out->blocks = (st->st_size + 511) / 512;
    out->blksize = 4096;
    out->atime.sec = st->st_atime;
    out->mtime.sec = st->st_mtime;
    out->ctime.sec = st->st_ctime;
    out->birthtime = out->ctime;
}

static int64_t do_fstat(int fd, void *out)
{
#ifdef __SWITCH__
    if (active->guest_size && (!save_span(out, sizeof(GuestStat)))) return -EFAULT;
#endif
    if (!out) return -EFAULT;
    struct stat st;
    int err = 0;
    if (fd >= 0 && fd < 3) {
        if (fstat(fd, &st)) err = errno;
    } else {
        int host = -1, track = 0;
        FileSlot *slot = slot_acquire_io(fd, &host, &track);
        if (slot) {
            if (fstat(host, &st)) err = errno;
            slot_release_io(fd, slot);
        } else {
            pthread_mutex_lock(&file_lock);
            FileSlot *dslot = get_slot(fd);
            if (!dslot) { pthread_mutex_unlock(&file_lock); return -EBADF; }
            char spath[sizeof(dslot->path)];
            memcpy(spath, dslot->path, sizeof(spath));
            pthread_mutex_unlock(&file_lock);
            if (stat(spath, &st)) err = errno;
        }
    }
    if (err) return -err;
    GuestStat value;
    convert_stat(&st, &value);
    memcpy(out, &value, sizeof(value));
    written(out, sizeof(GuestStat));
    return 0;
}

static int64_t do_stat(const char *guest, void *out)
{
#ifdef __SWITCH__
    if (active->guest_size && (!save_span(out, sizeof(GuestStat)) || guest_path_error(guest))) return -EFAULT;
#endif
    if (!out) return -EFAULT;
    struct stat st;
#ifdef __SWITCH__
    int open_error = 0;
    if (save_stat_writer(guest, &st, &open_error)) {
        printf("BBBOOT: SaveData stat %s (open for writing) -> %s\n", guest,
               open_error ? strerror(open_error) : "ok");
        if (open_error) return -open_error;
    } else
#endif
    {
        char path[1024];
        int err = bb_switch_file_translate(active, guest, path, sizeof(path));
        if (err) return -err;
        if (stat(path, &st)) return -errno;
    }
    GuestStat value;
    convert_stat(&st, &value);
    memcpy(out, &value, sizeof(value));
    written(out, sizeof(GuestStat));
    return 0;
}

static int64_t do_getdirentries(int fd, char *buffer, uint64_t size,
                                int64_t *basep)
{
#ifdef __SWITCH__
    if (active->guest_size && ((size && !save_span(buffer, size)) || (basep && !save_span(basep, sizeof(*basep))))) return -EFAULT;
#endif
    if (!buffer) return -EFAULT;
    if (size < 512 || size > (uint64_t)PTRDIFF_MAX) return -EINVAL;
    pthread_mutex_lock(&file_lock);
    FileSlot *slot = get_slot(fd);
    if (!slot) { pthread_mutex_unlock(&file_lock); return -EBADF; }
    if (!slot->dir) { pthread_mutex_unlock(&file_lock); return -EINVAL; }
    if (basep) *basep = (int64_t)slot->position;
    size_t used = 0;
    while (slot->position < slot->dir->count) {
        const DirEntry *entry = &slot->dir->entries[slot->position];
        size_t n = strlen(entry->name);
        if (n > 255) n = 255;
        const uint16_t reclen = (uint16_t)((8 + n + 1 + 7) & ~(size_t)7);
        if (reclen > size - used) break;
        char *dest = buffer + used;
        memset(dest, 0, reclen);
        const uint32_t ino = (uint32_t)slot->position + 1;
        memcpy(dest, &ino, 4);
        memcpy(dest + 4, &reclen, 2);
        dest[6] = entry->type;
        dest[7] = (uint8_t)n;
        memcpy(dest + 8, entry->name, n);
        used += reclen;
        ++slot->position;
    }
    pthread_mutex_unlock(&file_lock);
    written(buffer, used);
    if (basep) written(basep, sizeof(*basep));
    return (int64_t)used;
}

static int64_t sce_open(const char *p, int flags, int mode)
{ return sce_result(do_open(p, flags, mode)); }
static int64_t sce_close(int fd)
{ return sce_result(do_close(fd)); }
static int64_t sce_read(int fd, void *buffer, uint64_t bytes)
{ return sce_result(do_read(fd, buffer, bytes)); }
static int64_t sce_pread(int fd, void *buffer, uint64_t bytes, int64_t offset)
{ return sce_result(do_pread(fd, buffer, bytes, offset)); }
static int64_t sce_lseek(int fd, int64_t offset, int whence)
{ return sce_result(do_lseek(fd, offset, whence)); }
static int64_t sce_fstat(int fd, void *out)
{ return sce_result(do_fstat(fd, out)); }
static int64_t sce_stat(const char *path, void *out)
{ return sce_result(do_stat(path, out)); }
static int64_t do_write(int fd, const void *buffer, uint64_t bytes)
{
    if (bytes > PTRDIFF_MAX) return -EINVAL;
    if (guest_available(buffer) < bytes) return -EFAULT;
    pthread_mutex_lock(&file_lock);
    FileSlot *slot = get_slot(fd);
    int host = slot ? slot->host : fd == 1 || fd == 2 ? fd : -1;
    ssize_t count = -1;
    int error = EBADF;
    if (host >= 0) {
        count = write(host, buffer, (size_t)bytes);
        if (count < 0) error = errno;
#ifdef __SWITCH__
        if (slot && slot->save_temp) {
            if (count < 0) {
                slot->write_failed = 1;
                printf("BBBOOT: SaveData write of %llu bytes to %s FAILED errno %d\n",
                       (unsigned long long)bytes, slot->path, error);
            } else if (count) slot->dirty = 1;
        }
#endif
    }
    pthread_mutex_unlock(&file_lock);
    return count < 0 ? -error : count;
}

static int64_t sce_write(int fd, const void *buffer, uint64_t bytes)
{
    return sce_result(do_write(fd, buffer, bytes));
}

static int64_t posix_result(int64_t result)
{
    if (result >= 0) return result;
    int32_t *slot = active->errno_slot();
    if (slot) {
        *slot = guest_errno((int)-result);
        written(slot, sizeof(*slot));
    }
    return -1;
}

static int64_t posix_write(int fd, const void *buffer, uint64_t bytes)
{
    return posix_result(do_write(fd, buffer, bytes));
}

static int64_t posix_stat(const char *path, void *out)
{
    if (guest_available(out) < sizeof(GuestStat)) return posix_result(-EFAULT);
    int error = guest_path_error(path);
    if (error) return posix_result(-error);
    return posix_result(do_stat(path, out));
}

static int64_t posix_fstat(int fd, void *out)
{
    if (guest_available(out) < sizeof(GuestStat)) return posix_result(-EFAULT);
    return posix_result(do_fstat(fd, out));
}


static int64_t posix_open(const char *p, int flags, int mode)
{ return posix_result(do_open(p, flags, mode)); }
static int64_t posix_close(int fd)
{ return posix_result(do_close(fd)); }
static int64_t posix_read(int fd, void *buffer, uint64_t bytes)
{ return posix_result(do_read(fd, buffer, bytes)); }
static int64_t posix_lseek(int fd, int64_t offset, int whence)
{ return posix_result(do_lseek(fd, offset, whence)); }
static int64_t posix_fsync(int fd)
{
    pthread_mutex_lock(&file_lock);
    FileSlot *slot = get_slot(fd);
    int host = slot ? slot->host : -1;
    pthread_mutex_unlock(&file_lock);
    if (host < 0) return posix_result(-EBADF);
    return fsync(host) == 0 ? 0 : posix_result(-errno);
}
static int64_t posix_ftruncate(int fd, int64_t length)
{
    pthread_mutex_lock(&file_lock);
    FileSlot *slot = get_slot(fd);
    int host = slot ? slot->host : -1;
    pthread_mutex_unlock(&file_lock);
    if (host < 0) return posix_result(-EBADF);
    return ftruncate(host, (off_t)length) == 0 ? 0 : posix_result(-errno);
}
static int64_t posix_unlink(const char *path)
{
    char host[1024];
    int err = bb_switch_file_translate(active, path, host, sizeof(host));
    if (err) return posix_result(-err);
    return unlink(host) == 0 ? 0 : posix_result(-errno);
}
static int64_t posix_mkdir(const char *path, int mode)
{
    char host[1024];
    int err = bb_switch_file_translate(active, path, host, sizeof(host));
    if (err) return posix_result(-err);
    return mkdir(host, (mode_t)(mode ? mode : 0777)) == 0 ? 0 : posix_result(-errno);
}
static int64_t posix_rename(const char *oldpath, const char *newpath)
{
    char host_old[1024], host_new[1024];
    int err = bb_switch_file_translate(active, oldpath, host_old, sizeof(host_old));
    if (err) return posix_result(-err);
    err = bb_switch_file_translate(active, newpath, host_new, sizeof(host_new));
    if (err) return posix_result(-err);
    return rename(host_old, host_new) == 0 ? 0 : posix_result(-errno);
}
static int64_t posix_fcntl(int fd, int cmd, uint64_t arg)
{
    (void)fd; (void)cmd; (void)arg;
    return 0;
}

static int64_t sce_getdirentries(int fd, char *buffer, uint64_t size,
                                 int64_t *basep)
{ return sce_result(do_getdirentries(fd, buffer, size, basep)); }

// runtime_services.c uses the installed-content path for both disc queries.
// No bitmap is available, so the guest's output parameters stay untouched.
#define DISC_MAP_NO_BITMAP ((int32_t)UINT32_C(0x81100004))
static int32_t discmap_on_hdd(const char *path, int64_t offset, int64_t size,
                              int32_t *result)
{
    (void)path;
    (void)offset;
    (void)size;
    (void)result;
    return DISC_MAP_NO_BITMAP;
}

static int32_t discmap_8a82(const char *path, int64_t offset, int64_t size,
                            int32_t *flags, int32_t *result1, int32_t *result2)
{
    (void)flags;
    (void)result2;
    return discmap_on_hdd(path, offset, size, result1);
}

#define EXPORT(key, function) if (bb_nid_eq(nid, key)) return (uintptr_t)(function)
uintptr_t bb_switch_file_resolve(const char *nid, int is_data, void *context)
{
    if (!nid || is_data || !active || context != active) return 0;
#ifdef __SWITCH__
    if (active->guest_size) {
        uintptr_t save = save_resolve(nid);
        if (save) return save;
    }
#endif
    EXPORT("1G3lF1Gg1k8#p#J", sce_open);
    EXPORT("UK2Tl2DWUns#p#J", sce_close);
    EXPORT("Cg4srZ6TKbU#p#J", sce_read);
    EXPORT("+r3rMFwItV4#p#J", sce_pread);
    EXPORT("oib76F-12fk#p#J", sce_lseek);
    EXPORT("kBwCPsYX-m4#p#J", sce_fstat);
    EXPORT("eV9wAD2riIA#p#J", sce_stat);
    if (active->guest_size) { EXPORT("4wSze92BhLI#p#J", sce_write); }
    if (active->errno_slot) {
        EXPORT("E6ao34wPw+U#I#J", posix_stat);
        EXPORT("mqQMh1zPPT8#p#J", posix_fstat);
        EXPORT("FxVZqBAA7ks#p#J", posix_write);
        EXPORT("FN4gaPmuFV8#I#J", posix_write);
        EXPORT("wuCroIGjt2g#I#J", posix_open);
        EXPORT("bY-PO6JhzhQ#I#J", posix_close);
        EXPORT("AqBioC2vF3I#I#J", posix_read);
        EXPORT("Oy6IpwgtYOk#I#J", posix_lseek);
        EXPORT("juWbTNM+8hw#I#J", posix_fsync);
        EXPORT("ih4CD9-gghM#I#J", posix_ftruncate);
        EXPORT("VAzswvTOCzI#I#J", posix_unlink);
        EXPORT("JGMio+21L4c#I#J", posix_mkdir);
        EXPORT("NN01qLRhiqU#I#J", posix_rename);
        EXPORT("DRuBt2pvICk#I#J", posix_read);
        EXPORT("8nY19bKoiZk#I#J", posix_fcntl);
    }
    EXPORT("taRWhTJFTgE#p#J", sce_getdirentries);
    EXPORT("lbQKqsERhtE#libSceDiscMap", discmap_on_hdd);
    EXPORT("ioKMruft1ek#libSceDiscMap", discmap_8a82);
    EXPORT("fJgP+wqifno#libSceDiscMap", discmap_on_hdd);
    return 0;
}
#undef EXPORT
