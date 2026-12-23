// SPDX-License-Identifier: GPL-2.0-or-later
#include "../bb_switch_hle.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

static size_t writes;
static size_t allocation_size;
static unsigned calls;
static uintptr_t called[2];

static void *allocate(size_t n, void *opaque)
{
    (void)opaque;
    allocation_size = n;
    return calloc(1, n);
}

static uint64_t call_guest(uintptr_t function, int argc,
                           const uint64_t *args, void *opaque)
{
    (void)opaque;
    assert(calls < 2);
    called[calls++] = function;
    if (argc) assert(args && args[0] == 0x1234);
    return 0;
}

static void written(uintptr_t address, size_t bytes, void *opaque)
{
    (void)address;
    (void)opaque;
    writes += bytes;
}

static void test_user_service(BbSwitchHle *hle)
{
    int32_t (*initialize)(const void *) =
        (void *)bb_switch_hle_resolve("j3YMu1MVNNo#D#E", 0, hle);
    int32_t (*terminate)(void) =
        (void *)bb_switch_hle_resolve("bwFjS+bX9mA#D#E", 0, hle);
    int32_t (*initial)(int32_t *) =
        (void *)bb_switch_hle_resolve("CdWp0oHWGr0#D#E", 0, hle);
    int32_t (*list)(int32_t *) =
        (void *)bb_switch_hle_resolve("fPhymKNvK-A#D#E", 0, hle);
    int32_t (*name)(int32_t, char *, uint64_t) =
        (void *)bb_switch_hle_resolve("1xxcMiGu2fo#D#E", 0, hle);
    int32_t (*event)(int32_t *) =
        (void *)bb_switch_hle_resolve("yH17Q6NWtVg#D#E", 0, hle);
    assert(initialize && terminate && initial && list && name && event);
    assert(!bb_switch_hle_resolve("j3YMu1MVNNo#D#E", 1, hle));
    assert(initialize(NULL) == 0);
    const int32_t invalid = (int32_t)0x80960005;
    assert(initial(NULL) == invalid && list(NULL) == invalid && event(NULL) == invalid);

    int32_t id = 0, users[5] = {0, 0, 0, 0, 77};
    size_t before = writes;
    assert(initial(&id) == 0 && id == 1);
    assert(list(users) == 0);
    const int32_t expected[] = {1, -1, -1, -1, 77};
    assert(!memcmp(users, expected, sizeof(expected)));
    assert(writes - before == sizeof(id) + 4 * sizeof(*users));

    char buffer[] = "12345678";
    assert(unsetenv("BB_USER_NAME") == 0);
    assert(name(2, buffer, sizeof(buffer)) == invalid && name(1, NULL, 0) == invalid);
    assert(name(1, buffer, 6) == (int32_t)0x8096000a && !strcmp(buffer, "12345678"));
    assert(name(1, buffer, 7) == 0 && !strcmp(buffer, "Hunter") && buffer[7] == '8');
    assert(setenv("BB_USER_NAME", "Test", 1) == 0);
    assert(name(1, buffer, 5) == 0 && !strcmp(buffer, "Test"));
    assert(unsetenv("BB_USER_NAME") == 0);

    int32_t notification[3] = {-1, -1, 77};
    assert(event(notification) == 0);
    assert(notification[0] == 0 && notification[1] == 1 && notification[2] == 77);
    assert(terminate() == 0 && initialize(NULL) == 0);
    notification[0] = 33;
    assert(event(notification) == (int32_t)0x80960007 && notification[0] == 33);
}

static int32_t guest_errno = 99;
static int32_t *errno_slot(void)
{
    return &guest_errno;
}

int main(void)
{
    BbSwitchHle hle;
    assert(bb_switch_hle_init(&hle, allocate, call_guest, NULL, written,
                              NULL, 1) == 0);
    uint64_t *canary = (uint64_t *)bb_switch_hle_resolve(
        "f7uOxY9mM1U#p#J", 1, &hle);
    assert(canary && (*canary & 255) == 0);
    assert(*(int32_t *)bb_switch_hle_resolve(
        "ZT4ODD2Ts9o#libSceLibcInternal", 1, &hle) == 1);
    char **progname = (char **)bb_switch_hle_resolve("djxxOmW6-aw#p#J", 1, &hle);
    const uintptr_t begin = (uintptr_t)hle.imported_data, end = begin + allocation_size;
    assert((uintptr_t)progname >= begin && (uintptr_t)progname <= end - sizeof(*progname));
    assert((uintptr_t)*progname >= begin && (uintptr_t)*progname <= end - sizeof("eboot.bin"));
    assert(!strcmp(*progname, "eboot.bin"));
    assert(!bb_switch_hle_resolve("djxxOmW6-aw#p#J", 0, &hle));
    assert(bb_switch_hle_resolve("bzQExy189ZI#q#q", 0, &hle));
    assert(!bb_switch_hle_resolve("unknown#q#q", 0, &hle));
    assert(!bb_switch_hle_resolve("Q3VBxCXhUHs#q#q", 1, &hle));
    const uint8_t ctype_export[] = {
        0x48, 0x8d, 0x05, 1, 0, 0, 0, 0xc3, 0x27, 0x42};
    const void *(*getpctype)(void) = (void *)bb_switch_hle_resolve_native(
        "sUP1hBaouOw#q#q", 0, (uintptr_t)ctype_export, &hle);
    assert(getpctype && getpctype() == ctype_export + 8);

    void *(*copy)(void *, const void *, size_t) = (void *)
        bb_switch_hle_resolve("Q3VBxCXhUHs#q#q", 0, &hle);
    char text[8] = {0};
    assert(copy(text, "abc", 4) == text);
    assert(!strcmp(text, "abc") && writes == 4);
    size_t (*wcslen16)(const uint16_t *) = (void *)
        bb_switch_hle_resolve("WkkeywLJcgU#q#q", 0, &hle);
    const uint16_t wide[] = {'A', 'B', 0};
    assert(wcslen16(wide) == 2);

    int (*acquire)(uint64_t *) = (void *)
        bb_switch_hle_resolve("3GPpjQdAMTw#q#q", 0, &hle);
    void (*release)(uint64_t *) = (void *)
        bb_switch_hle_resolve("9rAeANT2tyE#q#q", 0, &hle);
    uint64_t guard = 0;
    assert(acquire(&guard) == 1);
    release(&guard);
    assert(acquire(&guard) == 0);

    const uint8_t template[] = {0x51, 0x73};
    assert(bb_switch_hle_set_module_tls(&hle, 2, template, 2, 4) == 0);
    void *(*tls_get)(const uint64_t *) = (void *)
        bb_switch_hle_resolve("vNe1w4diLCs#p#J", 0, &hle);
    const uint64_t index[] = {2, 1};
    uint8_t *byte = tls_get(index);
    assert(*byte == 0x73 && byte[1] == 0 && tls_get(index) == byte);

    int (*atexit_guest)(uintptr_t) = (void *)
        bb_switch_hle_resolve("8G2LB+A3rzg#q#q", 0, &hle);
    int (*cxa_guest)(uintptr_t, void *, void *) = (void *)
        bb_switch_hle_resolve("tsvEmnenz48#q#q", 0, &hle);
    assert(atexit_guest(0x1111) == 0);
    assert(cxa_guest(0x2222, (void *)0x1234, (void *)0x5555) == 0);
    bb_switch_hle_finalize(&hle, (void *)0x5555);
    assert(calls == 1 && called[0] == 0x2222);
    bb_switch_hle_finalize(&hle, NULL);
    assert(calls == 2 && called[1] == 0x1111);
    bb_switch_hle_finalize(&hle, NULL);
    assert(calls == 2);

    const uint32_t profile[5] = {3, 7, 11, 13, 17};
    assert(bb_switch_hle_set_content_profile(&hle, profile) == 0);
    int32_t (*load_module)(uint16_t) = (void *)
        bb_switch_hle_resolve("g8cM39EUZ6o#M#N", 0, &hle);
    int32_t (*init_content)(const unsigned char *, unsigned char *) = (void *)
        bb_switch_hle_resolve("R9lA82OraNs#c#d", 0, &hle);
    int32_t (*param_int)(uint32_t, int32_t *) = (void *)
        bb_switch_hle_resolve("99b82IKXpH4#c#d", 0, &hle);
    int32_t (*addon_list)(uint32_t, void *, uint32_t, uint32_t *) = (void *)
        bb_switch_hle_resolve("xnd8BJzAxmk#c#d", 0, &hle);
    assert(load_module(0x42) != 0); // Unsupported services stay unavailable.
    assert(load_module(0xb4) == 0);
    unsigned char init[32] = {0}, boot[40];
    memset(boot, 0xff, sizeof(boot));
    assert(init_content(init, boot) == 0);
    for (size_t i = 0; i < sizeof(boot); ++i) assert(boot[i] == 0);
    int32_t param = 0;
    assert(param_int(2, &param) == 0 && param == 11);
    uint32_t count = 99;
    assert(addon_list(0, NULL, 0, &count) == 0 && count == 0);

    struct { int64_t seconds, nanoseconds; } guest_clock = {0};
    int32_t (*clock_get)(uint32_t, void *) = (void *)
        bb_switch_hle_resolve("QBi7HCK03hw#p#J", 0, &hle);
    assert(clock_get(0, &guest_clock) == 0);
    assert(guest_clock.seconds > 0 && guest_clock.nanoseconds < 1000000000);
    assert(clock_get(999, &guest_clock) != 0);
    assert(!bb_switch_hle_resolve("lLMT9vJAck0#p#J", 0, &hle));
    hle.errno_slot = errno_slot;
    hle.guest_base = (uintptr_t)&guest_clock;
    hle.guest_size = sizeof(guest_clock);
    int32_t (*posix_clock)(uint32_t, void *) = (void *)
        bb_switch_hle_resolve("lLMT9vJAck0#p#J", 0, &hle);
    assert(posix_clock && posix_clock(13, &guest_clock) == 0);
    assert(guest_clock.seconds > 0 && guest_clock.nanoseconds == 0 && guest_errno == 99);
    assert(posix_clock(999, &guest_clock) == -1 && guest_errno == 22);
    assert(posix_clock(13, NULL) == -1 && guest_errno == 22);
    assert(posix_clock(13, (char *)&guest_clock + 1) == -1 && guest_errno == 14);

    uint64_t (*process_time)(void) = (void *)
        bb_switch_hle_resolve("4J2sUJmuHZQ#p#J", 0, &hle);
    uint64_t before = process_time(), after = process_time();
    assert(after >= before);

    struct { int64_t seconds, microseconds; } guest_now = {0};
    int32_t (*gettimeofday_guest)(void *, void *) = (void *)
        bb_switch_hle_resolve("n88vx3C5nW8#I#J", 0, &hle);
    assert(gettimeofday_guest(&guest_now, NULL) == 0);
    assert(guest_now.seconds > 0 && guest_now.microseconds < 1000000);

    typedef struct { uint16_t year, month, day, hour, minute, second;
                     uint32_t microsecond; } Calendar;
    Calendar calendar = {2024, 2, 29, 12, 34, 56, 123456}, converted = {0};
    int32_t (*rtc_get_tick)(const void *, uint64_t *) = (void *)
        bb_switch_hle_resolve("8w-H19ip48I#H#I", 0, &hle);
    int32_t (*rtc_set_tick)(void *, const uint64_t *) = (void *)
        bb_switch_hle_resolve("ueega6v3GUw#H#I", 0, &hle);
    int32_t (*rtc_day_of_week)(int32_t, int32_t, int32_t) = (void *)
        bb_switch_hle_resolve("CyIK-i4XdgQ#H#I", 0, &hle);
    uint64_t tick = 0;
    assert(rtc_get_tick(&calendar, &tick) == 0 && tick > 0);
    assert(rtc_set_tick(&converted, &tick) == 0);
    assert(!memcmp(&calendar, &converted, sizeof(calendar)));
    assert(rtc_day_of_week(2024, 2, 29) == 4);
    calendar.month = 13;
    assert(rtc_get_tick(&calendar, &tick) != 0);

    // Verify the portable timezone offset across daylight-saving seasons.
    assert(setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1) == 0);
    tzset();
    int32_t (*utc_to_local)(const uint64_t *, uint64_t *) = (void *)
        bb_switch_hle_resolve("M1TvFst-jrM#H#I", 0, &hle);
    calendar = (Calendar){2024, 7, 1, 12, 0, 0, 0};
    assert(rtc_get_tick(&calendar, &tick) == 0);
    uint64_t local_tick;
    assert(utc_to_local(&tick, &local_tick) == 0);
    assert(tick - local_tick == 4ull * 60 * 60 * 1000000);
    calendar = (Calendar){2024, 1, 1, 12, 0, 0, 0};
    assert(rtc_get_tick(&calendar, &tick) == 0);
    assert(utc_to_local(&tick, &local_tick) == 0);
    assert(tick - local_tick == 5ull * 60 * 60 * 1000000);
    test_user_service(&hle);
    int32_t (*common_init)(void) =
        (void *)bb_switch_hle_resolve("uoUpLGNkygk#Z#a", 0, &hle);
    assert(common_init && !__atomic_load_n(&hle.common_dialog_initialized, __ATOMIC_RELAXED));
    assert(common_init() == 0 && __atomic_load_n(&hle.common_dialog_initialized, __ATOMIC_RELAXED));
    assert(common_init() == 0 && __atomic_load_n(&hle.common_dialog_initialized, __ATOMIC_RELAXED));
    assert(!bb_switch_hle_resolve("b06Hh0DPEaE#j#k", 0, &hle));
    int32_t (*system_param)(int32_t, int32_t *) =
        (void *)bb_switch_hle_resolve("fZo48un7LK4#V#W", 0, &hle);
    int32_t value;
    assert(system_param && system_param(1, NULL) == (int32_t)0x80a10003);
    assert(unsetenv("BB_LANGUAGE") == 0);
    assert(system_param(1, &value) == 0 && value == 1);
    assert(setenv("BB_LANGUAGE", "17", 1) == 0);
    assert(system_param(1, &value) == 0 && value == 17);
    assert(unsetenv("BB_LANGUAGE") == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        system_param(7, &value);
        _exit(1);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 21);
    return 0;
}
