// SPDX-License-Identifier: GPL-2.0-or-later
// bbgpu bridge: mapping callbacks for every direct/flexible range, replay, and region queries.
#include "../bb_switch_ps4mem.h"
#include <assert.h>
#include <stdalign.h>
#include <stdio.h>
#include <string.h>

enum { PAGE = 16384 };
static alignas(PAGE) unsigned char arena[16 * PAGE];
static struct { uintptr_t at; uint64_t bytes; } maps[8], unmaps[8];
static int map_count, unmap_count;
static void on_map(uintptr_t at, uint64_t bytes) { maps[map_count].at = at; maps[map_count++].bytes = bytes; }
static void on_unmap(uintptr_t at, uint64_t bytes) { unmaps[unmap_count].at = at; unmaps[unmap_count++].bytes = bytes; }

int main(void)
{
    BbSwitchPs4Mem *m = bb_switch_ps4mem_create_layout((uintptr_t)arena, sizeof(arena),
                                                       PAGE, 4 * PAGE, 8 * PAGE, NULL, NULL);
    assert(m);
    int32_t (*map_flex)(void **, uint64_t, int, int) = (void *)bb_switch_ps4mem_resolve("IWIBBdTHit4#p#J", 0, m);
    int32_t (*unmap)(void *, uint64_t) = (void *)bb_switch_ps4mem_resolve("cQke9UuBQOk#p#J", 0, m);
    int32_t (*alloc)(int64_t, int64_t, uint64_t, uint64_t, int, int64_t *) = (void *)bb_switch_ps4mem_resolve("rTXw65xmLIA#p#J", 0, m);
    int32_t (*map_direct)(void **, uint64_t, int, int, int64_t, uint64_t) = (void *)bb_switch_ps4mem_resolve("L-Q3LEjIbgA#p#J", 0, m);
    int32_t (*release)(uint64_t, uint64_t) = (void *)bb_switch_ps4mem_resolve("MBuItvba6z8#p#J", 0, m);
    assert(map_flex && unmap && alloc && map_direct && release);

    // Mapped before registration: one GPU-visible (CPU RW + GPU RW), one CPU-only.
    void *early_gpu = NULL, *early_cpu = NULL;
    assert(map_flex(&early_gpu, PAGE, 0x33, 0) == 0);
    assert(map_flex(&early_cpu, PAGE, 0x03, 0) == 0);
    bb_switch_ps4mem_set_gpu_hooks(m, on_map, on_unmap);
    assert(map_count == 2);
    assert((maps[0].at == (uintptr_t)early_gpu && maps[1].at == (uintptr_t)early_cpu) ||
           (maps[1].at == (uintptr_t)early_gpu && maps[0].at == (uintptr_t)early_cpu));

    // Direct memory: identity view at direct_base + physical.
    int64_t phys = -1;
    assert(alloc(0, 4 * PAGE, 2 * PAGE, PAGE, 0, &phys) == 0);
    void *direct = NULL;
    assert(map_direct(&direct, 2 * PAGE, 0x13, 0, phys, PAGE) == 0);
    assert((uintptr_t)direct == bb_switch_ps4mem_direct_base(m) + (uint64_t)phys);
    assert(map_count == 3 && maps[2].at == (uintptr_t)direct && maps[2].bytes == 2 * PAGE);

    BbSwitchPs4VirtualQuery q;
    assert(bb_switch_ps4mem_query(m, (uintptr_t)direct + PAGE + 5, &q) == 0);
    assert(q.start == (uintptr_t)direct && q.end == (uintptr_t)direct + 2 * PAGE &&
           q.offset == (uint64_t)phys && q.protection == 0x13 && (q.flags & 2));
    assert(bb_switch_ps4mem_query(m, (uintptr_t)early_cpu, &q) == 0 && q.protection == 0x03 && (q.flags & 1));
    assert(bb_switch_ps4mem_query(m, (uintptr_t)arena + sizeof(arena) - 1, &q) != 0);

    // Every unmap and a direct release of a mapped block notify.
    assert(unmap(early_cpu, PAGE) == 0 && unmap_count == 1 && unmaps[0].at == (uintptr_t)early_cpu);
    assert(unmap(early_gpu, PAGE) == 0 && unmap_count == 2 && unmaps[1].at == (uintptr_t)early_gpu);
    assert(release((uint64_t)phys, 2 * PAGE) == 0);
    assert(unmap_count == 3 && unmaps[2].at == (uintptr_t)direct && unmaps[2].bytes == 2 * PAGE);
    // Answers the query kept (r139) end with their regions.
    assert(bb_switch_ps4mem_query(m, (uintptr_t)early_cpu, &q) != 0);
    assert(bb_switch_ps4mem_query(m, (uintptr_t)direct + PAGE + 5, &q) != 0);
    // The importable pool spans direct then flexible memory; mappings sit at address - base.
    uintptr_t pool = 0; uint64_t pool_bytes = 0;
    assert(bb_switch_ps4mem_pool(m, &pool, &pool_bytes) == 0);
    assert(pool == bb_switch_ps4mem_direct_base(m) && pool_bytes == 12 * PAGE);
    void *flex = NULL;
    assert(map_flex(&flex, PAGE, 0x33, 0) == 0);
    assert((uintptr_t)flex >= pool + 4 * PAGE && (uintptr_t)flex + PAGE <= pool + pool_bytes);
    bb_switch_ps4mem_destroy(m);
    puts("PASS mapping hooks: replay, map/unmap/release notifications, direct identity, query");
}
