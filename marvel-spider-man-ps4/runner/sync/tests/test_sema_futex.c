// SPDX-License-Identifier: GPL-2.0-or-later
// r162: the game's semaphores (kernel-sync/bb_switch_sema.c) on futex words, against the old
// pthread path: counts, partial needs, timeouts, poll, cancel, delete, and a ping-pong timing.
// Run as is, and with BB_FAST_LOCKS=0.
#include "bb_switch_sema.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef int32_t (*CreateFn)(uint32_t *, const char *, uint32_t, int32_t, int32_t, const void *);
typedef int32_t (*WaitFn)(uint32_t, int32_t, uint32_t *);
typedef int32_t (*SignalFn)(uint32_t, int32_t);
typedef int32_t (*PollFn)(uint32_t, int32_t);
typedef int32_t (*CancelFn)(uint32_t, int32_t, int32_t *);
typedef int32_t (*DeleteFn)(uint32_t);

static CreateFn create;
static WaitFn wait_sema;
static SignalFn signal_sema;
static PollFn poll_sema;
static CancelFn cancel_sema;
static DeleteFn delete_sema;

#define ERR(n) ((int32_t)(UINT32_C(0x80020000) | (n)))
#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static void pause_ms(int ms)
{
    const struct timespec t = {0, ms * 1000000L};
    nanosleep(&t, NULL);
}

enum { PRODUCERS = 4, CONSUMERS = 4, ITEMS = 100000 };
static uint32_t work;
static atomic_int consumed;

static void *producer(void *arg)
{
    (void)arg;
    for (int i = 0; i < ITEMS / PRODUCERS; ++i) {
        while (signal_sema(work, 1) == ERR(22)) {} // at the maximum: let consumers catch up
    }
    return NULL;
}

static void *consumer(void *arg)
{
    (void)arg;
    for (int i = 0; i < ITEMS / CONSUMERS; ++i) {
        CHECK(wait_sema(work, 1, NULL) == 0);
        atomic_fetch_add(&consumed, 1);
    }
    return NULL;
}

typedef struct {
    uint32_t id;
    int32_t need;
    uint32_t timeout;
    int timed;
    int32_t result;
    atomic_int finished;
} WaitJob;

static void *waiter(void *arg)
{
    WaitJob *job = arg;
    job->result = wait_sema(job->id, job->need, job->timed ? &job->timeout : NULL);
    atomic_store(&job->finished, 1);
    return NULL;
}

static uint32_t ping, pong;
enum { ROUNDS = 50000 };

static void *ponger(void *arg)
{
    (void)arg;
    for (int i = 0; i < ROUNDS; ++i) {
        CHECK(wait_sema(ping, 1, NULL) == 0);
        CHECK(signal_sema(pong, 1) == 0);
    }
    return NULL;
}

int main(void)
{
    static BbSwitchSema context;
    CHECK(bb_switch_sema_init(&context, NULL, NULL) == 0);
    create = (CreateFn)bb_switch_sema_resolve("188x57JYp0g#p#J", 0);
    wait_sema = (WaitFn)bb_switch_sema_resolve("Zxa0VhQVTsk#p#J", 0);
    signal_sema = (SignalFn)bb_switch_sema_resolve("4czppHBiriw#p#J", 0);
    poll_sema = (PollFn)bb_switch_sema_resolve("12wOHk8ywb0#p#J", 0);
    cancel_sema = (CancelFn)bb_switch_sema_resolve("4DM06U2BNEY#p#J", 0);
    delete_sema = (DeleteFn)bb_switch_sema_resolve("R1Jvn8bSCW8#p#J", 0);
    CHECK(create && wait_sema && signal_sema && poll_sema && cancel_sema && delete_sema);

    // Producers and consumers through one semaphore.
    CHECK(create(&work, "work", 1, 0, 64, NULL) == 0);
    pthread_t threads[PRODUCERS + CONSUMERS];
    const double t0 = now_s();
    for (int i = 0; i < CONSUMERS; ++i) pthread_create(&threads[i], NULL, consumer, NULL);
    for (int i = 0; i < PRODUCERS; ++i) pthread_create(&threads[CONSUMERS + i], NULL, producer, NULL);
    for (int i = 0; i < PRODUCERS + CONSUMERS; ++i) pthread_join(threads[i], NULL);
    const double queue_s = now_s() - t0;
    CHECK(atomic_load(&consumed) == ITEMS);
    CHECK(poll_sema(work, 1) == ERR(16));

    // Counts and limits.
    uint32_t s;
    CHECK(create(&s, "limits", 1, 2, 4, NULL) == 0);
    CHECK(signal_sema(s, 3) == ERR(22));
    CHECK(signal_sema(s, 2) == 0);
    CHECK(poll_sema(s, 5) == ERR(22));
    CHECK(poll_sema(s, 4) == 0);
    CHECK(poll_sema(s, 1) == ERR(16));
    CHECK(wait_sema(s, 0, NULL) == ERR(22));

    // A waiter needing 3 lets one needing 1 through on a signal of 1, then gets its 3.
    WaitJob big = {.id = s, .need = 3}, small = {.id = s, .need = 1};
    pthread_t tb, ts;
    pthread_create(&tb, NULL, waiter, &big);
    pause_ms(20);
    pthread_create(&ts, NULL, waiter, &small);
    pause_ms(20);
    CHECK(signal_sema(s, 1) == 0);
    pthread_join(ts, NULL);
    CHECK(small.result == 0);
    CHECK(!atomic_load(&big.finished));
    CHECK(signal_sema(s, 3) == 0);
    pthread_join(tb, NULL);
    CHECK(big.result == 0);
    CHECK(poll_sema(s, 1) == ERR(16));

    // Timeouts: one runs out (0 left), one is signalled in time (time left).
    WaitJob late = {.id = s, .need = 1, .timeout = 30000, .timed = 1};
    pthread_t tl;
    const double t1 = now_s();
    pthread_create(&tl, NULL, waiter, &late);
    pthread_join(tl, NULL);
    CHECK(late.result == ERR(60) && late.timeout == 0);
    CHECK(now_s() - t1 >= 0.025);
    WaitJob early = {.id = s, .need = 1, .timeout = 2000000, .timed = 1};
    pthread_create(&tl, NULL, waiter, &early);
    pause_ms(20);
    CHECK(signal_sema(s, 1) == 0);
    pthread_join(tl, NULL);
    CHECK(early.result == 0 && early.timeout > 0 && early.timeout < 2000000);
    uint32_t zero = 0;
    CHECK(wait_sema(s, 1, &zero) == ERR(60));

    // Cancel wakes everyone with ECANCELED and sets the count.
    WaitJob c1 = {.id = s, .need = 1}, c2 = {.id = s, .need = 2};
    pthread_t tc1, tc2;
    pthread_create(&tc1, NULL, waiter, &c1);
    pthread_create(&tc2, NULL, waiter, &c2);
    pause_ms(30);
    int32_t cancelled = -1;
    CHECK(cancel_sema(s, 1, &cancelled) == 0);
    pthread_join(tc1, NULL);
    pthread_join(tc2, NULL);
    CHECK(cancelled == 2 && c1.result == ERR(85) && c2.result == ERR(85));
    CHECK(poll_sema(s, 1) == 0);

    // Delete wakes waiters with EACCES; the id is gone.
    WaitJob d = {.id = s, .need = 1};
    pthread_t td;
    pthread_create(&td, NULL, waiter, &d);
    pause_ms(20);
    CHECK(delete_sema(s) == 0);
    pthread_join(td, NULL);
    CHECK(d.result == ERR(13));
    CHECK(signal_sema(s, 1) == ERR(3));
    uint32_t reused;
    CHECK(create(&reused, "reused", 1, 0, 1, NULL) == 0 && reused != s);

    // Ping-pong: one wake each way per round.
    CHECK(create(&ping, "ping", 1, 0, 1, NULL) == 0);
    CHECK(create(&pong, "pong", 1, 0, 1, NULL) == 0);
    pthread_t tp;
    pthread_create(&tp, NULL, ponger, NULL);
    const double t2 = now_s();
    for (int i = 0; i < ROUNDS; ++i) {
        CHECK(signal_sema(ping, 1) == 0);
        CHECK(wait_sema(pong, 1, NULL) == 0);
    }
    const double pingpong_s = now_s() - t2;
    pthread_join(tp, NULL);

    bb_switch_sema_shutdown(&context);
    const char *mode = getenv("BB_FAST_LOCKS");
    printf("PASS sema futex (BB_FAST_LOCKS=%s): %d items through %d producers/%d consumers in %.3f s; "
           "ping-pong %.2f us per round\n",
           mode ? mode : "1", ITEMS, PRODUCERS, CONSUMERS, queue_s, pingpong_s * 1e6 / ROUNDS);
    return 0;
}
