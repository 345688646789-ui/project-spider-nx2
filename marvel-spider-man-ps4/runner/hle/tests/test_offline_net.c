// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"

#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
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

static int32_t (*create_pool)(const char *, int32_t, int32_t);
static int32_t (*ep_wait)(int32_t, void *, int32_t, int32_t);
static int32_t *(*net_error_slot)(void);
static void *event_buffer;

static void *wait_for_abort(void *unused)
{
    (void)unused;
    assert(ep_wait(1, event_buffer, 1, 2000000) == (int32_t)0x80410104);
    assert(*net_error_slot() == 4);
    free(net_error_slot());
    return NULL;
}

static void *create_one_pool(void *handle)
{
    *(int32_t *)handle = create_pool(NULL, 4096, 0);
    return NULL;
}

int main(void)
{
    char names[32];
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, NULL, NULL, 0) == 0);
    hle.guest_base = (uintptr_t)names;
    hle.guest_size = sizeof(names);
    int32_t (*init)(void) = (void *)bb_switch_hle_resolve("Nlev7Lg8k3A#E#F", 0, &hle);
    int32_t (*term)(void) = (void *)bb_switch_hle_resolve("cTGkc6-TBlI#E#F", 0, &hle);
    int32_t (*create)(const char *, int32_t, int32_t) =
        (void *)bb_switch_hle_resolve("dgJBaeJnGpo#E#F", 0, &hle);
    int32_t (*destroy)(int32_t) = (void *)bb_switch_hle_resolve("K7RlrTkI-mw#E#F", 0, &hle);
    int32_t (*nat)(void *) = (void *)bb_switch_hle_resolve("JO4yuTuMoKI#J#K", 0, &hle);
    int32_t (*ep_create)(const char *, int32_t) = (void *)bb_switch_hle_resolve("SF47kB2MNTo#E#F", 0, &hle);
    int32_t (*ep_destroy)(int32_t) = (void *)bb_switch_hle_resolve("Inp1lfL+Jdw#E#F", 0, &hle);
    int32_t *(*ep_errno)(void) = (void *)bb_switch_hle_resolve("HQOwnfMGipQ#E#F", 0, &hle);
    ep_wait = (void *)bb_switch_hle_resolve("drjIbDbA7UQ#E#F", 0, &hle);
    int32_t (*ep_abort)(int32_t, uint32_t) = (void *)bb_switch_hle_resolve("w21YgGGNtBk#E#F", 0, &hle);
    assert(init && term && create && destroy);
    assert(bb_switch_hle_resolve("dgJBaeJnGpo#E#F", 1, &hle) == 0);
    assert(bb_switch_hle_resolve("dgJBaeJnGpo#F#E", 0, &hle) == 0);

    uint32_t info[] = {16, 9, 9, 9};
    memcpy(names + 1, info, sizeof(info));
    assert(nat && nat(NULL) == (int32_t)0x80412107);
    assert(nat(names + 1) == 0);
    memcpy(info, names + 1, sizeof(info));
    assert(info[0] == 16 && !info[1] && info[2] == 3 && !info[3]);
    memcpy(names + 28, info, 4);
    assert(nat(names + 28) == (int32_t)0x80412107);
    memset(names + 1, 0, 4);
    assert(nat(names + 1) == (int32_t)0x80412111);

    assert(create(NULL, 4096, 0) == (int32_t)0x804101c8);
    assert(init() == 0 && init() == 0 && hle.net_initialized);
    assert(ep_create && ep_destroy && ep_errno && *ep_errno() == 0);
    assert(ep_create(NULL, 4) == (int32_t)0x80410116 && *ep_errno() == 22);
    assert(ep_create((char *)UINTPTR_MAX, 0) == (int32_t)0x8041010e && *ep_errno() == 14);
    assert(ep_create(NULL, 0) == 1 && ep_create(NULL, 0) == 2);
    assert(ep_wait && ep_abort && ep_wait(1, NULL, 1, 0) == (int32_t)0x80410116);
    assert(ep_wait(1, names, 1, 0) == 0 && ep_wait(1, names, 1, 500) == 0);
    assert(ep_abort(1, 2) == (int32_t)0x80410116 && ep_abort(1, 0) == (int32_t)0x8041010f);
    assert(ep_abort(1, 1) == 0 && ep_wait(1, names, 1, -1) == (int32_t)0x80410104);
    assert(ep_wait(1, names, 1, 0) == 0);
    net_error_slot = ep_errno;
    event_buffer = names;
    pthread_t waiter;
    assert(pthread_create(&waiter, NULL, wait_for_abort, NULL) == 0);
    while (ep_abort(1, 0) == (int32_t)0x8041010f) sched_yield();
    assert(pthread_join(waiter, NULL) == 0);
    assert(ep_destroy(1) == 0 && ep_destroy(1) == (int32_t)0x80410109 && *ep_errno() == 9);
    assert(ep_create(NULL, 0) == 1);
    assert(create(NULL, 4095, 0) == (int32_t)0x80410116);
    assert(create(NULL, 4096, 1) == (int32_t)0x80410116);
    memset(names, 'n', sizeof(names));
    assert(create(names, 4096, 0) == (int32_t)0x8041013f);
    assert(create(names + 31, 4096, 0) == (int32_t)0x8041010e);
    assert(create((const char *)UINTPTR_MAX, 4096, 0) == (int32_t)0x8041010e);
    names[31] = '\0';
    assert(create(names + 31, 4096, 0) == 3000);
    for (int i = 1; i < 31; ++i) {
        assert(create(names, 4096 + i, 0) == 3000 + i);
        assert(hle.net_pool_sizes[i] == 4096 + i);
    }
    assert(init() == 0 && create(NULL, 4096, 0) == (int32_t)0x80410117);
    assert(destroy(INT_MIN) == (int32_t)0x80410109);
    assert(destroy(INT_MAX) == (int32_t)0x80410109);
    assert(destroy(3005) == 0 && destroy(3005) == (int32_t)0x80410109);
    assert(create(NULL, 8192, 0) == 3005);
    hle.net_pool_users[5] = 1;
    assert(destroy(3005) == (int32_t)0x80410142);
    assert(term() == (int32_t)0x80410110 && hle.net_initialized);
    assert(hle.net_pool_sizes[5] == 8192);
    hle.net_pool_users[5] = 0;
    assert(term() == 0 && term() == 0 && !hle.net_initialized);
    assert(ep_destroy(2) == (int32_t)0x80410109 && ep_create(NULL, 0) == (int32_t)0x804101c8);
    assert(destroy(3005) == (int32_t)0x804101c8);
    assert(init() == 0 && create(NULL, 8192, 0) == 3000);
    assert(destroy(3000) == 0);
    create_pool = create;
    pthread_t threads[31];
    int32_t handles[31] = {0};
    for (size_t i = 0; i < 31; ++i)
        assert(pthread_create(&threads[i], NULL, create_one_pool, &handles[i]) == 0);
    for (size_t i = 0; i < 31; ++i) assert(pthread_join(threads[i], NULL) == 0);
    for (size_t i = 0; i < 31; ++i) {
        assert(handles[i] >= 3000 && handles[i] < 3031);
        assert(destroy(handles[i]) == 0);
    }
    free(hle.imported_data);
    free(ep_errno());
    return 0;
}
