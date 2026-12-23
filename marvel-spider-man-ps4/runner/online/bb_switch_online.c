// SPDX-License-Identifier: GPL-2.0-or-later
// Online play through The Hunter's Dream (thehuntersdream.com): co-op, chalice dungeons
// included, with other bloodborne-ounce players and the server's other players.
//
// The online module (online/build-online.py: libbbnet-switch.a, the desktop runtime's bbnet20
// built with only The Hunter's Dream backend) answers the game's sceNet, sceNetCtl, NP and
// sceHttp/sceSsl imports when config.ini has online = on, an account (online_name, online_token)
// and no cheat was written into the game. Otherwise every such import stays with the port's
// offline versions (runner/hle). Trophies, commerce and the profile dialog always stay.
//
// The account reaches the module through the environment it reads (BB_THD_ONLINE_ID,
// BB_THD_TOKEN). The token is never written to the log.
//
// The launcher's Online page links the account (bb_switch_online_link: the module's
// thd_link.cpp over the network brought up here). TLS's random numbers come from csrng, opened
// for the link and for online play: libounce's mbedtls_hardware_poll reads csrng and reports
// success even when it could not, so without it every key would come from whatever the buffer held.
#include "bb_switch_online.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <switch.h>

// The module's interface, from the desktop tree it shares (raster/src/gpu/bbnet/bbnet.h).
#include "../../online/bbnet/bbnet.h"
#include "bb_switch_thread.h"

void bbnet_image_mapped(uint8_t *image, uint64_t size);
void bbnet_start(void);
int bb_config_get(const char *path, const char *key, char *value, size_t size);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);

static int online;
static void (*log_line)(const char *format, ...);

// Only on and 1, as the launcher's Online play row shows it (anything else: off).
static int is_on(const char *value) {
    return !strcasecmp(value, "on") || !strcmp(value, "1");
}

static void clear_account(void) {
    unsetenv("BB_ONLINE");
    unsetenv("BB_NET_BACKEND");
    unsetenv("BB_THD_ONLINE_ID");
    unsetenv("BB_THD_TOKEN");
}

// Decided before the patches are chosen: the patch build reads BB_ONLINE to keep the title's
// online/offline choice.
void bb_switch_online_decide(const char *settings_path, size_t cheats_wanted,
                             void (*report)(const char *format, ...)) {
    log_line = report;
    char value[16] = "";
    if (!bb_config_get(settings_path, "online", value, sizeof(value)) || !is_on(value)) {
        report("Online: off (config.ini online)\n");
        return;
    }
    static char name[64];
    char *token = calloc(1, 2048);
    if (!token) return;
    bb_config_get(settings_path, "online_name", name, sizeof(name));
    bb_config_get(settings_path, "online_token", token, 2048);
    if (!name[0] || !token[0]) {
        report("Online: config.ini online = on, but online_name or online_token is empty: offline play\n");
        free(token);
        return;
    }
    if (cheats_wanted) {
        report("Online: %zu cheat%s on: offline play (cheats are never used online)\n", cheats_wanted,
               cheats_wanted == 1 ? " is" : "s are");
        free(token);
        return;
    }
    setenv("BB_ONLINE", "1", 1);
    setenv("BB_NET_BACKEND", "thd", 1);
    setenv("BB_THD_ONLINE_ID", name, 1);
    setenv("BB_THD_TOKEN", token, 1);
    memset(token, 0, 2048);
    free(token);
    report("Online: wanted (the title asks PLAY ONLINE or PLAY OFFLINE)\n");
}

void bb_switch_online_configure(const char *game_dir, const char *round_label,
                                void (*report)(const char *format, ...)) {
    log_line = report;
    const char *wanted = getenv("BB_ONLINE");
    if (!wanted || strcmp(wanted, "1")) return; // bb_switch_online_decide said why
    // How the server tells clients apart ("bloodborne-ounce 0.1.0" -> "bloodborne-ounce/0.1.0");
    // dev/env.txt can set another.
    char client[64];
    snprintf(client, sizeof(client), "bloodborne-ounce %s", round_label && round_label[0] ? round_label : "dev");
    setenv("BB_CLIENT_VERSION", client, 0);

    // TLS's random numbers (see the top), kept open while the game runs.
    const Result random = csrngInitialize();
    if (R_FAILED(random)) {
        report("Online: no secure random numbers (csrng %#x): offline play\n", (unsigned)random);
        clear_account();
        return;
    }
    const Result sockets = socketInitializeDefault();
    if (R_FAILED(sockets)) {
        report("Online: the network sockets did not start (%#x): offline play\n", (unsigned)sockets);
        csrngExit();
        clear_account();
        return;
    }
    const BbNetHost host = {
        .abi = BBNET20_ABI_VERSION,
        .app0 = game_dir, .serial = "CUSA00900", .title = "Bloodborne", .app_ver = "01.09",
        .thread_spawn = (int32_t (*)(void **, void *(*)(void *), void *, uint64_t, const char *))
            bb_switch_thread_spawn_native,
        .thread_join = bb_switch_thread_join_native,
        .thread_exit = bb_switch_thread_exit_native,
        .memory_is_mapped = runtime_memory_is_mapped,
    };
    if (bbnet_init(&host)) {
        report("Online: the online module did not start: offline play\n");
        socketExit();
        csrngExit();
        clear_account();
        return;
    }
    online = 1;
    report("Online: on, The Hunter's Dream (client %s)\n", client);
}

int bb_switch_online_active(void) { return online; }

// The imports the module answers: network, HTTP/SSL and NP, except what stays in the port.
static int online_symbol(const char *symbol) {
    static const char *const answered[] = {"sceNet", "sceNp", "sceHttp", "sceSsl"};
    static const char *const kept[] = {"sceNpTrophy", "sceNpCommerce", "sceNpProfileDialog"};
    int match = 0;
    for (size_t i = 0; i < sizeof(answered) / sizeof(*answered); ++i)
        if (!strncmp(symbol, answered[i], strlen(answered[i]))) match = 1;
    for (size_t i = 0; i < sizeof(kept) / sizeof(*kept); ++i)
        if (!strncmp(symbol, kept[i], strlen(kept[i]))) match = 0;
    return match;
}

uintptr_t bb_switch_online_resolve(const char *nid, const char *symbol) {
    if (!online || !nid || !symbol || !online_symbol(symbol)) return 0;
    const uintptr_t address = bbnet_resolve(nid);
    if (!address && log_line) log_line("Online: %s has no online version; the offline one is used\n", symbol);
    return address;
}

void bb_switch_online_image_mapped(uint8_t *image, uint64_t size) {
    if (online) bbnet_image_mapped(image, size);
}

void bb_switch_online_start(void) {
    if (online) bbnet_start();
}

// ---- Linking an account from the launcher's Online page ----

// The network for one link or sign-out, on the page's thread: csrng first (TLS), then the sockets.
static int link_open(char *error, size_t size) {
    const Result random = csrngInitialize();
    if (R_FAILED(random)) {
        snprintf(error, size, "no secure random numbers (csrng %#x)", (unsigned)random);
        return -1;
    }
    const Result sockets = socketInitializeDefault();
    if (R_FAILED(sockets)) {
        csrngExit();
        snprintf(error, size, "the network did not start (sockets %#x)", (unsigned)sockets);
        return -1;
    }
    return 0;
}

static void link_close(void) {
    socketExit();
    csrngExit();
}

const BbOnlineLink *bb_switch_online_link(const char *round_label) {
    // The User-Agent: "bloodborne-ounce/0.1.0".
    static char client[64];
    snprintf(client, sizeof(client), "bloodborne-ounce/%s", round_label && round_label[0] ? round_label : "dev");
    static BbOnlineLink link;
    link = (BbOnlineLink){
        .open = link_open,
        .close = link_close,
        .start = bbnet_link_start,
        .poll = bbnet_link_poll,
        .logout = bbnet_link_logout,
        .client = client,
    };
    return &link;
}
