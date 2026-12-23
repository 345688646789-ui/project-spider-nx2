// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"

#include <assert.h>
#include <pthread.h>
#include <stdlib.h>

static BbSwitchHle hle;
static int32_t (*ssl_init)(uint64_t);
static int32_t (*ssl_term)(int32_t);
static int32_t (*http_init)(int32_t, int32_t, uint64_t);
static int32_t (*http_term)(int32_t);
static int32_t pool, ssl;

static void *allocate(size_t bytes, void *opaque)
{
    (void)opaque;
    return calloc(1, bytes);
}

static uint64_t call_guest(uintptr_t fn, int argc, const uint64_t *argv, void *opaque)
{
    (void)fn; (void)argc; (void)argv; (void)opaque;
    abort();
}

static void *create_and_release(void *opaque)
{
    (void)opaque;
    for (int i = 0; i < 300; ++i) {
        int32_t http = http_init(pool, ssl, 4096);
        assert(http > 0 && http_term(http) == 0);
    }
    return NULL;
}

int main(void)
{
    static char arena[1024 * 1024] = "test";
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, NULL, NULL, 1) == 0);
    hle.guest_base = (uintptr_t)arena;
    hle.guest_size = sizeof(arena);
    int32_t (*net_init)(void) = (void *)bb_switch_hle_resolve("Nlev7Lg8k3A#E#F", 0, &hle);
    int32_t (*net_term)(void) = (void *)bb_switch_hle_resolve("cTGkc6-TBlI#E#F", 0, &hle);
    int32_t (*create)(const char *, int32_t, int32_t) =
        (void *)bb_switch_hle_resolve("dgJBaeJnGpo#E#F", 0, &hle);
    int32_t (*destroy)(int32_t) = (void *)bb_switch_hle_resolve("K7RlrTkI-mw#E#F", 0, &hle);
    ssl_init = (void *)bb_switch_hle_resolve("hdpVEUDFW3s#L#M", 0, &hle);
    ssl_term = (void *)bb_switch_hle_resolve("0K1yQ6Lv-Yc#L#M", 0, &hle);
    http_init = (void *)bb_switch_hle_resolve("A9cVMUtEp4Y#K#L", 0, &hle);
    http_term = (void *)bb_switch_hle_resolve("Ik-KpLTlf7Q#K#L", 0, &hle);
    assert(net_init && net_term && create && destroy && ssl_init && ssl_term && http_init && http_term);
    assert(!bb_switch_hle_resolve("hdpVEUDFW3s#L#M", 1, &hle));
    assert(!bb_switch_hle_resolve("A9cVMUtEp4Y#K#L", 1, &hle));

    const int32_t ssl_invalid = (int32_t)0x8095f007, http_invalid = (int32_t)0x80431100;
    assert(ssl_init(0) == ssl_invalid && ssl_term(-1) == ssl_invalid);
    assert(ssl_init(UINT64_MAX) == (int32_t)0x8002000c);
    assert(http_term(-1) == (int32_t)0x80431001);
    assert(http_init(-1, -1, 0) == (int32_t)0x80020016);
    assert(net_init() == 0);
    pool = create(arena, 0x4000, 0);
    ssl = ssl_init(0x4c000);
    assert(pool == 3000 && ssl > 0);
    assert(http_init(-1, ssl, 4096) == http_invalid && http_init(pool, -1, 4096) == http_invalid);
    assert(http_init(pool, ssl, sizeof(arena)) == (int32_t)0x80431022);
    int32_t a = http_init(pool, ssl, 4096), b = http_init(pool, ssl, 8192);
    assert(a > 0 && b > 0 && a != b);
    assert(hle.web_pool_bytes == 0x4c000 + 4096 + 8192);
    assert(http_init(pool, a, 4096) == http_invalid);
    assert(http_term(ssl) == http_invalid && ssl_term(a) == ssl_invalid);
    assert(destroy(pool) == (int32_t)0x80410142 && net_term() == (int32_t)0x80410110);
    assert(ssl_term(ssl) == (int32_t)0x80020010);
    assert(http_term(a) == 0 && http_term(a) == http_invalid);
    assert(ssl_term(ssl) == (int32_t)0x80020010);

    pthread_t workers[4];
    for (size_t i = 0; i < 4; ++i) assert(pthread_create(&workers[i], NULL, create_and_release, NULL) == 0);
    for (size_t i = 0; i < 4; ++i) assert(pthread_join(workers[i], NULL) == 0);
    assert(http_term(b) == 0 && http_term(b) == (int32_t)0x80431001);
    assert(ssl_term(ssl) == 0 && ssl_term(ssl) == ssl_invalid);
    assert(!hle.web_pool_bytes && !hle.web_contexts);
    assert(destroy(pool) == 0 && net_term() == 0);
    int32_t fresh = ssl_init(sizeof(arena));
    assert(fresh > 0 && fresh != ssl && ssl_term(fresh) == 0);
    free(hle.imported_data);
}
