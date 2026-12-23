// SPDX-License-Identifier: GPL-2.0-or-later
// r184: bb_save_repair.h. Usage: test_save_repair [DAMAGED_DIR ORIGINAL_DIR] (real copies to check
// against; the synthetic cases run without them).
#include "../bb_save_repair.h"
#include <assert.h>
#include <stdint.h>

static int mkdirs_one(const char *path) { return mkdir(path, 0700) && errno != EEXIST; }

static void put(const char *path, const unsigned char *buf, size_t n) { assert(!bb_save_write_all(path, buf, n)); }

static unsigned char *get(const char *path, size_t *n)
{
    struct stat st;
    assert(!stat(path, &st));
    *n = (size_t)st.st_size;
    unsigned char *buf = malloc(*n ? *n : 1);
    assert(buf && !bb_save_read_all(path, buf, *n));
    return buf;
}

static void fill(unsigned char *buf, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; ++i) {
        seed = seed * 1664525u + 1013904223u;
        buf[i] = (unsigned char)(seed >> 24);
    }
}

// What a text-mode FTP app did: "cr_before_crlf" adds a CR before each CR LF; otherwise every LF
// becomes CR LF.
static size_t damage(const unsigned char *in, size_t n, unsigned char *out, int cr_before_crlf)
{
    size_t used = 0;
    for (size_t i = 0; i < n; ++i) {
        if (in[i] == '\n' && (!cr_before_crlf || (i && in[i - 1] == '\r'))) {
            out[used++] = '\r';
        }
        out[used++] = in[i];
    }
    return used;
}

int main(int argc, char **argv)
{
    char root[] = "/tmp/bb-repair-XXXXXX";
    assert(mkdtemp(root));
    char save[256], kept[256], path[512];
    snprintf(save, sizeof(save), "%s/SPRJ0005", root);
    snprintf(kept, sizeof(kept), "%s/kept", root);
    assert(!mkdir(save, 0700));

    const size_t slot = 0x140000, settings = 0x40000;
    unsigned char *a = malloc(slot), *b = malloc(slot), *bad = malloc(2 * slot);
    fill(a, slot, 1);
    fill(b, settings, 2);
    size_t n;
    n = damage(a, slot, bad, 1);
    assert(n > slot);
    snprintf(path, sizeof(path), "%s/userdata0000", save);
    put(path, bad, n);
    const size_t a_damaged = n;
    n = damage(b, settings, bad, 0);
    assert(n > settings && n - settings <= 65536);
    snprintf(path, sizeof(path), "%s/userdata0010", save);
    put(path, bad, n);
    // Intact, and too big for another reason: both left alone.
    snprintf(path, sizeof(path), "%s/userdata0001", save);
    put(path, a, slot);
    memcpy(bad, a, slot);
    bad[slot] = 'x';
    snprintf(path, sizeof(path), "%s/backup0001", save);
    put(path, bad, slot + 1);

    assert(bb_save_repair_folder(save, kept, mkdirs_one) == 2);
    unsigned char *got;
    snprintf(path, sizeof(path), "%s/userdata0000", save);
    got = get(path, &n);
    assert(n == slot && !memcmp(got, a, slot));
    free(got);
    snprintf(path, sizeof(path), "%s/userdata0010", save);
    got = get(path, &n);
    assert(n == settings && !memcmp(got, b, settings));
    free(got);
    snprintf(path, sizeof(path), "%s/userdata0000", kept);
    got = get(path, &n);
    assert(n == a_damaged);
    free(got);
    snprintf(path, sizeof(path), "%s/userdata0001", save);
    got = get(path, &n);
    assert(n == slot && !memcmp(got, a, slot));
    free(got);
    snprintf(path, sizeof(path), "%s/backup0001", save);
    got = get(path, &n);
    assert(n == slot + 1);
    free(got);
    assert(bb_save_repair_folder(save, kept, mkdirs_one) == 0);
    printf("synthetic: ok\n");

    // The user's copies: damaged (as the console had them) against the originals.
    if (argc == 3) {
        DIR *dir = opendir(argv[1]);
        assert(dir);
        int checked = 0;
        for (struct dirent *e; (e = readdir(dir));) {
            if (e->d_name[0] == '.')
                continue;
            char p1[1024], p2[1024];
            snprintf(p1, sizeof(p1), "%s/%s", argv[1], e->d_name);
            snprintf(p2, sizeof(p2), "%s/%s", argv[2], e->d_name);
            size_t dn, on;
            unsigned char *d = get(p1, &dn), *o = get(p2, &on), *fixed = malloc(dn);
            const size_t fn = bb_save_text_repair(d, dn, fixed);
            printf("%s: %zu -> %zu bytes, %s\n", e->d_name, dn, fn,
                   fn == on && !memcmp(fixed, o, on) ? "same as the original" : "DIFFERENT");
            assert(fn == on && !memcmp(fixed, o, on));
            ++checked;
            free(d);
            free(o);
            free(fixed);
        }
        closedir(dir);
        assert(checked);
    }
    printf("all ok\n");
    return 0;
}
