// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"

#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t size;
    int8_t age;
    uint8_t reserved[3];
    int32_t count;
    uint64_t table;
} GuestArgs;

static struct {
    GuestArgs args[2];
    BbSwitchNpAgeRestriction entries[256];
} arena;
static BbSwitchHle hle;
static int32_t (*set)(const void *);

static void *allocate(size_t size, void *opaque)
{
    (void)opaque;
    return calloc(1, size);
}

static uint64_t call_guest(uintptr_t function, int argc, const uint64_t *args, void *opaque)
{
    (void)function; (void)argc; (void)args; (void)opaque;
    abort();
}

static BbSwitchNpContentPolicy snapshot(void)
{
    BbSwitchNpContentPolicy policy;
    assert(bb_switch_hle_get_np_content_policy(&hle, &policy));
    return policy;
}

static void check_retail_policy(void)
{
    BbSwitchNpContentPolicy policy = snapshot();
    assert(policy.default_age == 17 && policy.region_count == 1);
    assert(memcmp(policy.regions[0].country, "br", 2) == 0 && policy.regions[0].age == 16);
}

static void test_registration(void)
{
    const int32_t invalid = (int32_t)0x80550003, invalid_size = (int32_t)0x80550011;
    uintptr_t end = (uintptr_t)&arena + sizeof(arena);
    GuestArgs *arg = &arena.args[0];
    BbSwitchNpAgeRestriction *last = &arena.entries[255];
    BbSwitchNpContentPolicy policy;
    assert(!bb_switch_hle_get_np_content_policy(&hle, &policy));
    *last = (BbSwitchNpAgeRestriction){ .country = {'b', 'r'}, .age = 16 };
    *arg = (GuestArgs){ .size = 24, .age = 17, .count = 1, .table = (uintptr_t)last };
    assert(set(arg) == 0); // Bloodborne 1.09, table at the last readable address.
    *last = (BbSwitchNpAgeRestriction){0};
    *arg = (GuestArgs){0};
    check_retail_policy(); // Both guest buffers have been overwritten.

    assert(set(NULL) == invalid && set((void *)(end - 7)) == invalid);
    assert(set((void *)UINTPTR_MAX) == invalid);
    assert(set(arg) == invalid_size);
    uint64_t size = 24;
    memcpy(last, &size, sizeof(size));
    assert(set(last) == invalid); // Header starts in range, ends outside it.
    *arg = (GuestArgs){ .size = 24, .age = -1 };
    assert(set(arg) == invalid);
    arg->age = 10;
    arg->count = -1;
    assert(set(arg) == invalid);
    arg->count = 257;
    arg->table = (uintptr_t)arena.entries;
    assert(set(arg) == invalid);
    arg->count = 1;
    arg->table = 0;
    assert(set(arg) == invalid);
    arg->table = end - 7;
    assert(set(arg) == invalid);
    arg->table = UINTPTR_MAX;
    assert(set(arg) == invalid);
    check_retail_policy();

    for (unsigned i = 0; i < 256; ++i)
        arena.entries[i] = (BbSwitchNpAgeRestriction){ .age = (int8_t)(i % 100) };
    *arg = (GuestArgs){ .size = 24, .age = 50, .count = 256, .table = (uintptr_t)arena.entries };
    assert(set(arg) == 0);
    policy = snapshot();
    assert(policy.default_age == 50 && policy.region_count == 256);
    assert(memcmp(policy.regions, arena.entries, sizeof(arena.entries)) == 0);
    *arg = (GuestArgs){ .size = 24, .age = 12, .table = UINTPTR_MAX };
    assert(set(arg) == 0); // The zero-count table is unused.
    policy = snapshot();
    assert(policy.default_age == 12 && policy.region_count == 0 && policy.regions[255].age == 0);
    arg->table = 0;
    assert(set(arg) == 0);
}

static void *update(void *arg)
{
    for (unsigned i = 0; i < 2000; ++i) assert(set(arg) == 0);
    return NULL;
}

static void test_concurrent_replacement(void)
{
    arena.args[0] = (GuestArgs){ .size = 24, .age = 17, .count = 1, .table = (uintptr_t)arena.entries };
    arena.args[1] = (GuestArgs){ .size = 24, .age = 10, .count = 255, .table = (uintptr_t)&arena.entries[1] };
    assert(set(&arena.args[0]) == 0);
    pthread_t writers[2];
    for (unsigned i = 0; i < 2; ++i)
        assert(pthread_create(&writers[i], NULL, update, &arena.args[i]) == 0);
    for (unsigned i = 0; i < 4000; ++i) {
        BbSwitchNpContentPolicy policy = snapshot();
        if (policy.default_age == 17) {
            assert(policy.region_count == 1 && policy.regions[0].age == 0);
        } else {
            assert(policy.default_age == 10 && policy.region_count == 255);
            assert(memcmp(policy.regions, &arena.entries[1], 255 * sizeof(arena.entries[0])) == 0);
        }
    }
    for (unsigned i = 0; i < 2; ++i) assert(pthread_join(writers[i], NULL) == 0);
}

int main(void)
{
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, NULL, NULL, 1) == 0);
    hle.guest_base = (uintptr_t)&arena;
    hle.guest_size = sizeof(arena);
    set = (void *)bb_switch_hle_resolve("A2CQ3kgSopQ#R#S", 0, &hle);
    assert(set && !bb_switch_hle_resolve("A2CQ3kgSopQ#R#S", 1, &hle));
    test_registration();
    test_concurrent_replacement();
    free(hle.imported_data);
}
