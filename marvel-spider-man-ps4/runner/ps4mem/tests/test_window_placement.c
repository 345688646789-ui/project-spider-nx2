// SPDX-License-Identifier: GPL-2.0-or-later
// r33: direct-memory allocations that fit in a 2 GiB GPU import window are not placed across a
// window boundary; one that only fits across a boundary is still placed (second pass).
// Allocation only records blocks, so the arena need not be backed.
// Build: cc -O1 -pthread -I. -I.. tests/test_window_placement.c bb_switch_ps4mem.c
#include "bb_switch_ps4mem.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define MiB (UINT64_C(1) << 20)

int main(void)
{
    const uint64_t low = 512 * MiB, direct = 4736 * MiB, flex = 384 * MiB;
    BbSwitchPs4Mem *m = bb_switch_ps4mem_create_layout((uintptr_t)(UINT64_C(1) << 36),
                                                       low + direct + flex + 192 * MiB, low, direct,
                                                       flex, NULL, NULL);
    assert(m);
    int32_t (*alloc)(int64_t, int64_t, uint64_t, uint64_t, int, int64_t *) =
        (void *)bb_switch_ps4mem_resolve("rTXw65xmLIA#p#J", 0, m);
    assert(alloc);
    const int64_t end = (int64_t)direct;
    int64_t a = -1, b = -1, c = -1, d = -1;
    // 1500 MiB at 0; 1000 MiB would cross 2048 MiB at 1500: it goes to 2048 instead.
    assert(alloc(0, end, 1500 * MiB, 64 * 1024, 0, &a) == 0 && a == 0);
    assert(alloc(0, end, 1000 * MiB, 64 * 1024, 0, &b) == 0);
    assert((uint64_t)b == 2048 * MiB);
    // The gap below 2048 MiB still takes what fits in it.
    assert(alloc(0, end, 500 * MiB, 64 * 1024, 0, &c) == 0 && (uint64_t)c == 1500 * MiB);
    // 3048..4736 MiB is free (1688 MiB); 1600 MiB would cross 4096 MiB: no room inside one
    // window, so the second pass places it across.
    assert(alloc(0, end, 1600 * MiB, 64 * 1024, 0, &d) == 0 && (uint64_t)d == 3048 * MiB);
    printf("PASS window placement: %lld, %lld, %lld MiB inside windows; the last at %lld MiB across\n",
           (long long)(a / (int64_t)MiB), (long long)(b / (int64_t)MiB), (long long)(c / (int64_t)MiB),
           (long long)(d / (int64_t)MiB));
    bb_switch_ps4mem_destroy(m);
    // r34: Bloodborne's layout: small heaps, then 2287 MiB (more than a window) starts on the
    // 2048 MiB boundary, and the 886 MiB heap after it fits below that boundary.
    BbSwitchPs4Mem *g = bb_switch_ps4mem_create_layout((uintptr_t)(UINT64_C(1) << 37),
                                                       low + direct + flex + 192 * MiB, low, direct,
                                                       flex, NULL, NULL);
    int32_t (*galloc)(int64_t, int64_t, uint64_t, uint64_t, int, int64_t *) =
        (void *)bb_switch_ps4mem_resolve("rTXw65xmLIA#p#J", 0, g);
    const uint64_t sizes[] = {116, 524, 276, 152, 2287, 886, 10, 6, 14, 5, 8, 9, 296};
    int64_t at[13];
    for (int i = 0; i < 13; ++i) assert(galloc(0, end, sizes[i] * MiB, 64 * 1024, 0, &at[i]) == 0);
    assert((uint64_t)at[4] == 2048 * MiB);                                   // big heap on the boundary
    assert((uint64_t)at[5] + 886 * MiB <= 2048 * MiB);                       // 886 MiB below it
    for (int i = 0; i < 13; ++i)
        if (i != 4) assert((uint64_t)at[i] / (2048 * MiB) == ((uint64_t)at[i] + sizes[i] * MiB - 1) / (2048 * MiB));
    bb_switch_ps4mem_destroy(g);
    printf("PASS game layout: 2287 MiB at %lld MiB, 886 MiB at %lld MiB, nothing else crosses\n",
           (long long)(at[4] / (int64_t)MiB), (long long)(at[5] / (int64_t)MiB));
    return 0;
}
