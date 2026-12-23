// SPDX-License-Identifier: GPL-2.0-or-later
// The guarded batch holds guest mappings stable until the decoder has finished.
static _Thread_local int ajm_mapping_pinned;
static int ajm_span(const void *address, uint64_t bytes, int write)
{
    if (!bytes) return 1;
    if (!ajm_mapping_pinned) bb_gpu_memory_pin(guest_memory);
    int ok = (write
        ? bb_gpu_memory_map(guest_memory, (uintptr_t)address, bytes, 2)
        : bb_gpu_memory_map_allow_wo(guest_memory, (uintptr_t)address, bytes, 1)) != NULL;
    if (!ajm_mapping_pinned) bb_gpu_memory_unpin(guest_memory);
    return ok;
}
#define BB_AJM_CHECK_SPAN ajm_span



static int ajm_buffer_ok(const void *p, uint64_t size, int write)
{
    return size <= UINT32_MAX && BB_AJM_CHECK_SPAN(p, size, write);
}

static ABI int32_t checked_ajm_initialize(int64_t reserved, void *out)
{
    uint32_t result;
    if (!BB_AJM_CHECK_SPAN(out, sizeof(result), 1)) return ERR_INVALID_PARAMETER;
    int32_t rc = ajm_initialize(reserved, &result);
    if (!rc) memcpy(out, &result, sizeof(result));
    return rc;
}

static ABI int32_t checked_ajm_instance_create(uint32_t id, uint32_t codec, uint64_t flags, void *out)
{
    uint32_t result;
    if (!BB_AJM_CHECK_SPAN(out, sizeof(result), 1)) return ERR_INVALID_PARAMETER;
    int32_t rc = ajm_instance_create(id, codec, flags, &result);
    if (!rc) memcpy(out, &result, sizeof(result));
    return rc;
}

static ABI void *checked_job_control(void *dst, uint32_t instance, uint64_t flags, void *in,
    uint64_t in_size, void *out, uint64_t out_size, void *ret)
{
    size_t bytes = 2 * sizeof(Chunk) + (2u + (ret != NULL)) * sizeof(ChunkBuffer);
    if (!BB_AJM_CHECK_SPAN(dst, bytes, 1) || !ajm_buffer_ok(in, in_size, 0) ||
        !ajm_buffer_ok(out, out_size, 1)) return NULL;
    return job_control(dst, instance, flags, in, in_size, out, out_size, ret);
}

static ABI void *checked_job_run(void *dst, uint32_t instance, uint64_t flags, void *in,
    uint64_t in_size, void *out, uint64_t out_size, void *side, uint64_t side_size, void *ret)
{
    size_t bytes = 2 * sizeof(Chunk) + (3u + (ret != NULL)) * sizeof(ChunkBuffer);
    if (!BB_AJM_CHECK_SPAN(dst, bytes, 1) || !ajm_buffer_ok(in, in_size, 0) ||
        !ajm_buffer_ok(out, out_size, 1) || !ajm_buffer_ok(side, side_size, 1)) return NULL;
    return job_run(dst, instance, flags, in, in_size, out, out_size, side, side_size, ret);
}

static ABI void *checked_job_run_split(void *dst, uint32_t instance, uint64_t flags,
    const void *in, uint64_t nr_in, const void *out, uint64_t nr_out,
    void *side, uint64_t side_size, void *ret)
{
    // The pinned decoder accepts at most 16 chunks in each direction.
    AjmBuffer inputs[16], outputs[16];
    if (nr_in > 16 || nr_out > 16 || !BB_AJM_CHECK_SPAN(in, nr_in * sizeof(AjmBuffer), 0) ||
        !BB_AJM_CHECK_SPAN(out, nr_out * sizeof(AjmBuffer), 0) || !ajm_buffer_ok(side, side_size, 1))
        return NULL;
    size_t bytes = 2 * sizeof(Chunk) + (nr_in + nr_out + 1 + (ret != NULL)) * sizeof(ChunkBuffer);
    if (!BB_AJM_CHECK_SPAN(dst, bytes, 1)) return NULL;
    if (nr_in) memcpy(inputs, in, nr_in * sizeof(AjmBuffer));
    if (nr_out) memcpy(outputs, out, nr_out * sizeof(AjmBuffer));
    for (size_t i = 0; i < nr_in; ++i)
        if (!ajm_buffer_ok(inputs[i].address, inputs[i].size, 0)) return NULL;
    for (size_t i = 0; i < nr_out; ++i)
        if (!ajm_buffer_ok(outputs[i].address, outputs[i].size, 1)) return NULL;
    return job_run_split(dst, instance, flags, inputs, nr_in, outputs, nr_out, side, side_size, ret);
}

static ABI void *checked_job_inline(void *dst, const void *in, uint64_t size, void *address)
{
    if (size > UINT32_MAX - 7u) return NULL;
    uint64_t padded = (size + 7u) & ~UINT64_C(7);
    if (!BB_AJM_CHECK_SPAN(dst, sizeof(Chunk) + padded, 1) || !BB_AJM_CHECK_SPAN(in, size, 0) ||
        (address && !BB_AJM_CHECK_SPAN(address, sizeof(void *), 1))) return NULL;
    const void *result;
    void *end = job_inline(dst, size ? in : dst, size, &result);
    if (address) memcpy(address, &result, sizeof(result));
    return end;
}

// Inspect the exact bytes the runtime will execute. A guest can build these
// packets directly and may reuse its own staging memory after submission.
static int ajm_checked_job(const unsigned char *body, uint32_t size)
{
    int have_flags = 0, inputs = 0, outputs = 0;
    for (size_t at = 0; at < size;) {
        if (size - at < sizeof(Chunk)) return 0;
        Chunk head;
        memcpy(&head, body + at, sizeof(head));
        uint32_t kind = ident(head.word);
        if (kind == IDENT_CONTROL_FLAGS || kind == IDENT_RUN_FLAGS) {
            have_flags = 1;
            at += sizeof(head);
            continue;
        }
        if (size - at < sizeof(ChunkBuffer)) return 0;
        ChunkBuffer item;
        memcpy(&item, body + at, sizeof(item));
        at += sizeof(item);
        switch (kind) {
        case IDENT_INPUT_RUN:
            if (++inputs > 16) return 0;
            break;
        case IDENT_OUTPUT_RUN:
            if (++outputs > 16) return 0;
            break;
        case IDENT_RETURN_ADDRESS:
            continue; // Opaque diagnostic value, never dereferenced.
        case IDENT_INPUT_CONTROL:
        case IDENT_OUTPUT_CONTROL:
            break;
        default:
            return 0;
        }
        if (!BB_AJM_CHECK_SPAN(item.address, item.size,
                kind == IDENT_OUTPUT_RUN || kind == IDENT_OUTPUT_CONTROL)) return 0;
    }
    return have_flags;
}

static ABI int32_t checked_ajm_batch_start(uint32_t id, unsigned char *guest, uint32_t size,
    int priority, void *error, void *out)
{
    if (size & 7u) return ERR_MALFORMED_BATCH;
    {
        int ok_guest = BB_AJM_CHECK_SPAN(guest, size, 0);
        int ok_out = BB_AJM_CHECK_SPAN(out, sizeof(uint32_t), 1);
        int ok_err = !error || BB_AJM_CHECK_SPAN(error, sizeof(BatchError), 1);
        if (!ok_guest || !ok_out || !ok_err) {
            static unsigned ajm_invalid_logged = 0;
            if (ajm_invalid_logged < 10) {
                ajm_invalid_logged++;
                fprintf(stderr,
                        "v32: sceAjmBatchStartBuffer INVALID_PARAMETER (#%u): id=%u guest=%p(size=%u ok=%d) out=%p(ok=%d) err=%p(ok=%d)\n",
                        ajm_invalid_logged, id, (void *)guest, size, ok_guest, out, ok_out, error, ok_err);
            }
            return ERR_INVALID_PARAMETER;
        }
    }
    // runtime_heap.h routes ordinary malloc to guest-addressable low storage.
    // Keep this immutable descriptor snapshot in host-owned memory instead.
    unsigned char *copy = (malloc)(size ? size : 1);
    if (!copy) return ERR_OUT_OF_RESOURCES;
    if (size) memcpy(copy, guest, size);
    BatchError detail = {0};
    uint32_t result;
    int32_t rc = ERR_MALFORMED_BATCH;
    for (size_t at = 0; at < size;) {
        Chunk chunk;
        memcpy(&chunk, copy + at, sizeof(chunk)); // at and size are multiples of eight.
        size_t body = at + sizeof(chunk);
        if (chunk.size & 7u || chunk.size > size - body ||
            (ident(chunk.word) != IDENT_INLINE &&
             (ident(chunk.word) != IDENT_JOB || !ajm_checked_job(copy + body, chunk.size)))) {
            detail.error_code = rc;
            detail.job_address = guest + at;
            detail.command_offset = (uint32_t)at;
            goto done;
        }
        at = body + chunk.size;
    }
    rc = ajm_batch_start(id, copy, size, priority, &detail, &result);
    if (detail.job_address) {
        uintptr_t p = (uintptr_t)detail.job_address, start = (uintptr_t)copy;
        detail.job_address = (p >= start && p - start < size) ? guest + (p - start) : NULL;
    }
done:
    (free)(copy);
    if (detail.error_code && error) memcpy(error, &detail, sizeof(detail));
    if (!rc) {
        memcpy(out, &result, sizeof(result));
        static unsigned ajm_ok_logged = 0;
        if (ajm_ok_logged < 5) {
            ajm_ok_logged++;
            fprintf(stderr,
                    "v32: sceAjmBatchStartBuffer OK (#%u): id=%u guest=%p(size=%u) batch_id=%u\n",
                    ajm_ok_logged, id, (void *)guest, size, result);
        }
    } else {
        static unsigned ajm_err_logged = 0;
        if (ajm_err_logged < 5) {
            ajm_err_logged++;
            fprintf(stderr,
                    "v32: sceAjmBatchStartBuffer rc=0x%08x (#%u): id=%u guest=%p(size=%u) detail=0x%08x\n",
                    (unsigned)rc, ajm_err_logged, id, (void *)guest, size, (unsigned)detail.error_code);
        }
    }
    return rc;
}

// These definitions only remap the following public export table.
static int32_t pinned_ajm_batch_start(uint32_t id, unsigned char *guest, uint32_t bytes,
                                     int priority, void *error, void *out)
{
    bb_gpu_memory_pin(guest_memory);
    ajm_mapping_pinned = 1;
    int32_t rc = checked_ajm_batch_start(id, guest, bytes, priority, error, out);
    ajm_mapping_pinned = 0;
    bb_gpu_memory_unpin(guest_memory);
    return rc;
}

#define ajm_initialize checked_ajm_initialize
#define ajm_instance_create checked_ajm_instance_create
#define job_control checked_job_control
#define job_run checked_job_run
#define job_run_split checked_job_run_split
#define job_inline checked_job_inline
#define ajm_batch_start pinned_ajm_batch_start
