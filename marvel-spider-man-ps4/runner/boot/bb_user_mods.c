// SPDX-License-Identifier: GPL-2.0-or-later
// The player's patches and cheats (see bb_user_mods.h).
#include "bb_user_mods.h"
#include "runtime_patches.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define EBOOT_BASE 0x400000ull

static const char *const BLOODBORNE_IDS[] = {"CUSA00900", "CUSA00207", "CUSA00208",
                                             "CUSA00299", "CUSA01363", "CUSA03179",
                                             "CUSA03173", "CUSA03014", "CUSA03023"};

// ---- a small JSON reader (the cheat files and enabled.json) ----

typedef enum { J_NULL, J_BOOL, J_NUMBER, J_STRING, J_ARRAY, J_OBJECT } JsonType;
typedef struct Json {
    JsonType type;
    char *text;          // J_STRING; J_NUMBER's spelling
    int truth;           // J_BOOL
    struct Json *items;  // J_ARRAY, J_OBJECT (values)
    char **keys;         // J_OBJECT
    size_t count;
} Json;

typedef struct { const char *p, *end; int depth; } JsonReader;

static void json_free(Json *j)
{
    if (!j)
        return;
    free(j->text);
    for (size_t i = 0; i < j->count; ++i) {
        json_free(&j->items[i]);
        if (j->keys)
            free(j->keys[i]);
    }
    free(j->items);
    free(j->keys);
    memset(j, 0, sizeof(*j));
}

static void skip_space(JsonReader *r)
{
    while (r->p < r->end && (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r'))
        ++r->p;
}

static void put_utf8(char **o, unsigned long c)
{
    if (c < 0x80) {
        *(*o)++ = (char)c;
    } else if (c < 0x800) {
        *(*o)++ = (char)(0xc0 | (c >> 6));
        *(*o)++ = (char)(0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
        *(*o)++ = (char)(0xe0 | (c >> 12));
        *(*o)++ = (char)(0x80 | ((c >> 6) & 0x3f));
        *(*o)++ = (char)(0x80 | (c & 0x3f));
    } else {
        *(*o)++ = (char)(0xf0 | (c >> 18));
        *(*o)++ = (char)(0x80 | ((c >> 12) & 0x3f));
        *(*o)++ = (char)(0x80 | ((c >> 6) & 0x3f));
        *(*o)++ = (char)(0x80 | (c & 0x3f));
    }
}

static int hex4(const char *p, unsigned long *out)
{
    unsigned long v = 0;
    for (int i = 0; i < 4; ++i) {
        if (!isxdigit((unsigned char)p[i]))
            return -1;
        v = v * 16 + (unsigned long)(isdigit((unsigned char)p[i]) ? p[i] - '0'
                                                                   : (tolower((unsigned char)p[i]) - 'a' + 10));
    }
    *out = v;
    return 0;
}

static char *read_string(JsonReader *r)
{
    if (r->p >= r->end || *r->p != '"')
        return NULL;
    ++r->p;
    const char *start = r->p;
    while (r->p < r->end && *r->p != '"')
        r->p += (*r->p == '\\' && r->p + 1 < r->end) ? 2 : 1;
    if (r->p >= r->end)
        return NULL;
    // Escapes only shrink the text (\uXXXX is 6 bytes for at most 4 UTF-8 bytes).
    char *out = malloc((size_t)(r->p - start) + 1), *o = out;
    if (!out)
        return NULL;
    for (const char *s = start; s < r->p; ++s) {
        if (*s != '\\') {
            *o++ = *s;
            continue;
        }
        ++s;
        switch (*s) {
        case 'n': *o++ = '\n'; break;
        case 't': *o++ = '\t'; break;
        case 'r': *o++ = '\r'; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'u': {
            unsigned long c;
            if (r->p - s < 5 || hex4(s + 1, &c)) {
                free(out);
                return NULL;
            }
            s += 4;
            unsigned long low;
            if (c >= 0xd800 && c < 0xdc00 && r->p - s >= 7 && s[1] == '\\' && s[2] == 'u' &&
                !hex4(s + 3, &low) && low >= 0xdc00 && low < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
                s += 6;
            }
            put_utf8(&o, c);
            break;
        }
        default: *o++ = *s; break;
        }
    }
    *o = 0;
    ++r->p;
    return out;
}

static int read_value(JsonReader *r, Json *out);

static int append(Json *container, Json *value, char *key)
{
    Json *items = realloc(container->items, (container->count + 1) * sizeof(*items));
    if (!items)
        return -1;
    container->items = items;
    if (container->type == J_OBJECT) {
        char **keys = realloc(container->keys, (container->count + 1) * sizeof(*keys));
        if (!keys)
            return -1;
        container->keys = keys;
        keys[container->count] = key;
    }
    items[container->count++] = *value;
    return 0;
}

static int read_container(JsonReader *r, Json *out, char open)
{
    out->type = open == '{' ? J_OBJECT : J_ARRAY;
    const char close = open == '{' ? '}' : ']';
    ++r->p;
    skip_space(r);
    if (r->p < r->end && *r->p == close) {
        ++r->p;
        return 0;
    }
    for (;;) {
        char *key = NULL;
        skip_space(r);
        if (out->type == J_OBJECT) {
            if (!(key = read_string(r)))
                return -1;
            skip_space(r);
            if (r->p >= r->end || *r->p != ':') {
                free(key);
                return -1;
            }
            ++r->p;
        }
        Json value = {0};
        if (read_value(r, &value) || append(out, &value, key)) {
            json_free(&value);
            free(key);
            return -1;
        }
        skip_space(r);
        if (r->p < r->end && *r->p == ',') {
            ++r->p;
            continue;
        }
        if (r->p < r->end && *r->p == close) {
            ++r->p;
            return 0;
        }
        return -1;
    }
}

static int read_value(JsonReader *r, Json *out)
{
    memset(out, 0, sizeof(*out));
    skip_space(r);
    if (r->p >= r->end || ++r->depth > 32)
        return -1;
    int rc = 0;
    const char c = *r->p;
    if (c == '{' || c == '[') {
        rc = read_container(r, out, c);
    } else if (c == '"') {
        out->type = J_STRING;
        rc = (out->text = read_string(r)) ? 0 : -1;
    } else if (!strncmp(r->p, "true", 4) || !strncmp(r->p, "false", 5)) {
        out->type = J_BOOL;
        out->truth = c == 't';
        r->p += out->truth ? 4 : 5;
    } else if (!strncmp(r->p, "null", 4)) {
        r->p += 4;
    } else if (c == '-' || isdigit((unsigned char)c)) {
        const char *start = r->p;
        while (r->p < r->end && (isdigit((unsigned char)*r->p) || strchr("+-.eE", *r->p)))
            ++r->p;
        out->type = J_NUMBER;
        out->text = strndup(start, (size_t)(r->p - start));
        rc = out->text ? 0 : -1;
    } else {
        rc = -1;
    }
    --r->depth;
    return rc;
}

static int json_parse(const char *text, size_t size, Json *out)
{
    JsonReader r = {text, text + size, 0};
    if (size >= 3 && !memcmp(text, "\xef\xbb\xbf", 3))
        r.p += 3; // a UTF-8 byte order mark
    if (read_value(&r, out)) {
        json_free(out);
        return -1;
    }
    return 0;
}

static const Json *json_get(const Json *object, const char *key)
{
    if (!object || object->type != J_OBJECT)
        return NULL;
    for (size_t i = 0; i < object->count; ++i)
        if (!strcmp(object->keys[i], key))
            return &object->items[i];
    return NULL;
}

static const char *json_text(const Json *object, const char *key)
{
    const Json *v = json_get(object, key);
    return v && v->type == J_STRING ? v->text : NULL;
}

static char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char *text = NULL;
    if (!fseek(f, 0, SEEK_END)) {
        const long length = ftell(f);
        if (length >= 0 && length < 16 * 1024 * 1024 && !fseek(f, 0, SEEK_SET) &&
            (text = malloc((size_t)length + 1))) {
            if (fread(text, 1, (size_t)length, f) != (size_t)length) {
                free(text);
                text = NULL;
            } else {
                text[length] = 0;
                if (size)
                    *size = (size_t)length;
            }
        }
    }
    fclose(f);
    return text;
}

// ---- enabled.json ----

typedef struct { char **items; size_t count; } Keys;

static int keys_has(const Keys *k, const char *key)
{
    for (size_t i = 0; i < k->count; ++i)
        if (!strcmp(k->items[i], key))
            return 1;
    return 0;
}

static void keys_add(Keys *k, const char *key)
{
    if (keys_has(k, key))
        return;
    char **items = realloc(k->items, (k->count + 1) * sizeof(*items));
    if (!items)
        return;
    k->items = items;
    if ((items[k->count] = strdup(key)))
        ++k->count;
}

static void keys_free(Keys *k)
{
    for (size_t i = 0; i < k->count; ++i)
        free(k->items[i]);
    free(k->items);
    memset(k, 0, sizeof(*k));
}

static void state_read(const char *path, Keys *enabled, Keys *disabled)
{
    size_t size = 0;
    char *text = read_file(path, &size);
    Json root = {0};
    if (text && !json_parse(text, size, &root)) {
        for (int pass = 0; pass < 2; ++pass) {
            const Json *list = json_get(&root, pass ? "disabled" : "enabled");
            for (size_t i = 0; list && list->type == J_ARRAY && i < list->count; ++i)
                if (list->items[i].type == J_STRING)
                    keys_add(pass ? disabled : enabled, list->items[i].text);
        }
    }
    json_free(&root);
    free(text);
}

static void write_json_string(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; ++s) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            fprintf(f, "\\%c", c);
        else if (c < 0x20)
            fprintf(f, "\\u%04x", c);
        else
            fputc(c, f);
    }
    fputc('"', f);
}

static int state_write(const char *path, const Keys *enabled, const Keys *disabled)
{
    char temporary[640];
    snprintf(temporary, sizeof(temporary), "%s.new", path);
    FILE *f = fopen(temporary, "wb");
    if (!f)
        return -1;
    fputs("{\n", f);
    for (int pass = 0; pass < 2; ++pass) {
        const Keys *k = pass ? disabled : enabled;
        fprintf(f, "  \"%s\": [", pass ? "disabled" : "enabled");
        for (size_t i = 0; i < k->count; ++i) {
            fputs(i ? ",\n    " : "\n    ", f);
            write_json_string(f, k->items[i]);
        }
        fputs(k->count ? "\n  ]" : "]", f);
        fputs(pass ? "\n" : ",\n", f);
    }
    fputs("}\n", f);
    const int bad = ferror(f);
    if (fclose(f) || bad) {
        remove(temporary);
        return -1;
    }
    remove(path);
    return rename(temporary, path);
}

// ---- cheat files ----

typedef struct { char *file; Json root; } CheatFile;

static int bloodborne_id(const char *id)
{
    for (size_t i = 0; id && i < sizeof(BLOODBORNE_IDS) / sizeof(*BLOODBORNE_IDS); ++i)
        if (!strcmp(id, BLOODBORNE_IDS[i]))
            return 1;
    return 0;
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// The cheat files for this game and version in FOLDER/user/cheats, sorted by name.
static size_t cheat_files(const char *folder, const char *app_version, CheatFile **out,
                          void (*report)(const char *format, ...))
{
    *out = NULL;
    char directory[512];
    snprintf(directory, sizeof(directory), "%s/user/cheats", folder);
    DIR *dir = opendir(directory);
    if (!dir)
        return 0;
    char **names = NULL;
    size_t name_count = 0;
    struct dirent *e;
    while ((e = readdir(dir))) {
        const size_t n = strlen(e->d_name);
        if (e->d_name[0] == '.' || n <= 5 || strcasecmp(e->d_name + n - 5, ".json") ||
            !strcasecmp(e->d_name, "enabled.json"))
            continue;
        char **grown = realloc(names, (name_count + 1) * sizeof(*names));
        if (!grown)
            break;
        names = grown;
        if ((names[name_count] = strdup(e->d_name)))
            ++name_count;
    }
    closedir(dir);
    if (name_count > 1)
        qsort(names, name_count, sizeof(*names), compare_names);
    CheatFile *files = calloc(name_count ? name_count : 1, sizeof(*files));
    size_t count = 0;
    for (size_t i = 0; files && i < name_count; ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", directory, names[i]);
        size_t size = 0;
        char *text = read_file(path, &size);
        Json root = {0};
        if (!text || json_parse(text, size, &root) || root.type != J_OBJECT) {
            if (report)
                report("Cheats: %s: %s\n", names[i], text ? "not a JSON cheat file" : "cannot be read");
            free(text);
            json_free(&root);
            continue;
        }
        free(text);
        const char *id = json_text(&root, "id"), *version = json_text(&root, "version");
        const char *process = json_text(&root, "process");
        const Json *mods = json_get(&root, "mods");
        if (!mods || mods->type != J_ARRAY || !bloodborne_id(id) || !version ||
            strcmp(version, app_version) || (process && strcasecmp(process, "eboot.bin"))) {
            if (report && mods && mods->type == J_ARRAY)
                report("Cheats: %s is for %s %s %s, not this game's %s eboot.bin; not used\n",
                       names[i], id ? id : "another game", version ? version : "?",
                       process ? process : "eboot.bin", app_version);
            json_free(&root);
            continue;
        }
        files[count].file = names[i];
        names[i] = NULL;
        files[count++].root = root;
    }
    for (size_t i = 0; i < name_count; ++i)
        free(names[i]);
    free(names);
    if (!count) {
        free(files);
        files = NULL;
    }
    *out = files;
    return count;
}

static void cheat_files_free(CheatFile *files, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        free(files[i].file);
        json_free(&files[i].root);
    }
    free(files);
}

static void cheat_key(char *key, size_t size, const char *file, const Json *mod)
{
    const char *name = json_text(mod, "name");
    snprintf(key, size, "%s/%s", file, name ? name : "None");
}

// ---- the list and its state ----

typedef struct { BbUserModItem *items; size_t count, capacity; } ItemList;

static BbUserModItem *item_add(ItemList *list)
{
    if (list->count == list->capacity) {
        const size_t capacity = list->capacity ? list->capacity * 2 : 32;
        BbUserModItem *grown = realloc(list->items, capacity * sizeof(*grown));
        if (!grown)
            return NULL;
        list->items = grown;
        list->capacity = capacity;
    }
    BbUserModItem *item = &list->items[list->count++];
    memset(item, 0, sizeof(*item));
    return item;
}

// An item's line in the menus is what the cheat or patch does; the files keep their credits.
static void describe(char *out, size_t size, const char *note)
{
    snprintf(out, size, "%s", note && *note ? note : "");
}

static void each_patch(void *context, const char *key, const char *name, const char *author,
                       const char *note, const char *file, int default_on)
{
    BbUserModItem *item = item_add(context);
    if (!item)
        return;
    snprintf(item->key, sizeof(item->key), "%s", key);
    snprintf(item->name, sizeof(item->name), "%s", name);
    (void)author;
    (void)file;
    describe(item->detail, sizeof(item->detail), note);
    item->default_on = (uint8_t)(default_on != 0);
}

size_t bb_user_mods_list(const char *folder, BbUserModItem **items)
{
    ItemList list = {0};
    char directory[512], state[600];
    snprintf(directory, sizeof(directory), "%s/user/patches", folder);
    bb_patches_list(directory, "01.09", each_patch, &list);
    Keys enabled = {0}, disabled = {0};
    snprintf(state, sizeof(state), "%s/enabled.json", directory);
    state_read(state, &enabled, &disabled);
    for (size_t i = 0; i < list.count; ++i)
        list.items[i].on = keys_has(&enabled, list.items[i].key) ||
                           (list.items[i].default_on && !keys_has(&disabled, list.items[i].key));
    keys_free(&enabled);
    keys_free(&disabled);

    CheatFile *files = NULL;
    const size_t file_count = cheat_files(folder, "01.09", &files, NULL);
    snprintf(state, sizeof(state), "%s/user/cheats/enabled.json", folder);
    state_read(state, &enabled, &disabled);
    for (size_t f = 0; f < file_count; ++f) {
        const Json *mods = json_get(&files[f].root, "mods");
        for (size_t m = 0; m < mods->count; ++m) {
            const Json *mod = &mods->items[m];
            const Json *memory = json_get(mod, "memory");
            if (mod->type != J_OBJECT || !memory || memory->type != J_ARRAY || !memory->count)
                continue;
            BbUserModItem *item = item_add(&list);
            if (!item)
                break;
            const char *name = json_text(mod, "name"), *about = json_text(mod, "description");
            cheat_key(item->key, sizeof(item->key), files[f].file, mod);
            snprintf(item->name, sizeof(item->name), "%s", name ? name : "None");
            describe(item->detail, sizeof(item->detail), about);
            item->cheat = 1;
            item->on = keys_has(&enabled, item->key) && !keys_has(&disabled, item->key);
        }
    }
    keys_free(&enabled);
    keys_free(&disabled);
    cheat_files_free(files, file_count);
    if (!list.count) {
        free(list.items);
        list.items = NULL;
    }
    *items = list.items;
    return list.count;
}

// The length of ITEM's file part with its '/' ("<file>/<name>"), or 0 when the key does not end
// with the name.
static size_t key_file_length(const BbUserModItem *item)
{
    const size_t key = strlen(item->key), name = strlen(item->name);
    if (name >= key || item->key[key - name - 1] != '/' || strcmp(item->key + key - name, item->name))
        return 0;
    return key - name;
}

int bb_user_mods_save(const char *folder, const BbUserModItem *items, size_t count,
                      char *error, size_t error_size)
{
    for (int cheat = 0; cheat < 2; ++cheat) {
        char directory[512], path[600];
        snprintf(directory, sizeof(directory), "%s/user/%s", folder, cheat ? "cheats" : "patches");
        snprintf(path, sizeof(path), "%s/enabled.json", directory);
        Keys old_on = {0}, old_off = {0}, on = {0}, off = {0};
        state_read(path, &old_on, &old_off);
        int shown_any = 0, changed = 0;
        // Keys of files that are not listed now stay as they were; a listed file keeps only its
        // items' keys (a renamed or removed cheat's old key goes).
        for (int pass = 0; pass < 2; ++pass) {
            const Keys *old = pass ? &old_off : &old_on;
            for (size_t i = 0; i < old->count; ++i) {
                int listed = 0;
                for (size_t k = 0; k < count && !listed; ++k) {
                    if (items[k].cheat != cheat)
                        continue;
                    const size_t file = key_file_length(&items[k]);
                    listed = file ? !strncmp(old->items[i], items[k].key, file)
                                  : !strcmp(old->items[i], items[k].key);
                }
                if (!listed)
                    keys_add(pass ? &off : &on, old->items[i]);
            }
        }
        for (size_t k = 0; k < count; ++k) {
            if (items[k].cheat != cheat)
                continue;
            shown_any = 1;
            if (items[k].on != items[k].default_on)
                keys_add(items[k].on ? &on : &off, items[k].key);
        }
        // Unchanged: the same keys in each list (order aside).
        changed = on.count != old_on.count || off.count != old_off.count;
        for (size_t i = 0; !changed && i < on.count; ++i)
            changed = !keys_has(&old_on, on.items[i]);
        for (size_t i = 0; !changed && i < off.count; ++i)
            changed = !keys_has(&old_off, off.items[i]);
        int rc = 0;
        if (changed && shown_any) {
            mkdir(directory, 0777);
            rc = state_write(path, &on, &off);
        }
        keys_free(&old_on);
        keys_free(&old_off);
        keys_free(&on);
        keys_free(&off);
        if (rc) {
            if (error && error_size)
                snprintf(error, error_size, "cannot write %s", path);
            return -1;
        }
    }
    return 0;
}

// ---- applying cheats ----

// Hex bytes ("C3", "0x9090", "90 90"); NULL when the text is not whole bytes.
static uint8_t *hex_bytes(const char *text, size_t *size)
{
    if (!text)
        return NULL;
    while (isspace((unsigned char)*text))
        ++text;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text += 2;
    uint8_t *out = malloc(strlen(text) / 2 + 1);
    size_t n = 0;
    int half = -1;
    for (const char *p = text; out && *p; ++p) {
        if (isspace((unsigned char)*p))
            continue;
        if (!isxdigit((unsigned char)*p)) {
            free(out);
            return NULL;
        }
        const int digit = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
        if (half < 0) {
            half = digit;
        } else {
            out[n++] = (uint8_t)(half * 16 + digit);
            half = -1;
        }
    }
    if (!out || half >= 0 || !n) {
        free(out);
        return NULL;
    }
    *size = n;
    return out;
}

static uint64_t fnv1a64(const uint8_t *data, size_t size)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i)
        h = (h ^ data[i]) * 0x100000001b3ull;
    return h;
}

// A line's original-byte check: "off" (the bytes), or "size" and "check" ("fnv1a64:<16 hex
// digits>", a hash of them: the port's own bloodborne-ounce.json carries no game bytes). 1 when
// the line has one, filling *SIZE and either *OFF (malloc'd) or *HASH.
static int line_check(const Json *line, uint8_t **off, size_t *size, uint64_t *hash)
{
    *off = hex_bytes(json_text(line, "off"), size);
    if (*off)
        return 1;
    const char *check = json_text(line, "check");
    const Json *bytes = json_get(line, "size");
    if (!check || strncmp(check, "fnv1a64:", 8) || !bytes || bytes->type != J_NUMBER)
        return 0;
    char *end = NULL;
    *hash = strtoull(check + 8, &end, 16);
    const long n = strtol(bytes->text, NULL, 10);
    if (!end || *end || n <= 0 || n > 4096)
        return 0;
    *size = (size_t)n;
    return 1;
}

static int check_matches(const uint8_t *at, const uint8_t *off, size_t size, uint64_t hash)
{
    return off ? !memcmp(at, off, size) : fnv1a64(at, size) == hash;
}

static int parse_offset(const char *text, uint64_t *out)
{
    if (!text)
        return -1;
    while (isspace((unsigned char)*text))
        ++text;
    char *end = NULL;
    const unsigned long long v = strtoull(text, &end, 16); // accepts a 0x prefix
    if (end == text)
        return -1;
    while (end && isspace((unsigned char)*end))
        ++end;
    if (end && *end)
        return -1;
    *out = v;
    return 0;
}

typedef struct {
    uint64_t offset;
    uint8_t *on, *off;
    size_t on_size, off_size;
    uint64_t off_hash;
    int has_check;
    const char *offset_text;
    uint8_t *before; // on_size bytes: what the line replaced, put back when it comes out
} Write;

static void writes_free(Write *w, size_t count)
{
    for (size_t i = 0; w && i < count; ++i)
        free(w[i].on), free(w[i].off), free(w[i].before);
    free(w);
}

// The PS4 maps segments in 16 KiB pages, so an executable segment's last page runs on past its
// end, as zeros, up to the page boundary. Cheats put their own code there (GoldHEN's code caves:
// Bloodborne 1.09's text ends at 0x50d96dc, its cheats write 0x50db800-0x50dbc00), and
// bb_switch_cpu_register registers that tail as code too.
#define PS4_PAGE 0x4000ull

// Where the eboot's own code and data are: its loadable segments (an executable one with its last
// page's tail) below the first linked module.
static int in_eboot(const BbBoot *boot, uint64_t offset, uint64_t bytes)
{
    uint64_t end = boot->size;
    for (size_t i = 0; i < boot->module_count; ++i)
        if (boot->modules[i].base && boot->modules[i].base < end)
            end = boot->modules[i].base;
    if (!bytes || offset >= end || bytes > end - offset)
        return 0;
    for (size_t i = 0; i < boot->load_count; ++i) {
        const BbBootLoad *load = &boot->loads[i];
        uint64_t size = load->memsz;
        if (load->flags & 1) {
            uint64_t limit = (load->vaddr + size + PS4_PAGE - 1) & ~(PS4_PAGE - 1);
            for (size_t k = 0; k < boot->load_count; ++k)
                if (boot->loads[k].vaddr > load->vaddr && boot->loads[k].vaddr < limit)
                    limit = boot->loads[k].vaddr;
            if (limit > end)
                limit = end;
            if (limit > load->vaddr + size)
                size = limit - load->vaddr;
        }
        if (offset >= load->vaddr && bytes <= size && offset - load->vaddr <= size - bytes)
            return 1;
    }
    return 0;
}

static int touches_reloc(const BbBoot *boot, uint64_t offset, uint64_t bytes)
{
    for (size_t r = 0; r < boot->reloc_count; ++r) {
        const BbBootReloc *reloc = &boot->relocs[r];
        const uint64_t width = reloc->kind == 3 ? 4 : 8;
        if (reloc->target < offset + bytes && offset < reloc->target + width)
            return 1;
    }
    return 0;
}

// The memory entries of one mod (or the master code) as writes at image offsets, BASE subtracted
// from each "offset". NULL with WHY when one cannot be used.
static Write *mod_writes(const BbBoot *boot, const uint8_t *image, const Json *memory, uint64_t base,
                         int check, size_t *count, const char **why)
{
    *count = 0;
    if (!memory || memory->type != J_ARRAY || !memory->count) {
        *why = "it has no memory lines";
        return NULL;
    }
    Write *writes = calloc(memory->count, sizeof(*writes));
    if (!writes) {
        *why = "out of memory";
        return NULL;
    }
    for (size_t i = 0; i < memory->count; ++i) {
        const Json *line = &memory->items[i];
        Write *w = &writes[i];
        uint64_t offset;
        w->offset_text = json_text(line, "offset");
        if (parse_offset(w->offset_text, &offset) || !(w->on = hex_bytes(json_text(line, "on"), &w->on_size))) {
            *why = "a line's offset or bytes are not hex";
            writes_free(writes, i + 1);
            return NULL;
        }
        w->has_check = line_check(line, &w->off, &w->off_size, &w->off_hash);
        const uint64_t span = w->on_size > w->off_size ? w->on_size : w->off_size;
        if (offset < base || !in_eboot(boot, offset - base, span)) {
            *why = "a line is outside the game's executable";
            writes_free(writes, i + 1);
            return NULL;
        }
        w->offset = offset - base;
        if (touches_reloc(boot, w->offset, span)) {
            *why = "a line overwrites a pointer the loader fixes up";
            writes_free(writes, i + 1);
            return NULL;
        }
        // "off" is what the bytes are before the cheat, with the file's master code and the cheats
        // already written: GoldHEN's lines can sit on what the master code wrote.
        if (!(w->before = malloc(w->on_size))) {
            *why = "out of memory";
            writes_free(writes, i + 1);
            return NULL;
        }
        if (check && w->has_check && !check_matches(image + w->offset, w->off, w->off_size, w->off_hash)) {
            *why = memcmp(image + w->offset, boot->image + w->offset, span)
                       ? "another cheat already uses those bytes (switch one of them off)"
                       : "the game's bytes are not the cheat's \"off\" bytes (a different game version?)";
            writes_free(writes, i + 1);
            return NULL;
        }
    }
    *count = memory->count;
    return writes;
}

// Whether the file's "offset"s count from the executable's start (GoldHEN) or are PS4 addresses
// (0x400000 + offset, like the patch files): whichever makes more "off" bytes match.
static uint64_t file_base(const BbBoot *boot, const Json *mods)
{
    size_t relative = 0, absolute = 0;
    for (size_t m = 0; m < mods->count; ++m) {
        const Json *memory = json_get(&mods->items[m], "memory");
        for (size_t i = 0; memory && memory->type == J_ARRAY && i < memory->count; ++i) {
            uint64_t offset, hash = 0;
            size_t size = 0;
            uint8_t *off = NULL;
            if (line_check(&memory->items[i], &off, &size, &hash) &&
                !parse_offset(json_text(&memory->items[i], "offset"), &offset)) {
                if (in_eboot(boot, offset, size) && check_matches(boot->image + offset, off, size, hash))
                    ++relative;
                if (offset >= EBOOT_BASE && in_eboot(boot, offset - EBOOT_BASE, size) &&
                    check_matches(boot->image + offset - EBOOT_BASE, off, size, hash))
                    ++absolute;
            }
            free(off);
        }
    }
    return absolute > relative ? EBOOT_BASE : 0;
}

static uint64_t le64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (int bit = 7; bit >= 0; --bit)
        value = (value << 8) | bytes[bit];
    return value;
}

// Whether a write of the BBPATCH2 blob (the game's patches and the player's patch files, applied
// after the cheats) overlaps [offset, offset + bytes).
static int patched(const uint8_t *blob, size_t blob_size, uint64_t offset, uint64_t bytes)
{
    if (!blob || blob_size < 24 || memcmp(blob, "BBPATCH2", 8))
        return 0;
    const uint64_t count = le64(blob + 16);
    size_t cursor = 24;
    for (uint64_t i = 0; i < count && blob_size - cursor >= 16; ++i) {
        const uint64_t at = le64(blob + cursor), length = le64(blob + cursor + 8);
        cursor += 16;
        if (length > blob_size - cursor)
            break;
        if (at < offset + bytes && offset < at + length)
            return 1;
        cursor += (size_t)length;
    }
    return 0;
}

// Whether a patch writes any of the lines' bytes (the patch would undo the cheat).
static int any_patched(const uint8_t *blob, size_t blob_size, const Write *w, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        const size_t span = w[i].on_size > w[i].off_size ? w[i].on_size : w[i].off_size;
        if (patched(blob, blob_size, w[i].offset, span))
            return 1;
    }
    return 0;
}

// ---- cheats switched while the game runs ----
//
// At boot every cheat of every file goes into `live`, its lines at image offsets, checked as far as
// boot can (inside the executable, no loader fix-up, no patch over them), and the enabled ones are
// written. In game, bb_user_cheats_sync makes the running game's cheats what the
// saved choices say. A cheat goes in after its file's master code, each line in the file's order
// (GoldHEN's lines write the cheat's own code into the code segment's tail first, then the jump to
// it), and only when every line's bytes are the cheat's "off" bytes in the running game and no
// other cheat holds them; it comes out in the reverse order, each line putting back what it
// replaced, and the master code with the file's last cheat. A line's bytes are written last byte
// first (the first, an opcode, makes the new code reachable).
//
// The game's code also runs as recompiled functions (bloodborne-recomp), compiled from the original
// bytes: the ones a line falls in are handed to the translator before the line is written
// (bbcpu_recomp_release), the translator drops what it decoded from the old bytes
// (bbcpu_invalidate), and with the original bytes back they are used again (bbcpu_recomp_restore).
// A call already inside one when it is handed over finishes the old code: the cheat holds from its
// next call. At boot neither is needed: the recompiled library is loaded later and checks each
// function's bytes then.

// bbcpu's (weak, so this file links without it).
void bbcpu_invalidate(uintptr_t address, size_t size) __attribute__((weak));
size_t bbcpu_recomp_release(uint64_t address, size_t size) __attribute__((weak));
size_t bbcpu_recomp_restore(uint64_t address, size_t size) __attribute__((weak));

typedef struct {
    char key[512];
    size_t file;         // its live.files entry
    Write *lines;        // NULL: it can't be used (`unusable` says why)
    size_t count;
    const char *unusable;
    int on;              // its bytes are in the game
    int wanted;          // what the last sync asked for (a failure is reported once per change)
} LiveCheat;

typedef struct {
    char name[256];      // the file's name, for the log
    Write *master;       // the file's master code, NULL when it has none
    size_t master_count;
    const char *master_unusable;
    int master_on;
} LiveFile;

static struct {
    uint8_t *image;      // the game's image in memory (guest addresses: the same)
    LiveCheat *cheats;
    size_t count;
    LiveFile *files;
    size_t file_count;
    size_t moved;        // recompiled functions handed over or back by the last change
} live;
static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;

static int overlaps(const Write *a, const Write *b)
{
    return a->offset < b->offset + b->on_size && b->offset < a->offset + a->on_size;
}

// Whether a line of W is on bytes another cheat (or another file's master code) holds now.
static int held_by_another(const Write *w, size_t count, size_t file, const LiveCheat *self)
{
    for (size_t i = 0; i < count; ++i) {
        for (size_t c = 0; c < live.count; ++c) {
            const LiveCheat *other = &live.cheats[c];
            if (other == self || !other->on)
                continue;
            for (size_t k = 0; k < other->count; ++k)
                if (overlaps(&w[i], &other->lines[k]))
                    return 1;
        }
        for (size_t f = 0; f < live.file_count; ++f) {
            const LiveFile *other = &live.files[f];
            if (f == file || !other->master_on)
                continue;
            for (size_t k = 0; k < other->master_count; ++k)
                if (overlaps(&w[i], &other->master[k]))
                    return 1;
        }
    }
    return 0;
}

static int off_bytes_match(const Write *w, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (w[i].has_check && !check_matches(live.image + w[i].offset, w[i].off, w[i].off_size, w[i].off_hash))
            return 0;
    return 1;
}

static int on_bytes_there(const Write *w, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (memcmp(live.image + w[i].offset, w[i].on, w[i].on_size))
            return 0;
    return 1;
}

static void store(uint8_t *at, const uint8_t *bytes, size_t size)
{
    for (size_t i = size; i-- > 1;)
        __atomic_store_n(at + i, bytes[i], __ATOMIC_SEQ_CST);
    __atomic_store_n(at, bytes[0], __ATOMIC_SEQ_CST);
}

// The lines in, in order (`running`: the game runs: the recompiled functions and the translator
// are told).
static void put_in(Write *w, size_t count, int running)
{
    for (size_t i = 0; i < count; ++i) {
        uint8_t *at = live.image + w[i].offset;
        const uint64_t address = (uint64_t)(uintptr_t)at;
        if (running && bbcpu_recomp_release)
            live.moved += bbcpu_recomp_release(address, w[i].on_size);
        memcpy(w[i].before, at, w[i].on_size);
        store(at, w[i].on, w[i].on_size);
        if (running && bbcpu_invalidate)
            bbcpu_invalidate((uintptr_t)at, w[i].on_size);
    }
}

// The lines out, in the reverse order.
static void take_out(Write *w, size_t count, int running)
{
    for (size_t i = count; i-- > 0;) {
        uint8_t *at = live.image + w[i].offset;
        store(at, w[i].before, w[i].on_size);
        if (running && bbcpu_invalidate)
            bbcpu_invalidate((uintptr_t)at, w[i].on_size);
    }
    for (size_t i = 0; running && i < count && bbcpu_recomp_restore; ++i)
        live.moved += bbcpu_recomp_restore((uint64_t)(uintptr_t)(live.image + w[i].offset), w[i].on_size);
}

static int file_has_cheat_on(size_t file)
{
    for (size_t c = 0; c < live.count; ++c)
        if (live.cheats[c].file == file && live.cheats[c].on)
            return 1;
    return 0;
}

// The file's master code out once none of its cheats is in. 1 when it came out.
static int master_out_if_unused(size_t file, int running, void (*report)(const char *format, ...))
{
    LiveFile *f = &live.files[file];
    if (!f->master_on || file_has_cheat_on(file))
        return 0;
    if (!on_bytes_there(f->master, f->master_count)) {
        if (report)
            report("Cheats: %s: master code stays in: the game's bytes there changed since it went in\n", f->name);
        return 0;
    }
    take_out(f->master, f->master_count, running);
    f->master_on = 0;
    return 1;
}

// C in (its file's master code first). 0, or -1 with WHY.
static int cheat_in(LiveCheat *c, int running, const char **why)
{
    if (!c->lines) {
        *why = c->unusable;
        return -1;
    }
    LiveFile *f = &live.files[c->file];
    if (f->master && !f->master_on) {
        if (!f->master_count || f->master_unusable) {
            *why = f->master_unusable ? f->master_unusable : "its file's master code can't be used";
            return -1;
        }
        if (held_by_another(f->master, f->master_count, c->file, NULL)) {
            *why = "its file's master code is on bytes another cheat holds (switch that one off)";
            return -1;
        }
        if (!off_bytes_match(f->master, f->master_count)) {
            *why = "its file's master code doesn't match the game's bytes (a different game version?)";
            return -1;
        }
        put_in(f->master, f->master_count, running);
        f->master_on = 1;
    }
    if (held_by_another(c->lines, c->count, c->file, c))
        *why = "another cheat already uses those bytes (switch one of them off)";
    else if (!off_bytes_match(c->lines, c->count))
        *why = "the game's bytes are not the cheat's \"off\" bytes (a different game version?)";
    else {
        put_in(c->lines, c->count, running);
        c->on = 1;
        return 0;
    }
    master_out_if_unused(c->file, running, NULL);
    return -1;
}

// C out. Its file's master code stays for now: bb_user_cheats_sync takes it out after switching
// on, so a cheat of the same file switched on at the same time finds it in. 0, or -1 with WHY.
static int cheat_out(LiveCheat *c, const char **why)
{
    if (!on_bytes_there(c->lines, c->count)) {
        *why = "the game's bytes there changed since it went in";
        return -1;
    }
    take_out(c->lines, c->count, 1);
    c->on = 0;
    return 0;
}

static void live_free(void)
{
    for (size_t c = 0; c < live.count; ++c)
        writes_free(live.cheats[c].lines, live.cheats[c].count);
    for (size_t f = 0; f < live.file_count; ++f)
        writes_free(live.files[f].master, live.files[f].master_count);
    free(live.cheats);
    free(live.files);
    memset(&live, 0, sizeof(live));
}

static int wanted(const Keys *enabled, const Keys *disabled, const char *key)
{
    return keys_has(enabled, key) && !keys_has(disabled, key);
}

// Before the patches are chosen (online play needs none of these).
size_t bb_user_cheats_wanted(const char *folder, const char *app_version)
{
    if (!folder)
        return 0;
    char state[600];
    snprintf(state, sizeof(state), "%s/user/cheats/enabled.json", folder);
    Keys enabled = {0}, disabled = {0};
    state_read(state, &enabled, &disabled);
    CheatFile *files = NULL;
    const size_t file_count = cheat_files(folder, app_version, &files, NULL);
    size_t count = 0;
    for (size_t f = 0; f < file_count; ++f) {
        const Json *mods = json_get(&files[f].root, "mods");
        for (size_t m = 0; m < mods->count; ++m) {
            char key[sizeof(((LiveCheat *)0)->key)];
            cheat_key(key, sizeof(key), files[f].file, &mods->items[m]);
            count += wanted(&enabled, &disabled, key) != 0;
        }
    }
    cheat_files_free(files, file_count);
    keys_free(&enabled);
    keys_free(&disabled);
    return count;
}

size_t bb_user_cheats_apply(const BbBoot *boot, const uint8_t *patches, size_t patches_size,
                            void *image, const char *folder, const char *app_version, int use,
                            void (*report)(const char *format, ...))
{
    if (!boot || !boot->image || !image || !folder)
        return 0;
    pthread_mutex_lock(&live_lock);
    live_free();
    char state[600];
    snprintf(state, sizeof(state), "%s/user/cheats/enabled.json", folder);
    Keys enabled = {0}, disabled = {0};
    state_read(state, &enabled, &disabled);
    CheatFile *files = NULL;
    const size_t file_count = cheat_files(folder, app_version, &files, report);
    size_t total = 0;
    for (size_t f = 0; f < file_count; ++f)
        total += json_get(&files[f].root, "mods")->count;
    live.image = image;
    live.files = calloc(file_count ? file_count : 1, sizeof(*live.files));
    live.cheats = calloc(total ? total : 1, sizeof(*live.cheats));
    if (!live.files || !live.cheats) {
        if (report)
            report("Cheats: out of memory; none used\n");
        live_free();
        cheat_files_free(files, file_count);
        keys_free(&enabled);
        keys_free(&disabled);
        pthread_mutex_unlock(&live_lock);
        return 0;
    }
    live.file_count = file_count;
    // Every cheat, read and checked as far as boot can; its "off" bytes are checked as it goes in.
    for (size_t f = 0; f < file_count; ++f) {
        const Json *mods = json_get(&files[f].root, "mods");
        const uint64_t base = file_base(boot, mods);
        const Json *master = json_get(&files[f].root, "master");
        LiveFile *lf = &live.files[f];
        snprintf(lf->name, sizeof(lf->name), "%s", files[f].file);
        if (master && json_get(master, "memory")) {
            const char *why = "";
            lf->master = mod_writes(boot, image, json_get(master, "memory"), base, 0, &lf->master_count, &why);
            if (!lf->master) {
                lf->master = calloc(1, sizeof(*lf->master)); // marks "has one"; none of its cheats go in
                lf->master_count = 0;
                lf->master_unusable = why;
            } else if (any_patched(patches, patches_size, lf->master, lf->master_count)) {
                lf->master_unusable = "a patch writes the same bytes as its file's master code";
            }
            if (lf->master_unusable && report)
                report("Cheats: %s: master code can't be used: %s; its cheats are left out\n", files[f].file,
                       lf->master_unusable);
        }
        for (size_t m = 0; m < mods->count; ++m) {
            LiveCheat *c = &live.cheats[live.count++];
            cheat_key(c->key, sizeof(c->key), files[f].file, &mods->items[m]);
            c->file = f;
            const char *why = "";
            c->lines = mod_writes(boot, image, json_get(&mods->items[m], "memory"), base, 0, &c->count, &why);
            if (!c->lines)
                c->unusable = why;
            else if (any_patched(patches, patches_size, c->lines, c->count)) {
                writes_free(c->lines, c->count);
                c->lines = NULL;
                c->count = 0;
                c->unusable = "a patch writes the same bytes";
            }
        }
    }
    // The enabled ones in at boot (the "off" check against the game's own bytes).
    size_t applied = 0, unusable = 0;
    for (size_t i = 0; i < live.count; ++i) {
        LiveCheat *c = &live.cheats[i];
        unusable += c->lines == NULL;
        c->wanted = use && wanted(&enabled, &disabled, c->key);
        if (!c->wanted)
            continue;
        const int master_was_on = live.files[c->file].master_on;
        const char *why = "";
        if (cheat_in(c, 0, &why)) {
            // Bytes that differ from the original image were changed by another cheat: say so.
            if (c->lines && !off_bytes_match(c->lines, c->count) && !held_by_another(c->lines, c->count, c->file, c)) {
                for (size_t k = 0; k < c->count; ++k)
                    if (memcmp(live.image + c->lines[k].offset, boot->image + c->lines[k].offset, c->lines[k].on_size))
                        why = "another cheat already uses those bytes (switch one of them off)";
            }
            if (report)
                report("Cheats: skipped %s: %s\n", c->key, why);
            continue;
        }
        if (!master_was_on && live.files[c->file].master_on && report)
            report("Cheats: %s: master code (%zu lines)\n", files[c->file].file, live.files[c->file].master_count);
        if (report)
            report("Cheats: on %s (%zu lines)\n", c->key, c->count);
        ++applied;
    }
    if (report)
        report("Cheats: %zu of %zu can be switched in game (%zu can't be used)%s\n", live.count - unusable,
               live.count, unusable, use ? "" : "; config.ini cheats = off: none in now");
    cheat_files_free(files, file_count);
    keys_free(&enabled);
    keys_free(&disabled);
    pthread_mutex_unlock(&live_lock);
    return applied;
}

size_t bb_user_cheats_sync(const char *folder, int use, void (*report)(const char *format, ...))
{
    if (!folder)
        return 0;
    pthread_mutex_lock(&live_lock);
    if (!live.image) {
        pthread_mutex_unlock(&live_lock);
        return 0;
    }
    char state[600];
    snprintf(state, sizeof(state), "%s/user/cheats/enabled.json", folder);
    Keys enabled = {0}, disabled = {0};
    state_read(state, &enabled, &disabled);
    size_t changed = 0;
    // Out first: a cheat switched off may free bytes one switched on needs.
    for (size_t i = live.count; i-- > 0;) {
        LiveCheat *c = &live.cheats[i];
        const int want = use && wanted(&enabled, &disabled, c->key);
        if (!c->on || want)
            continue;
        const char *why = "";
        live.moved = 0;
        if (cheat_out(c, &why)) {
            if (report && c->wanted != want)
                report("Cheats: %s stays on: %s\n", c->key, why);
        } else {
            ++changed;
            if (report)
                report("Cheats: off %s (in game; %zu recompiled functions back)\n", c->key, live.moved);
        }
        c->wanted = want;
    }
    for (size_t i = 0; i < live.count; ++i) {
        LiveCheat *c = &live.cheats[i];
        const int want = use && wanted(&enabled, &disabled, c->key);
        if (c->on || !want) {
            c->wanted = want;
            continue;
        }
        const char *why = "";
        live.moved = 0;
        const int master_was_on = live.files[c->file].master_on;
        if (cheat_in(c, 1, &why)) {
            if (report && c->wanted != want)
                report("Cheats: not switched on %s: %s\n", c->key, why);
        } else {
            ++changed;
            if (report)
                report("Cheats: on %s (in game; %zu lines%s; %zu recompiled functions to the translator)\n", c->key,
                       c->count, master_was_on || !live.files[c->file].master_on ? "" : ", its file's master code first",
                       live.moved);
        }
        c->wanted = want;
    }
    // The master codes no cheat of their file needs now.
    for (size_t f = 0; f < live.file_count; ++f) {
        live.moved = 0;
        if (master_out_if_unused(f, 1, report) && report)
            report("Cheats: %s: master code out (in game; %zu recompiled functions back)\n", live.files[f].name,
                   live.moved);
    }
    keys_free(&enabled);
    keys_free(&disabled);
    pthread_mutex_unlock(&live_lock);
    return changed;
}
