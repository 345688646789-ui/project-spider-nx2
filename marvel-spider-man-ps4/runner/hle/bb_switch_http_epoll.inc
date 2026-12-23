// SPDX-License-Identifier: GPL-2.0-or-later
// Opaque PS4 event handles owned by an HTTP context. Callers of the
// workspace allocator hold net_lock. HTTP termination releases the workspace.
typedef struct HttpEpoll {
    struct HttpEpoll *next;
    uintptr_t handle;
    int aborted;
} HttpEpoll;

// An active wait lives on its thread's stack. The context can be destroyed
// while the thread sleeps: notifications copy the result before it is freed.
typedef struct HttpWaiter {
    struct HttpWaiter *next;
    int32_t context, result;
    uintptr_t handle;
    int done;
} HttpWaiter;
static HttpWaiter *http_waiters;
static pthread_cond_t http_wait_changed = PTHREAD_COND_INITIALIZER;

static void wake_http_waiters(int32_t context, uintptr_t handle, int32_t result)
{
    int changed = 0;
    for (HttpWaiter *w = http_waiters; w; w = w->next) {
        if (!w->done && w->context == context && (!handle || handle == w->handle)) {
            w->done = 1;
            w->result = result;
            changed = 1;
        }
    }
    if (changed) pthread_cond_broadcast(&http_wait_changed);
}

static HttpEpoll *lookup_http_epoll(uintptr_t handle, int32_t *owner)
{
    for (WebContext *ctx = active->web_contexts; ctx; ctx = ctx->next) {
        for (HttpEpoll *poll = ctx->epolls; poll; poll = poll->next) {
            if (poll->handle == handle) {
                *owner = ctx->id;
                return poll;
            }
        }
    }
    return NULL;
}

static int32_t http_create_epoll(int32_t ctx_id, void *guest_output)
{
    pthread_mutex_lock(&net_lock);
    int32_t result = (int32_t)0x80431001; // HTTP before init
    if (active->http_context_count) {
        WebContext *ctx = *find_web_context(ctx_id);
        result = (int32_t)0x80431100; // invalid ID
        if (ctx && ctx->ssl) {
            result = (int32_t)0x804311fe; // invalid value
            if (guest_readable((uintptr_t)guest_output, sizeof(uint64_t))) {
                result = (int32_t)0x80431022; // out of memory
                HttpEpoll *poll = active->last_web_context_id == INT32_MAX ? NULL :
                    http_workspace_alloc(ctx, sizeof(HttpEpoll));
                if (poll) {
                    uint64_t handle = ++active->last_web_context_id;
                    *poll = (HttpEpoll){ .next = ctx->epolls, .handle = handle };
                    ctx->epolls = poll;
                    memcpy(guest_output, &handle, sizeof(handle));
                    result = 0;
                }
            }
        }
    }
    pthread_mutex_unlock(&net_lock);
    if (result == 0 && active->written)
        active->written((uintptr_t)guest_output, sizeof(uint64_t), active->opaque);
    return result;
}

static int32_t http_destroy_epoll(int32_t ctx_id, uintptr_t handle)
{
    pthread_mutex_lock(&net_lock);
    int32_t result = (int32_t)0x80431001; // HTTP before init
    if (active->http_context_count) {
        WebContext *ctx = *find_web_context(ctx_id);
        result = (int32_t)0x80431100; // invalid ID
        if (ctx && ctx->ssl) {
            if (!handle) {
                result = (int32_t)0x804311fe;
            } else {
                HttpEpoll **link = &ctx->epolls;
                while (*link && (*link)->handle != handle) link = &(*link)->next;
                if (*link) {
                    HttpEpoll *poll = *link;
                    wake_http_waiters(ctx_id, handle, 0);
                    *link = poll->next;
                    http_workspace_free(ctx, poll);
                    result = 0;
                }
            }
        }
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

static int32_t http_abort_wait(uintptr_t handle)
{
    pthread_mutex_lock(&net_lock);
    int32_t owner = 0;
    HttpEpoll *poll = lookup_http_epoll(handle, &owner);
    int32_t result = 0;
    if (!active->http_context_count) result = (int32_t)0x80431001;
    else if (!handle) result = (int32_t)0x804311fe;
    else if (!poll) result = (int32_t)0x80431100;
    else {
        poll->aborted = 1;
        wake_http_waiters(owner, handle, (int32_t)0x80431080);
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

// Offline HTTP has no requests that can deliver a completion. It can still
// poll, time out, or be woken by abort, handle destruction, or context teardown.
static int32_t http_wait_request(uintptr_t handle, void *events, int32_t count, int32_t timeout_us)
{
    pthread_mutex_lock(&net_lock);
    int32_t owner = 0;
    HttpEpoll *poll = lookup_http_epoll(handle, &owner);
    int32_t result = 0;
    if (!active->http_context_count) result = (int32_t)0x80431001;
    else if (!handle || count <= 0 || !guest_readable((uintptr_t)events, (size_t)count * 24))
        result = (int32_t)0x804311fe;
    else if (!poll) result = (int32_t)0x80431100;
    else if (poll->aborted) result = (int32_t)0x80431080;
    else if (timeout_us) {
        struct timespec until = {0};
        int error = 0;
        if (timeout_us > 0) {
            error = clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += (long)(timeout_us % 1000000) * 1000;
            until.tv_sec += timeout_us / 1000000 + until.tv_nsec / 1000000000;
            until.tv_nsec %= 1000000000;
        }
        HttpWaiter waiter = { .next = http_waiters, .context = owner, .handle = handle };
        http_waiters = &waiter;
        while (!waiter.done && !error) {
            error = timeout_us < 0 ? pthread_cond_wait(&http_wait_changed, &net_lock)
                                   : pthread_cond_timedwait(&http_wait_changed, &net_lock, &until);
            if (__builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) break;
        }
        HttpWaiter **link = &http_waiters;
        while (*link != &waiter) link = &(*link)->next;
        *link = waiter.next;
        result = error && error != ETIMEDOUT ? (int32_t)0x80431081 : waiter.result;
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}
