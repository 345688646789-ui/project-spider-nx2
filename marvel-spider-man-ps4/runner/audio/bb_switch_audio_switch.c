// SPDX-License-Identifier: GPL-2.0-or-later
// Real 48 kHz stereo sink via libounce's audren driver on Switch 2.
#include "device.h"

#include <switch.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { PORTS = 25, RING = 4, MAX_FRAMES = 2048 };
enum { SLOT_BYTES = MAX_FRAMES * 2 * (int)sizeof(int16_t) };
enum { POOL_BYTES = PORTS * RING * SLOT_BYTES };

// One voice after the game's ports plays the trophy chime (bb_audio_device_play_once), from a
// pool of its own made at its first use.
enum { CHIME_VOICE = PORTS, CHIME_MAX_FRAMES = 48000 * 10 };
enum { CHIME_POOL_BYTES = (CHIME_MAX_FRAMES * 2 * (int)sizeof(int16_t) + 0xfff) & ~0xfff };
static uint8_t *chime_pool;
static bool chime_ready;
static AudioDriverWaveBuf chime_wave;

static AudioDriver driver;
static AudioDriverWaveBuf wavebufs[PORTS][RING];
static uint8_t *sample_pool;
static bool voice_used[PORTS];
static bool audren_ready, driver_ready, renderer_started;
static unsigned next_slot[PORTS];
// Guards the driver (audren is not thread-safe). Held only while touching it, never while
// waiting for a free buffer, so one port waiting cannot stall the others.
static Mutex device_lock;

int bb_audio_device_active(void) { return driver_ready; }

// Per-port output rate and underruns (the queue was empty when the next buffer came: the
// speaker ran dry, heard as a click), every 5 s.
static uint64_t stat_start[PORTS], stat_submits[PORTS], stat_frames[PORTS], stat_dry[PORTS];
static void audio_stats(unsigned port, size_t frames, int was_dry)
{
    const uint64_t now = armGetSystemTick();
    if (!stat_start[port]) stat_start[port] = now;
    ++stat_submits[port];
    stat_frames[port] += frames;
    stat_dry[port] += (uint64_t)was_dry;
    const uint64_t span = now - stat_start[port];
    if (span < 5 * armGetSystemTickFreq()) return;
    const double seconds = (double)span / (double)armGetSystemTickFreq();
    fprintf(stderr, "Audio port %u: %.0f buffers/s, %.0f%% of real time, %llu underruns in %.0f s\n",
            port, (double)stat_submits[port] / seconds,
            100.0 * (double)stat_frames[port] / (48000.0 * seconds),
            (unsigned long long)stat_dry[port], seconds);
    stat_start[port] = now;
    stat_submits[port] = stat_frames[port] = stat_dry[port] = 0;
}

void bb_audio_device_exit(void)
{
    if (driver_ready) {
        for (unsigned i = 0; i < PORTS; ++i)
            if (voice_used[i]) {
                audrvVoiceStop(&driver, (int)i);
                audrvVoiceDrop(&driver, (int)i);
            }
        if (chime_ready) {
            audrvVoiceStop(&driver, CHIME_VOICE);
            audrvVoiceDrop(&driver, CHIME_VOICE);
        }
        audrvClose(&driver);
    }
    free(chime_pool);
    chime_pool = NULL;
    chime_ready = false;
    memset(&chime_wave, 0, sizeof(chime_wave));
    if (renderer_started) audrenStopAudioRenderer();
    if (audren_ready) audrenExit();
    free(sample_pool);
    sample_pool = NULL;
    memset(voice_used, 0, sizeof(voice_used));
    memset(wavebufs, 0, sizeof(wavebufs));
    memset(next_slot, 0, sizeof(next_slot));
    driver_ready = renderer_started = audren_ready = false;
}

int bb_audio_device_init(void)
{
    if (audren_ready || driver_ready) return -1;
    static const AudioRendererConfig config = {
        .output_rate = AudioRendererOutputRate_48kHz,
        .num_voices = PORTS + 1, // + the chime voice
        .num_effects = 0,
        .num_sinks = 1,
        .num_mix_objs = 1,
        .num_mix_buffers = 2,
    };
    Result result = audrenInitialize(&config);
    if (R_FAILED(result)) return -1;
    audren_ready = true;

    sample_pool = memalign(AUDREN_MEMPOOL_ALIGNMENT, POOL_BYTES);
    if (!sample_pool) goto failed;
    memset(sample_pool, 0, POOL_BYTES);
    armDCacheFlush(sample_pool, POOL_BYTES);

    result = audrvCreate(&driver, &config, 2);
    if (R_FAILED(result)) goto failed;
    driver_ready = true;
    const int pool_id = audrvMemPoolAdd(&driver, sample_pool, POOL_BYTES);
    if (pool_id < 0 || !audrvMemPoolAttach(&driver, pool_id)) goto failed;
    static const u8 sink_channels[] = {0, 1};
    if (audrvDeviceSinkAdd(&driver, AUDREN_DEFAULT_DEVICE_NAME, 2,
                           sink_channels) < 0) goto failed;
    result = audrvUpdate(&driver);
    if (R_FAILED(result)) goto failed;
    result = audrenStartAudioRenderer();
    if (R_FAILED(result)) goto failed;
    renderer_started = true;
    return 0;

failed:
    bb_audio_device_exit();
    return -1;
}

int bb_audio_device_open(unsigned port)
{
    if (!driver_ready || port >= PORTS || voice_used[port]) return -1;
    mutexLock(&device_lock);
    if (!audrvVoiceInit(&driver, (int)port, 2, PcmFormat_Int16, 48000)) {
        mutexUnlock(&device_lock);
        return -1;
    }
    voice_used[port] = true;
    audrvVoiceSetDestinationMix(&driver, (int)port, AUDREN_FINAL_MIX_ID);
    audrvVoiceSetMixFactor(&driver, (int)port, 1.0f, 0, 0);
    audrvVoiceSetMixFactor(&driver, (int)port, 1.0f, 1, 1);
    audrvVoiceStart(&driver, (int)port);
    const int ok = R_SUCCEEDED(audrvUpdate(&driver));
    mutexUnlock(&device_lock);
    if (!ok) {
        bb_audio_device_close(port);
        return -1;
    }
    return 0;
}

void bb_audio_device_close(unsigned port)
{
    if (!driver_ready || port >= PORTS || !voice_used[port]) return;
    mutexLock(&device_lock);
    audrvVoiceStop(&driver, (int)port);
    audrvVoiceDrop(&driver, (int)port);
    audrvUpdate(&driver);
    mutexUnlock(&device_lock);
    voice_used[port] = false;
    next_slot[port] = 0;
    memset(wavebufs[port], 0, sizeof(wavebufs[port]));
}

int bb_audio_device_submit(unsigned port, const int16_t *stereo, size_t frames)
{
    if (!driver_ready || port >= PORTS || !voice_used[port] || !stereo ||
        !frames || frames > MAX_FRAMES)
        return -1;
    const size_t bytes = frames * 2 * sizeof(int16_t);
    // All 4 slots: a 2-deep queue starves the device (audren reports a buffer done too late to
    // keep it fed).
    enum { QUEUED = RING };
    for (unsigned attempt = 0; attempt < 500; ++attempt) {
        mutexLock(&device_lock);
        if (R_FAILED(audrvUpdate(&driver))) { mutexUnlock(&device_lock); return -1; }
        unsigned busy = 0;
        for (unsigned k = 0; k < RING; ++k)
            if (wavebufs[port][k].state != AudioDriverWaveBufState_Free &&
                wavebufs[port][k].state != AudioDriverWaveBufState_Done)
                ++busy;
        if (busy >= QUEUED) {
            mutexUnlock(&device_lock);
            const struct timespec wait = {0, 500000};
            nanosleep(&wait, NULL);
            continue;
        }
        for (unsigned step = 0; step < RING; ++step) {
            const unsigned slot = (next_slot[port] + step) % RING;
            AudioDriverWaveBuf *wave = &wavebufs[port][slot];
            if (wave->state != AudioDriverWaveBufState_Free &&
                wave->state != AudioDriverWaveBufState_Done)
                continue;
            int dry = 1;
            for (unsigned k = 0; k < RING; ++k)
                if (wavebufs[port][k].state != AudioDriverWaveBufState_Free &&
                    wavebufs[port][k].state != AudioDriverWaveBufState_Done)
                    dry = 0;
            audio_stats(port, frames, dry);
            uint8_t *destination = sample_pool +
                ((size_t)port * RING + slot) * SLOT_BYTES;
            memcpy(destination, stereo, bytes);
            armDCacheFlush(destination, bytes);
            wave->data_pcm16 = (int16_t *)destination;
            wave->size = bytes;
            wave->start_sample_offset = 0;
            wave->end_sample_offset = (int32_t)frames;
            wave->is_looping = false;
            if (!audrvVoiceAddWaveBuf(&driver, (int)port, wave)) {
                mutexUnlock(&device_lock);
                return -1;
            }
            next_slot[port] = (slot + 1) % RING;
            const int ok = R_SUCCEEDED(audrvUpdate(&driver));
            mutexUnlock(&device_lock);
            return ok ? 0 : -1;
        }
        mutexUnlock(&device_lock);
        const struct timespec delay = {0, 500000};
        nanosleep(&delay, NULL);
    }
    return -1; // No released buffer after 250 ms: device is not draining.
}

int bb_audio_device_play_once(const int16_t *stereo, size_t frames)
{
    if (!driver_ready || !stereo || !frames || frames > CHIME_MAX_FRAMES) return -1;
    mutexLock(&device_lock);
    if (!chime_ready) {
        if (!chime_pool) {
            chime_pool = memalign(AUDREN_MEMPOOL_ALIGNMENT, CHIME_POOL_BYTES);
            if (!chime_pool) { mutexUnlock(&device_lock); return -1; }
            memset(chime_pool, 0, CHIME_POOL_BYTES);
            armDCacheFlush(chime_pool, CHIME_POOL_BYTES);
            const int pool_id = audrvMemPoolAdd(&driver, chime_pool, CHIME_POOL_BYTES);
            if (pool_id < 0 || !audrvMemPoolAttach(&driver, pool_id)) {
                printf("Audio: no memory pool for the trophy sound\n");
                mutexUnlock(&device_lock);
                return -1; // the pool stays allocated: audren may hold it
            }
        }
        if (!audrvVoiceInit(&driver, CHIME_VOICE, 2, PcmFormat_Int16, 48000)) {
            printf("Audio: no voice for the trophy sound\n");
            mutexUnlock(&device_lock);
            return -1;
        }
        audrvVoiceSetDestinationMix(&driver, CHIME_VOICE, AUDREN_FINAL_MIX_ID);
        audrvVoiceSetMixFactor(&driver, CHIME_VOICE, 1.0f, 0, 0);
        audrvVoiceSetMixFactor(&driver, CHIME_VOICE, 1.0f, 1, 1);
        chime_ready = true;
    }
    if (R_FAILED(audrvUpdate(&driver)) ||
        (chime_wave.state != AudioDriverWaveBufState_Free &&
         chime_wave.state != AudioDriverWaveBufState_Done)) {
        mutexUnlock(&device_lock);
        return -1;
    }
    const size_t bytes = frames * 2 * sizeof(int16_t);
    memcpy(chime_pool, stereo, bytes);
    armDCacheFlush(chime_pool, bytes);
    memset(&chime_wave, 0, sizeof(chime_wave));
    chime_wave.data_pcm16 = (int16_t *)chime_pool;
    chime_wave.size = bytes;
    chime_wave.start_sample_offset = 0;
    chime_wave.end_sample_offset = (int32_t)frames;
    chime_wave.is_looping = false;
    int ok = audrvVoiceAddWaveBuf(&driver, CHIME_VOICE, &chime_wave);
    if (ok) {
        audrvVoiceStart(&driver, CHIME_VOICE);
        ok = R_SUCCEEDED(audrvUpdate(&driver));
    }
    mutexUnlock(&device_lock);
    return ok ? 0 : -1;
}
