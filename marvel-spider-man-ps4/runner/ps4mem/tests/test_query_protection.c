// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_ps4mem.h"
#include <assert.h>
#include <stdalign.h>
#include <string.h>

enum { PAGE = 16384 };
static alignas(PAGE) unsigned char arena[8 * PAGE];

int main(void)
{
    BbSwitchPs4Mem *m = bb_switch_ps4mem_create_layout((uintptr_t)arena, sizeof(arena),
                                                       PAGE, PAGE, 6 * PAGE, NULL, NULL);
    assert(m);
    int32_t (*map)(void **, uint64_t, int, int) =
        (void *)bb_switch_ps4mem_resolve("IWIBBdTHit4#p#J", 0, m);
    int32_t (*unmap)(void *, uint64_t) =
        (void *)bb_switch_ps4mem_resolve("cQke9UuBQOk#p#J", 0, m);
    int32_t (*query)(void *, void **, void **, uint32_t *) =
        (void *)bb_switch_ps4mem_resolve("WFcfL2lzido#p#J", 0, m);
    assert(map && unmap && query && !bb_switch_ps4mem_resolve("WFcfL2lzido#p#J", 1, m));
    unsigned char *base = arena + 2 * PAGE;
    struct Result { void *start, *end; uint32_t prot; } *out = (void *)arena;
    int sequence[] = {2, 0, 1, 3};
    for (size_t i = 0; i < 4; ++i) {
        void *where = base + sequence[i] * PAGE;
        assert(map(&where, PAGE, sequence[i] == 3 ? 1 : 3, 0x10) == 0);
    }
    assert(query(base + PAGE, &out->start, &out->end, &out->prot) == 0);
    assert(out->start == base && out->end == base + 3 * PAGE && out->prot == 3);
    assert(query(base + 3 * PAGE, NULL, NULL, &out->prot) == 0 && out->prot == 1);
    assert(unmap(base + PAGE, PAGE) == 0);
    assert(query(base + PAGE, NULL, NULL, NULL) == (int32_t)0x8002000d);
    assert(query(base, &out->start, &out->end, NULL) == 0);
    assert(out->start == base && out->end == base + PAGE);
    assert(query(base, NULL, NULL, (uint32_t *)(arena + sizeof(arena) - 1)) == (int32_t)0x8002000e);
    bb_switch_ps4mem_destroy(m);
}
