// SPDX-License-Identifier: GPL-2.0-or-later
// Orbis ABI layouts and service contracts adapted from pinned runtime_savedata.c.
#include <strings.h>
#include <sys/statvfs.h>
#include <time.h>
#include "bb_save_repair.h"
#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
#define ERR_NOT_MOUNTED ((int32_t)0x809F0004)
#define ERR_EXISTS ((int32_t)0x809F0007)
#define ERR_NOT_FOUND ((int32_t)0x809F0008)
#define ERR_INTERNAL ((int32_t)0x809F000B)
#define ERR_MOUNT_FULL ((int32_t)0x809F000C)
#define ERR_BAD_MOUNTED ((int32_t)0x809F000D)
#define ERR_INVALID_USER ((int32_t)0x809F0011)
#define ERR_NO_PERMISSION ((int32_t)0x809F0005)
// The runner's save window (crash_report.c); absent in host tests.
extern void bb_crash_save_window(int on) __attribute__((weak));
extern void bb_switch_boot_done(void) __attribute__((weak)); // title screen reached
#define MODE_RDONLY 1
#define MODE_CREATE 4
#define MODE_COPY_ICON 16
#define MODE_CREATE2 32
#define SLOTS 16

typedef struct {
    char data[10];
    char pad[6];
} TitleId;
typedef struct {
    char data[32];
} DirName;
typedef struct {
    char data[16];
} MountPoint;
typedef struct {
    char title[128], subtitle[128], detail[1024];
    uint32_t user_param;
    int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
} Param;
typedef struct {
    int32_t user;
    int32_t pad;
    const TitleId *title;
    const DirName *dir;
    const void *fingerprint;
    uint64_t blocks;
    uint32_t mode;
    uint8_t reserved[32];
} Mount1;
typedef struct {
    MountPoint point;
    uint64_t required_blocks;
    uint32_t unused, status;
    uint8_t reserved[28];
    int32_t pad;
} MountResult;
typedef struct {
    int32_t user;
    int32_t pad;
    const TitleId *title;
    const DirName *dir;
    uint32_t key, order;
    uint8_t reserved[32];
} SearchCond;
typedef struct {
    uint64_t blocks, free_blocks;
    uint8_t reserved[32];
} SearchInfo;
typedef struct {
    uint32_t hits;
    int32_t pad;
    DirName *names;
    uint32_t names_capacity, set_count;
    Param *params;
    SearchInfo *infos;
    uint8_t reserved[12];
    int32_t pad2;
} SearchResult;
typedef struct {
    const void *buffer;
    uint64_t buffer_size, data_size;
    uint8_t reserved[32];
} Icon;
typedef struct {
    int32_t user;
    int32_t pad;
    const TitleId *title;
    const DirName *dir;
    uint32_t unused;
    uint8_t reserved[32];
    int32_t pad2;
} Delete;
_Static_assert(sizeof(Delete) == 64, "OrbisSaveDataDelete layout");
_Static_assert(sizeof(Param) == 1328, "OrbisSaveDataParam layout");
_Static_assert(sizeof(Mount1) == 80, "OrbisSaveDataMount layouts");
_Static_assert(sizeof(MountResult) == 64, "OrbisSaveDataMountResult layout");
_Static_assert(sizeof(SearchCond) == 64 && sizeof(SearchResult) == 56, "dir name search layouts");

typedef struct {
    int used, writable;
    char root[768], meta[784];
} SaveMount;
static SaveMount save_mounts[SLOTS];
static char save_base[692], save_title[10];
static unsigned save_serial;

static void save_reset(void)
{
    memset(save_mounts, 0, sizeof(save_mounts));
    save_base[0] = save_title[0] = 0;
}
static int save_span(const void *p, size_t n) { return p && guest_available(p) >= n; }
static int save_char(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-';
}
static int save_name(const char *s)
{
    size_t n = strnlen(s, 32);
    if (!n || n == 32)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!save_char(s[i]))
            return 0;
    return 1;
}
static uint16_t save_u16(const unsigned char *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
static uint32_t save_u32(const unsigned char *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
static int save_read_title(char title[10])
{
    char path[sizeof(active->app0) + 32];
    snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", active->app0);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    int ok = 0;
    unsigned char *b = NULL;
    if (fseek(f, 0, SEEK_END))
        goto done;
    long l = ftell(f);
    if (l < 20 || l > 1024 * 1024 || fseek(f, 0, SEEK_SET))
        goto done;
    size_t n = (size_t)l;
    b = malloc(n);
    if (!b || fread(b, 1, n, f) != n || memcmp(b, "\0PSF", 4))
        goto done;
    uint32_t keys = save_u32(b + 8), data = save_u32(b + 12), count = save_u32(b + 16);
    if (keys > data || data > n || keys < 20 || count > (keys - 20) / 16)
        goto done;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *entry = b + 20 + 16 * i;
        uint16_t key = save_u16(entry);
        uint32_t len = save_u32(entry + 4), off = save_u32(entry + 12);
        if (key >= data - keys || data - keys - key < sizeof("TITLE_ID") ||
            memcmp(b + keys + key, "TITLE_ID", sizeof("TITLE_ID")))
            continue;
        if (save_u16(entry + 2) != 0x0204 || off > n - data || len < 10 || len > n - data - off)
            break;
        const unsigned char *v = b + data + off;
        if (memcmp(v, "CUSA", 4) || v[9])
            break;
        unsigned j = 4;
        while (j < 9 && v[j] >= '0' && v[j] <= '9')
            ++j;
        if (j == 9) {
            memcpy(title, v, 10);
            ok = 1;
        }
        break;
    }
done:
    free(b);
    fclose(f);
    return ok ? 0 : -1;
}
static int32_t save_init(const void *ignored)
{
    (void)ignored;
    pthread_mutex_lock(&file_lock);
    if (!save_title[0] && !save_read_title(save_title))
        snprintf(save_base, sizeof(save_base), "%s/savedata/1/%s", active->user_root, save_title);
    int32_t r = save_title[0] ? 0 : ERR_INTERNAL;
    pthread_mutex_unlock(&file_lock);
    return r;
}
static int32_t save_term(void)
{
    pthread_mutex_lock(&file_lock);
    int32_t r = save_title[0] ? 0 : ERR_NOT_INITIALIZED;
    for (int i = 0; i < SLOTS; ++i)
        if (save_mounts[i].used) {
            r = ERR_BAD_MOUNTED;
            break;
        }
    if (!r)
        save_reset();
    pthread_mutex_unlock(&file_lock);
    return r;
}
static int32_t save_owner(int32_t user, const TitleId *title)
{
    if (!save_title[0])
        return ERR_NOT_INITIALIZED;
    if (user != 1)
        return ERR_INVALID_USER;
    if (title && (!save_span(title, sizeof(*title)) || memcmp(title->data, save_title, 10)))
        return ERR_PARAMETER;
    return 0;
}
static int save_mkdirs(const char *path)
{
    char buf[1024];
    if (strlen(path) >= sizeof(buf))
        return ENAMETOOLONG;
    strcpy(buf, path);
    for (char *p = buf;; ++p) {
        char c = *p;
        if ((!c || c == '/') && p != buf && p[-1] != ':') {
            *p = 0;
            int e = 0;
            if (mkdir(buf, 0700)) {
                struct stat st;
                if (errno != EEXIST || stat(buf, &st))
                    e = errno;
                else if (!S_ISDIR(st.st_mode))
                    e = ENOTDIR;
            }
            *p = c;
            if (e)
                return e;
        }
        if (!c)
            return 0;
    }
}
static int save_index(const char *p, const char **suffix)
{
    if (strncmp(p, "/savedata", 9))
        return -1;
    p += 9;
    if (*p < '0' || *p > '9')
        return -1;
    int i = *p++ - '0';
    if (*p >= '0' && *p <= '9') {
        if (i != 1)
            return -1;
        i = 10 + *p++ - '0';
    }
    if (i >= SLOTS || (*p && *p != '/') || !save_mounts[i].used)
        return -1;
    *suffix = p;
    return i;
}
static int save_point(const MountPoint *p)
{
    if (!save_span(p, sizeof(*p)) || !memchr(p->data, 0, sizeof(p->data)))
        return -1;
    const char *tail = NULL;
    int i = save_index(p->data, &tail);
    return i >= 0 && !*tail ? i : -1;
}
static int save_path(const char *guest, int writable, char *out, size_t size, int *slot)
{
    const char *tail = NULL;
    int i = save_index(guest, &tail);
    if (i < 0)
        return ENOENT;
    if (writable && !save_mounts[i].writable)
        return EROFS;
    for (const char *p = tail; *p;) {
        const char *b = ++p;
        while (*p && *p != '/') {
            if (!save_char(*p) && *p != '.')
                return EACCES;
            ++p;
        }
        if (b == p && !*p)
            break;
        if (b == p || *b == '.' || p[-1] == '.' || p - b > 240)
            return EACCES;
        if (p - b >= 6 && !strncasecmp(p - 6, ".bbtmp", 6))
            return EACCES;
    }
    if (snprintf(out, size, "%s%s", save_mounts[i].root, tail) >= (int)size)
        return ENAMETOOLONG;
    size_t n = strlen(out);
    if (n && out[n - 1] == '/')
        out[n - 1] = 0;
    if (slot)
        *slot = i;
    return 0;
}
static int save_backup_name(const char *path, char *out, size_t size)
{
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1])
        return EINVAL;
    return snprintf(out, size, "%.*s/.bb-save-old-%s", (int)(slash - path), path, slash + 1) >=
                   (int)size
               ? ENAMETOOLONG
               : 0;
}
// A power loss between FAT's two rename operations leaves the previous
// committed file under a deterministic recovery name. Readers see that file.
static int save_committed(const char *path, char *out, size_t size)
{
    struct stat st;
    if (!stat(path, &st)) {
        if (strlen(path) >= size)
            return ENAMETOOLONG;
        strcpy(out, path);
        return 0;
    }
    if (errno != ENOENT)
        return errno;
    int e = save_backup_name(path, out, size);
    if (e)
        return e;
    if (stat(out, &st))
        return errno;
    return S_ISREG(st.st_mode) ? 0 : EIO;
}
static int save_recover_writable(const char *path)
{
    char candidate[1024];
    int e = save_committed(path, candidate, sizeof(candidate));
    if (e == ENOENT)
        return 0;
    if (!e && strcmp(candidate, path) && rename(candidate, path))
        e = errno;
    return e;
}
static FileSlot *save_writer(const char *path)
{
    for (int i = 3; i < MAX_FILES; ++i)
        if (slots[i].used && slots[i].save_temp && !strcasecmp(slots[i].path, path))
            return &slots[i];
    return NULL;
}
// Stat of a save file the game has open for writing, from that open descriptor. The Switch
// filesystem refuses to open a file a second time while it is open for writing, and stat() by
// path opens it (EIO, 0x80020005). 1: answered (st filled or *error set); 0: no writer, stat by
// path as usual.
static int save_stat_writer(const char *guest, struct stat *st, int *error)
{
    if (strncmp(guest, "/savedata", 9))
        return 0;
    char path[1024];
    pthread_mutex_lock(&file_lock);
    int handled = 0;
    if (!save_path(guest, 0, path, sizeof(path), NULL)) {
        FileSlot *w = save_writer(path);
        if (w && w->host >= 0) {
            *error = fstat(w->host, st) ? errno : 0;
            handled = 1;
        }
    }
    pthread_mutex_unlock(&file_lock);
    return handled;
}
static int save_translate(const char *guest, char *out, size_t size)
{
    pthread_mutex_lock(&file_lock);
    int e = save_path(guest, 0, out, size, NULL);
    FileSlot *w = e ? NULL : save_writer(out);
    if (w && snprintf(out, size, "%s", w->save_temp) >= (int)size)
        e = ENAMETOOLONG;
    if (!e && !w) {
        char src[1024];
        int found = save_committed(out, src, sizeof(src));
        if (!found && strlen(src) < size)
            strcpy(out, src);
        else if (!found)
            e = ENAMETOOLONG;
        else if (found != ENOENT)
            e = found;
    }
    pthread_mutex_unlock(&file_lock);
    return e;
}
static int save_tempfile(const char *path, char *tmp, size_t size)
{
    const char *s = strrchr(path, '/');
    if (!s) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; i < 256; ++i) {
        if (snprintf(tmp, size, "%.*s/.bb-save-%08x.bbtmp", (int)(s - path), path, ++save_serial) >=
            (int)size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        int fd = open(tmp, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd >= 0 || errno != EEXIST)
            return fd;
    }
    errno = EEXIST;
    return -1;
}
static int save_write_full(int fd, const void *p, size_t size)
{
    const unsigned char *src = p;
    while (size) {
        ssize_t n = write(fd, src, size);
        if (n <= 0)
            return n < 0 ? errno : EIO;
        src += n;
        size -= (size_t)n;
    }
    return 0;
}
static int save_copy(int dst, const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return errno;
    unsigned char *buf = malloc(32768);
    int e = buf ? 0 : ENOMEM;
    while (!e) {
        ssize_t n = read(fd, buf, 32768);
        if (n <= 0) {
            if (n < 0)
                e = errno;
            break;
        }
        e = save_write_full(dst, buf, (size_t)n);
    }
    close(fd);
    free(buf);
    return e;
}
// The devoptab may reject replacement renames on FAT. Preserve the original
// under a private recovery name until its successor has actually been published.
static int save_publish(const char *temp, const char *dest)
{
    struct stat st;
    int e = save_recover_writable(dest);
    if (e)
        return e;
    if (!rename(temp, dest))
        return 0;
    e = errno;
    if ((e != EEXIST && e != ENOTEMPTY && e != EACCES) || stat(dest, &st) || !S_ISREG(st.st_mode))
        return e;
    char backup[1024];
    e = save_backup_name(dest, backup, sizeof(backup));
    if (e)
        return e;
    // Both names can survive if the prior replacement finished just as the
    // console powered off. The active name is its committed generation.
    if (!stat(backup, &st)) {
        if (!S_ISREG(st.st_mode) || unlink(backup))
            return EIO;
    } else if (errno != ENOENT)
        return errno;
    struct stat src;
    if (stat(temp, &src))
        return errno;
    if (!S_ISREG(src.st_mode))
        return EISDIR;
    if (rename(dest, backup))
        return errno;
    if (rename(temp, dest)) {
        e = errno;
        if (rename(backup, dest))
            fprintf(stderr, "[SaveData] failed to restore %s; preserved old file at %s\n", dest,
                    backup);
        return e;
    }
    if (unlink(backup))
        fprintf(stderr, "[SaveData] retained recovery copy %s\n", backup);
    return 0;
}
static int save_copy_icon(const char *meta)
{
    // The optional system-provided save icon is included in a title as
    // /sce_sys/save_data.png. Titles may instead supply an icon with SaveIcon.
    char source[sizeof(active->app0) + 32], dest[832], temp[1024];
    snprintf(source, sizeof(source), "%s/sce_sys/save_data.png", active->app0);
    struct stat st;
    if (stat(source, &st))
        return errno == ENOENT ? 0 : errno;
    if (!S_ISREG(st.st_mode))
        return EINVAL;
    snprintf(dest, sizeof(dest), "%s/icon0.png", meta);
    int fd = save_tempfile(dest, temp, sizeof(temp));
    if (fd < 0)
        return errno;
    int e = save_copy(fd, source);
    if (!e && fsync(fd))
        e = errno;
    if (close(fd) && !e)
        e = errno;
    if (!e)
        e = save_publish(temp, dest);
    if (e)
        unlink(temp);
    return e;
}
static int save_blob(const char *path, const void *buf, size_t n)
{
    char tmp[1024];
    int fd = save_tempfile(path, tmp, sizeof(tmp));
    if (fd < 0)
        return errno;
    int e = save_write_full(fd, buf, n);
    if (!e && fsync(fd))
        e = errno;
    if (close(fd) && !e)
        e = errno;
    if (!e)
        e = save_publish(tmp, path);
    if (e)
        unlink(tmp);
    return e;
}
// Once a session for each save folder, before the game reads it (bb_save_repair.h).
static void save_repair_once(const char *root, const char *name)
{
    static char checked[4][768];
    for (int i = 0; i < 4; ++i)
        if (!strcmp(checked[i], root))
            return;
    for (int i = 0; i < 4; ++i)
        if (!checked[i][0] || i == 3) {
            snprintf(checked[i], sizeof(checked[i]), "%s", root);
            break;
        }
    char stamp[32] = "undated", kept[900];
    const time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm))
        strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    snprintf(kept, sizeof(kept), "%s/savedata/deleted/%s/%s-%s-before-repair", active->user_root, save_title,
             name, stamp);
    bb_save_repair_folder(root, kept, save_mkdirs);
}
// mount_is_host: m is a host-stack copy made by save_mount2 from the guest's Mount2 (already
// checked there); only the guest pointers inside it (dir, title) and result are guest-checked.
static int32_t save_mount_one_impl(const Mount1 *m, MountResult *result, int mount_is_host)
{
    if (!m || (!mount_is_host && !save_span(m, sizeof(*m))) || !save_span(result, sizeof(*result))) {
        printf("BBBOOT: SaveData mount FAILED: parameter %p or result %p outside guest memory\n",
               (const void *)m, (void *)result);
        return ERR_PARAMETER;
    }
    Mount1 in = *m;
    if (!save_span(in.dir, sizeof(*in.dir)) || !save_name(in.dir->data)) {
        printf("BBBOOT: SaveData mount FAILED: directory name %p is not a valid save name (%.32s)\n",
               (const void *)in.dir, in.dir && save_span(in.dir, sizeof(*in.dir)) ? in.dir->data : "-");
        return ERR_PARAMETER;
    }
    char name[32];
    memcpy(name, in.dir->data, sizeof(name));
    // Any mode, as the pinned runtime (runtime_savedata.c) accepts: the game's create mount sets
    // bits beyond RDONLY/RDWR/CREATE/COPY_ICON/CREATE2 (such as DESTRUCT_OFF 8) or no access bit.
    // Only RDONLY limits writes.
    unsigned mode = in.mode;
    char title_given[11] = "";
    if (in.title && save_span(in.title, sizeof(*in.title)))
        memcpy(title_given, in.title->data, 10);
    if (bb_switch_boot_done)
        bb_switch_boot_done();
    pthread_mutex_lock(&file_lock);
    // The game's own title is the save root whatever title the mount names (the pinned runtime
    // never refuses one); a different one is logged.
    int32_t r = save_owner(in.user, NULL);
    if (r)
        goto done;
    if (title_given[0] && memcmp(title_given, save_title, 10))
        printf("BBBOOT: SaveData mount names title %.10s; using %.10s\n", title_given, save_title);
    SaveMount mount = {.used = 1, .writable = !(mode & MODE_RDONLY)};
    snprintf(mount.root, sizeof(mount.root), "%s/%s", save_base, name);
    snprintf(mount.meta, sizeof(mount.meta), "%s/%s.sce_sys", save_base, name);
    int index = -1;
    for (int i = 0; i < SLOTS; ++i) {
        if (save_mounts[i].used && !strcasecmp(mount.root, save_mounts[i].root)) {
            r = ERR_BAD_MOUNTED;
            goto done;
        }
        if (index < 0 && !save_mounts[i].used)
            index = i;
    }
    if (index < 0) {
        r = ERR_MOUNT_FULL;
        goto done;
    }
    struct stat st;
    int exists = !stat(mount.root, &st);
    if ((!exists && errno != ENOENT) || (exists && !S_ISDIR(st.st_mode))) {
        r = ERR_INTERNAL;
        goto done;
    }
    if (exists && (mode & MODE_CREATE)) {
        r = ERR_EXISTS;
        goto done;
    }
    if (!exists && !(mode & (MODE_CREATE | MODE_CREATE2))) {
        r = ERR_NOT_FOUND;
        goto done;
    }
    if (!exists) {
        if (save_mkdirs(save_base)) {
            r = ERR_INTERNAL;
            goto done;
        }
        // A pre-existing sidecar without its data directory indicates an interrupted
        // or externally modified save. Preserve it for recovery.
        if (!stat(mount.meta, &st) || errno != ENOENT || mkdir(mount.meta, 0700)) {
            r = ERR_INTERNAL;
            goto done;
        }
        char param[832];
        snprintf(param, sizeof(param), "%s/param.bin", mount.meta);
        Param initial = {0};
        if (save_blob(param, &initial, sizeof(initial)) ||
            ((mode & MODE_COPY_ICON) && save_copy_icon(mount.meta)) || mkdir(mount.root, 0700)) {
            char icon[832];
            snprintf(icon, sizeof(icon), "%s/icon0.png", mount.meta);
            unlink(icon);
            unlink(param);
            rmdir(mount.meta);
            r = ERR_INTERNAL;
            goto done;
        }
    }
    if (exists)
        save_repair_once(mount.root, name);
    save_mounts[index] = mount;
    if (bb_crash_save_window)
        bb_crash_save_window(1); // until the unmount
    MountResult out = {0};
    snprintf(out.point.data, sizeof(out.point.data), "/savedata%u", (unsigned)index & 15);
    out.status = exists ? 0 : 1;
    memcpy(result, &out, sizeof(out));
    written(result, sizeof(out));
    printf("BBBOOT: SaveData %s mounted %s at %s (%s)\n", name, exists ? "existing" : "new",
           out.point.data, mount.writable ? "read/write" : "read-only");
done:
    pthread_mutex_unlock(&file_lock);
    if (r)
        printf("BBBOOT: SaveData mount of %s FAILED 0x%08x (user %d, mode %#x, title %.10s, base %s)\n",
               name, (unsigned)r, in.user, mode, title_given[0] ? title_given : "-", save_base);
    return r;
}
static int32_t save_mount_one(const Mount1 *m, MountResult *result)
{
    return save_mount_one_impl(m, result, 0);
}
static int32_t save_umount(const MountPoint *point)
{
    pthread_mutex_lock(&file_lock);
    int i = save_point(point);
    int32_t r = !save_title[0] ? ERR_NOT_INITIALIZED : i < 0 ? ERR_NOT_MOUNTED : 0;
    // The mount is released even with files still open in it, as the pinned runtime does
    // (runtime_savedata.c): refusing leaves the game's new save mounted, so every later mount of
    // it fails "already mounted" (0x809f000d). A file left open is closed here, its writes
    // published; left open, it would stay the file's writer and the next write-open would fail.
    for (int j = 3; !r && j < MAX_FILES; ++j)
        if (slots[j].used && slots[j].save_slot == i + 1) {
            const int writing = slots[j].save_temp != NULL;
            const int e = writing ? save_close(&slots[j], 1) : 0;
            if (!writing && slots[j].host >= 0)
                close(slots[j].host);
            printf("BBBOOT: SaveData unmount of %s closed %s left open (%s; %s)\n", point->data,
                   slots[j].path, writing ? "writes published" : "read", e ? strerror(e) : "ok");
            free_listing(slots[j].dir);
            memset(&slots[j], 0, sizeof(slots[j]));
        }
    if (!r)
        memset(&save_mounts[i], 0, sizeof(save_mounts[i]));
    pthread_mutex_unlock(&file_lock);
    if (bb_crash_save_window)
        bb_crash_save_window(0);
    if (r)
        printf("BBBOOT: SaveData unmount FAILED 0x%08x\n", (unsigned)r);
    else
        printf("BBBOOT: SaveData unmounted %s\n", point->data);
    return r;
}
static int save_read_param(const char *meta, Param *out)
{
    char path[900];
    snprintf(path, sizeof(path), "%s/param.bin", meta);
    char source[1024];
    memset(out, 0, sizeof(*out));
    int e = save_committed(path, source, sizeof(source));
    if (e)
        return e == ENOENT ? 0 : e;
    FILE *f = fopen(source, "rb");
    if (!f)
        return errno;
    e = fread(out, 1, sizeof(*out), f) == sizeof(*out) ? 0 : EIO;
    fclose(f);
    return e;
}
static int32_t save_mutable_meta(const MountPoint *point, int *index)
{
    if (!save_title[0])
        return ERR_NOT_INITIALIZED;
    *index = save_point(point);
    if (*index < 0)
        return ERR_NOT_MOUNTED;
    return save_mounts[*index].writable ? 0 : ERR_NO_PERMISSION;
}
static int32_t save_param(const MountPoint *point, uint32_t type, const void *p, uint64_t len)
{
    if (len > SIZE_MAX || !save_span(p, (size_t)len) || type > 4)
        return ERR_PARAMETER;
    pthread_mutex_lock(&file_lock);
    int index;
    int32_t r = save_mutable_meta(point, &index);
    if (r)
        goto done;
    Param value;
    if (save_read_param(save_mounts[index].meta, &value)) {
        r = ERR_INTERNAL;
        goto done;
    }
    if (type == 0 || type == 4) {
        size_t n = type ? sizeof(value.user_param) : sizeof(value);
        if (len < n) {
            r = ERR_PARAMETER;
            goto done;
        }
        memcpy(type ? (void *)&value.user_param : (void *)&value, p, n);
    } else {
        char *field = type == 1 ? value.title : type == 2 ? value.subtitle : value.detail;
        size_t size = type == 1   ? sizeof(value.title)
                      : type == 2 ? sizeof(value.subtitle)
                                  : sizeof(value.detail);
        size_t n = strnlen(p, len < size - 1 ? (size_t)len : size - 1);
        memset(field, 0, size);
        memcpy(field, p, n);
    }
    char path[832];
    snprintf(path, sizeof(path), "%s/param.bin", save_mounts[index].meta);
    if (save_blob(path, &value, sizeof(value)))
        r = ERR_INTERNAL;
done:
    pthread_mutex_unlock(&file_lock);
    return r;
}
static int32_t save_icon(const MountPoint *point, const Icon *icon)
{
    if (!save_span(icon, sizeof(*icon)))
        return ERR_PARAMETER;
    Icon in = *icon;
    if (in.data_size > in.buffer_size || !save_span(in.buffer, (size_t)in.data_size))
        return ERR_PARAMETER;
    pthread_mutex_lock(&file_lock);
    int index;
    int32_t r = save_mutable_meta(point, &index);
    if (!r) {
        char path[832];
        snprintf(path, sizeof(path), "%s/icon0.png", save_mounts[index].meta);
        if (save_blob(path, in.buffer, (size_t)in.data_size))
            r = ERR_INTERNAL;
    }
    pthread_mutex_unlock(&file_lock);
    return r;
}
static int save_close(FileSlot *s, int publish)
{
    int e = publish && s->write_failed ? EIO : 0;
    if (publish && s->dirty && !e && fsync(s->host))
        e = errno;
    if (close(s->host) && !e)
        e = errno;
    if (publish && s->dirty && !e)
        e = save_publish(s->save_temp, s->path);
    if (!publish || !s->dirty || e)
        unlink(s->save_temp);
    free(s->save_temp);
    return e;
}
// sceSaveDataDelete. The game calls it for "recreate" after its corrupt-data prompt. Nothing is
// erased: the save's folder and its .sce_sys move to
// <user>/savedata/deleted/<title>/<name>-<date and time>, where they can be copied back.
static int save_in_use(const char *path);
static int32_t save_delete(const Delete *d)
{
    if (!save_span(d, sizeof(*d)))
        return ERR_PARAMETER;
    const Delete in = *d;
    if (!save_span(in.dir, sizeof(*in.dir)) || !save_name(in.dir->data))
        return ERR_PARAMETER;
    char name[33];
    memcpy(name, in.dir->data, 32);
    name[32] = 0;
    char root[768], meta[784], kept_dir[700], kept[800], kept_meta[820];
    pthread_mutex_lock(&file_lock);
    // The game's own title is used whatever title the call names, as for a mount.
    int32_t r = save_owner(in.user, NULL);
    struct stat st;
    if (!r) {
        snprintf(root, sizeof(root), "%s/%s", save_base, name);
        snprintf(meta, sizeof(meta), "%s/%s.sce_sys", save_base, name);
        if (stat(root, &st))
            r = errno == ENOENT ? ERR_NOT_FOUND : ERR_INTERNAL;
    }
    for (int i = 0; !r && i < SLOTS; ++i)
        if (save_mounts[i].used && !strcasecmp(root, save_mounts[i].root))
            r = ERR_BAD_MOUNTED;
    if (!r && (save_in_use(root) || save_in_use(meta)))
        r = ERR_BAD_MOUNTED;
    if (!r) {
        char stamp[32] = "undated";
        const time_t now = time(NULL);
        struct tm tm;
        if (localtime_r(&now, &tm))
            strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
        snprintf(kept_dir, sizeof(kept_dir), "%s/savedata/deleted/%s", active->user_root, save_title);
        if (save_mkdirs(kept_dir))
            r = ERR_INTERNAL;
        for (int n = 1; !r; ++n) {
            if (n == 1)
                snprintf(kept, sizeof(kept), "%s/%s-%s", kept_dir, name, stamp);
            else
                snprintf(kept, sizeof(kept), "%s/%s-%s-%d", kept_dir, name, stamp, n);
            snprintf(kept_meta, sizeof(kept_meta), "%s.sce_sys", kept);
            if (stat(kept, &st) && errno == ENOENT && stat(kept_meta, &st) && errno == ENOENT)
                break;
            if (n == 100)
                r = ERR_INTERNAL;
        }
    }
    if (!r && rename(root, kept))
        r = ERR_INTERNAL;
    if (!r && !stat(meta, &st) && rename(meta, kept_meta)) {
        // Keep the save whole: put its folder back rather than leave half of it.
        rename(kept, root);
        r = ERR_INTERNAL;
    }
    pthread_mutex_unlock(&file_lock);
    if (r)
        printf("BBBOOT: SaveData delete of %s FAILED 0x%08x\n", name, (unsigned)r);
    else
        printf("BBBOOT: SaveData %s deleted by the game: moved to %s (not erased)\n", name, kept);
    return r;
}
static int64_t save_open_locked(const char *guest, int flags, int mode)
{
    (void)mode;
    if ((flags & ~(3 | 8 | 0x200 | 0x400 | 0x800 | 0x20000)) || (flags & 3) == 3)
        return -EINVAL;
    int modify = flags & (3 | 8 | 0x200 | 0x400 | 0x800);
    if (modify && !(flags & 3))
        return -EINVAL;
    int fd = free_descriptor(), index = -1;
    int e = fd < 0 ? EMFILE : 0;
    char path[1024];
    if (!e)
        e = save_path(guest, modify, path, sizeof(path), &index);
    if (e)
        goto done;
    FileSlot *s = &slots[fd];
    FileSlot *writer = save_writer(path);
    char committed[1024];
    const char *current = writer ? writer->save_temp : path;
    if (!writer) {
        int found = save_committed(path, committed, sizeof(committed));
        if (!found)
            current = committed;
        else if (found != ENOENT) {
            e = found;
            goto done;
        }
    }
    struct stat st;
    int exists = !stat(current, &st);
    if (!exists && errno != ENOENT) {
        e = errno;
        goto done;
    }
    if ((flags & 0x20000) && (!exists || !S_ISDIR(st.st_mode))) {
        e = exists ? ENOTDIR : ENOENT;
        goto done;
    }
    if (exists && S_ISDIR(st.st_mode)) {
        if (modify) {
            e = EISDIR;
            goto done;
        }
        s->dir = list_directory(path, 1);
        s->host = -1;
        if (!s->dir) {
            e = errno;
            goto done;
        }
    } else if (!modify) {
        s->host = open(current, O_RDONLY);
        if (s->host < 0) {
            e = errno;
            goto done;
        }
    } else {
        if (writer) {
            e = EBUSY;
            goto done;
        }
        if (exists && !S_ISREG(st.st_mode)) {
            e = EINVAL;
            goto done;
        }
        if (exists && (flags & 0x200) && (flags & 0x800)) {
            e = EEXIST;
            goto done;
        }
        if (!exists && !(flags & 0x200)) {
            e = ENOENT;
            goto done;
        }
        char temp[1024];
        int t = save_tempfile(path, temp, sizeof(temp));
        if (t < 0) {
            e = errno;
            goto done;
        }
        if (exists && !(flags & 0x400))
            e = save_copy(t, current);
        if (close(t) && !e)
            e = errno;
        if (!e && !(s->save_temp = strdup(temp)))
            e = ENOMEM;
        s->host = -1;
        int access = (flags & 3) == 1 ? O_WRONLY : O_RDWR;
        if (!e && (s->host = open(temp, access | ((flags & 8) ? O_APPEND : 0))) < 0)
            e = errno;
        if (e) {
            unlink(temp);
            free(s->save_temp);
            s->save_temp = NULL;
            goto done;
        }
        s->dirty = !exists || !!(flags & 0x400);
    }
    s->used = 1;
    s->save_slot = (unsigned char)(index + 1);
    strcpy(s->path, path);
done:
    return e ? -e : fd;
}
static int64_t save_open(const char *guest, int flags, int mode)
{
    pthread_mutex_lock(&file_lock);
    int64_t result = save_open_locked(guest, flags, mode);
    pthread_mutex_unlock(&file_lock);
    // Every save-file open with its flags and result (few per save).
    if (result >= 0)
        printf("BBBOOT: SaveData open %s flags %#x -> fd %lld\n", guest, flags, (long long)result);
    else
        printf("BBBOOT: SaveData open %s flags %#x FAILED %s\n", guest, flags,
               strerror((int)-result));
    return result;
}
typedef struct {
    DirName name;
    Param param;
} SaveEntry;
static uint32_t save_sort_key, save_sort_order;
static int save_compare(const void *a, const void *b)
{
    const SaveEntry *x = a, *y = b;
    int cmp = strcmp(x->name.data, y->name.data);
    if (save_sort_key == 1 && x->param.user_param != y->param.user_param)
        cmp = x->param.user_param < y->param.user_param ? -1 : 1;
    if (save_sort_key == 3 && x->param.mtime != y->param.mtime)
        cmp = x->param.mtime < y->param.mtime ? -1 : 1;
    return save_sort_order ? -cmp : cmp;
}
static int save_matches(const char *name, const char *pattern)
{
    if (!pattern || !*pattern)
        return 1;
    const char *star = NULL, *retry = NULL;
    while (*name) {
        if (*pattern == '%') {
            star = ++pattern;
            retry = name;
            continue;
        }
        if (*pattern == '_' || *pattern == *name) {
            ++pattern;
            ++name;
            continue;
        }
        if (!star)
            return 0;
        name = ++retry;
        pattern = star;
    }
    while (*pattern == '%')
        ++pattern;
    return !*pattern;
}
static int32_t save_search(const SearchCond *cond, SearchResult *result)
{
    if (!save_span(cond, sizeof(*cond)) || !save_span(result, sizeof(*result)))
        return ERR_PARAMETER;
    SearchCond in = *cond;
    SearchResult out = *result;
    size_t cap = out.names_capacity;
    if ((out.names && !save_span(out.names, cap * sizeof(*out.names))) ||
        (out.params && !save_span(out.params, cap * sizeof(*out.params))) ||
        (out.infos && !save_span(out.infos, cap * sizeof(*out.infos))))
        return ERR_PARAMETER;
    char pattern[32] = {0};
    if (in.dir) {
        if (!save_span(in.dir, sizeof(*in.dir)) || !memchr(in.dir->data, 0, sizeof(pattern)))
            return ERR_PARAMETER;
        memcpy(pattern, in.dir->data, sizeof(pattern));
    }
    if (in.key > 3 || in.order > 1)
        return ERR_PARAMETER;
    pthread_mutex_lock(&file_lock);
    int32_t r = save_owner(in.user, in.title);
    SaveEntry *entries = NULL;
    DIR *d = NULL;
    size_t count = 0, capacity = 0;
    if (r)
        goto done;
    d = opendir(save_base);
    if (!d && errno != ENOENT) {
        r = ERR_INTERNAL;
        goto done;
    }
    while (d) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno)
                r = ERR_INTERNAL;
            break;
        }
        if (!save_name(e->d_name) || !save_matches(e->d_name, pattern))
            continue;
        char path[768], meta[784];
        snprintf(path, sizeof(path), "%s/%.*s", save_base, 31, e->d_name);
        struct stat st;
        if (stat(path, &st)) {
            r = ERR_INTERNAL;
            break;
        }
        if (!S_ISDIR(st.st_mode))
            continue;
        if (count == capacity) {
            if (capacity > UINT32_MAX / 2 || capacity > SIZE_MAX / 2 / sizeof(*entries)) {
                r = ERR_INTERNAL;
                break;
            }
            size_t n = capacity ? capacity * 2 : 8;
            SaveEntry *next = realloc(entries, n * sizeof(*entries));
            if (!next) {
                r = ERR_INTERNAL;
                break;
            }
            entries = next;
            capacity = n;
        }
        memset(&entries[count], 0, sizeof(entries[count]));
        strcpy(entries[count].name.data, e->d_name);
        snprintf(meta, sizeof(meta), "%s.sce_sys", path);
        if (save_read_param(meta, &entries[count].param)) {
            r = ERR_INTERNAL;
            break;
        }
        ++count;
    }
    if (r)
        goto done;
    save_sort_key = in.key;
    save_sort_order = in.order;
    if (count > 1)
        qsort(entries, count, sizeof(*entries), save_compare);
    size_t n = count < cap ? count : cap;
    // Saves on this provider share the physical SD filesystem. Convert its
    // available storage and capacity to Orbis 32KiB allocation blocks.
    SearchInfo info = {0};
    if (n && out.infos) {
        struct statvfs fs;
        if (statvfs(save_base, &fs)) {
            r = ERR_INTERNAL;
            goto done;
        }
        uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        info.blocks = (uint64_t)fs.f_blocks * unit / 32768;
        info.free_blocks = (uint64_t)fs.f_bavail * unit / 32768;
    }
    for (size_t j = 0; j < n; ++j) {
        if (out.names)
            out.names[j] = entries[j].name;
        if (out.params)
            out.params[j] = entries[j].param;
        if (out.infos)
            out.infos[j] = info;
    }
    if (out.names)
        written(out.names, n * sizeof(*out.names));
    if (out.params)
        written(out.params, n * sizeof(*out.params));
    if (out.infos)
        written(out.infos, n * sizeof(*out.infos));
    result->hits = (uint32_t)count;
    result->set_count = (uint32_t)n;
    written(&result->hits, sizeof(result->hits));
    written(&result->set_count, sizeof(result->set_count));
done:
    if (d)
        closedir(d);
    free(entries);
    pthread_mutex_unlock(&file_lock);
    return r;
}
static int64_t save_fsync(int fd)
{
    pthread_mutex_lock(&file_lock);
    FileSlot *s = get_slot(fd);
    int e = !s || s->host < 0 ? EBADF : fsync(s->host) ? errno : 0;
    if (e && s && s->save_temp)
        s->write_failed = 1;
    pthread_mutex_unlock(&file_lock);
    if (e)
        printf("BBBOOT: SaveData fsync of %s FAILED errno %d\n", s ? s->path : "?", e);
    return sce_result(-e);
}
static int64_t save_ftruncate(int fd, int64_t size)
{
    if (size < 0)
        return sce_result(-EINVAL);
    pthread_mutex_lock(&file_lock);
    FileSlot *s = get_slot(fd);
    int e = !s || s->host < 0 ? EBADF : !s->save_temp ? EROFS : 0;
    if (!e) {
        if (ftruncate(s->host, (off_t)size)) {
            e = errno;
            s->write_failed = 1;
        } else
            s->dirty = 1;
    }
    pthread_mutex_unlock(&file_lock);
    if (e)
        printf("BBBOOT: SaveData ftruncate to %lld of %s FAILED errno %d\n", (long long)size,
               s ? s->path : "?", e);
    return sce_result(-e);
}
static int64_t save_pwrite(int fd, const void *buf, uint64_t n, int64_t at)
{
    if (at < 0 || n > PTRDIFF_MAX)
        return sce_result(-EINVAL);
    if (n && !save_span(buf, (size_t)n))
        return sce_result(-EFAULT);
    pthread_mutex_lock(&file_lock);
    FileSlot *s = get_slot(fd);
    int e = !s || s->host < 0 ? EBADF : !s->save_temp ? EROFS : 0;
    ssize_t count = 0;
    if (!e) {
        // Write through the slot's own descriptor at the offset, then put the file offset back:
        // the Switch filesystem refuses a second write descriptor on a file while the first is
        // open. The file lock keeps other calls from seeing the moved offset.
        const off_t keep = lseek(s->host, 0, SEEK_CUR);
        if (keep < 0 || lseek(s->host, (off_t)at, SEEK_SET) < 0 ||
            (count = write(s->host, buf, (size_t)n)) < 0)
            e = errno;
        if (keep >= 0 && lseek(s->host, keep, SEEK_SET) < 0 && !e)
            e = errno;
        if (e)
            s->write_failed = 1;
        else if (count)
            s->dirty = 1;
    }
    pthread_mutex_unlock(&file_lock);
    if (e)
        printf("BBBOOT: SaveData pwrite of %llu bytes at %lld to %s FAILED errno %d\n",
               (unsigned long long)n, (long long)at, s ? s->path : "?", e);
    return sce_result(e ? -e : count);
}
static int save_change_path(const char *guest, char *path, int *i)
{
    int e = guest_path_error(guest);
    if (e)
        return e;
    if (strncmp(guest, "/savedata", 9))
        return EROFS;
    e = save_path(guest, 1, path, 1024, i);
    if (!e && !strcmp(path, save_mounts[*i].root))
        return EACCES;
    return e;
}
static int save_in_use(const char *path)
{
    size_t n = strlen(path);
    for (int i = 3; i < MAX_FILES; ++i) {
        if (!slots[i].used || !slots[i].save_slot)
            continue;
        if (!strncasecmp(path, slots[i].path, n) &&
            (slots[i].path[n] == 0 || slots[i].path[n] == '/'))
            return 1;
    }
    return 0;
}
static int64_t save_rename(const char *from, const char *to)
{
    char a[1024], b[1024];
    int i = -1, j = -1;
    pthread_mutex_lock(&file_lock);
    int e = save_change_path(from, a, &i);
    if (!e)
        e = save_change_path(to, b, &j);
    if (!e && i != j)
        e = EXDEV;
    if (!e && (save_in_use(a) || save_in_use(b)))
        e = EBUSY;
    if (!e)
        e = save_recover_writable(a);
    if (!e && strcasecmp(a, b))
        e = save_publish(a, b);
    else if (!e) {
        struct stat st;
        if (stat(a, &st))
            e = errno;
    }
    pthread_mutex_unlock(&file_lock);
    return sce_result(-e);
}
static int64_t save_change(const char *guest, int op)
{
    char p[1024];
    int i = -1;
    pthread_mutex_lock(&file_lock);
    int e = save_change_path(guest, p, &i);
    if (!e && save_in_use(p))
        e = EBUSY;
    if (!e)
        e = save_recover_writable(p);
    if (!e && (op == 0 ? mkdir(p, 0700) : op == 1 ? rmdir(p) : unlink(p)))
        e = errno;
    pthread_mutex_unlock(&file_lock);
    return sce_result(-e);
}
static int64_t save_truncate(const char *guest, int64_t size)
{
    if (size < 0)
        return sce_result(-EINVAL);
    char path[1024];
    int i = -1;
    pthread_mutex_lock(&file_lock);
    int e = save_change_path(guest, path, &i);
    FileSlot *w = e ? NULL : save_writer(path);
    int internal = -1;
    if (!e && !w) {
        internal = (int)save_open_locked(guest, 2, 0);
        if (internal < 0)
            e = -internal;
        else
            w = &slots[internal];
    }
    if (!e) {
        if (ftruncate(w->host, (off_t)size)) {
            e = errno;
            w->write_failed = 1;
        } else
            w->dirty = 1;
    }
    if (internal >= 0) {
        int close_error = save_close(w, 1);
        memset(w, 0, sizeof(*w));
        if (!e)
            e = close_error;
    }
    pthread_mutex_unlock(&file_lock);
    return sce_result(-e);
}
static int64_t save_mkdir(const char *p, int mode)
{
    (void)mode;
    return save_change(p, 0);
}
static int64_t save_rmdir(const char *p) { return save_change(p, 1); }
static int64_t save_unlink(const char *p) { return save_change(p, 2); }

typedef struct {
    int32_t user_id;
    int32_t pad0;
    const DirName *dir;
    uint64_t blocks;
    uint32_t mount_mode;
    uint8_t reserved[36];
} Mount2;

static int32_t save_mount2(const Mount2 *m2, MountResult *result)
{
    if (!save_span(m2, sizeof(*m2)) || !save_span(result, sizeof(*result)))
        return ERR_PARAMETER;
    Mount1 m1;
    memset(&m1, 0, sizeof(m1));
    m1.user = m2->user_id;
    m1.dir = m2->dir;
    m1.blocks = m2->blocks;
    m1.mode = m2->mount_mode;
    // v29: m1 lives on the host stack; v28 passed it to save_mount_one, whose guest-range check
    // rejected it ("parameter ... outside guest memory") on every sceSaveDataMount2 call.
    const int32_t r = save_mount_one_impl(&m1, result, 1);
    if (!r)
        printf("v29: sceSaveDataMount2 succeeded (user %d, mode %#x, blocks %llu, dir %.32s, point %.16s, status %u)\n",
               m1.user, m1.mode, (unsigned long long)m1.blocks,
               m1.dir && save_span(m1.dir, sizeof(*m1.dir)) ? m1.dir->data : "-",
               result->point.data, result->status);
    else
        printf("v29: sceSaveDataMount2 failed 0x%08x (user %d, mode %#x)\n", (unsigned)r, m1.user,
               m1.mode);
    return r;
}

static int32_t save_check_backup(const void *param) { (void)param; return (int32_t)UINT32_C(0x809f0008); }
static int32_t save_restore_backup(const void *param) { (void)param; return 0; }
static int32_t save_clear_progress(void) { return 0; }

static uintptr_t save_resolve(const char *nid)
{
    static const struct {
        const char *nid;
        uintptr_t fn;
    } exports[] = {
        {"ZkZhskCPXFw#O#P", (uintptr_t)save_init},
        {"S1GkePI17zQ#O#P", (uintptr_t)save_delete},
        {"yKDy8S5yLA0#O#P", (uintptr_t)save_term},
        {"dyIhnXq-0SM#O#P", (uintptr_t)save_search},
        {"32HQAQdwM2o#O#P", (uintptr_t)save_mount_one},
        {"BMR4F-Uek3E#O#P", (uintptr_t)save_umount},
        {"85zul--eGXs#O#P", (uintptr_t)save_param},
        {"c88Yy54Mx0w#O#P", (uintptr_t)save_icon},
        {"52NcYU9+lEo#p#J", (uintptr_t)save_rename},
        {"1-LFLmRFxxM#p#J", (uintptr_t)save_mkdir},
        {"naInUjYt3so#p#J", (uintptr_t)save_rmdir},
        {"AUXVxWeJU-A#p#J", (uintptr_t)save_unlink},
        {"VW3TVZiM4-E#p#J", (uintptr_t)save_ftruncate},
        {"WlyEA-sLDf0#p#J", (uintptr_t)save_truncate},
        {"fTx66l5iWIA#p#J", (uintptr_t)save_fsync},
        {"nKWi-N2HBV4#p#J", (uintptr_t)save_pwrite},
        {"TywrFKCoLGY#O#P", (uintptr_t)save_init},
        {"0z45PIH+SNI#O#P", (uintptr_t)save_mount2},
        {"VwadwBBBJ80#O#P", (uintptr_t)save_umount},
        {"RQOqDbk3bSU#O#P", (uintptr_t)save_check_backup},
        {"lU9YRFsgwSU#O#P", (uintptr_t)save_restore_backup},
        {"Wz-4JZfeO9g#O#P", (uintptr_t)save_clear_progress},
    };
    for (size_t i = 0; i < sizeof(exports) / sizeof(*exports); ++i)
        if (bb_nid_eq(nid, exports[i].nid))
            return exports[i].fn;
    return 0;
}
