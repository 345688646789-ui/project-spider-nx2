// SPDX-License-Identifier: GPL-2.0-or-later
// PlayGo for a complete, unpacked local installation. The mounted package
// declares its own chunk count in the little-endian PLGO header.
#define PG_ERROR(n) ((int32_t)(UINT32_C(0x80b20000) + (n)))
static pthread_mutex_t playgo_lock = PTHREAD_MUTEX_INITIALIZER;

static int32_t playgo_init(const void *params)
{
    struct { uint64_t buffer; uint32_t size, reserved; } input;
    if (!guest_readable((uintptr_t)params, sizeof(input))) return PG_ERROR(10);
    memcpy(&input, params, sizeof(input));
    if (!input.buffer) return PG_ERROR(10);
    if (input.size < 0x200000) return PG_ERROR(11);
    if (!guest_readable(input.buffer, input.size)) return PG_ERROR(10);
    pthread_mutex_lock(&playgo_lock);
    int32_t result = PG_ERROR(6);
    if (!active->playgo_chunks) {
        unsigned char header[20];
        FILE *f = active->playgo_path ? fopen(active->playgo_path, "rb") : NULL;
        result = PG_ERROR(14); // No readable installation manifest.
        if (f) {
            if (fread(header, 1, sizeof(header), f) == sizeof(header) &&
                memcmp(header, "plgo", 4) == 0 && fseek(f, 0, SEEK_END) == 0) {
                uint32_t declared_size = (uint32_t)header[16] | (uint32_t)header[17] << 8 |
                    (uint32_t)header[18] << 16 | (uint32_t)header[19] << 24;
                uint32_t count = header[10] | (uint32_t)header[11] << 8;
                if (count && declared_size >= sizeof(header) && ftell(f) == (long)declared_size) {
                    active->playgo_chunks = count;
                    result = 0;
                }
            }
            fclose(f);
        }
    }
    pthread_mutex_unlock(&playgo_lock);
    return result;
}

static int32_t playgo_open(int32_t *out, const void *param)
{
    if (!guest_readable((uintptr_t)out, sizeof(*out))) return PG_ERROR(10);
    if (param) return PG_ERROR(4);
    pthread_mutex_lock(&playgo_lock);
    int32_t result = PG_ERROR(5);
    if (active->playgo_chunks) {
        int32_t handle = 1;
        memcpy(out, &handle, sizeof(handle));
        active->playgo_open = 1;
        result = 0;
    }
    pthread_mutex_unlock(&playgo_lock);
    if (!result) note_write(out, sizeof(*out));
    return result;
}

static int32_t playgo_chunk_ids(int32_t handle, uint16_t *ids, uint32_t capacity, uint32_t *out)
{
    pthread_mutex_lock(&playgo_lock);
    uint32_t count = active->playgo_chunks;
    int valid = active->playgo_open && handle == 1;
    pthread_mutex_unlock(&playgo_lock);
    if (!valid) return PG_ERROR(9);
    if (!guest_readable((uintptr_t)out, sizeof(*out))) return PG_ERROR(10);
    if (ids) {
        if (!capacity) return PG_ERROR(11);
        if (count > capacity) count = capacity;
        if (!guest_readable((uintptr_t)ids, count * sizeof(*ids))) return PG_ERROR(10);
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t id = (uint16_t)i;
            memcpy((char *)ids + i * sizeof(id), &id, sizeof(id));
        }
        note_write(ids, count * sizeof(*ids));
    }
    memcpy(out, &count, sizeof(count));
    note_write(out, sizeof(count));
    return 0;
}

static int32_t playgo_get_locus(int32_t handle, const uint16_t *ids, uint32_t count, uint8_t *loci)
{
    pthread_mutex_lock(&playgo_lock);
    uint32_t chunks = active->playgo_chunks;
    int valid = active->playgo_open && handle == 1;
    pthread_mutex_unlock(&playgo_lock);
    if (!valid) return PG_ERROR(9);
    if (!ids || !loci) return PG_ERROR(10);
    if (!count) return PG_ERROR(11);
    if (!guest_readable((uintptr_t)ids, (size_t)count * sizeof(*ids)) ||
        !guest_readable((uintptr_t)loci, count)) return PG_ERROR(10);
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t id;
        memcpy(&id, (const char *)ids + (size_t)i * sizeof(id), sizeof(id));
        if (id >= chunks) return PG_ERROR(12);
    }
    memset(loci, 3, count); // LocalFast: extracted package content is mounted locally.
    note_write(loci, count);
    return 0;
}

static int32_t playgo_set_speed(int32_t handle, int32_t speed)
{
    pthread_mutex_lock(&playgo_lock);
    int32_t result = 0;
    if (!active->playgo_open || handle != 1) result = PG_ERROR(9);
    else if ((unsigned)speed > 2) result = PG_ERROR(4);
    else active->playgo_speed = speed;
    pthread_mutex_unlock(&playgo_lock);
    return result;
}
