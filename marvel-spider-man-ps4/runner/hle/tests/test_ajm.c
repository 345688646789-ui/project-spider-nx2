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
    unsigned char buffer[5] = {0}; // The last four bytes may be unaligned.
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, NULL, NULL, 1) == 0);
    hle.guest_base = (uintptr_t)buffer;
    hle.guest_size = sizeof(buffer);
#define IMPORT(nid) ((void *)bb_switch_hle_resolve(nid, 0, &hle))
    int32_t (*init)(int64_t, void *) = IMPORT("dl+4eHSzUu4#N#O");
    int32_t (*fini)(uint32_t) = IMPORT("MHur6qCsUus#N#O");
    int32_t (*reg)(uint32_t, uint32_t, int64_t) = IMPORT("Q3dyFuwGn64#N#O");
    int32_t (*unreg)(uint32_t, uint32_t) = IMPORT("Wi7DtlLV+KI#N#O");
    int32_t (*create)(uint32_t, uint32_t, uint64_t, void *) = IMPORT("AxoDrINp4J8#N#O");
    int32_t (*destroy)(uint32_t, uint32_t) = IMPORT("RbLbuKv8zho#N#O");
#define AJM(n) ((int32_t)(UINT32_C(0x80930000) + (n)))
    assert(init && fini && reg && unreg && create && destroy);
    assert(!bb_switch_hle_resolve("dl+4eHSzUu4#N#O", 1, &hle));
    assert(init(1, buffer) == AJM(5) && init(0, NULL) == AJM(5));
    assert(init(0, buffer + 2) == AJM(5) && init(0, (void *)UINTPTR_MAX) == AJM(5));
    assert(fini(0) == AJM(2) && reg(9, 1, 0) == AJM(2));
    uint32_t id = 0;
    for (uint32_t i = 1; i <= 8; ++i) {
        assert(init(0, buffer + 1) == 0);
        memcpy(&id, buffer + 1, sizeof(id));
        assert(id == i);
    }
    assert(init(0, buffer + 1) == AJM(7));
    for (uint32_t codec = 0; codec < 24; ++codec) {
        assert(reg(1, codec, 0) == 0 && reg(1, codec, 0) == AJM(9));
        assert(unreg(2, codec) == AJM(10));
    }
    assert(reg(1, 24, 0) == AJM(5) && reg(1, 0, -1) == AJM(5));
    assert(unreg(1, 24) == AJM(5) && unreg(42, 1) == AJM(2));
    assert(create(0, 1, 1, buffer) == AJM(2) && destroy(9, 0x4001) == AJM(2));
    assert(create(1, 24, 1, buffer) == AJM(5) && create(1, 1, 1, buffer + 2) == AJM(5));
    assert(create(1, 1, 0x400, buffer) == AJM(11));
    assert(create(2, 1, 1, buffer) == AJM(10) && create(1, 1, (3u << 7) | 1, buffer) == AJM(5));
    for (uint32_t slot = 1; slot <= 0x3fff; ++slot) {
        assert(create(1, 1, UINT64_C(0x133700000511), buffer + 1) == 0);
        memcpy(&id, buffer + 1, sizeof(id));
        assert(id == (0x4000u | slot));
    }
    assert(create(1, 1, 1, buffer) == AJM(7));
    assert(destroy(1, 0) == AJM(3) && destroy(1, 0x8001) == AJM(3));
    assert(destroy(2, 0x4001) == AJM(3) && destroy(1, 0x4020) == 0);
    assert(destroy(1, 0x4020) == AJM(3) && create(1, 1, 1, buffer) == 0);
    memcpy(&id, buffer, sizeof(id)); assert(id == 0x4020);
    assert(unreg(1, 1) == 0 && unreg(1, 1) == AJM(10));
    assert(fini(1) == 0 && fini(1) == AJM(2));
    assert(init(0, buffer) == 0 && reg(1, 0, 0) == 0); // Slot recycled with modules reset.
    assert(reg(1, 1, 0) == 0 && create(1, 1, 1, buffer) == 0);
    memcpy(&id, buffer, sizeof(id)); assert(id == 0x4001 && destroy(1, id) == 0);
    for (uint32_t i = 1; i <= 8; ++i) assert(fini(i) == 0);
    free(hle.imported_data);
}
