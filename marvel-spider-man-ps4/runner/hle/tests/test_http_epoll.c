// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"
#include <assert.h>
#include <pthread.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

static void *allocate(size_t bytes, void *unused)
{
    (void)unused;
    return calloc(1, bytes);
}

static uint64_t guest_call(uintptr_t fn, int argc, const uint64_t *args, void *unused)
{
    (void)fn; (void)argc; (void)args; (void)unused;
    abort();
}

static unsigned writes;
static void written(uintptr_t address, size_t bytes, void *slot)
{
    assert(address == (uintptr_t)slot && bytes == 8);
    ++writes;
}

typedef struct {
    uint64_t handle;
    void *events;
    int32_t (*wait)(uintptr_t, void *, int32_t, int32_t);
    int32_t result;
} WaitArgs;

static void *wait_thread(void *arg)
{
    WaitArgs *w = arg;
    w->result = w->wait(w->handle, w->events, 1, -1);
    return NULL;
}

int main(void)
{
    uint64_t arena[1024] = {0};
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, guest_call, NULL, written, arena, 0) == 0);
    hle.guest_base = (uintptr_t)arena;
    hle.guest_size = sizeof(arena);
    #define RESOLVE(nid) (void *)bb_switch_hle_resolve(nid, 0, &hle)
    int32_t (*net_init)(void) = RESOLVE("Nlev7Lg8k3A#E#F");
    int32_t (*pool)(const char *,int32_t,int32_t) = RESOLVE("dgJBaeJnGpo#E#F");
    int32_t (*ssl)(uint64_t) = RESOLVE("hdpVEUDFW3s#L#M");
    int32_t (*http)(int32_t,int32_t,uint64_t) = RESOLVE("A9cVMUtEp4Y#K#L");
    int32_t (*term)(int32_t) = RESOLVE("Ik-KpLTlf7Q#K#L");
    int32_t (*ssl_term)(int32_t) = RESOLVE("0K1yQ6Lv-Yc#L#M");
    int32_t (*create)(int32_t,void *) = RESOLVE("6381dWF+xsQ#K#L");
    int32_t (*destroy)(int32_t,uintptr_t) = RESOLVE("wYhXVfS2Et4#K#L");
    assert(net_init && pool && ssl && http && term && ssl_term && create && destroy);
    assert(create(1, arena) == (int32_t)0x80431001);
    assert(net_init() == 0);
    int32_t p = pool(NULL,4096,0), s = ssl(512);
    int32_t c = http(p,s,2048), other = http(p,s,2048);
    assert(p > 0 && s > 0 && c > 0 && other > 0);
    assert(create(s, arena) == (int32_t)0x80431100);
    assert(create(c, (char *)arena + sizeof(arena) - 7) == (int32_t)0x804311fe);
    assert(create(c, arena) == 0 && arena[0] && writes == 1);
    uint64_t saved = arena[0];
    assert(destroy(other, saved) == (int32_t)0x80431100);
    assert(destroy(c, 0) == (int32_t)0x804311fe);
    assert(destroy(c, saved) == 0 && destroy(c, saved) == (int32_t)0x80431100);
    assert(create(c, arena) == 0 && arena[0] != saved && writes == 2);
    int32_t (*wait)(uintptr_t,void *,int32_t,int32_t) = RESOLVE("qISjDHrxONc#K#L");
    int32_t (*abort_wait)(uintptr_t) = RESOLVE("sWQiqKvYTVA#K#L");
    assert(wait && abort_wait);
    assert(wait(arena[0], arena+1, 128, 0) == 0 && arena[1] == 0);
    assert(wait(arena[0], NULL, 1, 0) == (int32_t)0x804311fe);
    assert(wait(arena[0], arena+1, 0, 0) == (int32_t)0x804311fe);
    assert(wait(arena[0], arena+1022, 1, 0) == (int32_t)0x804311fe);
    assert(wait(arena[0], arena+1, 1, 500) == 0);
    pthread_t worker;
    WaitArgs w = { .handle = arena[0], .events = arena+1, .wait = wait };
    assert(pthread_create(&worker, NULL, wait_thread, &w) == 0);
    assert(abort_wait(w.handle) == 0);
    assert(pthread_join(worker, NULL) == 0 && w.result == (int32_t)0x80431080);
    assert(wait(w.handle, w.events, 1, 0) == (int32_t)0x80431080);

    assert(destroy(c, w.handle) == 0 && create(c, arena) == 0);
    w.handle = arena[0];
    assert(pthread_create(&worker, NULL, wait_thread, &w) == 0);
    assert(destroy(c, w.handle) == 0);
    assert(pthread_join(worker, NULL) == 0);
    assert(w.result == 0 || w.result == (int32_t)0x80431100);
    assert(create(c, arena) == 0);
    w.handle = arena[0];
    assert(pthread_create(&worker, NULL, wait_thread, &w) == 0);
    assert(term(c) == 0 && destroy(c, arena[0]) == (int32_t)0x80431100);
    assert(pthread_join(worker, NULL) == 0);
    assert(w.result == 0 || w.result == (int32_t)0x80431100);

    assert(term(other) == 0 && ssl_term(s) == 0);
    assert(destroy(c, saved) == (int32_t)0x80431001);
    free(hle.imported_data);
}
