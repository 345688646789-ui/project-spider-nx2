// SPDX-License-Identifier: GPL-2.0-or-later
// Code memory for bbcpu's translator (jit_arm64.c). The game may not map code
// itself; kaiHEN's RO maps locked heap pages executable at a free code address and keeps its own
// writable view of them, and code is copied in through RO. The requests are libkaihen's
// (libkaihen/source/jit.c, ISC, kaiHEN contributors); this keeps one staging window for all
// chunks where libounce's jitCreate keeps a staging copy of each.
#include <switch.h>
#include <kaihen.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Result __nx_jit_map_code(void *rx_addr, void *src_addr, size_t size);
Result __nx_jit_unmap_code(void *rx_addr, void *src_addr, size_t size);
Result __nx_jit_map_alias(void *rx_addr, size_t size);

typedef struct {
    uint8_t *rx;
    size_t size;
} Chunk;

enum { MAX_CHUNKS = 32, MAX_WORDS = 64 };
static Chunk chunks[MAX_CHUNKS];
static int chunk_count;
static Service ro;
static uint64_t publish_requests, publish_ticks; // for the translator's 10 s line

void bb_switch_jit_publish_stats(uint64_t *requests, uint64_t *us) {
    *requests = __atomic_load_n(&publish_requests, __ATOMIC_RELAXED);
    *us = armTicksToNs(__atomic_load_n(&publish_ticks, __ATOMIC_RELAXED)) / 1000;
}

static void publish_done(uint64_t start) {
    __atomic_fetch_add(&publish_requests, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&publish_ticks, armGetSystemTick() - start, __ATOMIC_RELAXED);
}

static Result ro_session(Service **out) {
    if (!serviceIsActive(&ro)) {
        const Result rc = kaihenGetRoSession(&ro);
        if (R_FAILED(rc)) return rc;
    }
    *out = &ro;
    return 0;
}

void *bb_switch_jit_map(size_t size) {
    if (chunk_count == MAX_CHUNKS) return NULL;
    size = (size + 0xfff) & ~(size_t)0xfff;
    void *src = aligned_alloc(0x1000, size);
    if (!src) {
        printf("CPU: JIT: no memory for %zu MiB of code\n", size >> 20);
        return NULL;
    }
    armDCacheFlush(src, size);
    virtmemLock();
    void *rx = virtmemFindCodeMemory(size, 0x1000);
    VirtmemReservation *reservation = rx ? virtmemAddReservation(rx, size) : NULL;
    virtmemUnlock();
    if (!reservation) {
        free(src);
        printf("CPU: JIT: no code address for %zu MiB\n", size >> 20);
        return NULL;
    }
    Result rc = __nx_jit_map_code(rx, src, size);
    if (R_SUCCEEDED(rc)) {
        rc = __nx_jit_map_alias(rx, size);
        if (R_FAILED(rc)) {
            printf("CPU: JIT: RO's view of the code failed (0x%x)\n", rc);
            // The pages stay RO's if the unmap fails too: leaked, never reused.
            if (R_FAILED(__nx_jit_unmap_code(rx, src, size))) return NULL;
        }
    } else {
        printf("CPU: JIT: mapping code failed (0x%x)\n", rc);
    }
    if (R_FAILED(rc)) {
        virtmemLock();
        virtmemRemoveReservation(reservation);
        virtmemUnlock();
        free(src);
        return NULL;
    }
    chunks[chunk_count++] = (Chunk){rx, size};
    return rx;
}

static Chunk *chunk_of(const void *p) {
    const uint8_t *at = p;
    for (int i = 0; i < chunk_count; ++i)
        if (at >= chunks[i].rx && at < chunks[i].rx + chunks[i].size) return &chunks[i];
    return NULL;
}

// Copies `size` bytes into the code at `rx` (all in one chunk) and invalidates them in the
// instruction cache. 0 on success.
int bb_switch_jit_publish(void *rx, const void *bytes, size_t size) {
    Chunk *chunk = chunk_of(rx);
    if (!chunk || !size || (uint8_t *)rx + size > chunk->rx + chunk->size) return -1;
    const uint64_t start = armGetSystemTick();
    Service *service;
    Result rc = ro_session(&service);
    if (R_SUCCEEDED(rc)) {
        const struct {
            u64 pid_placeholder;
            u64 destination;
            u64 offset;
            u64 size;
        } in = {0, (u64)chunk->rx, (u64)((uint8_t *)rx - chunk->rx), size};
        rc = serviceDispatchIn(service, KaihenRoCommand_PublishJitAlias, in,
                               .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                               .buffers = {{bytes, size}},
                               .in_send_pid = true);
        publish_done(start);
    }
    if (R_FAILED(rc)) {
        printf("CPU: JIT: publishing %zu bytes failed (0x%x)\n", size, rc);
        return -1;
    }
    armICacheInvalidate(rx, size);
    return 0;
}

// Single instructions (block links, retired entries), each written whole: RO copies a 4-byte
// range with one aligned 4-byte store, so a thread running the old branch sees the old one or
// the new one. One request per chunk. 0 on success.
int bb_switch_jit_publish_words(uint32_t *const *sites, const uint32_t *words, size_t count) {
    int failed = 0;
    uint8_t done[MAX_WORDS];
    for (size_t first = 0; first < count; first += MAX_WORDS) {
        const size_t n = count - first < MAX_WORDS ? count - first : MAX_WORDS;
        memset(done, 0, sizeof(done));
        for (size_t i = 0; i < n; ++i) {
            if (done[i]) continue;
            Chunk *chunk = chunk_of(sites[first + i]);
            if (!chunk) { failed = 1; continue; }
            KaihenJitRange ranges[MAX_WORDS];
            uint32_t payload[MAX_WORDS];
            size_t k = 0;
            for (size_t j = i; j < n; ++j) {
                if (done[j] || chunk_of(sites[first + j]) != chunk) continue;
                done[j] = 1;
                ranges[k] = (KaihenJitRange){(u64)((uint8_t *)sites[first + j] - chunk->rx), 4};
                payload[k++] = words[first + j];
            }
            const uint64_t start = armGetSystemTick();
            Service *service;
            Result rc = ro_session(&service);
            if (R_SUCCEEDED(rc)) {
                const struct {
                    u64 pid_placeholder;
                    u64 destination;
                    u64 count;
                } in = {0, (u64)chunk->rx, k};
                rc = serviceDispatchIn(service, KaihenRoCommand_PublishJitRanges, in,
                                       .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
                                                        SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                                       .buffers = {{ranges, k * sizeof(ranges[0])}, {payload, k * 4}},
                                       .in_send_pid = true);
                publish_done(start);
            }
            if (R_FAILED(rc)) {
                printf("CPU: JIT: publishing %zu instructions failed (0x%x)\n", k, rc);
                failed = 1;
                continue;
            }
            for (size_t r = 0; r < k; ++r) armICacheInvalidate(chunk->rx + ranges[r].offset, 4);
        }
    }
    return failed ? -1 : 0;
}
