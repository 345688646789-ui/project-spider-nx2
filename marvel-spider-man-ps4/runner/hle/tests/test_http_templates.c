// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void *allocate(size_t bytes, void *opaque)
{
    (void)opaque;
    return calloc(1, bytes);
}

static uint64_t call_guest(uintptr_t addr, int argc, const uint64_t *args, void *opaque)
{
    (void)addr; (void)argc; (void)args; (void)opaque;
    abort();
}

int main(void)
{
    static char arena[32768];
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, NULL, NULL, 1) == 0);
    hle.guest_base = (uintptr_t)arena;
    hle.guest_size = sizeof(arena);
#define IMPORT(nid) ((void *)bb_switch_hle_resolve(nid, 0, &hle))
    int32_t (*net_init)(void) = IMPORT("Nlev7Lg8k3A#E#F");
    int32_t (*pool_create)(const char *, int32_t, int32_t) = IMPORT("dgJBaeJnGpo#E#F");
    int32_t (*ssl_init)(uint64_t) = IMPORT("hdpVEUDFW3s#L#M");
    int32_t (*ssl_term)(int32_t) = IMPORT("0K1yQ6Lv-Yc#L#M");
    int32_t (*http_init)(int32_t, int32_t, uint64_t) = IMPORT("A9cVMUtEp4Y#K#L");
    int32_t (*http_term)(int32_t) = IMPORT("Ik-KpLTlf7Q#K#L");
    int32_t (*create)(int32_t, const char *, int32_t, int32_t) = IMPORT("0gYjPTR-6cY#K#L");
    int32_t (*remove_template)(int32_t) = IMPORT("4I8vEpuEhZ8#K#L");
    int32_t (*nonblock)(int32_t, int32_t) = IMPORT("s2-NPIvz+iA#K#L");
    int32_t (*header)(int32_t, const char *, const char *, int32_t) = IMPORT("EY28T2bkN7k#K#L");
    int32_t (*enable)(int32_t, uint32_t) = IMPORT("f42K37mm5RM#K#L");
    int32_t (*disable)(int32_t, uint32_t) = IMPORT("mSQCxzWTwVI#K#L");
    const int32_t before = (int32_t)0x80431001, invalid = (int32_t)0x80431100;
    const int32_t bad_value = (int32_t)0x804311fe, no_memory = (int32_t)0x80431022;
    assert(create && remove_template && nonblock && header && enable && disable);
    assert(create(0, NULL, 2, 1) == before && remove_template(5) == before && nonblock(5, 0) == before);
    assert(header(0, NULL, NULL, 3) == before);
    assert(enable(0, 0xff) == before && disable(0, 0xff) == before);
    assert(net_init() == 0);
    int32_t pool = pool_create(NULL, 4096, 0), ssl = ssl_init(1024);
    int32_t http = http_init(pool, ssl, 1024), other = http_init(pool, ssl, 128);
    assert(pool > 0 && ssl > 0 && http > 0 && other > 0 && http != other);
    assert(create(ssl, NULL, 2, 1) == invalid);
    assert(create(http, (char *)UINTPTR_MAX, 2, 1) == bad_value);
    char *last = &arena[sizeof(arena) - 1];
    *last = 'x';
    assert(create(http, last, 2, 1) == bad_value);
    *last = 0;
    int32_t empty = create(http, last, 2, 1);
    assert(empty > 0 && remove_template(empty) == 0 && remove_template(empty) == invalid);
    memset(arena, 'a', 79);
    arena[79] = 0;
    int32_t real = create(http, arena, 2, 1);
    assert(real > 0 && nonblock(real, 1) == 0 && nonblock(real, 0) == 0);
    assert(enable(real, 0x20ff) == 0 && disable(real, 7) == 0);
    assert(enable(real, 0x0100) == bad_value && disable(real, 0x80000) == bad_value);
    assert(enable(http, 7) == invalid && disable(http, 7) == invalid);
    assert(nonblock(http, 1) == invalid);

    char *name = arena + 100, *value = arena + 180;
    strcpy(name, "Example-Name");
    strcpy(value, "abcdefgh");
    assert(header(http, name, value, 0) == invalid);
    assert(header(real, NULL, value, 0) == bad_value && header(real, name, value, 2) == bad_value);
    assert(header(real, name, (char *)UINTPTR_MAX, 1) == bad_value);
    int copies = 0;
    while (header(real, name, value, 1) == 0) ++copies;
    assert(copies > 2);
    strcpy(name, "eXAMPLE-nAME");
    assert(header(real, name, value, 0) == 0); // In-place replace even while the pool is full.
    for (int i = 1; i < copies; ++i) assert(header(real, name, value, 1) == 0);
    assert(header(real, name, value, 1) == no_memory);
    assert(header(real, name, value, 0) == 0); // All prior duplicates are released.
    assert(remove_template(real) == 0);
    real = create(http, arena, 2, 1);
    assert(real > 0);

    // Exhaust the small context, then remove an interior allocation to reuse it.
    int32_t ids[64];
    size_t n = 0;
    while (n < 64 && (ids[n] = create(http, arena, 2, 1)) > 0) ++n;
    assert(n >= 3 && n < 64 && ids[n] == no_memory);
    assert(remove_template(ids[1]) == 0);
    int32_t replacement = create(http, arena, 2, 1);
    assert(replacement > 0 && replacement != ids[1]);
    assert(create(http, arena, 2, 1) == no_memory);
    int32_t peer = create(other, NULL, 2, 1);
    assert(peer > 0);
    assert(http_term(http) == 0); // Reclaims all templates belonging to http.
    assert(nonblock(real, 1) == invalid && remove_template(replacement) == invalid);
    assert(nonblock(peer, 1) == 0 && remove_template(peer) == 0);
    assert(http_term(other) == 0 && nonblock(peer, 1) == before);
    assert(ssl_term(ssl) == 0 && !hle.web_pool_bytes);
    free(hle.imported_data);
}
