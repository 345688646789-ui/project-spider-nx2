// SPDX-License-Identifier: GPL-2.0-or-later
// Offline libSceHttp templates and the HTTP context workspace. Callers hold
// net_lock while they traverse or modify a context's objects.
typedef union HttpBlock HttpBlock;
union HttpBlock {
    struct { HttpBlock *next; size_t span; } allocation;
    max_align_t alignment;
};

static void *http_workspace_alloc(WebContext *ctx, size_t bytes)
{
    const size_t align = _Alignof(HttpBlock);
    if (bytes > SIZE_MAX - sizeof(HttpBlock) - (align - 1)) return NULL;
    size_t span = sizeof(HttpBlock) + (bytes + align - 1) / align * align;
    uint8_t *position = ctx->workspace;
    HttpBlock **link = &ctx->blocks;
    for (;;) {
        uint8_t *end = *link ? (uint8_t *)*link : ctx->workspace + ctx->bytes;
        if ((size_t)(end - position) >= span) {
            HttpBlock *block = (HttpBlock *)position;
            block->allocation.next = *link;
            block->allocation.span = span;
            *link = block;
            return block + 1;
        }
        if (!*link) return NULL;
        position = (uint8_t *)*link + (*link)->allocation.span;
        link = &(*link)->allocation.next;
    }
}

static void http_workspace_free(WebContext *ctx, void *payload)
{
    HttpBlock *block = (HttpBlock *)payload - 1;
    HttpBlock **link = &ctx->blocks;
    while (*link && *link != block) link = &(*link)->allocation.next;
    if (*link) *link = block->allocation.next;
}

typedef struct HttpHeader {
    struct HttpHeader *next;
    size_t name_length, capacity;
    char text[]; // NUL-terminated name, followed by NUL-terminated value.
} HttpHeader;

typedef struct HttpTemplate {
    struct HttpTemplate *next;
    HttpHeader *headers;
    int32_t id, version, auto_proxy, nonblock;
    uint32_t ssl_flags;
    char app_user_agent[];
} HttpTemplate;

static int32_t http_string_length(const WebContext *ctx, const char *text, size_t *length)
{
    if (!guest_readable((uintptr_t)text, 1)) return (int32_t)0x804311fe;
    size_t available = active->guest_size - ((uintptr_t)text - active->guest_base);
    size_t limit = available < ctx->bytes ? available : ctx->bytes;
    const char *end = memchr(text, '\0', limit);
    if (!end) return available > limit ? (int32_t)0x80431022 : (int32_t)0x804311fe;
    *length = (size_t)(end - text);
    return 0;
}

static int32_t http_template_create(int32_t ctx_id, const char *agent,
                                    int32_t version, int32_t auto_proxy)
{
    pthread_mutex_lock(&net_lock);
    int32_t result = active->http_context_count ? (int32_t)0x80431100 : (int32_t)0x80431001;
    WebContext *ctx = *find_web_context(ctx_id);
    if (!ctx || !ctx->ssl) goto done;

    size_t length = 0;
    if (agent) {
        result = http_string_length(ctx, agent, &length);
        if (result) goto done;
    }
    result = (int32_t)0x80431022;
    if (active->last_web_context_id == INT32_MAX || length > SIZE_MAX - sizeof(HttpTemplate) - 1) goto done;
    HttpTemplate *tmpl = http_workspace_alloc(ctx, sizeof(*tmpl) + length + 1);
    if (!tmpl) goto done;
    *tmpl = (HttpTemplate){.next = ctx->templates, .id = ++active->last_web_context_id,
                           .version = version, .auto_proxy = auto_proxy,
                           .ssl_flags = 0xa5}; // Server, CN, known CA and SNI (SDK defaults).
    if (length) memcpy(tmpl->app_user_agent, agent, length);
    tmpl->app_user_agent[length] = '\0';
    ctx->templates = tmpl;
    result = tmpl->id;
done:
    pthread_mutex_unlock(&net_lock);
    return result;
}

static HttpTemplate **find_http_template(int32_t id, WebContext **owner)
{
    for (WebContext *ctx = active->web_contexts; ctx; ctx = ctx->next) {
        for (HttpTemplate **p = &ctx->templates; *p; p = &(*p)->next) {
            if ((*p)->id == id) {
                if (owner) *owner = ctx;
                return p;
            }
        }
    }
    return NULL;
}

static int32_t http_template_set_nonblock(int32_t id, int32_t enable)
{
    pthread_mutex_lock(&net_lock);
    int32_t result = active->http_context_count ? (int32_t)0x80431100 : (int32_t)0x80431001;
    HttpTemplate **link = find_http_template(id, NULL);
    if (link) {
        (*link)->nonblock = enable != 0;
        result = 0;
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

static int32_t http_template_ssl_option(int32_t id, uint32_t flags, int enable)
{
    pthread_mutex_lock(&net_lock);
    int32_t result = (int32_t)0x80431001;
    if (active->http_context_count) {
        result = (int32_t)0x804311fe;
        if ((flags & ~UINT32_C(0x20ff)) == 0) {
            HttpTemplate **link = find_http_template(id, NULL);
            result = (int32_t)0x80431100;
            if (link) {
                if (enable) (*link)->ssl_flags |= flags;
                else (*link)->ssl_flags &= ~flags;
                result = 0;
            }
        }
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

static int32_t https_enable_option(int32_t id, uint32_t flags)
{
    return http_template_ssl_option(id, flags, 1);
}

static int32_t https_disable_option(int32_t id, uint32_t flags)
{
    return http_template_ssl_option(id, flags, 0);
}

static int http_header_matches(const HttpHeader *header, const char *name, size_t length)
{
    if (header->name_length != length) return 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char a = (unsigned char)header->text[i], b = (unsigned char)name[i];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return 0;
    }
    return 1;
}

static int32_t http_template_add_header(int32_t id, const char *name, const char *value, int32_t mode)
{
    pthread_mutex_lock(&net_lock);
    int32_t result = (int32_t)0x80431001; // HTTP before init
    if (!active->http_context_count) goto done;
    result = (int32_t)0x804311fe; // HTTP invalid value
    if (!name || !value || (mode != 0 && mode != 1)) goto done;
    WebContext *ctx;
    HttpTemplate **link = find_http_template(id, &ctx);
    result = (int32_t)0x80431100; // HTTP invalid ID
    if (!link) goto done;
    size_t name_length, value_length;
    result = http_string_length(ctx, name, &name_length);
    if (result) goto done;
    result = http_string_length(ctx, value, &value_length);
    if (result) goto done;
    result = (int32_t)0x80431022; // HTTP out of memory
    if (value_length > SIZE_MAX - sizeof(HttpHeader) - 2 ||
        name_length > SIZE_MAX - sizeof(HttpHeader) - 2 - value_length) goto done;
    size_t bytes = name_length + value_length + 2;
    HttpHeader **headers = &(*link)->headers;
    HttpHeader *entry = NULL;
    if (mode == 0) {
        for (HttpHeader *h = *headers; h; h = h->next) {
            if (h->capacity >= bytes && http_header_matches(h, name, name_length)) {
                entry = h;
                break;
            }
        }
    }
    if (!entry) {
        entry = http_workspace_alloc(ctx, sizeof(*entry) + bytes);
        if (!entry) goto done; // Preserve the old list until replacement fits.
        entry->capacity = bytes;
    }
    while (*headers) {
        HttpHeader *h = *headers;
        if (mode == 0 && http_header_matches(h, name, name_length)) {
            *headers = h->next;
            if (h != entry) http_workspace_free(ctx, h);
        } else {
            headers = &h->next;
        }
    }
    entry->next = NULL;
    entry->name_length = name_length;
    memcpy(entry->text, name, name_length + 1);
    memcpy(entry->text + name_length + 1, value, value_length + 1);
    *headers = entry;
    result = 0;
done:
    pthread_mutex_unlock(&net_lock);
    return result;
}

static int32_t http_template_delete(int32_t id)
{
    pthread_mutex_lock(&net_lock);
    int32_t result = active->http_context_count ? (int32_t)0x80431100 : (int32_t)0x80431001;
    WebContext *ctx;
    HttpTemplate **link = find_http_template(id, &ctx);
    if (link) {
        HttpTemplate *tmpl = *link;
        *link = tmpl->next;
        while (tmpl->headers) {
            HttpHeader *header = tmpl->headers;
            tmpl->headers = header->next;
            http_workspace_free(ctx, header);
        }
        http_workspace_free(ctx, tmpl);
        result = 0;
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}
