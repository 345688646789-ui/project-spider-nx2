#include "bb_nid.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Switch adaptation of bloodborne-runtime/src/runtime_audio.c's 1.09 ABI.
// Unknown NIDs and failed device operations never report success.
#define _POSIX_C_SOURCE 200809L
#include "bb_switch_audio.h"
#include "device.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { PORTS = 25, MAX_FRAMES = 2048, VOLUME_0DB = 32768 };
#define ERR_NOT_OPENED ((int32_t)0x80260001)
#define ERR_INVALID_PORT ((int32_t)0x80260003)
#define ERR_INVALID_POINTER ((int32_t)0x80260004)
#define ERR_PORT_FULL ((int32_t)0x80260005)
#define ERR_INVALID_SIZE ((int32_t)0x80260006)
#define ERR_INVALID_FORMAT ((int32_t)0x80260007)
#define ERR_INVALID_FREQ ((int32_t)0x80260008)
#define ERR_INVALID_VOLUME ((int32_t)0x80260009)
#define ERR_INVALID_TYPE ((int32_t)0x8026000a)
#define ERR_ALREADY_INIT ((int32_t)0x8026000e)
#define ERR_NOT_INIT ((int32_t)0x8026000f)

typedef struct {
    int used, type, channels, is_float, frames, std_layout;
    int32_t volume[8];
    uint64_t next_deadline_ns, last_output_us;
} Port;

typedef struct {
    uint16_t output;
    uint8_t channel, reserved;
    int16_t volume;
    uint16_t reroute;
    uint64_t flag, reserved64[2];
} PortState;
_Static_assert(sizeof(PortState) == 32, "PS4 AudioOut port state layout");

static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static Port ports[PORTS];
static int initialized;

static uint64_t now_ns(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) return 0;
    return (uint64_t)time.tv_sec * UINT64_C(1000000000) +
           (uint64_t)time.tv_nsec;
}

static void wait_until(uint64_t deadline)
{
    uint64_t now;
    while (deadline && (now = now_ns()) && now < deadline) {
        const uint64_t remaining = deadline - now;
        struct timespec delay = {
            .tv_sec = (time_t)(remaining / UINT64_C(1000000000)),
            .tv_nsec = (long)(remaining % UINT64_C(1000000000)),
        };
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
    }
}

static int port_range(int type, int *first, int *last)
{
    switch (type) {
    case 0: *first = 0; *last = 7; return 1;
    case 1: *first = 8; *last = 8; return 1;
    case 2: *first = 9; *last = 12; return 1;
    case 3: *first = 13; *last = 16; return 1;
    case 4: *first = 17; *last = 20; return 1;
    case 126: *first = 21; *last = 22; return 1;
    case 127: *first = 23; *last = 24; return 1;
    default: return 0;
    }
}

static Port *port_of(int32_t handle, int32_t *error)
{
    const unsigned id = (unsigned)handle & 0xffu;
    if ((handle & 0x3f000000) != 0x20000000 || id >= PORTS) {
        *error = ERR_INVALID_PORT;
        return NULL;
    }
    if (!ports[id].used) {
        *error = ERR_NOT_OPENED;
        return NULL;
    }
    return &ports[id];
}

static int32_t audio_init(void)
{
    pthread_mutex_lock(&audio_lock);
    if (initialized) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_ALREADY_INIT;
    }
    if (bb_audio_device_init()) {
        pthread_mutex_unlock(&audio_lock);
        fputs("Switch audio: audren initialization failed\n", stderr);
        return ERR_NOT_INIT;
    }
    initialized = 1;
    pthread_mutex_unlock(&audio_lock);
    return 0;
}

static int32_t audio_open(int32_t user, int32_t type, int32_t index,
                          uint32_t length, uint32_t freq, uint32_t param)
{
    (void)user;
    (void)index;
    pthread_mutex_lock(&audio_lock);
    if (!initialized) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_NOT_INIT;
    }
    if (!length || length > MAX_FRAMES || (length & 0xff)) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_INVALID_SIZE;
    }
    if (freq != 48000) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_INVALID_FREQ;
    }
    const unsigned format = param & 0xff;
    if (format > 7) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_INVALID_FORMAT;
    }
    int first, last;
    if (!port_range(type, &first, &last)) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_INVALID_TYPE;
    }
    int id = -1;
    for (int i = first; i <= last; ++i)
        if (!ports[i].used) { id = i; break; }
    if (id < 0) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_PORT_FULL;
    }
    if (bb_audio_device_open((unsigned)id)) {
        pthread_mutex_unlock(&audio_lock);
        fprintf(stderr, "Switch audio: audren voice %d open failed\n", id);
        return ERR_NOT_INIT;
    }
    static const int channels[8] = {1, 2, 8, 1, 2, 8, 8, 8};
    Port *p = &ports[id];
    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->type = type;
    p->channels = channels[format];
    p->is_float = format >= 3 && format != 6;
    p->frames = (int)length;
    p->std_layout = format >= 6;
    for (int i = 0; i < 8; ++i) p->volume[i] = VOLUME_0DB;
    fprintf(stderr, "Audio open port %d: type %d, format %u (%d channels, %s%s), %u frames\n", id, type,
            format, p->channels, p->is_float ? "float" : "s16", p->std_layout ? ", standard layout" : "",
            length);
    pthread_mutex_unlock(&audio_lock);
    return (type << 16) | id | 0x20000000;
}

static int32_t audio_close(int32_t handle)
{
    pthread_mutex_lock(&audio_lock);
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (p) {
        const unsigned id = (unsigned)(p - ports);
        bb_audio_device_close(id);
        memset(p, 0, sizeof(*p));
    }
    pthread_mutex_unlock(&audio_lock);
    return p ? 0 : error;
}

static float source_sample(const Port *p, const void *data,
                           size_t frame, int channel)
{
    const size_t index = frame * (size_t)p->channels + (size_t)channel;
    float sample;
    if (p->is_float) {
        memcpy(&sample, (const uint8_t *)data + index * 4, 4);
        if (sample != sample) sample = 0.0f; // NaN cannot become PCM.
    } else {
        int16_t signed_sample;
        memcpy(&signed_sample, (const uint8_t *)data + index * 2, 2);
        sample = (float)signed_sample / 32768.0f;
    }
    return sample * ((float)p->volume[channel] / 32768.0f);
}

// A soft knee above 0.9 instead of hard clipping (the 7.1 to stereo downmix adds up to ~2.9x
// full scale on loud scenes; hard clipping sounds like tearing). Unchanged below 0.9.
static int16_t pcm16(float sample)
{
    if (sample != sample) sample = 0.0f;
    const float magnitude = fabsf(sample);
    if (magnitude > 0.9f) {
        const float limited = 0.9f + 0.1f * tanhf((magnitude - 0.9f) * 10.0f);
        sample = sample < 0 ? -limited : limited;
    }
    const float scaled = sample * 32767.0f;
    return (int16_t)(scaled >= 32767.0f ? 32767 : scaled <= -32768.0f ? -32768 : scaled);
}

static void convert_stereo(const Port *p, const void *data, int16_t *stereo)
{
    for (int frame = 0; frame < p->frames; ++frame) {
        float left = source_sample(p, data, (size_t)frame, 0);
        float right = p->channels == 1 ? left :
                      source_sample(p, data, (size_t)frame, 1);
        if (p->channels == 8) {
            const float center = source_sample(p, data, (size_t)frame, 2);
            const float lfe = source_sample(p, data, (size_t)frame, 3);
            const int side_left = p->std_layout ? 6 : 4;
            const int side_right = p->std_layout ? 7 : 5;
            const int back_left = p->std_layout ? 4 : 6;
            const int back_right = p->std_layout ? 5 : 7;
            left += 0.70710678f * center + 0.5f * lfe +
                    0.70710678f * source_sample(p, data, (size_t)frame, side_left) +
                    0.5f * source_sample(p, data, (size_t)frame, back_left);
            right += 0.70710678f * center + 0.5f * lfe +
                     0.70710678f * source_sample(p, data, (size_t)frame, side_right) +
                     0.5f * source_sample(p, data, (size_t)frame, back_right);
        }
        stereo[(size_t)frame * 2] = pcm16(left);
        stereo[(size_t)frame * 2 + 1] = pcm16(right);
    }
}

static int32_t audio_output(int32_t handle, const void *data)
{
    pthread_mutex_lock(&audio_lock);
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (!p) {
        pthread_mutex_unlock(&audio_lock);
        return error;
    }
    // With the real sink, its 4-buffer queue paces the game, as PS4 audio output blocks until a
    // buffer is free (a software deadline on top lets the queue run dry: crackling). The submit
    // runs outside audio_lock, so one port waiting on the device does not stall the others.
    if (data && bb_audio_device_active()) {
        int16_t stereo[MAX_FRAMES * 2];
        const unsigned index = (unsigned)(p - ports);
        convert_stereo(p, data, stereo);
        const int frames = p->frames, channels = p->channels;
        pthread_mutex_unlock(&audio_lock);
        if (bb_audio_device_submit(index, stereo, (size_t)frames)) {
            fputs("Switch audio: audren buffer submission failed\n", stderr);
            return ERR_NOT_INIT;
        }
        pthread_mutex_lock(&audio_lock);
        p = port_of(handle, &error);
        if (p) p->last_output_us = now_ns() / 1000;
        pthread_mutex_unlock(&audio_lock);
        return frames * channels;
    }
    const uint64_t period = (uint64_t)p->frames * UINT64_C(1000000000) / 48000;
    const uint64_t now = now_ns();
    if (!now) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_NOT_INIT;
    }
    if (!p->next_deadline_ns || now > p->next_deadline_ns + 8 * period)
        p->next_deadline_ns = now;
    const uint64_t deadline = p->next_deadline_ns;
    p->next_deadline_ns += period;
    pthread_mutex_unlock(&audio_lock);
    wait_until(deadline);

    pthread_mutex_lock(&audio_lock);
    p = port_of(handle, &error);
    if (!p) {
        pthread_mutex_unlock(&audio_lock);
        return error;
    }
    if (data) {
        int16_t stereo[MAX_FRAMES * 2];
        convert_stereo(p, data, stereo);
        if (bb_audio_device_submit((unsigned)(p - ports), stereo,
                                   (size_t)p->frames)) {
            pthread_mutex_unlock(&audio_lock);
            fputs("Switch audio: audren buffer submission failed\n", stderr);
            return ERR_NOT_INIT;
        }
    }
    p->last_output_us = now_ns() / 1000;
    const int32_t samples = data ? p->frames * p->channels : 0;
    pthread_mutex_unlock(&audio_lock);
    return samples;
}

static int32_t audio_volume(int32_t handle, int32_t flags,
                            const int32_t *volume)
{
    pthread_mutex_lock(&audio_lock);
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (!p) {
        pthread_mutex_unlock(&audio_lock);
        return error;
    }
    if (!volume) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_INVALID_POINTER;
    }
    for (int c = 0; c < 8; ++c) {
        if ((flags & (1 << c)) &&
            (volume[c] < 0 || volume[c] > VOLUME_0DB)) {
            pthread_mutex_unlock(&audio_lock);
            return ERR_INVALID_VOLUME;
        }
    }
    for (int c = 0; c < 8; ++c)
        if (flags & (1 << c)) p->volume[c] = volume[c];
    pthread_mutex_unlock(&audio_lock);
    return 0;
}

static int32_t audio_state(int32_t handle, PortState *state)
{
    pthread_mutex_lock(&audio_lock);
    int32_t error = 0;
    Port *p = port_of(handle, &error);
    if (!p) {
        pthread_mutex_unlock(&audio_lock);
        return error;
    }
    if (!state) {
        pthread_mutex_unlock(&audio_lock);
        return ERR_INVALID_POINTER;
    }
    memset(state, 0, sizeof(*state));
    switch (p->type) {
    case 2: case 3: state->output = 0x40; state->channel = 1; break;
    case 4: state->output = 0x04; state->channel = 1;
            state->volume = 127; break;
    default: state->output = 0x01;
             state->channel = (uint8_t)(p->channels > 2 ? 2 : p->channels);
             break;
    }
    pthread_mutex_unlock(&audio_lock);
    return 0;
}


typedef struct {
    int32_t handle;
    int32_t pad;
    const void *ptr;
} AudioOutOutputParam;

static int32_t audio_outputs(const AudioOutOutputParam *params, uint32_t num)
{
    if (!params) return ERR_INVALID_POINTER;
    int32_t last = 0;
    for (uint32_t i = 0; i < num; ++i) {
        int32_t r = audio_output(params[i].handle, params[i].ptr);
        if (r < 0) return r;
        last = r;
    }
    return last;
}

uintptr_t bb_switch_audio_resolve(const char *nid)
{
    if (!nid) return 0;
    if (bb_nid_eq(nid, "JfEPXVxhFqA#G#H")) return (uintptr_t)audio_init;
    if (bb_nid_eq(nid, "ekNvsT22rsY#G#H")) return (uintptr_t)audio_open;
    if (bb_nid_eq(nid, "b+uAV89IlxE#G#H")) return (uintptr_t)audio_volume;
    if (bb_nid_eq(nid, "QOQtbeDqsT4#G#H")) return (uintptr_t)audio_output;
    if (bb_nid_eq(nid, "s1--uE9mBFw#G#H")) return (uintptr_t)audio_close;
    if (bb_nid_eq(nid, "GrQ9s4IrNaQ#G#H")) return (uintptr_t)audio_state;
    if (bb_nid_eq(nid, "w3PdaSTSwGE#G#H")) return (uintptr_t)audio_outputs;
    return 0;
}

void bb_switch_audio_shutdown(void)
{
    pthread_mutex_lock(&audio_lock);
    if (initialized) {
        for (unsigned i = 0; i < PORTS; ++i)
            if (ports[i].used) bb_audio_device_close(i);
        bb_audio_device_exit();
    }
    memset(ports, 0, sizeof(ports));
    initialized = 0;
    pthread_mutex_unlock(&audio_lock);
}
