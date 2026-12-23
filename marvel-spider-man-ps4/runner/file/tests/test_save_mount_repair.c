// SPDX-License-Identifier: GPL-2.0-or-later
// r184: a save folder copied by an FTP app as text is repaired when the game first mounts it.
// Usage: test_save_mount_repair DAMAGED_DIR ORIGINAL_DIR (the original is a whole save folder).
#include "../bb_switch_file.h"
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *bbcpu_get_thread_label(void) { return "test"; }
void bb_crash_save_window(int on) { (void)on; }
void bb_switch_boot_done(void) {}

typedef struct { char data[10]; char pad[6]; } TitleId;
typedef struct { char data[32]; } DirName;
typedef struct { char data[16]; } MountPoint;
typedef struct {
    int32_t user, pad;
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
static struct {
    TitleId title;
    DirName dir;
    Mount1 mount;
    MountResult result;
} guest;
static int32_t error;
static int32_t *errno_slot(void) { return &error; }

static unsigned char *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    assert(f && !fseek(f, 0, SEEK_END));
    *n = (size_t)ftell(f);
    rewind(f);
    unsigned char *b = malloc(*n ? *n : 1);
    assert(b && fread(b, 1, *n, f) == *n);
    fclose(f);
    return b;
}
static void save(const char *path, const void *b, size_t n)
{
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(b, 1, n, f) == n && !fclose(f));
}
static int count_files(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    int n = 0;
    for (struct dirent *e; (e = readdir(d));)
        n += e->d_name[0] != '.';
    closedir(d);
    return n;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    char root[] = "/tmp/bb-mount-repair-XXXXXX";
    assert(mkdtemp(root));
    char app0[512], user[512], path[1024], dir[700];
    snprintf(app0, sizeof(app0), "%s/app0", root);
    snprintf(user, sizeof(user), "%s/user", root);
    snprintf(path, sizeof(path), "%s/sce_sys", app0);
    assert(!mkdir(app0, 0700) && !mkdir(path, 0700) && !mkdir(user, 0700));
    unsigned char sfo[60] = {0, 'P', 'S', 'F', 1, 1, 0, 0, 36, 0, 0, 0, 48, 0, 0, 0, 1, 0, 0, 0,
                             0, 0, 4, 2, 10, 0, 0, 0, 12, 0, 0, 0, 0, 0, 0, 0};
    memcpy(sfo + 36, "TITLE_ID", 9);
    memcpy(sfo + 48, "CUSA00900", 10);
    snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", app0);
    save(path, sfo, sizeof(sfo));
    snprintf(dir, sizeof(dir), "%s/savedata", user);
    assert(!mkdir(dir, 0700));
    snprintf(dir, sizeof(dir), "%s/savedata/1", user);
    assert(!mkdir(dir, 0700));
    snprintf(dir, sizeof(dir), "%s/savedata/1/CUSA00900", user);
    assert(!mkdir(dir, 0700));
    snprintf(dir, sizeof(dir), "%s/savedata/1/CUSA00900/SPRJ0005", user);
    assert(!mkdir(dir, 0700));
    // The folder as the console had it: the originals, with the damaged files over them.
    for (int pass = 0; pass < 2; ++pass) {
        DIR *d = opendir(argv[2 - pass]);
        assert(d);
        for (struct dirent *e; (e = readdir(d));) {
            char from[1024], to[1024];
            snprintf(from, sizeof(from), "%s/%s", argv[2 - pass], e->d_name);
            struct stat st;
            if (e->d_name[0] == '.' || stat(from, &st) || !S_ISREG(st.st_mode))
                continue;
            size_t n;
            unsigned char *b = load(from, &n);
            snprintf(to, sizeof(to), "%s/%s", dir, e->d_name);
            save(to, b, n);
            free(b);
        }
        closedir(d);
    }

    BbSwitchFile files;
    assert(bb_switch_file_init(&files, app0, user, NULL, NULL) == 0);
    files.guest_base = (uintptr_t)&guest;
    files.guest_size = sizeof(guest);
    files.errno_slot = errno_slot;
    int32_t (*init)(const void *) = (void *)bb_switch_file_resolve("ZkZhskCPXFw#O#P", 0, &files);
    int32_t (*mount)(const Mount1 *, MountResult *) = (void *)bb_switch_file_resolve("32HQAQdwM2o#O#P", 0, &files);
    int32_t (*umount)(const MountPoint *) = (void *)bb_switch_file_resolve("BMR4F-Uek3E#O#P", 0, &files);
    assert(init && mount && umount && init(NULL) == 0);
    memcpy(guest.title.data, "CUSA00900", 10);
    memcpy(guest.dir.data, "SPRJ0005", 9);
    guest.mount = (Mount1){.user = 1, .title = &guest.title, .dir = &guest.dir, .mode = 1};
    for (int round = 0; round < 2; ++round) {
        assert(mount(&guest.mount, &guest.result) == 0);
        assert(umount(&guest.result.point) == 0);
    }

    // Every file now matches the original, and the damaged ones are kept once.
    DIR *d = opendir(argv[2]);
    int same = 0;
    for (struct dirent *e; (e = readdir(d));) {
        char a[1024], b[1024];
        snprintf(a, sizeof(a), "%s/%s", argv[2], e->d_name);
        snprintf(b, sizeof(b), "%s/%s", dir, e->d_name);
        struct stat st;
        if (e->d_name[0] == '.' || stat(a, &st) || !S_ISREG(st.st_mode))
            continue;
        size_t na, nb;
        unsigned char *x = load(a, &na), *y = load(b, &nb);
        assert(na == nb && !memcmp(x, y, na));
        ++same;
        free(x);
        free(y);
    }
    closedir(d);
    char deleted[800];
    snprintf(deleted, sizeof(deleted), "%s/savedata/deleted/CUSA00900", user);
    assert(count_files(deleted) == 1);
    d = opendir(deleted);
    char kept[1100] = "";
    for (struct dirent *e; (e = readdir(d));)
        if (e->d_name[0] != '.')
            snprintf(kept, sizeof(kept), "%s/%s", deleted, e->d_name);
    closedir(d);
    printf("%d files match the originals; %d files kept in %s\n", same, count_files(kept), kept);
    assert(count_files(kept) == count_files(argv[1]));
    bb_switch_file_exit(&files);
    printf("all ok\n");
    return 0;
}
