// SPDX-License-Identifier: GPL-2.0-or-later
// AJM's process-local context and module lifecycle, adapted from the pinned
// runtime's src/runtime_ajm.c. Decoder batches are separate guest imports.
#define AJM_ERROR(code) ((int32_t)(UINT32_C(0x80930000) + (code)))
#define AJM_SLOT_LIMIT 0x4000u
typedef struct BbSwitchAjmInstance {
    uint32_t handle, codec_flags;
    uint8_t channels_hint, format, gapless_loop;
} BbSwitchAjmInstance;
static pthread_mutex_t ajm_lock = PTHREAD_MUTEX_INITIALIZER;

static BbSwitchAjmContext *ajm_context(uint32_t id)
{
    if (!id || id > sizeof(active->ajm_contexts) / sizeof(active->ajm_contexts[0])) return NULL;
    BbSwitchAjmContext *ctx = &active->ajm_contexts[id - 1];
    return ctx->in_use ? ctx : NULL;
}

static int32_t ajm_initialize(int64_t reserved, void *out)
{
    if (reserved || !guest_readable((uintptr_t)out, sizeof(uint32_t))) return AJM_ERROR(5);
    pthread_mutex_lock(&ajm_lock);
    int32_t result = AJM_ERROR(7);
    for (size_t i = 0; i < sizeof(active->ajm_contexts) / sizeof(active->ajm_contexts[0]); ++i) {
        if (active->ajm_contexts[i].in_use) continue;
        active->ajm_contexts[i] = (BbSwitchAjmContext){.in_use = 1, .first_free = 1};
        uint32_t id = (uint32_t)i + 1;
        memcpy(out, &id, sizeof(id));
        result = 0;
        break;
    }
    pthread_mutex_unlock(&ajm_lock);
    if (!result) note_write(out, sizeof(uint32_t));
    return result;
}

static int32_t ajm_finalize(uint32_t id)
{
    pthread_mutex_lock(&ajm_lock);
    BbSwitchAjmContext *ctx = ajm_context(id);
    int32_t result = AJM_ERROR(2);
    if (ctx) {
        free(ctx->instances);
        memset(ctx, 0, sizeof(*ctx));
        result = 0;
    }
    pthread_mutex_unlock(&ajm_lock);
    return result;
}

static int32_t ajm_module_register(uint32_t id, uint32_t codec, int64_t reserved)
{
    if (reserved || codec >= 24) return AJM_ERROR(5);
    pthread_mutex_lock(&ajm_lock);
    BbSwitchAjmContext *ctx = ajm_context(id);
    int32_t result = AJM_ERROR(2);
    if (ctx) {
        uint32_t bit = UINT32_C(1) << codec;
        result = (ctx->modules & bit) ? AJM_ERROR(9) : 0;
        ctx->modules |= bit;
    }
    pthread_mutex_unlock(&ajm_lock);
    return result;
}

static int32_t ajm_module_unregister(uint32_t id, uint32_t codec)
{
    pthread_mutex_lock(&ajm_lock);
    BbSwitchAjmContext *ctx = ajm_context(id);
    int32_t result = AJM_ERROR(2);
    if (ctx) {
        result = AJM_ERROR(5);
        if (codec < 24) {
            uint32_t bit = UINT32_C(1) << codec;
            result = (ctx->modules & bit) ? 0 : AJM_ERROR(10);
            ctx->modules &= ~bit;
        }
    }
    pthread_mutex_unlock(&ajm_lock);
    return result;
}

static int32_t ajm_instance_create(uint32_t id, uint32_t codec, uint64_t flags, void *out)
{
    if (codec >= 24 || !guest_readable((uintptr_t)out, sizeof(uint32_t))) return AJM_ERROR(5);
    if (!(flags & 7)) return AJM_ERROR(11);
    if (codec != 1) stop("STOP AJM instance codec requires a decoder beyond ATRAC9\n", 21);
    pthread_mutex_lock(&ajm_lock);
    BbSwitchAjmContext *ctx = ajm_context(id);
    int32_t result = AJM_ERROR(2);
    if (!ctx) goto done;
    result = AJM_ERROR(10);
    if (!(ctx->modules & (UINT32_C(1) << codec))) goto done;
    unsigned format = (unsigned)((flags >> 7) & 7);
    result = AJM_ERROR(5);
    if (format > 2) goto done;
    unsigned slot = ctx->first_free;
    result = AJM_ERROR(7);
    if (slot >= AJM_SLOT_LIMIT) goto done;
    if (slot >= ctx->capacity) {
        unsigned capacity = ctx->capacity ? ctx->capacity * 2 : 16;
        BbSwitchAjmInstance *p = realloc(ctx->instances, capacity * sizeof(*p));
        if (!p) goto done;
        memset(p + ctx->capacity, 0, (capacity - ctx->capacity) * sizeof(*p));
        ctx->instances = p;
        ctx->capacity = capacity;
    }
    uint32_t handle = slot | (codec << 14);
    ctx->instances[slot] = (BbSwitchAjmInstance){
        .handle = handle, .codec_flags = (uint32_t)(flags >> 32),
        .channels_hint = (flags >> 3) & 15, .format = (uint8_t)format,
        .gapless_loop = (flags >> 10) & 1
    };
    do { ++ctx->first_free; }
    while (ctx->first_free < ctx->capacity && ctx->instances[ctx->first_free].handle);
    memcpy(out, &handle, sizeof(handle));
    result = 0;
done:
    pthread_mutex_unlock(&ajm_lock);
    if (!result) note_write(out, sizeof(uint32_t));
    return result;
}

static int32_t ajm_instance_destroy(uint32_t id, uint32_t handle)
{
    pthread_mutex_lock(&ajm_lock);
    BbSwitchAjmContext *ctx = ajm_context(id);
    int32_t result = AJM_ERROR(2);
    if (ctx) {
        unsigned slot = handle & (AJM_SLOT_LIMIT - 1);
        result = AJM_ERROR(3);
        if (slot && slot < ctx->capacity && ctx->instances[slot].handle == handle) {
            ctx->instances[slot] = (BbSwitchAjmInstance){0};
            if (slot < ctx->first_free) ctx->first_free = slot;
            result = 0;
        }
    }
    pthread_mutex_unlock(&ajm_lock);
    return result;
}
