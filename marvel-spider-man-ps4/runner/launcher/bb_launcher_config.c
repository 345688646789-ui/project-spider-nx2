// SPDX-License-Identifier: GPL-2.0-or-later
// config.ini rewritten with the settings changed in the launcher. Every other
// line, comment and line ending stays as the player (or bb_config.c) wrote it. The lines are read
// as bb_config_get reads them (leading spaces skipped, '#' a comment, "key = value", later lines
// win), so the line that is replaced is the one that decides the setting.
#include "bb_launcher.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    size_t start, length; // the line's bytes, its ending included
    size_t ending;        // bytes of that ending: 0 (the file's last line), 1 "\n", 2 "\r\n"
} Line;

// The key of a `key = value` line, as bb_config_get finds it: `commented` 0 for a line that sets
// it, 1 for "# key = value" (any number of '#' and spaces first). 1 if `line` is `key`'s.
static int line_is(const char *line, size_t length, const char *key, int commented)
{
    const char *p = line, *end = line + length;
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    if (commented) {
        if (p == end || *p != '#') return 0;
        while (p < end && (*p == '#' || *p == ' ' || *p == '\t')) ++p;
    } else if (p < end && *p == '#') {
        return 0;
    }
    const char *eq = memchr(p, '=', (size_t)(end - p));
    if (!eq) return 0;
    const char *k_end = eq;
    while (k_end > p && (k_end[-1] == ' ' || k_end[-1] == '\t')) --k_end;
    const size_t n = strlen(key);
    return (size_t)(k_end - p) == n && !memcmp(p, key, n);
}

static int fail(char *error, size_t size, const char *what, const char *path)
{
    snprintf(error, size, "%s %s (%s)", what, path, strerror(errno));
    return -1;
}

// `account` 1 lets online_token through (bb_launcher_config_write_account only).
static int config_write(const char *path, const char *const *keys, const char *const *values, size_t count,
                        int account, char *error, size_t error_size)
{
    for (size_t i = 0; i < count; ++i) {
        if (!keys[i] || !values[i] || !*keys[i] || strchr(keys[i], '=') ||
            strpbrk(keys[i], "\r\n#") || strpbrk(values[i], "\r\n")) {
            snprintf(error, error_size, "invalid setting");
            return -1;
        }
        // The trophy key is the player's own secret: the launcher never writes it, nor the online
        // account's token.
        if (!strcmp(keys[i], "trophy_key") || (!account && !strcmp(keys[i], "online_token"))) {
            snprintf(error, error_size, "%s is never written by the launcher", keys[i]);
            return -1;
        }
    }
    // The file as it is (none yet: an empty one).
    char *text = NULL;
    size_t size = 0;
    FILE *f = fopen(path, "rb");
    const int existed = f != NULL;
    if (f) {
        size_t capacity = 0;
        for (;;) {
            if (size == capacity) {
                capacity = capacity ? capacity * 2 : 8192;
                char *grown = realloc(text, capacity);
                if (!grown) {
                    fclose(f);
                    free(text);
                    snprintf(error, error_size, "out of memory reading %s", path);
                    return -1;
                }
                text = grown;
            }
            const size_t got = fread(text + size, 1, capacity - size, f);
            size += got;
            if (!got) break;
        }
        const int bad = ferror(f);
        fclose(f);
        if (bad) {
            free(text);
            return fail(error, error_size, "cannot read", path);
        }
    } else if (errno != ENOENT) {
        return fail(error, error_size, "cannot open", path);
    }

    // Its lines, and the ending new lines get: the file's own ("\r\n" if its first line has one).
    size_t line_count = 0;
    for (size_t i = 0; i < size; ++i) line_count += text[i] == '\n';
    Line *lines = calloc(line_count + 1, sizeof(*lines));
    long *target = calloc(count ? count : 1, sizeof(*target));
    if (!lines || !target) {
        free(lines);
        free(target);
        free(text);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    line_count = 0;
    for (size_t start = 0; start < size;) {
        const char *nl = memchr(text + start, '\n', size - start);
        Line *l = &lines[line_count++];
        l->start = start;
        l->length = nl ? (size_t)(nl - (text + start)) + 1 : size - start;
        l->ending = nl ? (nl > text + start && nl[-1] == '\r' ? 2 : 1) : 0;
        start += l->length;
    }
    const char *eol = line_count && lines[0].ending == 2 ? "\r\n" : "\n";

    // Each key's line: its last setting line, else its last commented one, else none (-1: added).
    size_t extra = 0;
    for (size_t k = 0; k < count; ++k) {
        long set = -1, commented = -1;
        for (size_t i = 0; i < line_count; ++i) {
            const char *line = text + lines[i].start;
            const size_t length = lines[i].length - lines[i].ending;
            if (line_is(line, length, keys[k], 0)) set = (long)i;
            else if (line_is(line, length, keys[k], 1)) commented = (long)i;
        }
        target[k] = set >= 0 ? set : commented;
        extra += strlen(keys[k]) + strlen(values[k]) + 8;
    }

    char *out = malloc(size + extra + 4);
    if (!out) {
        free(lines);
        free(target);
        free(text);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    size_t used = 0;
    for (size_t i = 0; i < line_count; ++i) {
        size_t k = 0;
        while (k < count && target[k] != (long)i) ++k;
        if (k == count) {
            memcpy(out + used, text + lines[i].start, lines[i].length);
            used += lines[i].length;
            continue;
        }
        // The replaced line keeps its own line ending.
        used += (size_t)sprintf(out + used, "%s = %s", keys[k], values[k]);
        memcpy(out + used, text + lines[i].start + lines[i].length - lines[i].ending, lines[i].ending);
        used += lines[i].ending;
    }
    for (size_t k = 0; k < count; ++k) {
        if (target[k] >= 0) continue;
        if (used && out[used - 1] != '\n') used += (size_t)sprintf(out + used, "%s", eol);
        used += (size_t)sprintf(out + used, "%s = %s%s", keys[k], values[k], eol);
    }
    free(lines);
    free(target);

    // Unchanged (each key already so): nothing is written.
    const int same = existed ? used == size && !memcmp(out, text, size) : !used;
    free(text);
    if (same) {
        free(out);
        return 0;
    }

    // A whole new file first, then renamed over the old one. The SD card's rename does not
    // replace a file, so the old one is removed when it is in the way (bb_config_ensure takes up
    // config.ini.tmp if the console stops between the two).
    char temp[1024];
    if (snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp)) {
        free(out);
        snprintf(error, error_size, "path too long");
        return -1;
    }
    FILE *w = fopen(temp, "wb");
    if (!w) {
        free(out);
        return fail(error, error_size, "cannot create", temp);
    }
    const int written = fwrite(out, 1, used, w) == used && !fflush(w);
    if (written) (void)fsync(fileno(w));
    free(out);
    if (fclose(w) || !written) {
        remove(temp);
        return fail(error, error_size, "cannot write", temp);
    }
    if (rename(temp, path)) {
        remove(path);
        if (rename(temp, path)) return fail(error, error_size, "cannot rename to", path);
    }
    return 0;
}

int bb_launcher_config_write(const char *path, const char *const *keys, const char *const *values,
                             size_t count, char *error, size_t error_size)
{
    return config_write(path, keys, values, count, 0, error, error_size);
}

// The Online page's link (the name and token the server gave) and unlink ("" for both).
int bb_launcher_config_write_account(const char *path, const char *name, const char *token, char *error,
                                     size_t error_size)
{
    static const char *const keys[2] = {"online_name", "online_token"};
    const char *values[2] = {name ? name : "", token ? token : ""};
    return config_write(path, keys, values, 2, 1, error, error_size);
}
