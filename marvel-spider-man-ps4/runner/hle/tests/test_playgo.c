// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct {
    struct { uint64_t address; uint32_t size, reserved; } param;
    int32_t handle;
    uint32_t count;
    uint16_t ids[4];
    uint8_t loci[4], work[2 * 1024 * 1024];
} arena;
static void *allocate(size_t bytes, void *ctx) { (void)ctx; return calloc(1, bytes); }
static uint64_t call_guest(uintptr_t f, int n, const uint64_t *a, void *ctx)
{
    (void)f; (void)n; (void)a; (void)ctx; abort();
}

int main(void)
{
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, NULL, NULL, 0) == 0);
    hle.guest_base = (uintptr_t)&arena;
    hle.guest_size = sizeof(arena);
    #define LOOKUP(nid) (void *)bb_switch_hle_resolve(nid, 0, &hle)
    int32_t (*init)(void *) = LOOKUP("ts6GlZOKRrE#n#o");
    int32_t (*open_handle)(int32_t *,const void *) = LOOKUP("M1Gma1ocrGE#n#o");
    int32_t (*ids)(int32_t,uint16_t *,uint32_t,uint32_t *) = LOOKUP("73fF1MFU8hA#n#o");
    int32_t (*locus)(int32_t,const uint16_t *,uint32_t,uint8_t *) = LOOKUP("uWIYLFkkwqk#n#o");
    int32_t (*speed)(int32_t,int32_t) = LOOKUP("4AAcTU9R3XM#n#o");
    assert(init && open_handle && ids && locus && speed);
    assert(init(NULL) == (int32_t)0x80b2000a);
    arena.param.address = (uintptr_t)arena.work;
    assert(init(&arena.param) == (int32_t)0x80b2000b);
    arena.param.size = sizeof(arena.work);
    assert(init(&arena.param) == (int32_t)0x80b2000e);
    assert(open_handle(&arena.handle,NULL) == (int32_t)0x80b20005);
    char path[] = "/tmp/bb-playgo-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    hle.playgo_path = path;
    unsigned char header[20] = {'p','l','g','o',0,0,0,0,1,0,3,0,2,0,1,0,20,0,0,0};
    assert(write(fd, header, 12) == 12);
    assert(init(&arena.param) == (int32_t)0x80b2000e);
    assert(write(fd, header + 12, 8) == 8 && close(fd) == 0);
    assert(init(&arena.param) == 0 && unlink(path) == 0);
    assert(init(&arena.param) == (int32_t)0x80b20006);
    assert(open_handle(&arena.handle, NULL) == 0 && arena.handle == 1);
    assert(ids(1, NULL, 0, &arena.count) == 0 && arena.count == 3);
    assert(ids(1, arena.ids, 2, &arena.count) == 0 && arena.count == 2);
    assert(ids(1, arena.ids, 4, &arena.count) == 0 && arena.count == 3);
    assert(arena.ids[0] == 0 && arena.ids[1] == 1 && arena.ids[2] == 2);
    arena.ids[2] = 3;
    assert(locus(1, arena.ids, 3, arena.loci) == (int32_t)0x80b2000c && !arena.loci[0]);
    arena.ids[2] = 2;
    assert(locus(1, arena.ids, 3, arena.loci) == 0 && !memcmp(arena.loci, "\3\3\3", 3));
    assert(speed(0, 2) == (int32_t)0x80b20009 && speed(1, 3) == (int32_t)0x80b20004);
    assert(speed(1, 1) == 0 && hle.playgo_speed == 1);
    free(hle.imported_data);
}
