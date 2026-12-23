// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static unsigned writes, logs;
static uint8_t arena[15];
static int32_t button;
static void *allocate(size_t n, void *ctx) { (void)ctx; return calloc(1, n); }
static uint64_t call_guest(uintptr_t fn, int n, const uint64_t *args, void *ctx)
{
    (void)fn; (void)n; (void)args; (void)ctx;
    abort();
}
static void log_message(const char *message, void *ctx)
{
    (void)ctx;
    assert(strstr(message, "dismissed"));
    ++logs;
}
static void written(uintptr_t dest, size_t n, void *ctx)
{
    (void)ctx;
    assert((dest == (uintptr_t)&arena[1] && n == 12) ||
           (dest == (uintptr_t)&button && n == sizeof(button)));
    ++writes;
}
int main(void)
{
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, call_guest, log_message, written, NULL, 0) == 0);
    hle.guest_base = (uintptr_t)arena;
    hle.guest_size = sizeof(arena);
    int32_t (*status)(void *) = (void *)bb_switch_hle_resolve("rPo6tV8D9bM#V#W", 0, &hle);
    int32_t (*receive)(void *) = (void *)bb_switch_hle_resolve("656LMQSrg6U#V#W", 0, &hle);
    int32_t (*hide)(void) = (void *)bb_switch_hle_resolve("Vo5V8KAwCmk#V#W", 0, &hle);
    int32_t (*param)(int32_t, int32_t *) = (void *)bb_switch_hle_resolve("fZo48un7LK4#V#W", 0, &hle);
    assert(status && receive && hide && param);
    memset(arena, 0xa5, sizeof(arena));
    assert(status(NULL) == (int32_t)0x80a10003);
    assert(status(arena + 4) == (int32_t)0x80a10003 && writes == 0);
    assert(status(arena + 1) == 0 && writes == 1);
    assert(!memcmp(arena + 1, (uint8_t[12]){0}, 12) && arena[0] == 0xa5 && arena[13] == 0xa5);
    assert(receive(arena) == (int32_t)0x80a10004 && writes == 1);
    assert(param(1000, &button) == 0 && writes == 2 && button == 1);
    assert(!hle.system_splash_hidden && hide() == 0 && hide() == 0);
    assert(hle.system_splash_hidden && logs == 1);
    free(hle.imported_data);
    return 0;
}
