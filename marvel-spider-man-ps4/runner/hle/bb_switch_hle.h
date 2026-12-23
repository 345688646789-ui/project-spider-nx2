// SPDX-License-Identifier: GPL-2.0-or-later
// Narrow PS4 import layer for the supported Bloodborne 1.09 image.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void *(*BbSwitchHleAlloc)(size_t bytes, void *opaque);
typedef uint64_t (*BbSwitchHleGuestCall)(uintptr_t function, int argc,
                                         const uint64_t *arguments, void *opaque);
typedef void (*BbSwitchHleLog)(const char *message, void *opaque);
typedef void (*BbSwitchHleWritten)(uintptr_t address, size_t bytes, void *opaque);

typedef struct {
    const void *data;
    uint64_t filesz, memsz;
} BbSwitchHleTlsModule;

enum { BB_NP_MAX_REGIONS = 256 };
typedef struct {
    char country[2], terminator, padding;
    int8_t age;
    uint8_t reserved[3];
} BbSwitchNpAgeRestriction;

typedef struct {
    int8_t default_age;
    int32_t region_count;
    BbSwitchNpAgeRestriction regions[BB_NP_MAX_REGIONS];
} BbSwitchNpContentPolicy;

typedef struct {
    uint32_t in_use, modules;
    struct BbSwitchAjmInstance *instances;
    unsigned capacity, first_free;
} BbSwitchAjmContext;

typedef struct {
    uintptr_t function, userdata;
} BbSwitchGuestCallback;

typedef struct {
    int32_t user;
    uint32_t label;
    char communication_id[14];
    unsigned live, registered;
    uint32_t unlocked[4]; ///< unlocked trophy ids (SCE_NP_TROPHY_FLAG_SETSIZE), kept across runs
    void *list; ///< the decrypted trophy list (names, grades), with the player's trophy key
} BbSwitchTrophyContext;

/// A trophy the game unlocked, for the popup.
typedef struct {
    int32_t id;
    int32_t grade;    ///< 1 platinum, 2 gold, 3 silver, 4 bronze; 0 unknown (no trophy key)
    const char *name; ///< UTF-8; NULL without the trophy key
    const void *icon; ///< its PNG from the game's trophy file (valid during the call); NULL if none
    size_t icon_size;
} BbSwitchTrophyUnlock;

/// One trophy as the in-game menu's Trophies page shows it (bb_switch_trophy_view).
typedef struct {
    int32_t id;
    int32_t grade;     ///< 1 platinum, 2 gold, 3 silver, 4 bronze; 0 unknown (no trophy key)
    uint8_t hidden;    ///< the game keeps it secret until it is unlocked
    uint8_t unlocked;
    int64_t time;      ///< when it was unlocked (Unix time); 0 when not known
    char name[128];    ///< UTF-8; "" without the trophy key
    char detail[256];  ///< what it asks for; "" without the trophy key
} BbSwitchTrophyView;

/// The game's trophies in id order, at most `max` into `out`; returns how many. 0 until the
/// game has opened its trophies. *named is 1 when names and grades come from the player's trophy
/// key; without it the ids are the ones the trophy file has an icon for (each trophy has one).
size_t bb_switch_trophy_view(BbSwitchTrophyView *out, size_t max, int *named);
// Trophy `id`'s icon (a PNG from the game's trophy file): malloc'd bytes and their size, or NULL.
unsigned char *bb_switch_trophy_icon(int32_t id, size_t *size);

typedef struct {
    BbSwitchHleAlloc alloc;
    BbSwitchHleGuestCall guest_call;
    BbSwitchHleLog log;
    BbSwitchHleWritten written;
    void *opaque;
    void *imported_data;
    void *procparam;
    void **application_heap_api;
    BbSwitchHleTlsModule tls[8];
    uint32_t content_profile[5];
    char addon_label[17]; // the one add-on reported as owned ("" for none)
    unsigned content_configured, content_refs, content_initialized;
    unsigned common_dialog_initialized;
    unsigned system_splash_hidden;
    const char *playgo_path;
    const char *trophy_root;
    BbSwitchTrophyContext trophies[8];
    unsigned trophy_handles[4];
    const char *trophy_save_dir;  ///< unlocked trophies are kept here (<communication id>.txt)
    uint8_t trophy_key[16];       ///< the player's own PS4 trophy key (config.ini trophy_key)
    unsigned trophy_key_set;
    /// Called (on the game's thread) for each trophy unlocked; NULL: none shown.
    void (*trophy_unlocked)(const BbSwitchTrophyUnlock *unlock, void *opaque);
    uint32_t playgo_chunks;
    int playgo_open, playgo_speed;
    BbSwitchAjmContext ajm_contexts[8];
    unsigned net_initialized;
    struct BbNetEpoll *net_epolls;
    int32_t net_pool_sizes[31];
    unsigned net_pool_users[31];
    int32_t *(*errno_slot)(void);
    uintptr_t guest_base;
    size_t guest_size;
    BbSwitchNpContentPolicy np_content_policy;
    int np_content_policy_set;
    char np_title_id[13];
    int np_title_id_set;
    BbSwitchGuestCallback netctl_callbacks[8], np_state_callback, np_presence_callback;
    int np_login_notification;
    struct {
        uint64_t pool_size, stack_size, ssl_pool_size;
        int32_t priority, initialized;
    } np_matching;
    struct BbSwitchWebContext *web_contexts;
    size_t web_pool_bytes;
    int32_t last_web_context_id;
    unsigned http_context_count;
    uint64_t process_start_ns;
    int init_env_is_ret;
} BbSwitchHle;

// Allocates the guest-visible imported variables in the reserved low VA.
// The boot preparer must have verified the linked libc's _init_env RET before
// its host replacement is exported. Returns -1 on allocation/entropy failure.
int bb_switch_hle_init(BbSwitchHle *hle, BbSwitchHleAlloc alloc,
                       BbSwitchHleGuestCall guest_call, BbSwitchHleLog log,
                       BbSwitchHleWritten written, void *opaque,
                       int init_env_is_ret);
int bb_switch_hle_set_module_tls(BbSwitchHle *hle, unsigned module,
                                 const void *data, uint64_t filesz,
                                 uint64_t memsz);
void bb_switch_hle_set_procparam(BbSwitchHle *hle, void *procparam);
// Copies the last successfully registered NP policy. Returns 0 before registration.
int bb_switch_hle_get_np_content_policy(const BbSwitchHle *hle,
                                        BbSwitchNpContentPolicy *out);
// Values are sku and USER_DEFINED_PARAM_1..4 from bb_content_profile.
int bb_switch_hle_set_content_profile(BbSwitchHle *hle,
                                      const uint32_t values[5]);
// An add-on the game is told is owned (an entitlement label of up to 16 characters, such as
// The Old Hunters' "SPEXPANSIONDLC03"), as sceAppContentGetAddcontInfoList reports it. 0 or -1.
int bb_switch_hle_set_addon(BbSwitchHle *hle, const char *label);
void bb_switch_hle_finalize(BbSwitchHle *hle, void *dso);

// Callback signatures match BbSwitchRelocOptions in port/boot/relocate.h.
// Zero means the import is unsupported; the loader leaves a diagnostic trap.
uintptr_t bb_switch_hle_resolve(const char *nid, int is_data, void *context);
uintptr_t bb_switch_hle_resolve_native(const char *nid, int is_data,
                                       uintptr_t native, void *context);
