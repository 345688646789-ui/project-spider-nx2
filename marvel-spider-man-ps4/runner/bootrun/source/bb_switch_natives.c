// SPDX-License-Identifier: GPL-3.0-or-later
// Host versions of hot game functions (bbcpu_set_native). Each is used only when the game's bytes
// hash as the recompiled library's table says, and the recompiled copy is left out
// (bbcpu_recomp_exclude) so calls of it reach the host version.
#include <cpu/bbcpu.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bb_switch_bbgpu.h"

uint64_t bbcpu_recomp_hash(uint64_t start, uint64_t size); // bbcpu trace.h

static void written(uintptr_t address, size_t bytes)
{
    if (!bytes) return;
    bbcpu_watch_write(address, bytes);
    runtime_memory_note_cpu_write(address, bytes);
}

// --- The second zlib copy's inflate_fast (zlib 1.2.3; Core.Res.PostProcessor_*, ~1 core in
// Old Yharnam, every output byte through a store stub). The guest's z_stream and inflate
// state are LP64 structures used in place: guest addresses are host addresses.
enum {
    INFLATE_FAST = 0x26219d0, INFLATE_FAST_SIZE = 2776,
    MSG_LITLEN = 0x4866c19, MSG_DIST = 0x4866c03, MSG_TOO_FAR = 0x4866be5,
    MODE_TYPE = 11, MODE_BAD = 27,
};
static const uint64_t INFLATE_FAST_HASH = 0xea843c2e118ff44ull;

typedef struct {
    uint8_t op, bits;
    uint16_t val;
} Code;
typedef struct {
    uint64_t next_in;
    uint32_t avail_in, pad0;
    uint64_t total_in;
    uint64_t next_out;
    uint32_t avail_out, pad1;
    uint64_t total_out;
    uint64_t msg;
    uint64_t state;
} Stream;
typedef struct {
    int32_t mode;
    uint8_t unused[0x30];
    uint32_t wsize, whave, wnext;
    uint64_t window;
    uint64_t hold;
    uint32_t bits, length, offset, extra;
    uint64_t lencode, distcode;
    uint32_t lenbits, distbits;
} InflateState;
_Static_assert(offsetof(Stream, state) == 0x38, "z_stream layout");
_Static_assert(offsetof(InflateState, wsize) == 0x34 && offsetof(InflateState, hold) == 0x48 &&
               offsetof(InflateState, lencode) == 0x60 && offsetof(InflateState, distbits) == 0x74,
               "inflate state layout");

static uint64_t image_base;

static inline uint8_t *copy_forward(uint8_t *out, const uint8_t *from, unsigned n)
{
    if (from + n <= out || out + n <= from) {
        memcpy(out, from, n);
        return out + n;
    }
    if (out - from == 1) { // a run of one byte
        memset(out, from[0], n);
        return out + n;
    }
    while (n--) *out++ = *from++;
    return out;
}

static uint64_t native_inflate_fast(uint64_t stream_address, uint64_t start)
{
    Stream *strm = (Stream *)(uintptr_t)stream_address;
    InflateState *st = (InflateState *)(uintptr_t)strm->state;
    const uint8_t *in = (const uint8_t *)(uintptr_t)strm->next_in;
    const uint8_t *const in_end = in + strm->avail_in;
    const uint8_t *const in_limit = in_end - 5;
    uint8_t *out = (uint8_t *)(uintptr_t)strm->next_out;
    uint8_t *const out_first = out;
    uint8_t *const out_end = out + strm->avail_out;
    uint8_t *const out_limit = out_end - 257;
    uint8_t *const call_start = out - ((uint32_t)start - strm->avail_out);
    const uint8_t *const window = (const uint8_t *)(uintptr_t)st->window;
    const unsigned wsize = st->wsize, whave = st->whave, wnext = st->wnext;
    const Code *const lcode = (const Code *)(uintptr_t)st->lencode;
    const Code *const dcode = (const Code *)(uintptr_t)st->distcode;
    const uint64_t lmask = (UINT64_C(1) << st->lenbits) - 1, dmask = (UINT64_C(1) << st->distbits) - 1;
    uint64_t hold = st->hold;
    unsigned bits = st->bits;
    int mode = -1;
    uint64_t message = 0;

#define PULL_BYTE() (hold += (uint64_t)*in++ << bits, bits += 8)
    do {
        if (bits < 15) { PULL_BYTE(); PULL_BYTE(); }
        Code c = lcode[hold & lmask];
        for (;;) {
            hold >>= c.bits;
            bits -= c.bits;
            if (c.op == 0) { // literal
                *out++ = (uint8_t)c.val;
                break;
            }
            if (c.op & 16) { // length, then a distance
                unsigned len = c.val, extra = c.op & 15;
                if (extra) {
                    if (bits < extra) PULL_BYTE();
                    len += (unsigned)(hold & ((UINT64_C(1) << extra) - 1));
                    hold >>= extra;
                    bits -= extra;
                }
                if (bits < 15) { PULL_BYTE(); PULL_BYTE(); }
                Code d = dcode[hold & dmask];
                for (;;) {
                    hold >>= d.bits;
                    bits -= d.bits;
                    if (d.op & 16) break;
                    if (d.op & 64) {
                        message = MSG_DIST;
                        mode = MODE_BAD;
                        goto finished;
                    }
                    d = dcode[d.val + (hold & ((UINT64_C(1) << d.op) - 1))];
                }
                unsigned dist = d.val;
                extra = d.op & 15;
                if (bits < extra) {
                    PULL_BYTE();
                    if (bits < extra) PULL_BYTE();
                }
                dist += (unsigned)(hold & ((UINT64_C(1) << extra) - 1));
                hold >>= extra;
                bits -= extra;
                const unsigned produced = (unsigned)(out - call_start);
                if (dist <= produced) {
                    out = copy_forward(out, out - dist, len);
                    break;
                }
                // Part of the match is older than this call's output: in the sliding window, whose
                // newest byte is just before wnext (before wsize when wnext is 0).
                unsigned back = dist - produced;
                if (back > whave) {
                    message = MSG_TOO_FAR;
                    mode = MODE_BAD;
                    goto finished;
                }
                if (back > wnext) { // the older part, at the window's end
                    const unsigned tail = back - wnext;
                    const uint8_t *from = window + wsize - tail;
                    if (len <= tail) {
                        out = copy_forward(out, from, len);
                        break;
                    }
                    out = copy_forward(out, from, tail);
                    len -= tail;
                    back = wnext;
                }
                const uint8_t *from = window + wnext - back;
                if (len <= back) {
                    out = copy_forward(out, from, len);
                    break;
                }
                out = copy_forward(out, from, back);
                len -= back;
                out = copy_forward(out, call_start, len);
                break;
            }
            if (!(c.op & 64)) { // a second-level table
                c = lcode[c.val + (hold & ((UINT64_C(1) << c.op) - 1))];
                continue;
            }
            if (c.op & 32) {
                mode = MODE_TYPE; // end of the block
            } else {
                message = MSG_LITLEN;
                mode = MODE_BAD;
            }
            goto finished;
        }
    } while (in < in_limit && out < out_limit);
#undef PULL_BYTE
finished: {
        const unsigned unused = bits >> 3; // whole bytes read ahead go back
        in -= unused;
        bits -= unused << 3;
        hold &= (UINT64_C(1) << bits) - 1;
    }
    strm->next_in = (uint64_t)(uintptr_t)in;
    strm->avail_in = (uint32_t)(in_end - in);
    strm->next_out = (uint64_t)(uintptr_t)out;
    strm->avail_out = (uint32_t)(out_end - out);
    st->hold = hold;
    st->bits = bits;
    if (mode >= 0) st->mode = mode;
    if (message) strm->msg = image_base + message;
    written((uintptr_t)out_first, (size_t)(out - out_first));
    written((uintptr_t)strm, sizeof(*strm));
    written((uintptr_t)st, sizeof(*st));
    return 0;
}

// --- The same copy's adler32 (the next busiest part of the PostProcessors once inflate_fast is
// native): a pure function of (adler, buf, len).
enum { ADLER32 = 0x261e1d0, ADLER32_SIZE = 937 };
static const uint64_t ADLER32_HASH = 0x9a5297ab00d6deull;

static uint64_t native_adler32(uint64_t adler, uint64_t buf, uint64_t len)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)buf;
    if (!p) return 1;
    uint32_t a = (uint32_t)adler & 0xffff, b = (uint32_t)(adler >> 16) & 0xffff;
    uint32_t left = (uint32_t)len;
    while (left) {
        uint32_t n = left < 5552 ? left : 5552; // b stays under 2^32 for this many bytes
        left -= n;
        for (; n >= 4; n -= 4, p += 4) {
            a += p[0]; b += a;
            a += p[1]; b += a;
            a += p[2]; b += a;
            a += p[3]; b += a;
        }
        while (n--) { a += *p++; b += a; }
        a %= 65521;
        b %= 65521;
    }
    return ((uint64_t)b << 16) | a;
}

// --- The game's spin-then-sleep mutex (its heap and many subsystems), after the iOS port's
// runtime_game_lock.c (bloodborne-runtime). The lock word at +0x18: the owner's thread id in the
// low 40 bits (all ones: handed to a woken waiter), the waiter count above; the semaphore handle
// at +0x10, the spin time in TSC ticks at +0x8. The game's lock does a locked exchange on every
// pass of its spin; this one spins on plain loads until the same deadline. The game's trylock
// (0x20369b0) keeps the same protocol and stays as it is.
enum {
    GAME_LOCK = 0x20368c0, GAME_LOCK_SIZE = 0xe8,
    GAME_UNLOCK = 0x2036a40, GAME_UNLOCK_SIZE = 0x94,
    PTHREAD_SELF = 0x2bbfe78, SEMA_WAIT = 0x2bbec78, SEMA_SIGNAL = 0x2bbec88,
};
static const uint64_t GAME_LOCK_HASH = 0xd42072c375950c3dull, GAME_UNLOCK_HASH = 0xe9182e976eb081f7ull;
#define LOCK_OWNER UINT64_C(0xffffffffff)
#define LOCK_WAITER (UINT64_C(1) << 40)

static void (*report_line)(const char *format, ...);

static uint64_t game_call(uint64_t offset, int count, uint64_t a, uint64_t b, uint64_t c)
{
    const uint64_t args[3] = {a, b, c};
    return bbcpu_call((uintptr_t)(image_base + offset), count, args);
}

static uint64_t thread_id(void)
{
    static _Thread_local uint64_t id;
    if (!id) id = game_call(PTHREAD_SELF, 0, 0, 0, 0);
    return id;
}

static inline void spin_pause(void)
{
    __asm__ volatile("yield");
}

static uint64_t native_game_lock(uint64_t mutex)
{
    uint64_t *word = (uint64_t *)(uintptr_t)(mutex + 0x18);
    const uint64_t id = thread_id(), self = id & LOCK_OWNER;
    uint64_t w = __atomic_load_n(word, __ATOMIC_RELAXED), deadline = 0;
    int timed = 0;
    for (;;) {
        const uint64_t owner = w & LOCK_OWNER;
        if (!owner || owner == id) {
            if (__atomic_compare_exchange_n(word, &w, (w & ~LOCK_OWNER) | self, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                return 0;
            continue;
        }
        const uint64_t now = bbcpu_tsc();
        if (!timed) {
            deadline = now + (uint64_t)(int64_t)*(const int32_t *)(uintptr_t)(mutex + 8);
            timed = 1;
        }
        if (now < deadline) {
            spin_pause();
            w = __atomic_load_n(word, __ATOMIC_RELAXED);
            continue;
        }
        if (__atomic_compare_exchange_n(word, &w, w + LOCK_WAITER, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            const int32_t error = (int32_t)game_call(SEMA_WAIT, 3, *(const uint64_t *)(uintptr_t)(mutex + 0x10), 1, 0);
            if (error && report_line) report_line("Native: game lock semaphore wait failed (%#x)\n", (unsigned)error);
            return 0; // unlock handed the mutex over
        }
    }
}

static uint64_t native_game_unlock(uint64_t mutex)
{
    uint64_t *word = (uint64_t *)(uintptr_t)(mutex + 0x18);
    uint64_t w = __atomic_load_n(word, __ATOMIC_RELAXED), next;
    do next = w >> 40 ? (w - LOCK_WAITER) | LOCK_OWNER : w & ~LOCK_OWNER;
    while (!__atomic_compare_exchange_n(word, &w, next, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
    if (next & LOCK_OWNER) {
        const int32_t error = (int32_t)game_call(SEMA_SIGNAL, 2, *(const uint64_t *)(uintptr_t)(mutex + 0x10), 1, 0);
        if (error && report_line) report_line("Native: game lock semaphore signal failed (%#x)\n", (unsigned)error);
    }
    return 0;
}

static int message_at(uint64_t offset, const char *text)
{
    return !memcmp((const void *)(uintptr_t)(image_base + offset), text, strlen(text) + 1);
}

static void load_game_lock(uint64_t image, void (*report)(const char *format, ...))
{
    if (bbcpu_recomp_hash(image + GAME_LOCK, GAME_LOCK_SIZE) != GAME_LOCK_HASH ||
        bbcpu_recomp_hash(image + GAME_UNLOCK, GAME_UNLOCK_SIZE) != GAME_UNLOCK_HASH) {
        report("Native: game lock not as expected; left to the game's code\n");
        return;
    }
    bbcpu_set_native(image + GAME_LOCK, (const void *)native_game_lock);
    bbcpu_set_native(image + GAME_UNLOCK, (const void *)native_game_unlock);
    bbcpu_recomp_exclude(image + GAME_LOCK, GAME_LOCK_SIZE);
    bbcpu_recomp_exclude(image + GAME_UNLOCK, GAME_UNLOCK_SIZE);
    report("Native: game lock and unlock\n");
}

static void load_zlib(uint64_t image, void (*report)(const char *format, ...))
{
    if (bbcpu_recomp_hash(image + INFLATE_FAST, INFLATE_FAST_SIZE) != INFLATE_FAST_HASH ||
        !message_at(MSG_LITLEN, "invalid literal/length code") || !message_at(MSG_DIST, "invalid distance code") ||
        !message_at(MSG_TOO_FAR, "invalid distance too far back")) {
        report("Native: inflate_fast not as expected; left to the game's code\n");
        return;
    }
    bbcpu_set_native(image + INFLATE_FAST, (const void *)native_inflate_fast);
    bbcpu_recomp_exclude(image + INFLATE_FAST, INFLATE_FAST_SIZE);
    const int adler = bbcpu_recomp_hash(image + ADLER32, ADLER32_SIZE) == ADLER32_HASH;
    if (adler) {
        bbcpu_set_native(image + ADLER32, (const void *)native_adler32);
        bbcpu_recomp_exclude(image + ADLER32, ADLER32_SIZE);
    }
    report("Native: zlib 1.2.3 inflate_fast%s\n", adler ? " and adler32" : "");
}

void bb_switch_natives_load(uint64_t image, void (*report)(const char *format, ...))
{
    image_base = image;
    report_line = report;
    load_zlib(image, report);
    load_game_lock(image, report);
}
