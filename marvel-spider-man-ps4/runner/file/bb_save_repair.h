// SPDX-License-Identifier: GPL-2.0-or-later
// An FTP app copying a save as text adds a CR before each CR LF (or turns each
// LF into CR LF), and the game calls the too-big file corrupt. Taking out the CR just before each
// LF that follows a CR undoes both; it is done only when that gives exactly a size the game writes.
#pragma once
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const size_t bb_save_sizes[] = {0x140000, 0x40000}; // a character slot, the settings file

/// The repaired length, with the repaired bytes in `out` (room for n), or 0 if `in` is not a
/// text-mode copy of a file the game writes.
static size_t bb_save_text_repair(const unsigned char *in, size_t n, unsigned char *out)
{
    size_t extra = 0;
    for (size_t i = 1; i < n; ++i)
        extra += in[i] == '\n' && in[i - 1] == '\r';
    int match = 0;
    for (size_t k = 0; k < sizeof(bb_save_sizes) / sizeof(bb_save_sizes[0]); ++k)
        match |= extra && n - extra == bb_save_sizes[k];
    if (!match)
        return 0;
    size_t used = 0;
    for (size_t i = 0; i < n; ++i)
        if (!(in[i] == '\r' && i + 1 < n && in[i + 1] == '\n'))
            out[used++] = in[i];
    return used;
}

static int bb_save_read_all(const char *path, unsigned char *buf, size_t n)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    size_t got = 0;
    while (got < n) {
        const ssize_t r = read(fd, buf + got, n - got);
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);
    return got == n ? 0 : -1;
}

static int bb_save_write_all(const char *path, const unsigned char *buf, size_t n)
{
    const int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0)
        return -1;
    size_t put = 0;
    while (put < n) {
        const ssize_t w = write(fd, buf + put, n - put);
        if (w <= 0)
            break;
        put += (size_t)w;
    }
    const int synced = fsync(fd);
    return close(fd) == 0 && synced == 0 && put == n ? 0 : -1;
}

/// Repairs the userdata and backup files in the save folder `root`. Each file as it was copied is
/// moved into `kept` (made with `mkdirs` when needed). Returns how many were repaired.
static int bb_save_repair_folder(const char *root, const char *kept, int (*mkdirs)(const char *))
{
    char names[32][64];
    int count = 0;
    DIR *dir = opendir(root);
    if (!dir)
        return 0;
    for (struct dirent *e; (e = readdir(dir)) && count < 32;)
        if ((!strncmp(e->d_name, "userdata", 8) || !strncmp(e->d_name, "backup", 6)) &&
            strlen(e->d_name) < sizeof(names[0]))
            strcpy(names[count++], e->d_name);
    closedir(dir);
    int repaired = 0;
    for (int f = 0; f < count; ++f) {
        char path[1024], temp[1100], moved[1100];
        struct stat st;
        if (snprintf(path, sizeof(path), "%s/%s", root, names[f]) >= (int)sizeof(path) ||
            snprintf(temp, sizeof(temp), "%s/.bb-repair-%s", root, names[f]) >= (int)sizeof(temp) ||
            snprintf(moved, sizeof(moved), "%s/%s", kept, names[f]) >= (int)sizeof(moved) ||
            stat(path, &st) || !S_ISREG(st.st_mode))
            continue;
        const size_t n = (size_t)st.st_size;
        int near = 0;
        for (size_t k = 0; k < sizeof(bb_save_sizes) / sizeof(bb_save_sizes[0]); ++k)
            near |= n > bb_save_sizes[k] && n - bb_save_sizes[k] <= 65536;
        if (!near)
            continue;
        unsigned char *in = malloc(n), *out = malloc(n);
        const size_t fixed = in && out && !bb_save_read_all(path, in, n) ? bb_save_text_repair(in, n, out) : 0;
        int done = 0;
        if (fixed) {
            if (!bb_save_write_all(temp, out, fixed) && !mkdirs(kept) && !rename(path, moved)) {
                if (!rename(temp, path))
                    done = 1;
                else
                    rename(moved, path);
            }
            unlink(temp);
        }
        if (done) {
            ++repaired;
            printf("BBBOOT: SaveData %s was %zu byte%s too big (copied by an FTP app as text); repaired to "
                   "%zu bytes, the file as copied is in %s\n",
                   names[f], n - fixed, n - fixed == 1 ? "" : "s", fixed, kept);
        } else {
            printf("BBBOOT: SaveData %s is %zu bytes, not a size the game writes%s; left as it is\n", names[f],
                   n, fixed ? " (repair failed)" : "");
        }
        free(in);
        free(out);
    }
    return repaired;
}
