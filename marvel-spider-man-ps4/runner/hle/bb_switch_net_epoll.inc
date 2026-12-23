// SPDX-License-Identifier: GPL-2.0-or-later
// Local libSceNet epoll descriptors. These do not open a host network socket.
typedef struct BbNetEpoll {
    struct BbNetEpoll *next;
    int32_t id;
    unsigned waiters;
    uint64_t abort_generation;
    int pending_abort, closed;
} BbNetEpoll;

static _Thread_local int32_t *thread_net_errno;
static pthread_cond_t net_epoll_changed = PTHREAD_COND_INITIALIZER;

static int32_t *net_errno_location(void)
{
    if (!thread_net_errno) {
        thread_net_errno = active->alloc(sizeof(*thread_net_errno), active->opaque);
        if (thread_net_errno) *thread_net_errno = 0;
    }
    return thread_net_errno;
}

static int32_t net_failure(int32_t error)
{
    int32_t *slot = net_errno_location();
    if (slot) { *slot = error; note_write(slot, sizeof(*slot)); }
    if (active->errno_slot && (slot = active->errno_slot())) {
        *slot = error;
        note_write(slot, sizeof(*slot));
    }
    return NET_ERROR(error);
}

static void net_epoll_close(BbNetEpoll *ep)
{
    ep->closed = 1;
    if (ep->waiters) pthread_cond_broadcast(&net_epoll_changed);
    else free(ep);
}

static void net_release_epolls(void)
{
    while (active->net_epolls) {
        BbNetEpoll *ep = active->net_epolls;
        active->net_epolls = ep->next;
        net_epoll_close(ep);
    }
}

static int32_t net_epoll_create(const char *name, int32_t flags)
{
    if (flags) return net_failure(22);
    if (name) {
        for (size_t i = 0; ; ++i) {
            if (!guest_readable((uintptr_t)name, i + 1)) return net_failure(14);
            if (!name[i]) break;
            if (i == NET_DEBUG_NAME_MAX) return net_failure(63);
        }
    }
    pthread_mutex_lock(&net_lock);
    int32_t result = -200; // ENOTINIT
    if (active->net_initialized) {
        BbNetEpoll **link = &active->net_epolls;
        int32_t id = 1;
        while (*link && (*link)->id == id && id != INT32_MAX) {
            link = &(*link)->next;
            ++id;
        }
        result = -23; // ENFILE
        if (!*link || (*link)->id != id) {
            BbNetEpoll *ep = malloc(sizeof(*ep));
            result = -55; // ENOBUFS
            if (ep) {
                *ep = (BbNetEpoll){.next = *link, .id = id};
                *link = ep;
                result = id;
            }
        }
    }
    pthread_mutex_unlock(&net_lock);
    return result < 0 ? net_failure(-result) : result;
}

static int32_t net_epoll_destroy(int32_t id)
{
    pthread_mutex_lock(&net_lock);
    BbNetEpoll **link = &active->net_epolls;
    while (*link && (*link)->id != id) link = &(*link)->next;
    int32_t result = -9; // EBADF
    if (*link) {
        BbNetEpoll *ep = *link;
        *link = ep->next;
        net_epoll_close(ep);
        result = 0;
    }
    pthread_mutex_unlock(&net_lock);
    return result ? net_failure(-result) : 0;
}

static BbNetEpoll *net_find_epoll(int32_t id)
{
    for (BbNetEpoll *ep = active->net_epolls; ep; ep = ep->next)
        if (ep->id == id) return ep;
    return NULL;
}

static int32_t net_epoll_abort(int32_t id, uint32_t flags)
{
    pthread_mutex_lock(&net_lock);
    BbNetEpoll *ep = net_find_epoll(id);
    int error = 0;
    if (!ep) error = 9;
    else if (flags & ~1u) error = 22;
    else if (ep->waiters) {
        ++ep->abort_generation;
        pthread_cond_broadcast(&net_epoll_changed);
    } else if (flags) ep->pending_abort = 1;
    else error = 15; // ENOTBLK: no waiter to interrupt.
    pthread_mutex_unlock(&net_lock);
    return error ? net_failure(error) : 0;
}

static int32_t net_epoll_wait(int32_t id, void *events, int32_t count, int32_t timeout_us)
{
    // Leaving, and no lock to finish with: the thread ends at the boundary instead.
    if (timeout_us && __builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) return 0;
    int error = 0;
    pthread_mutex_lock(&net_lock);
    BbNetEpoll *ep = net_find_epoll(id);
    if (!ep) error = 9;
    else if (count <= 0 || !guest_readable((uintptr_t)events, (size_t)count * 24)) error = 22;
    else if (ep->pending_abort) {
        ep->pending_abort = 0;
        error = 4; // EINTR
    } else if (timeout_us) {
        struct timespec until = {0};
        if (timeout_us > 0) {
            if (clock_gettime(CLOCK_REALTIME, &until)) error = 5;
            until.tv_nsec += (long)(timeout_us % 1000000) * 1000;
            until.tv_sec += timeout_us / 1000000 + until.tv_nsec / 1000000000;
            until.tv_nsec %= 1000000000;
        }
        uint64_t generation = ep->abort_generation;
        ++ep->waiters;
        while (!error && !ep->closed && generation == ep->abort_generation) {
            int rc = timeout_us < 0 ? pthread_cond_wait(&net_epoll_changed, &net_lock)
                                    : pthread_cond_timedwait(&net_epoll_changed, &net_lock, &until);
            if (rc == ETIMEDOUT) break;
            if (rc) error = 5;
            if (__builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) break;
        }
        if (ep->closed || generation != ep->abort_generation) error = 4;
        if (!--ep->waiters && ep->closed) free(ep);
    }
    pthread_mutex_unlock(&net_lock);
    return error ? net_failure(error) : 0; // No socket has reported readiness.
}
