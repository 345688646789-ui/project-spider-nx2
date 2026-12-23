// SPDX-License-Identifier: GPL-2.0-or-later
// sceAvPlayer without a video decoder (the renderer's ffmpeg player is not built for Switch).
// Each player accepts sources and reports the state changes of a movie that reached its end at
// once: StateReady when a source is added, StatePlay then StateStop when started. It never has
// a video or audio frame and is never active, so the game moves past its intro movies.
// Init data layouts and event values follow pinned shadPS4 core/libraries/avplayer/avplayer.h.
#include "bb_switch_avplayer.h"
#include "cpu/bbcpu.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

enum { EVENT_STOP = 0x01, EVENT_READY = 0x02, EVENT_PLAY = 0x03, MAX_PLAYERS = 8 };
typedef struct {
    bool used;
    uint64_t callback_object, callback;
} Player;
static Player players[MAX_PLAYERS];

static Player *player_new(uint64_t object, uint64_t callback)
{
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        if (__atomic_test_and_set(&players[i].used, __ATOMIC_ACQ_REL)) continue;
        players[i].callback_object = object;
        players[i].callback = callback;
        return &players[i];
    }
    return NULL;
}

static Player *player(void *handle)
{
    Player *p = handle;
    return p >= players && p < players + MAX_PLAYERS && p->used ? p : NULL;
}

static void emit(Player *p, int event)
{
    if (!p || !p->callback) return;
    const uint64_t args[4] = {p->callback_object, (uint64_t)event, 0, 0};
    bbcpu_call((uintptr_t)p->callback, 4, args);
}

static uint64_t read64(const void *base, size_t offset)
{
    uint64_t v;
    memcpy(&v, (const uint8_t *)base + offset, sizeof(v));
    return v;
}

// AvPlayerInitData: memory (5 pointers) and file (5 pointers) replacements, then the event
// replacement {object, callback} at byte 80.
static void *av_init(const void *init)
{
    Player *p = init ? player_new(read64(init, 80), read64(init, 88)) : NULL;
    fprintf(stderr, "AvPlayer: player %p without a decoder (movies end at once)\n", (void *)p);
    return p;
}
// AvPlayerInitDataEx: this_size first, so the event replacement starts at byte 88.
static int32_t av_init_ex(const void *init, void **handle)
{
    if (!init || !handle) return -1;
    Player *p = player_new(read64(init, 88), read64(init, 96));
    *handle = p;
    fprintf(stderr, "AvPlayer: player %p (Ex) without a decoder (movies end at once)\n", (void *)p);
    return p ? 0 : -1;
}
static int32_t av_post_init(void *h, const void *data) { (void)data; return player(h) ? 0 : -1; }
static int32_t av_add_source(void *h, const char *path)
{
    Player *p = player(h);
    if (!p) return -1;
    fprintf(stderr, "AvPlayer: source %s skipped\n", path ? path : "(null)");
    emit(p, EVENT_READY);
    return 0;
}
static int32_t av_add_source_ex(void *h, uint32_t uri_type, const void *source)
{
    (void)uri_type;
    return av_add_source(h, source ? *(const char *const *)source : NULL);
}
static int32_t av_start(void *h)
{
    Player *p = player(h);
    if (!p) return -1;
    emit(p, EVENT_PLAY);
    emit(p, EVENT_STOP);
    return 0;
}
static int32_t av_ok(void *h) { return player(h) ? 0 : -1; }
static int32_t av_ok1(void *h, uint64_t a) { (void)a; return player(h) ? 0 : -1; }
static bool av_inactive(void *h) { (void)h; return false; }
static bool av_no_frame(void *h, void *frame) { (void)h; (void)frame; return false; }
static int32_t av_stream_count(void *h) { (void)h; return 0; }
static int32_t av_stream_info(void *h, uint32_t index, void *info) { (void)h; (void)index; (void)info; return -1; }
static uint64_t av_current_time(void *h) { (void)h; return 0; }
static int32_t av_close(void *h)
{
    Player *p = player(h);
    if (!p) return -1;
    p->callback = 0;
    __atomic_clear(&p->used, __ATOMIC_RELEASE);
    return 0;
}

uintptr_t bb_switch_avplayer_resolve(const char *symbol)
{
    if (!symbol || strncmp(symbol, "sceAvPlayer", 11)) return 0;
    static const struct { const char *name; void *fn; } table[] = {
        {"sceAvPlayerInit", av_init}, {"sceAvPlayerInitEx", av_init_ex},
        {"sceAvPlayerPostInit", av_post_init}, {"sceAvPlayerAddSource", av_add_source},
        {"sceAvPlayerAddSourceEx", av_add_source_ex}, {"sceAvPlayerStart", av_start},
        {"sceAvPlayerStop", av_ok}, {"sceAvPlayerPause", av_ok}, {"sceAvPlayerResume", av_ok},
        {"sceAvPlayerSetLooping", av_ok1}, {"sceAvPlayerEnableStream", av_ok1},
        {"sceAvPlayerDisableStream", av_ok1}, {"sceAvPlayerChangeStream", av_ok1},
        {"sceAvPlayerJumpToTime", av_ok1}, {"sceAvPlayerSetAvSyncMode", av_ok1},
        {"sceAvPlayerSetTrickSpeed", av_ok1}, {"sceAvPlayerSetLogCallback", av_ok1},
        {"sceAvPlayerIsActive", av_inactive}, {"sceAvPlayerGetVideoData", av_no_frame},
        {"sceAvPlayerGetVideoDataEx", av_no_frame}, {"sceAvPlayerGetAudioData", av_no_frame},
        {"sceAvPlayerStreamCount", av_stream_count}, {"sceAvPlayerGetStreamInfo", av_stream_info},
        {"sceAvPlayerCurrentTime", av_current_time}, {"sceAvPlayerClose", av_close},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (!strcmp(table[i].name, symbol)) return (uintptr_t)table[i].fn;
    return 0;
}
