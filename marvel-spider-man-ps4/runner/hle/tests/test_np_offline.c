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

static unsigned notifications;
static uintptr_t expected_callback;
static int32_t (*poll_np)(void);

static uint64_t call_guest(uintptr_t addr, int argc, const uint64_t *args, void *opaque)
{
    (void)opaque;
    assert(addr == expected_callback && argc == 4);
    assert(args[0] == 1 && args[1] == 1 && args[2] == 0 && args[3] == 86);
    assert(++notifications == 1 && poll_np() == 0); // Reentrant polling must not redeliver.
    return 0;
}

int main(void)
{
    static unsigned char arena[256];
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, NULL, NULL, 1) == 0);
    hle.guest_base = (uintptr_t)arena;
    hle.guest_size = sizeof(arena);
#define IMPORT(nid) ((void *)bb_switch_hle_resolve(nid, 0, &hle))
    int32_t (*set_title)(const void *, const void *) = IMPORT("Ec63y59l9tw#R#S");
    const int32_t invalid = (int32_t)0x80550003;
    assert(set_title && !hle.np_title_id_set);
    memcpy(arena, "TEST-TITLE-ID", 13);
    assert(set_title(arena, NULL) == invalid && set_title(NULL, arena) == invalid);
    assert(set_title(arena + 241, arena) == invalid && set_title(arena, arena + 129) == invalid);
    assert(set_title(arena, arena + 128) == 0 && hle.np_title_id_set);
    memset(arena, 0xab, 128);
    assert(memcmp(hle.np_title_id, "TEST-TITLE-ID", 13) == 0);
    assert(set_title((void *)UINTPTR_MAX, arena) == invalid);
    assert(memcmp(hle.np_title_id, "TEST-TITLE-ID", 13) == 0);
    assert(set_title(arena + 240, arena) == 0);
    assert(memcmp(hle.np_title_id, arena + 240, 13) == 0);

    int32_t (*init)(const void *) = IMPORT("10t3e5+JPnU#P#Q");
    int32_t (*term)(void) = IMPORT("Mqp3lJ+sjy4#P#Q");
    assert(init && term && term() == (int32_t)0x80550c03);
    uint64_t parameters[] = {65536, 0, 10, 4096, 40, 1024};
    assert(init(NULL) == (int32_t)0x80550c0a);
    memcpy(arena + 216, parameters, 40);
    assert(init(arena + 216) == 0 && hle.np_matching.initialized);
    assert(hle.np_matching.pool_size == 65536 && hle.np_matching.stack_size == 4096);
    assert(hle.np_matching.priority == 10 && !hle.np_matching.ssl_pool_size);
    assert(init(NULL) == (int32_t)0x80550c02 && term() == 0);
    parameters[4] = 48;
    memcpy(arena + 216, parameters, 40);
    assert(init(arena + 216) == (int32_t)0x80550c0a);
    memcpy(arena + 208, parameters, 48);
    assert(init(arena + 208) == 0 && hle.np_matching.ssl_pool_size == 1024);
    assert(term() == 0 && !hle.np_matching.initialized && !hle.np_matching.pool_size);

    int32_t (*net_register)(uintptr_t, uintptr_t, void *) = IMPORT("UJ+Z7Q+4ck0#J#K");
    int32_t (*net_unregister)(int32_t) = IMPORT("Rqm2OnZMCz0#J#K");
    int32_t (*net_state)(void *) = IMPORT("uBPlr0lbuiI#J#K");
    int32_t (*np_register)(uintptr_t, uintptr_t) = IMPORT("VfRSmPmj8Q8#R#S");
    int32_t (*np_unregister)(void) = IMPORT("mjjTXh+NHWY#R#S");
    void (*presence)(uintptr_t, uintptr_t) = IMPORT("uFJpaKNBAj4#R#S");
    int32_t (*np_state)(int32_t, void *) = IMPORT("eQH7nWPcAgc#R#S");
    uintptr_t callback = (uintptr_t)arena;
    int32_t id;
    assert(net_register && net_unregister && net_state && np_register && np_unregister && presence && np_state);
    assert(net_register(0, 0, arena) == (int32_t)0x80412107);
    for (int i = 0; i < 8; ++i) {
        assert(net_register(callback, (uintptr_t)i, arena + 252) == 0);
        memcpy(&id, arena + 252, 4);
        assert(id == i && hle.netctl_callbacks[i].function == callback);
    }
    assert(net_register(callback, 0, arena) == (int32_t)0x80412103);
    assert(net_unregister(8) == (int32_t)0x80412105 && net_unregister(4) == 0);
    assert(net_unregister(4) == (int32_t)0x80412104 && net_register(callback, 0, arena) == 0);
    memcpy(&id, arena, 4);
    assert(id == 4);
    assert(np_register(0, 0) == invalid && np_unregister() == (int32_t)0x80550009);
    assert(np_register(callback, 42) == 0 && np_register(callback, 0) == (int32_t)0x80550008);
    assert(hle.np_state_callback.userdata == 42 && np_unregister() == 0);
    presence(callback, 7);
    assert(hle.np_presence_callback.function == callback && hle.np_presence_callback.userdata == 7);
    presence(0, 0);
    assert(!hle.np_presence_callback.function);
    assert(net_state(NULL) == (int32_t)0x80412107 && np_state(-1, arena) == invalid);
    assert(net_state(arena + 1) == 0);
    memcpy(&id, arena + 1, 4);
    assert(id == 0 && np_state(1, arena + 1) == 0);
    memcpy(&id, arena + 1, 4);
    assert(id == 1);
    poll_np = IMPORT("3Zl8BePTh9Y#R#S");
    int32_t (*poll_net)(void) = IMPORT("iQw3iQPhvUQ#J#K");
    int32_t (*user_event)(int32_t *) = IMPORT("yH17Q6NWtVg#D#E");
    expected_callback = callback;
    assert(poll_np && poll_net && user_event && np_register(callback, 86) == 0);
    assert(poll_np() == 0 && poll_net() == 0 && !notifications);
    int32_t event[2] = {-1, -1};
    assert(user_event(event) == 0 && event[0] == 0 && event[1] == 1);
    assert(poll_np() == 0 && notifications == 1 && poll_net() == 0);
    assert(poll_np() == 0 && notifications == 1);
    free(hle.imported_data);
}
