// SPDX-License-Identifier: GPL-2.0-or-later
// The trophy sound, found as shadPS4 finds its own: the player's
// user/custom_trophy/trophy.wav (PCM 8/16/24/32-bit or float, any rate and channel count), else a
// short chime made here (none is included). It is read once, at the first unlock, as 48 kHz
// stereo, and played on the audio device's own voice when a popup appears (the popup calls
// bb_switch_trophy_sound_play). trophy.mp3, which shadPS4 also reads, is not supported.
#include "bb_switch_trophy_sound.h"

#include "device.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RATE = 48000, MAX_FRAMES = RATE * 10, MAX_FILE = 32 << 20 };

static int16_t *sound;
static size_t sound_frames;
static atomic_int state; // 0 not read yet, 1 ready, -1 nothing to play

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

static float wav_sample(const uint8_t *p, unsigned bytes, unsigned format)
{
    if (format == 3) {
        float f;
        memcpy(&f, p, sizeof(f));
        return isfinite(f) ? f : 0.0f;
    }
    switch (bytes) {
    case 1: return ((int)p[0] - 128) / 128.0f;
    case 2: return (int16_t)le16(p) / 32768.0f;
    case 3: return (float)((int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8) /
                   8388608.0f;
    default: return (float)(int32_t)le32(p) / 2147483648.0f;
    }
}

// A RIFF WAVE file as 48 kHz stereo (mono to both sides; of more channels, the front pair),
// resampled linearly and cut at 10 s. 0 on success.
static int decode_wav(const uint8_t *d, size_t n, int16_t **out, size_t *frames)
{
    if (n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return -1;
    unsigned format = 0, channels = 0, rate = 0, bits = 0, align = 0;
    const uint8_t *data = NULL;
    size_t data_size = 0;
    for (size_t at = 12; at + 8 <= n;) {
        const uint32_t size = le32(d + at + 4);
        const uint8_t *body = d + at + 8;
        const size_t avail = n - at - 8;
        if (!memcmp(d + at, "fmt ", 4) && size >= 16 && avail >= 16) {
            format = le16(body);
            channels = le16(body + 2);
            rate = le32(body + 4);
            align = le16(body + 12);
            bits = le16(body + 14);
            if (format == 0xfffe && size >= 26 && avail >= 26) format = le16(body + 24);
        } else if (!memcmp(d + at, "data", 4) && !data) {
            data = body;
            data_size = size < avail ? size : avail;
        }
        if (size > avail) break;
        at += 8 + (size_t)size + (size & 1);
    }
    const unsigned bytes = bits / 8;
    if (!data || !channels || channels > 8 || rate < 8000 || rate > 192000 || bits % 8 ||
        !bytes || bytes > 4 || align != channels * bytes)
        return -1;
    if (!(format == 1 || (format == 3 && bits == 32))) return -1;
    const size_t in_frames = data_size / align;
    if (!in_frames) return -1;
    size_t count = (size_t)((uint64_t)in_frames * RATE / rate);
    if (count > MAX_FRAMES) count = MAX_FRAMES;
    if (!count) return -1;
    int16_t *pcm = malloc(count * 2 * sizeof(int16_t));
    if (!pcm) return -1;
    for (size_t i = 0; i < count; ++i) {
        const double position = (double)i * rate / RATE;
        const size_t f0 = (size_t)position, f1 = f0 + 1 < in_frames ? f0 + 1 : f0;
        const float t = (float)(position - (double)f0);
        for (unsigned side = 0; side < 2; ++side) {
            const unsigned channel = channels == 1 ? 0 : side;
            const float a = wav_sample(data + f0 * align + channel * bytes, bytes, format);
            const float b = wav_sample(data + f1 * align + channel * bytes, bytes, format);
            float v = a + (b - a) * t;
            v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
            pcm[i * 2 + side] = (int16_t)lrintf(v * 32767.0f);
        }
    }
    *out = pcm;
    *frames = count;
    return 0;
}

// The port's own chime: two soft bell tones a fifth apart, 0.9 s.
static int make_chime(int16_t **out, size_t *frames)
{
    const size_t count = RATE * 9 / 10;
    int16_t *pcm = malloc(count * 2 * sizeof(int16_t));
    if (!pcm) return -1;
    static const struct { double start, frequency; } tones[] = {{0.0, 880.0}, {0.11, 1318.5}};
    const double pi = 3.14159265358979323846;
    for (size_t i = 0; i < count; ++i) {
        const double t = (double)i / RATE;
        double v = 0.0;
        for (size_t k = 0; k < sizeof(tones) / sizeof(tones[0]); ++k) {
            const double dt = t - tones[k].start;
            if (dt < 0.0) continue;
            const double envelope = (1.0 - exp(-dt / 0.004)) * exp(-dt / 0.22);
            v += envelope * (sin(2.0 * pi * tones[k].frequency * dt) +
                             0.3 * exp(-dt / 0.08) * sin(4.0 * pi * tones[k].frequency * dt));
        }
        const int16_t sample = (int16_t)lrint(v * 0.1 * 32767.0); // about as loud as a typical chime file
        pcm[i * 2] = pcm[i * 2 + 1] = sample;
    }
    *out = pcm;
    *frames = count;
    return 0;
}

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *data = NULL;
    long length = -1;
    if (!fseek(f, 0, SEEK_END) && (length = ftell(f)) > 0 && length <= MAX_FILE && !fseek(f, 0, SEEK_SET) &&
        (data = malloc((size_t)length)) && fread(data, 1, (size_t)length, f) != (size_t)length) {
        free(data);
        data = NULL;
    }
    fclose(f);
    if (data) *size = (size_t)length;
    return data;
}

void bb_switch_trophy_sound_prepare(const char *dir)
{
    if (atomic_load_explicit(&state, memory_order_acquire) != 0) return;
    char path[512];
    if (dir && snprintf(path, sizeof(path), "%s/trophy.mp3", dir) < (int)sizeof(path)) {
        FILE *mp3 = fopen(path, "rb");
        if (mp3) {
            fclose(mp3);
            printf("Trophy sound: %s is not read (MP3 is not supported yet; use trophy.wav)\n", path);
        }
    }
    size_t size = 0;
    uint8_t *file = NULL;
    if (dir && snprintf(path, sizeof(path), "%s/trophy.wav", dir) < (int)sizeof(path))
        file = read_file(path, &size);
    if (file) {
        if (!decode_wav(file, size, &sound, &sound_frames))
            printf("Trophy sound: %s (%.1f s)\n", path, (double)sound_frames / RATE);
        else
            printf("Trophy sound: %s is not a WAV the port can read; its own chime is used\n", path);
        free(file);
    }
    if (!sound && !make_chime(&sound, &sound_frames))
        printf("Trophy sound: the port's chime (put a trophy.wav in %s for your own)\n", dir ? dir : "?");
    atomic_store_explicit(&state, sound ? 1 : -1, memory_order_release);
}

void bb_switch_trophy_sound_play(void)
{
    if (atomic_load_explicit(&state, memory_order_acquire) == 1)
        bb_audio_device_play_once(sound, sound_frames);
}
