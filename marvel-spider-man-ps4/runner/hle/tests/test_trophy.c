// SPDX-License-Identifier: GPL-2.0-or-later
#define _XOPEN_SOURCE 700
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "../bb_switch_hle.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void *allocate(size_t bytes, void *unused) { (void)unused; return calloc(1, bytes); }
static uint64_t call(uintptr_t f, int n, const uint64_t *a, void *o)
{ (void)f; (void)n; (void)a; (void)o; abort(); }
#ifdef __APPLE__
#include <CommonCrypto/CommonCryptor.h>
#endif
// r89: what the popup was handed.
static struct { int id, grade, named; char name[128]; size_t icon_size; } seen[8];
static int seen_count;
static void seen_unlock(const BbSwitchTrophyUnlock *unlock, void *opaque)
{
    (void)opaque;
    assert(seen_count < 8);
    seen[seen_count].id = unlock->id;
    seen[seen_count].grade = unlock->grade;
    seen[seen_count].named = unlock->name != NULL;
    snprintf(seen[seen_count].name, sizeof(seen[0].name), "%s", unlock->name ? unlock->name : "");
    seen[seen_count].icon_size = unlock->icon ? unlock->icon_size : 0;
    ++seen_count;
}
static void write_fixture(const char *path, const void *contents, size_t n)
{
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(contents, 1, n, f) == n && fclose(f) == 0);
}

int main(int argc, char **argv)
{
    unsigned char arena[16] = {0};
    BbSwitchHle h;
    assert(bb_switch_hle_init(&h, allocate, call, NULL, NULL, NULL, 1) == 0);
    h.guest_base = (uintptr_t)arena;
    h.guest_size = sizeof(arena);
#define GET(nid) ((void *)bb_switch_hle_resolve(nid, 0, &h))
#define ERROR(code) ((int32_t)(UINT32_C(0x80551600) + (code)))
    int32_t (*create)(void *, int32_t, uint32_t, uint64_t) = GET("XbkjbobZlCY#l#m");
    int32_t (*handle)(void *) = GET("q7U6tEAQf7c#l#m");
    int32_t (*reg)(int32_t, int32_t, uint64_t) = GET("TJCAxto9SEU#l#m");
    int32_t (*destroy)(int32_t) = GET("E1Wrwd07Lr8#l#m");
    int32_t (*close_handle)(int32_t) = GET("GNcF4oidY0Y#l#m");
    int32_t (*unlock)(int32_t, int32_t, int32_t, void *) = GET("28xmRUFao68#l#m");
    int32_t (*game_info)(int32_t, int32_t, void *, void *) = GET("YYP3f2W09og#l#m");
    int32_t (*info)(int32_t, int32_t, int32_t, void *, void *) = GET("qqUVGDgQBm0#l#m");
    assert(create && handle && reg && destroy && close_handle && unlock && game_info && info);
    assert(create(NULL, 1, 0, 0) == ERROR(4) && create(arena, 2, 0, 0) == ERROR(0x25));
    assert(create(arena, 1, 0, 1) == ERROR(4) && handle(arena + 13) == ERROR(4));
    for (int i = 0; i < 8; ++i) assert(create(arena + 12, 1, (uint32_t)i, 0) == 0);
    assert(create(arena, 1, 3, 0) == ERROR(0x13) && create(arena, 1, 8, 0) == ERROR(0x23));
    for (int i = 0; i < 4; ++i) assert(handle(arena + 1) == 0);
    assert(handle(arena) == ERROR(0x24));
    assert(reg(1, 0, 0) == ERROR(8) && reg(0, 1, 0) == ERROR(9) && reg(1, 1, 2) == ERROR(4));
    assert(reg(1, 1, 0) == (int32_t)0x8055060a);

    char temp[] = "/tmp/bb-trophy-fixture-XXXXXX";
    assert(mkdtemp(temp));
    char folder[160], manifest[160], trp[160];
    snprintf(folder, sizeof(folder), "%s/trophy", temp);
    snprintf(manifest, sizeof(manifest), "%s/npbind.dat", temp);
    snprintf(trp, sizeof(trp), "%s/trophy/trophy00.trp", temp);
    assert(mkdir(folder, 0700) == 0);
    unsigned char binding[0x80 + 4 + 12] = {0};
    binding[0x81] = 0x10; binding[0x83] = 12;
    memcpy(binding + 0x84, "NPWR00000_00", 12);
    write_fixture(manifest, binding, sizeof(binding));
    h.trophy_root = temp;
    assert(reg(2, 1, 0) == (int32_t)0x8055060a && reg(1, 1, 0) == ERROR(0x16));
    unsigned char archive[161] = {0xdc, 0xa2, 0x4d, 0};
    archive[7] = 3; archive[15] = sizeof(archive); archive[19] = 1; archive[23] = 64;
    memcpy(archive + 96, "TROPCONF.ESFM", 13);
    archive[96+39] = 160; archive[96+47] = 2; // Deliberately crosses EOF.
    write_fixture(trp, archive, sizeof(archive));
    assert(reg(1, 1, 0) == ERROR(0x16));
    archive[96+47] = 1;
    write_fixture(trp, archive, sizeof(archive));
    assert(reg(1, 1, 0) == 0 && h.trophies[0].registered);
    assert(!strcmp(h.trophies[0].communication_id, "NPWR00000_00"));
    assert(reg(1, 1, 0) == ERROR(0x10));
    // r88: unlocks succeed with no platinum; ids, contexts and handles are checked.
    int32_t platinum = 0;
    assert(unlock(1, 1, 5, arena + 4) == 0);
    memcpy(&platinum, arena + 4, 4);
    assert(platinum == -1 && h.trophies[0].unlocked[0] == (1u << 5));
    assert(unlock(1, 1, 5, arena + 4) == ERROR(0xc) && unlock(1, 1, 127, arena + 4) == 0);
    assert(h.trophies[0].unlocked[3] == (1u << 31));
    assert(unlock(1, 1, 128, arena + 4) == ERROR(0xa) && unlock(1, 1, -1, arena + 4) == ERROR(0xa));
    assert(unlock(1, 1, 3, NULL) == ERROR(4) && unlock(1, 1, 3, arena + 13) == ERROR(4));
    assert(unlock(2, 1, 3, arena + 4) == ERROR(0xf) && unlock(1, 0, 3, arena + 4) == ERROR(8));
    assert(unlock(9, 1, 3, arena + 4) == ERROR(9) && unlock(0, 1, 3, arena + 4) == ERROR(9));
    assert(game_info(1, 1, arena, arena) == ERROR(0x11) && game_info(1, 1, NULL, NULL) == ERROR(4));
    assert(game_info(2, 1, arena, NULL) == ERROR(0xf) && game_info(1, 5, arena, NULL) == ERROR(8));
    assert(info(1, 1, 2, arena, NULL) == ERROR(0x11) && info(1, 1, 200, arena, NULL) == ERROR(0xa));
    assert(info(1, 1, 2, NULL, NULL) == ERROR(4));
    // r89: unlocks are kept and read back at the next registration.
    char saves[200], kept[260];
    snprintf(saves, sizeof(saves), "%s/saves", temp);
    snprintf(kept, sizeof(kept), "%s/NPWR00000_00.txt", saves);
    h.trophy_save_dir = saves;
    assert(unlock(1, 1, 9, arena + 4) == 0);
    FILE *k = fopen(kept, "rb");
    int kept_id = -1;
    long long when = 0;
    assert(k && fscanf(k, "%d %lld", &kept_id, &when) == 2 && kept_id == 9 && when > 0 && !fclose(k));
    assert(destroy(1) == 0 && create(arena + 12, 1, 0, 0) == 0 && reg(1, 1, 0) == 0);
    assert(h.trophies[0].unlocked[0] == (1u << 9) && unlock(1, 1, 9, arena + 4) == ERROR(0xc));
#ifdef __APPLE__
    // r89: with the player's key, the list gives names and grades, and the platinum follows.
    static const char xml[] =
        "<!--Sce-Trop-Conf-Format ver.1.0-->\n<trophyconf version=\"1.0\" policy=\"large\">\n"
        "<npcommid>NPWR00000_00</npcommid>\n"
        "<trophy id=\"000\" hidden=\"no\" ttype=\"P\" pid=\"-1\"><name> All &amp; Everything </name>"
        "<detail>x</detail></trophy>\n"
        "<trophy id=\"001\" hidden=\"no\" ttype=\"B\" pid=\"000\"><name>First</name></trophy>\n"
        "<trophy id=\"002\" hidden=\"yes\" ttype=\"G\" pid=\"000\"><name>Caf&#233;</name></trophy>\n"
        "<trophy id=\"003\" hidden=\"no\" ttype=\"S\" pid=\"-1\" gid=\"001\"><name>Extra</name></trophy>\n"
        "</trophyconf>\n";
    uint8_t key[16], wrong[16], iv[16], padded_id[16] = "NPWR00000_00", title_key[16];
    memset(key, 0x11, 16); memset(wrong, 0x12, 16); memset(iv, 0x22, 16);
    size_t moved = 0;
    assert(CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, key, 16, NULL, padded_id, 16,
                   title_key, 16, &moved) == kCCSuccess);
    unsigned char plain[1024] = {0}, list_entry[16 + 1024];
    const size_t plain_size = (sizeof(xml) - 1 + 15) & ~(size_t)15;
    memcpy(plain, xml, sizeof(xml) - 1);
    memcpy(list_entry, iv, 16);
    assert(CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, title_key, 16, iv, plain, plain_size,
                   list_entry + 16, plain_size, &moved) == kCCSuccess);
    const unsigned char icon[] = {0x89, 'P', 'N', 'G', 1, 2, 3};
    const struct { const char *name; const void *data; size_t size; unsigned flag; } entries[] = {
        {"TROPCONF.ESFM", list_entry, 16 + plain_size, 3},
        {"TROP.ESFM", list_entry, 16 + plain_size, 3},
        {"TROP001.PNG", icon, sizeof(icon), 0}};
    unsigned char built[96 + 3 * 64 + 2 * (16 + 1024) + sizeof(icon)] = {0xdc, 0xa2, 0x4d, 0};
    size_t at = 96 + 3 * 64;
    built[7] = 3; built[19] = 3; built[23] = 64;
    for (int i = 0; i < 3; ++i) {
        unsigned char *e = built + 96 + i * 64;
        strcpy((char *)e, entries[i].name);
        for (int b = 0; b < 8; ++b) {
            e[39 - b] = (unsigned char)(at >> (8 * b));
            e[47 - b] = (unsigned char)(entries[i].size >> (8 * b));
        }
        e[51] = (unsigned char)entries[i].flag;
        memcpy(built + at, entries[i].data, entries[i].size);
        at += entries[i].size;
    }
    for (int b = 0; b < 8; ++b) built[15 - b] = (unsigned char)(at >> (8 * b));
    write_fixture(trp, built, at);
    h.trophy_unlocked = seen_unlock;
    memcpy(h.trophy_key, wrong, 16);
    h.trophy_key_set = 1;
    assert(destroy(1) == 0 && create(arena + 12, 1, 0, 0) == 0 && reg(1, 1, 0) == 0);
    assert(h.trophies[0].list == NULL && unlock(1, 1, 50, arena + 4) == 0); // a wrong key: no list
    assert(seen_count == 1 && seen[0].grade == 0 && !seen[0].named && !seen[0].icon_size);
    memcpy(h.trophy_key, key, 16);
    assert(destroy(1) == 0 && create(arena + 12, 1, 0, 0) == 0 && reg(1, 1, 0) == 0);
    assert(h.trophies[0].list != NULL);
    assert(unlock(1, 1, 0, arena + 4) == ERROR(0xd) && unlock(1, 1, 5, arena + 4) == ERROR(0xa));
    seen_count = 0;
    assert(unlock(1, 1, 1, arena + 4) == 0);
    memcpy(&platinum, arena + 4, 4);
    assert(platinum == -1 && seen_count == 1 && seen[0].id == 1 && seen[0].grade == 4);
    assert(!strcmp(seen[0].name, "First") && seen[0].icon_size == sizeof(icon));
    assert(unlock(1, 1, 3, arena + 4) == 0); // a DLC trophy: not toward the platinum
    memcpy(&platinum, arena + 4, 4);
    assert(platinum == -1 && seen_count == 2 && seen[1].grade == 3 && !seen[1].icon_size);
    assert(unlock(1, 1, 2, arena + 4) == 0);
    memcpy(&platinum, arena + 4, 4);
    assert(platinum == 0 && seen_count == 4);
    assert(!strcmp(seen[2].name, "Caf\xc3\xa9") && seen[2].grade == 2);
    assert(!strcmp(seen[3].name, "All & Everything") && seen[3].grade == 1 && seen[3].id == 0);
    // Kept: the platinum and the three, read back with the list.
    assert(destroy(1) == 0 && create(arena + 12, 1, 0, 0) == 0 && reg(1, 1, 0) == 0);
    assert(unlock(1, 1, 2, arena + 4) == ERROR(0xc) && (h.trophies[0].unlocked[0] & 0xf) == 0xf);
    h.trophy_unlocked = NULL;
    h.trophy_key_set = 0;
#endif
    assert(unlink(kept) == 0 && rmdir(saves) == 0);
    assert(unlink(manifest) == 0 && unlink(trp) == 0 && rmdir(folder) == 0 && rmdir(temp) == 0);
    for (int i = 1; i <= 8; ++i) assert(destroy(i) == 0);
    if (argc == 2) {
        h.trophy_root = argv[1];
        assert(create(arena, 1, 0, 0) == 0 && reg(1, 1, 0) == 0);
        assert(destroy(1) == 0);
    }
    for (int i = 1; i <= 4; ++i) assert(close_handle(i) == 0);
    assert(destroy(1) == ERROR(9) && close_handle(1) == ERROR(8));
    free(h.imported_data);
}
