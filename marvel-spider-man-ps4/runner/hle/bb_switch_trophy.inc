// SPDX-License-Identifier: GPL-2.0-or-later
// Local trophy service registration. Reads the application's service-label
// binding and TRP directory; no trophy has been earned by registering it.
#define TROPHY_ERROR(n) ((int32_t)(UINT32_C(0x80551600) + (n)))
#include <ctype.h>
#include <sys/stat.h>
static pthread_mutex_t trophy_lock = PTHREAD_MUTEX_INITIALIZER;

static int32_t trophy_create_context(void *out, int32_t user, uint32_t label, uint64_t options)
{
    if (options || !guest_readable((uintptr_t)out, 4)) return TROPHY_ERROR(4);
    if (user != LOCAL_USER_ID) return TROPHY_ERROR(0x25);
    pthread_mutex_lock(&trophy_lock);
    int32_t id = 0, result = TROPHY_ERROR(0x23);
    for (int i = 0; i < 8; ++i) {
        BbSwitchTrophyContext *ctx = &active->trophies[i];
        if (!ctx->live) { if (!id) id = i + 1; }
        else if (ctx->user == user && ctx->label == label) {
            result = TROPHY_ERROR(0x13);
            id = 0;
            break;
        }
    }
    if (id) {
        active->trophies[id - 1] = (BbSwitchTrophyContext){.user=user, .label=label, .live=1};
        memcpy(out, &id, sizeof(id));
        result = 0;
    }
    pthread_mutex_unlock(&trophy_lock);
    if (!result) note_write(out, sizeof(id));
    return result;
}

static int32_t trophy_destroy_context(int32_t id)
{
    pthread_mutex_lock(&trophy_lock);
    int32_t result = TROPHY_ERROR(9);
    if (id >= 1 && id <= 8 && active->trophies[id-1].live) {
        free(active->trophies[id-1].list);
        active->trophies[id-1] = (BbSwitchTrophyContext){0};
        result = 0;
    }
    pthread_mutex_unlock(&trophy_lock);
    return result;
}

static int32_t trophy_create_handle(void *out)
{
    if (!guest_readable((uintptr_t)out, 4)) return TROPHY_ERROR(4);
    pthread_mutex_lock(&trophy_lock);
    int32_t result = TROPHY_ERROR(0x24);
    for (int32_t id = 1; id <= 4; ++id) {
        if (active->trophy_handles[id-1]) continue;
        active->trophy_handles[id-1] = 1;
        memcpy(out, &id, sizeof(id));
        result = 0;
        break;
    }
    pthread_mutex_unlock(&trophy_lock);
    if (!result) note_write(out, 4);
    return result;
}

static int32_t trophy_destroy_handle(int32_t id)
{
    pthread_mutex_lock(&trophy_lock);
    int32_t result = TROPHY_ERROR(8);
    if (id >= 1 && id <= 4 && active->trophy_handles[id-1]) {
        active->trophy_handles[id-1] = 0;
        result = 0;
    }
    pthread_mutex_unlock(&trophy_lock);
    return result;
}

static uint64_t trophy_be(const unsigned char *p, size_t n)
{
    uint64_t value = 0;
    while (n--) value = (value << 8) | *p++;
    return value;
}

// npbind.dat tags enumerate communication IDs in service-label order.
static int trophy_binding(FILE *f, uint32_t label, char id[14])
{
    unsigned char head[4];
    if (fseek(f, 0x80, SEEK_SET)) return 0;
    while (fread(head, 1, 4, f) == 4) {
        unsigned tag = (unsigned)trophy_be(head, 2), size = (unsigned)trophy_be(head + 2, 2);
        if (tag == 0x10 && size && label-- == 0) {
            if (size < 12 || fread(id, 1, 12, f) != 12) return 0;
            id[12] = '\0';
            return memcmp(id, "NPWR", 4) == 0;
        }
        if (fseek(f, size, SEEK_CUR)) break;
    }
    return 0;
}

static int trophy_archive(FILE *file)
{
    unsigned char head[96], entry[64];
    if (fseek(file, 0, SEEK_END)) return 0;
    long end = ftell(file);
    if (end < 96 || fseek(file, 0, SEEK_SET) || fread(head, 1, sizeof(head), file) != sizeof(head)) return 0;
    uint64_t bytes = (uint64_t)end, count = trophy_be(head + 16, 4);
    if (trophy_be(head, 4) != UINT32_C(0xdca24d00) || trophy_be(head+4, 4) != 3 ||
        trophy_be(head+8, 8) != bytes || trophy_be(head+20, 4) != sizeof(entry) ||
        count > (bytes - sizeof(head)) / sizeof(entry)) return 0;
    int catalog = 0;
    uint64_t data_start = sizeof(head) + count * sizeof(entry);
    for (uint64_t i = 0; i < count; ++i) {
        if (fread(entry, 1, sizeof(entry), file) != sizeof(entry) || !memchr(entry, 0, 32)) return 0;
        uint64_t offset = trophy_be(entry + 32, 8), size = trophy_be(entry + 40, 8);
        if (offset < data_start || offset > bytes || size > bytes - offset) return 0;
        if (!strcmp((const char *)entry, "TROPCONF.ESFM") && size) catalog = 1;
    }
    return catalog;
}

// ---- Kept unlocks, the trophy list (with the player's key) and the popup ----

/// The decrypted trophy list: one entry per id (SCE_NP_TROPHY_FLAG_SETSIZE).
typedef struct {
    uint8_t present, grade, hidden;
    int16_t pid, gid;     ///< pid: the platinum it counts toward (-1: none, as DLC trophies)
    char name[128];
    char detail[256];     ///< what it asks for (the in-game menu's Trophies page)
} TrophyEntry;
typedef struct {
    int32_t platinum;     ///< its id, -1 when the list has none
    unsigned count;
    TrophyEntry trophies[128];
} TrophyList;

/// What a popup and the log say about one unlock (copied out of the context under the lock).
typedef struct {
    int32_t id, grade;
    unsigned label;
    char name[128];
} TrophyNote;

static int trophy_is_unlocked(const BbSwitchTrophyContext *ctx, int32_t trophy)
{
    return (ctx->unlocked[trophy / 32] >> (trophy % 32)) & 1;
}

static void trophy_mark(BbSwitchTrophyContext *ctx, int32_t trophy)
{
    ctx->unlocked[trophy / 32] |= UINT32_C(1) << (trophy % 32);
}

static int trophy_save_path(const BbSwitchTrophyContext *ctx, char *path, size_t size)
{
    const char *dir = active->trophy_save_dir;
    return dir && ctx->communication_id[0] &&
           snprintf(path, size, "%s/%s.txt", dir, ctx->communication_id) < (int)size;
}

/// The unlocks kept from earlier sessions: one "id unix-time" a line.
static void trophy_load(BbSwitchTrophyContext *ctx)
{
    char path[1024], line[64];
    if (!trophy_save_path(ctx, path, sizeof(path))) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *end = NULL;
        const long trophy = strtol(line, &end, 10);
        if (end != line && trophy >= 0 && trophy < 128) trophy_mark(ctx, (int32_t)trophy);
    }
    fclose(f);
}

/// Keeps one unlock (appended: a line cut short by power loss is skipped when read).
static void trophy_store(const BbSwitchTrophyContext *ctx, int32_t trophy)
{
    char path[1024];
    if (!trophy_save_path(ctx, path, sizeof(path))) return;
    mkdir(active->trophy_save_dir, 0777);
    FILE *f = fopen(path, "ab");
    if (!f) return;
    fprintf(f, "%d %lld\n", (int)trophy, (long long)time(NULL));
    fclose(f);
}

/// The entry `name` of the archive: its offset, size and flag (0 plain, 3 encrypted).
static int trophy_entry(FILE *f, const char *name, uint64_t *offset, uint64_t *size, uint32_t *flag)
{
    unsigned char head[96], entry[64];
    if (fseek(f, 0, SEEK_SET) || fread(head, 1, sizeof(head), f) != sizeof(head) ||
        trophy_be(head, 4) != UINT32_C(0xdca24d00)) return 0;
    const uint64_t count = trophy_be(head + 16, 4), stride = trophy_be(head + 20, 4);
    if (stride < sizeof(entry) || count > 4096) return 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (fseek(f, (long)(sizeof(head) + i * stride), SEEK_SET) ||
            fread(entry, 1, sizeof(entry), f) != sizeof(entry)) return 0;
        if (!memchr(entry, 0, 32) || strcmp((const char *)entry, name)) continue;
        *offset = trophy_be(entry + 32, 8);
        *size = trophy_be(entry + 40, 8);
        *flag = (uint32_t)trophy_be(entry + 48, 4);
        return 1;
    }
    return 0;
}

/// An entry of the context's archive (sce_sys/trophy/trophyNN.trp), read whole; NULL if missing.
static unsigned char *trophy_read(unsigned label, const char *name, size_t *size_out, uint32_t *flag_out)
{
    char path[1024];
    const char *root = active->trophy_root;
    if (!root || snprintf(path, sizeof(path), "%s/trophy/trophy%02u.trp", root, label) >= (int)sizeof(path))
        return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint64_t offset = 0, size = 0;
    uint32_t flag = 0;
    unsigned char *data = NULL;
    if (trophy_entry(f, name, &offset, &size, &flag) && size && size <= (16u << 20) &&
        !fseek(f, (long)offset, SEEK_SET) && (data = malloc((size_t)size + 1))) {
        if (fread(data, 1, (size_t)size, f) != size) {
            free(data);
            data = NULL;
        } else {
            data[size] = 0;
            *size_out = (size_t)size;
            *flag_out = flag;
        }
    }
    fclose(f);
    return data;
}

#if defined(__SWITCH__)
static int trophy_aes(int encrypt, const uint8_t key[16], const uint8_t iv[16], const void *in,
                      void *out, size_t size)
{
    Aes128CbcContext aes;
    aes128CbcContextCreate(&aes, key, iv, encrypt != 0);
    const size_t done = encrypt ? aes128CbcEncrypt(&aes, out, in, size)
                                : aes128CbcDecrypt(&aes, out, in, size);
    return done == size ? 0 : -1;
}
#elif defined(__APPLE__)
#include <CommonCrypto/CommonCryptor.h>
static int trophy_aes(int encrypt, const uint8_t key[16], const uint8_t iv[16], const void *in,
                      void *out, size_t size)
{
    size_t moved = 0;
    return CCCrypt(encrypt ? kCCEncrypt : kCCDecrypt, kCCAlgorithmAES, 0, key, 16, iv, in, size,
                   out, size, &moved) == kCCSuccess && moved == size ? 0 : -1;
}
#else
static int trophy_aes(int encrypt, const uint8_t key[16], const uint8_t iv[16], const void *in,
                      void *out, size_t size)
{
    (void)encrypt; (void)key; (void)iv; (void)in; (void)out; (void)size;
    return -1; // no AES here: no names
}
#endif

/// An encrypted list (ESFM) as text, as shadPS4 decrypts it: the title's key is the player's
/// trophy key encrypting the communication ID (zero-padded to 16 bytes, zero IV); the entry is a
/// 16-byte IV, then AES-128-CBC data, padded after the last '>'. NULL when it is not a list
/// (a wrong key).
static char *trophy_decrypt(const char *communication_id, const unsigned char *data, size_t size)
{
    if (size < 32) return NULL;
    uint8_t padded[16] = {0}, zero[16] = {0}, title_key[16];
    memcpy(padded, communication_id, strnlen(communication_id, sizeof(padded)));
    if (trophy_aes(1, active->trophy_key, zero, padded, title_key, sizeof(title_key))) return NULL;
    const size_t n = (size - 16) & ~(size_t)15;
    char *text = malloc(n + 1);
    if (!text) return NULL;
    if (trophy_aes(0, title_key, data, data + 16, text, n)) {
        free(text);
        return NULL;
    }
    text[n] = 0;
    for (size_t i = n; i-- > 0;) {
        if (text[i] == '>') {
            text[i + 1] = 0;
            break;
        }
    }
    if (!strstr(text, "<trophyconf")) {
        free(text);
        return NULL;
    }
    return text;
}

/// The value of attribute `name` in the tag [tag, end): 1 when present.
static int trophy_attr(const char *tag, const char *end, const char *name, char *out, size_t size)
{
    const size_t n = strlen(name);
    for (const char *p = tag + 1; p + n + 2 < end; ++p) {
        if (!isspace((unsigned char)p[-1]) || strncmp(p, name, n) || p[n] != '=' ||
            (p[n + 1] != '"' && p[n + 1] != '\'')) continue;
        const char *value = p + n + 2, *close = memchr(value, p[n + 1], (size_t)(end - value));
        if (!close) return 0;
        size_t len = (size_t)(close - value);
        if (len >= size) len = size - 1;
        memcpy(out, value, len);
        out[len] = 0;
        return 1;
    }
    return 0;
}

static size_t trophy_utf8(uint32_t c, char *out)
{
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) { out[0] = (char)(0xc0 | c >> 6); out[1] = (char)(0x80 | (c & 0x3f)); return 2; }
    if (c < 0x10000) {
        out[0] = (char)(0xe0 | c >> 12); out[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        out[2] = (char)(0x80 | (c & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | c >> 18); out[1] = (char)(0x80 | ((c >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3f)); out[3] = (char)(0x80 | (c & 0x3f));
    return 4;
}

/// XML text [s, end) with its entities replaced and its ends trimmed.
static void trophy_text(const char *s, const char *end, char *out, size_t size)
{
    static const struct { const char *name; char c; } named[] = {
        {"amp;", '&'}, {"lt;", '<'}, {"gt;", '>'}, {"quot;", '"'}, {"apos;", '\''}};
    while (s < end && isspace((unsigned char)*s)) ++s;
    while (end > s && isspace((unsigned char)end[-1])) --end;
    size_t n = 0;
    while (s < end && n + 5 < size) {
        if (*s != '&') { out[n++] = *s++; continue; }
        const char *semi = memchr(s, ';', (size_t)(end - s));
        size_t i = 0;
        for (; semi && i < sizeof(named) / sizeof(named[0]); ++i) {
            const size_t len = strlen(named[i].name);
            if ((size_t)(end - s - 1) >= len && !strncmp(s + 1, named[i].name, len)) {
                out[n++] = named[i].c;
                s += 1 + len;
                break;
            }
        }
        if (semi && i < sizeof(named) / sizeof(named[0])) continue;
        if (semi && s[1] == '#') {
            const uint32_t c = s[2] == 'x' || s[2] == 'X' ? (uint32_t)strtoul(s + 3, NULL, 16)
                                                            : (uint32_t)strtoul(s + 2, NULL, 10);
            if (c && c < 0x110000) n += trophy_utf8(c, out + n);
            s = semi + 1;
            continue;
        }
        out[n++] = *s++;
    }
    out[n] = 0;
}

/// The trophies of a decrypted list (TROP.XML: id, ttype, pid, gid, hidden, name).
static TrophyList *trophy_parse(const char *xml)
{
    TrophyList *list = calloc(1, sizeof(*list));
    if (!list) return NULL;
    list->platinum = -1;
    for (const char *p = strstr(xml, "<trophy"); p; p = strstr(p + 1, "<trophy")) {
        if (!isspace((unsigned char)p[7])) continue; // <trophyconf, <trophyset-version
        const char *end = strchr(p, '>');
        if (!end) break;
        char value[16];
        if (!trophy_attr(p, end, "id", value, sizeof(value))) continue;
        const long id = strtol(value, NULL, 10);
        if (id < 0 || id >= 128) continue;
        TrophyEntry *t = &list->trophies[id];
        t->present = 1;
        t->pid = trophy_attr(p, end, "pid", value, sizeof(value)) ? (int16_t)strtol(value, NULL, 10) : -1;
        t->gid = trophy_attr(p, end, "gid", value, sizeof(value)) ? (int16_t)strtol(value, NULL, 10) : -1;
        t->hidden = trophy_attr(p, end, "hidden", value, sizeof(value)) && !strcmp(value, "yes");
        if (trophy_attr(p, end, "ttype", value, sizeof(value))) {
            const char *grades = "PGSB", *g = strchr(grades, value[0]);
            t->grade = g && value[0] ? (uint8_t)(g - grades + 1) : 0;
        }
        if (t->grade == 1) list->platinum = (int32_t)id;
        const char *close = strstr(end, "</trophy>"), *name = strstr(end, "<name>");
        if (name && (!close || name < close)) {
            const char *name_end = strstr(name, "</name>");
            if (name_end) trophy_text(name + 6, name_end, t->name, sizeof(t->name));
        }
        const char *detail = strstr(end, "<detail>");
        if (detail && (!close || detail < close)) {
            const char *detail_end = strstr(detail, "</detail>");
            if (detail_end) trophy_text(detail + 8, detail_end, t->detail, sizeof(t->detail));
        }
        ++list->count;
    }
    if (!list->count) {
        free(list);
        return NULL;
    }
    return list;
}

/// With the player's key: the list in the game's language (TROP_NN, else TROP), into ctx->list.
static void trophy_open_list(BbSwitchTrophyContext *ctx)
{
    unsigned have = 0;
    for (int i = 0; i < 128; ++i) have += trophy_is_unlocked(ctx, i);
    char message[200];
    if (!active->trophy_key_set) {
        snprintf(message, sizeof(message), "Trophies: %u unlocked so far (%s); names, grades and the "
                 "platinum need config.ini's trophy_key\n", have, ctx->communication_id);
        diagnostic(message);
        return;
    }
    const char *language = getenv("BB_LANGUAGE");
    char name[32];
    snprintf(name, sizeof(name), "TROP_%02d.ESFM", language ? atoi(language) : 1);
    size_t size = 0;
    uint32_t flag = 0;
    unsigned char *data = trophy_read(ctx->label, name, &size, &flag);
    if (!data) data = trophy_read(ctx->label, "TROP.ESFM", &size, &flag);
    char *xml = data && flag == 3 ? trophy_decrypt(ctx->communication_id, data, size) : NULL;
    free(data);
    TrophyList *list = xml ? trophy_parse(xml) : NULL;
    free(xml);
    free(ctx->list);
    ctx->list = list;
    if (!list) {
        snprintf(message, sizeof(message), "Trophies: %u unlocked so far (%s); config.ini's trophy_key "
                 "did not decrypt the trophy list (a different key?): no names or platinum\n",
                 have, ctx->communication_id);
    } else {
        unsigned listed = 0;
        for (int i = 0; i < 128; ++i) listed += list->trophies[i].present && trophy_is_unlocked(ctx, i);
        snprintf(message, sizeof(message), "Trophies: %u of %u unlocked (%s); names and the platinum "
                 "from the trophy key\n", listed, list->count, ctx->communication_id);
    }
    diagnostic(message);
}

/// A note for the popup and the log (under the lock).
static TrophyNote trophy_note(const BbSwitchTrophyContext *ctx, int32_t trophy)
{
    TrophyNote note = {.id = trophy, .label = ctx->label};
    const TrophyList *list = ctx->list;
    if (list && list->trophies[trophy].present) {
        note.grade = list->trophies[trophy].grade;
        memcpy(note.name, list->trophies[trophy].name, sizeof(note.name));
    }
    return note;
}

/// The platinum, once every trophy that counts toward it is unlocked (as a PS4 does): unlocked,
/// kept and returned as a note; id -1 otherwise.
static TrophyNote trophy_check_platinum(BbSwitchTrophyContext *ctx)
{
    TrophyNote none = {.id = -1};
    const TrophyList *list = ctx->list;
    if (!list || list->platinum < 0 || trophy_is_unlocked(ctx, list->platinum)) return none;
    unsigned counted = 0;
    for (int32_t i = 0; i < 128; ++i) {
        const TrophyEntry *t = &list->trophies[i];
        if (!t->present || t->grade == 1 || t->pid != list->platinum) continue;
        if (!trophy_is_unlocked(ctx, i)) return none;
        ++counted;
    }
    if (!counted) return none;
    trophy_mark(ctx, list->platinum);
    trophy_store(ctx, list->platinum);
    return trophy_note(ctx, list->platinum);
}

/// Logs an unlock and hands it to the popup with its icon (outside the lock: reads the archive).
static void trophy_announce(const TrophyNote *note)
{
    static const char *const grades[] = {"", " (platinum)", " (gold)", " (silver)", " (bronze)"};
    char message[256];
    snprintf(message, sizeof(message), "Trophy %d unlocked%s%s%s\n", (int)note->id,
             note->name[0] ? ": " : "", note->name, grades[note->grade <= 4 ? note->grade : 0]);
    diagnostic(message);
    if (!active->trophy_unlocked) return;
    char entry[32];
    snprintf(entry, sizeof(entry), "TROP%03d.PNG", (int)note->id);
    size_t size = 0;
    uint32_t flag = 0;
    unsigned char *icon = trophy_read(note->label, entry, &size, &flag);
    if (icon && flag != 0) { // only plain icons
        free(icon);
        icon = NULL;
        size = 0;
    }
    const BbSwitchTrophyUnlock unlock = {
        .id = note->id, .grade = note->grade, .name = note->name[0] ? note->name : NULL,
        .icon = icon, .icon_size = icon ? size : 0};
    active->trophy_unlocked(&unlock, active->opaque);
    free(icon);
}

static int32_t trophy_register_context(int32_t id, int32_t handle, uint64_t options)
{
    if (options) return TROPHY_ERROR(4);
    TrophyNote platinum = {.id = -1};
    pthread_mutex_lock(&trophy_lock);
    int32_t result = TROPHY_ERROR(9);
    if (id < 1 || id > 8 || !active->trophies[id-1].live) goto done;
    BbSwitchTrophyContext *ctx = &active->trophies[id-1];
    result = TROPHY_ERROR(8);
    if (handle < 1 || handle > 4 || !active->trophy_handles[handle-1]) goto done;
    result = TROPHY_ERROR(0x10);
    if (ctx->registered) goto done;
    char path[1024], binding[14] = {0};
    const char *root = active->trophy_root;
    result = (int32_t)0x8055060a; // Service label has no NP communication ID.
    if (!root || snprintf(path, sizeof(path), "%s/npbind.dat", root) >= (int)sizeof(path)) goto done;
    FILE *file = fopen(path, "rb");
    if (!file) goto done;
    int found = trophy_binding(file, ctx->label, binding);
    fclose(file);
    if (!found) goto done;
    result = TROPHY_ERROR(0x16);
    if (snprintf(path, sizeof(path), "%s/trophy/trophy%02u.trp", root, ctx->label) >= (int)sizeof(path)) goto done;
    file = fopen(path, "rb");
    if (!file) goto done;
    found = trophy_archive(file);
    fclose(file);
    if (!found) goto done;
    memcpy(ctx->communication_id, binding, sizeof(binding));
    ctx->registered = 1;
    result = 0;
    // The trophies unlocked in earlier sessions, and the names with the player's key.
    trophy_load(ctx);
    trophy_open_list(ctx);
    platinum = trophy_check_platinum(ctx);
done:
    pthread_mutex_unlock(&trophy_lock);
    if (platinum.id >= 0) trophy_announce(&platinum); // a key added after the last trophy
    return result;
}


// A context and handle the game may use for trophies: TROPHY_ERROR codes when not.
static int32_t trophy_usable(int32_t id, int32_t handle)
{
    if (id < 1 || id > 8 || !active->trophies[id-1].live) return TROPHY_ERROR(9);
    if (handle < 1 || handle > 4 || !active->trophy_handles[handle-1]) return TROPHY_ERROR(8);
    return active->trophies[id-1].registered ? 0 : TROPHY_ERROR(0xf);
}

// sceNpTrophyUnlockTrophy. Unlocks are kept (user/trophies), a repeat answers "already unlocked"
// as a PS4 does, and each is shown in a popup. With the player's trophy key, ids are checked
// against the list and the platinum follows the last trophy that counts toward it (its id in
// *platinum).
static int32_t trophy_unlock(int32_t id, int32_t handle, int32_t trophy, void *platinum)
{
    if (!guest_readable((uintptr_t)platinum, 4)) return TROPHY_ERROR(4);
    if (trophy < 0 || trophy >= 128) return TROPHY_ERROR(0xa);
    TrophyNote note = {.id = -1}, platinum_note = {.id = -1};
    pthread_mutex_lock(&trophy_lock);
    int32_t result = trophy_usable(id, handle);
    if (!result) {
        BbSwitchTrophyContext *ctx = &active->trophies[id-1];
        const TrophyList *list = ctx->list;
        if (list && !list->trophies[trophy].present) result = TROPHY_ERROR(0xa);
        else if (list && trophy == list->platinum) result = TROPHY_ERROR(0xd);
        else if (trophy_is_unlocked(ctx, trophy)) result = TROPHY_ERROR(0xc);
        else {
            trophy_mark(ctx, trophy);
            trophy_store(ctx, trophy);
            note = trophy_note(ctx, trophy);
            platinum_note = trophy_check_platinum(ctx);
        }
    }
    pthread_mutex_unlock(&trophy_lock);
    if (result && result != TROPHY_ERROR(0xc)) return result;
    const int32_t earned = platinum_note.id; // -1: SCE_NP_TROPHY_INVALID_TROPHY_ID
    memcpy(platinum, &earned, sizeof(earned));
    note_write(platinum, sizeof(earned));
    if (note.id >= 0) trophy_announce(&note);
    if (platinum_note.id >= 0) trophy_announce(&platinum_note);
    return result;
}

// sceNpTrophyGetGameInfo and sceNpTrophyGetTrophyInfo: an error the game can handle (the PS4's
// for a damaged list), not a stop.
static int32_t trophy_info_missing(int32_t id, int32_t handle, const char *call)
{
    pthread_mutex_lock(&trophy_lock);
    const int32_t result = trophy_usable(id, handle);
    pthread_mutex_unlock(&trophy_lock);
    if (result) return result;
    static _Atomic int told;
    if (!told++) {
        char message[128];
        snprintf(message, sizeof(message), "%s: trophy details are not given to the game; answered "
                 "with an error\n", call);
        diagnostic(message);
    }
    return TROPHY_ERROR(0x11);
}

static int32_t trophy_game_info(int32_t id, int32_t handle, void *details, void *data)
{
    if (!details && !data) return TROPHY_ERROR(4);
    return trophy_info_missing(id, handle, "sceNpTrophyGetGameInfo");
}

static int32_t trophy_info(int32_t id, int32_t handle, int32_t trophy, void *details, void *data)
{
    if (!details && !data) return TROPHY_ERROR(4);
    if (trophy < 0 || trophy >= 128) return TROPHY_ERROR(0xa);
    return trophy_info_missing(id, handle, "sceNpTrophyGetTrophyInfo");
}

// ---- The in-game menu's Trophies page ----

/// The ids the archive has an icon for (TROPnnn.PNG): every trophy has one, so without the trophy
/// key they tell which trophies there are.
static void trophy_icon_ids(unsigned label, uint8_t present[128])
{
    char path[1024];
    const char *root = active->trophy_root;
    if (!root || snprintf(path, sizeof(path), "%s/trophy/trophy%02u.trp", root, label) >= (int)sizeof(path))
        return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    unsigned char head[96], entry[64];
    if (fread(head, 1, sizeof(head), f) == sizeof(head) && trophy_be(head, 4) == UINT32_C(0xdca24d00)) {
        const uint64_t count = trophy_be(head + 16, 4), stride = trophy_be(head + 20, 4);
        for (uint64_t i = 0; stride >= sizeof(entry) && count <= 4096 && i < count; ++i) {
            if (fseek(f, (long)(sizeof(head) + i * stride), SEEK_SET) ||
                fread(entry, 1, sizeof(entry), f) != sizeof(entry)) break;
            unsigned id = 0;
            char tail[8] = "";
            if (memchr(entry, 0, 32) && sscanf((const char *)entry, "TROP%3u.%7s", &id, tail) == 2 &&
                !strcmp(tail, "PNG") && id < 128)
                present[id] = 1;
        }
    }
    fclose(f);
}

size_t bb_switch_trophy_view(BbSwitchTrophyView *out, size_t max, int *named)
{
    *named = 0;
    if (!active || !out || !max) return 0;
    char communication_id[14] = "";
    uint32_t unlocked[4] = {0};
    unsigned label = 0;
    TrophyList *list = NULL;
    pthread_mutex_lock(&trophy_lock);
    for (int i = 0; i < 8; ++i) {
        const BbSwitchTrophyContext *ctx = &active->trophies[i];
        if (!ctx->live || !ctx->communication_id[0]) continue;
        memcpy(communication_id, ctx->communication_id, sizeof(communication_id));
        memcpy(unlocked, ctx->unlocked, sizeof(unlocked));
        label = ctx->label;
        if (ctx->list && (list = malloc(sizeof(*list)))) memcpy(list, ctx->list, sizeof(*list));
        break;
    }
    pthread_mutex_unlock(&trophy_lock);
    if (!communication_id[0]) return 0;
    // When each was unlocked: the save file's "id unix-time" lines (the first time counts).
    int64_t times[128] = {0};
    char path[1024], line[64];
    if (active->trophy_save_dir &&
        snprintf(path, sizeof(path), "%s/%s.txt", active->trophy_save_dir, communication_id) < (int)sizeof(path)) {
        FILE *f = fopen(path, "rb");
        while (f && fgets(line, sizeof(line), f)) {
            long id = -1;
            long long when = 0;
            if (sscanf(line, "%ld %lld", &id, &when) == 2 && id >= 0 && id < 128 && !times[id])
                times[id] = when;
        }
        if (f) fclose(f);
    }
    uint8_t present[128] = {0};
    if (list) {
        for (int i = 0; i < 128; ++i) present[i] = list->trophies[i].present;
        *named = 1;
    } else {
        trophy_icon_ids(label, present);
    }
    size_t n = 0;
    for (int i = 0; i < 128 && n < max; ++i) {
        const int is_unlocked = (unlocked[i / 32] >> (i % 32)) & 1;
        if (!present[i] && !is_unlocked) continue;
        BbSwitchTrophyView *v = &out[n++];
        memset(v, 0, sizeof(*v));
        v->id = i;
        v->unlocked = (uint8_t)is_unlocked;
        v->time = is_unlocked ? times[i] : 0;
        if (list && list->trophies[i].present) {
            const TrophyEntry *t = &list->trophies[i];
            v->grade = t->grade;
            v->hidden = t->hidden;
            memcpy(v->name, t->name, sizeof(v->name));
            memcpy(v->detail, t->detail, sizeof(v->detail));
        }
    }
    free(list);
    return n;
}

/// Trophy `id`'s icon (TROPnnn.PNG, plain icons only) from the live context's archive, for
/// the in-game menu's Trophies page: malloc'd PNG bytes and their size, or NULL.
unsigned char *bb_switch_trophy_icon(int32_t id, size_t *size)
{
    *size = 0;
    if (!active || id < 0 || id >= 128) return NULL;
    unsigned label = 0;
    int found = 0;
    pthread_mutex_lock(&trophy_lock);
    for (int i = 0; i < 8 && !found; ++i) {
        const BbSwitchTrophyContext *ctx = &active->trophies[i];
        if (!ctx->live || !ctx->communication_id[0]) continue;
        label = ctx->label;
        found = 1;
    }
    pthread_mutex_unlock(&trophy_lock);
    if (!found) return NULL;
    char entry[16];
    snprintf(entry, sizeof(entry), "TROP%03d.PNG", (int)id);
    uint32_t flag = 0;
    unsigned char *icon = trophy_read(label, entry, size, &flag);
    if (icon && flag != 0) { // only plain icons
        free(icon);
        icon = NULL;
    }
    if (!icon) *size = 0;
    return icon;
}
