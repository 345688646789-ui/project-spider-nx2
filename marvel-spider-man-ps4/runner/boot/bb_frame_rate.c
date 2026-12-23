// The game's frame rate set free: the values of the frame rate hooks.
//
// From bbport 0.6/0.7 (deadinside28/bloodborne_pc, gpu/shim/bbport_frame_rate.cpp: FrameStep,
// ClothStiffnessFactor, the pacer's mode). On desktop those hooks patch the game's code; here the
// recompiler changes the generated code of the same instructions (recomp/frame-sites.txt,
// bbrecomp.c's BB_RECOMP_SITES) and they call these functions or read bb_frame_live.
//
// The game's main loop (0x2018d20) runs its frame pacer (0x2034770: it spins on gettimeofday until
// its frame time, 1/30 s, has passed, and measures the frame at [pacer + 0x264]) and then steps the
// game by a fixed 1/30 s. With the hooks the pacer waits for the shortest frame only (1/60 s by
// default: the display's rate) and the game steps by the measured frame time, 1/60 to 1/30 s:
// from 30 to 60 FPS the game runs at its real speed; below 30 FPS it slows down, as on the PS4.
//
// config.ini's fps (sdmc:/switch/sm_ps4/config.ini): 60 when unset, 30 or locked the
// game's own pacing (the hooks off), a number up to 480 the most frames a second, uncap 480.
// BB_FPS in sdmc:/switch/sm_ps4/dev/env.txt (tests) wins over it; BB_FPS_LIMIT there limits it further.
//
// 30 FPS while a cutscene plays, unless config.ini cutscene_30fps = off (for a mod that fixes
// cutscenes above 30).
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define FRAME30 (1.0f / 30.0f)
#define MAX_RATE 480 // bbport: the game's loading screens break above it

int bb_frame_unlocked;
// The pacer sleeps, then spins the rest (frame-sites.txt 0x2034ad7), from 2 ms before the frame's
// time instead of the game's 5 ms (its margin floats at image +0x4929394 and +0x4929398, read by
// the pacer alone). BB_PACER_SLEEP=0 in env.txt: spin the whole wait.
int bb_pacer_sleep = 1;
// [0] dt, [1] shortest, [4] the damping at image 0x490b5b0 (0.95; patches change it) and [5..7]
// 0.95 per 30 FPS frame, [8] a 1/30 approach, [9] a 0.1 approach,
// [10] -0.1, [11] +0.1, [12] 0.8 per 30 FPS frame, [13] dt x 30, [14] 1.0 (frame-sites.txt).
__attribute__((aligned(64))) float bb_frame_live[16] = {
    FRAME30, FRAME30, 0.0f, 0.0f, 0.95f, 0.95f, 0.95f, 0.95f,
    FRAME30, 0.1f, -0.1f, 0.1f, 0.8f, 1.0f, 1.0f, 0.0f,
};

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static uintptr_t g_image;
static float g_damping = 0.95f;
static int g_cutscene;
static int g_cutscene_hold = 1;
static void (*g_report)(const char *format, ...);

// The cutscene player (SprjRemo, its pointer at image 0x5540058; the player at +0x8): flags at
// +0x168, bit 0 playing, bit 1 its camera in use.
static int cutscene_playing(void) {
    if (!g_image) return 0;
    const uint64_t remo = *(const volatile uint64_t *)(g_image + 0x5540058);
    if (!remo) return 0;
    const uint64_t player = *(const volatile uint64_t *)(uintptr_t)(remo + 0x8);
    return player && (*(const volatile uint8_t *)(uintptr_t)(player + 0x168) & 3);
}

static float shortest_frame(void) { return g_cutscene && g_cutscene_hold ? FRAME30 : bb_frame_live[1]; }

// The main loop's step (rbx: the pacer). This frame's values; the step the game takes.
uint32_t bb_frame_step(uint64_t pacer) {
    if (!bb_frame_unlocked) return 0x3d088889u; // 1/30
    float measured;
    memcpy(&measured, (const void *)(uintptr_t)(pacer + 0x264), sizeof(measured));
    const float shortest = shortest_frame();
    float dt = isfinite(measured) ? measured : FRAME30;
    if (dt < shortest) dt = shortest;
    if (dt > FRAME30) dt = FRAME30;
    const float frames = dt * 30.0f; // the frame's length in 30 FPS frames
    const float decay95 = powf(0.95f, frames);
    bb_frame_live[0] = dt;
    bb_frame_live[4] = powf(g_damping, frames);
    for (int i = 5; i < 8; ++i) bb_frame_live[i] = decay95;
    bb_frame_live[8] = 1.0f - powf(1.0f - FRAME30, frames);
    bb_frame_live[9] = 1.0f - powf(0.9f, frames);
    bb_frame_live[10] = -0.1f * frames;
    bb_frame_live[11] = 0.1f * frames;
    bb_frame_live[12] = powf(0.8f, frames);
    bb_frame_live[13] = frames;
    return float_bits(dt);
}

// For the renderer (BbFrameRate, renderer/bridge/bb_switch_desktop_stubs.cpp): 1 when the
// frame rate is free (fps above 30), so the game's flips go out on every vblank; and its most
// frames a second (30 while locked).
void bb_display_rate_apply(int most) __attribute__((weak)); // the renderer bridge
int bb_frame_rate_unlocked(void) { return bb_frame_unlocked; }
int bb_frame_rate_most(void) {
    return bb_frame_unlocked ? (int)lroundf(1.0f / bb_frame_live[1]) : 30;
}

// The in-game menu's frame rate (config.ini's fps values) while the game runs: between the
// unlocked values at once; 30, or anything when the game started at 30 (the hooks off), at the
// next start. 1 when applied.
int bb_frame_rate_set_live(const char *fps) {
    if (!bb_frame_unlocked || !fps || !*fps) return 0;
    int rate;
    if (!strcmp(fps, "uncap")) rate = MAX_RATE;
    else if (!strcmp(fps, "unlocked")) rate = 60;
    else rate = atoi(fps);
    if (rate <= 30) return 0;
    if (rate > MAX_RATE) rate = MAX_RATE;
    bb_frame_live[1] = 1.0f / (float)rate;
    if (bb_display_rate_apply) bb_display_rate_apply(rate);
    return 1;
}

void bb_frame_rate_set_cutscene_hold(int on) { g_cutscene_hold = on != 0; }

// Subsystems stepped by a fixed 1/30 s: the frame's time.
uint32_t bb_frame_dt_bits(void) {
    return bb_frame_unlocked ? float_bits(bb_frame_live[0]) : 0x3d088889u;
}

// The pacer's mode, after the game chose it (r12: the pacer): one vblank (+0x10), no flip skip
// (+0x14), the shortest frame as the frame time target (+0x18), no vblank counts (+0x268).
// Every frame, before the step.
void bb_frame_pacer_mode(uint64_t pacer) {
    if (!bb_frame_unlocked) return;
    const int cutscene = cutscene_playing();
    if (cutscene != g_cutscene) {
        g_cutscene = cutscene;
        if (g_report)
            g_report(!cutscene ? "Frame rate: cutscene over\n"
                     : g_cutscene_hold ? "Frame rate: cutscene, 30 FPS\n"
                                       : "Frame rate: cutscene, not held at 30 FPS (cutscene_30fps = off)\n");
    }
    const uint32_t one = 1;
    const uint8_t no = 0;
    const uint64_t none = 0;
    const float target = shortest_frame();
    memcpy((void *)(uintptr_t)(pacer + 0x10), &one, sizeof(one));
    memcpy((void *)(uintptr_t)(pacer + 0x14), &no, sizeof(no));
    memcpy((void *)(uintptr_t)(pacer + 0x18), &target, sizeof(float));
    memcpy((void *)(uintptr_t)(pacer + 0x268), &none, sizeof(none));
}

// Havok's cloth stiffness factor (0x1167a80) at its exit: the address of what it is multiplied
// by. Constraint sets of type 5, 8 and 10 keep the game's; the others are pulled as far a second
// as at 30 FPS (x frames, ClothStiffnessFactor of bbport 0.7).
uint64_t bb_frame_cloth_scale(uint64_t type) {
    const uint32_t t = (uint32_t)type;
    return (uint64_t)(uintptr_t)(t == 5 || t == 8 || t == 10 ? &bb_frame_live[14] : &bb_frame_live[13]);
}

// The same hooks where bbcpu's translator runs the game's code: frame-sites.txt's sites as the
// translator's (bbcpu.h's BbJitSite).
typedef struct {
    uint64_t address;
    int (*call)(uint64_t r[16], uint8_t (*ymm)[32]);
    const int *gate;
    uint64_t operand_from, operand_to;
} BbJitSite;
void bbcpu_jit_set_sites(const BbJitSite *sites, size_t count) __attribute__((weak));

static float guest_float(uint64_t address) {
    float value;
    memcpy(&value, (const void *)(uintptr_t)address, sizeof(value));
    return value;
}
static void guest_store32(uint64_t address, uint32_t value) {
    memcpy((void *)(uintptr_t)address, &value, sizeof(value));
}
// A VEX scalar float result in xmm0: bits 32-127 kept, the ymm's upper half cleared.
static void set_xmm0_float(uint8_t (*ymm)[32], float value) {
    memcpy(ymm[0], &value, sizeof(value));
    memset(ymm[0] + 16, 0, 16);
}
static float xmm0_float(uint8_t (*ymm)[32]) {
    float value;
    memcpy(&value, ymm[0], sizeof(value));
    return value;
}

// The main loop's step: `mov dword [rbp - 0x38], 1/30` (rbx the pacer).
static int site_step(uint64_t r[16], uint8_t (*ymm)[32]) {
    (void)ymm;
    guest_store32(r[5] - 0x38, bb_frame_step(r[3]));
    return 0;
}
static int site_fixed_b8(uint64_t r[16], uint8_t (*ymm)[32]) {
    (void)ymm;
    guest_store32(r[5] - 0x48, bb_frame_dt_bits());
    return 0;
}
static int site_fixed_d0(uint64_t r[16], uint8_t (*ymm)[32]) {
    (void)ymm;
    guest_store32(r[5] - 0x30, bb_frame_dt_bits());
    return 0;
}
// After the game chose the pacer's mode (r12 the pacer), then the instruction.
static int site_pacer_mode(uint64_t r[16], uint8_t (*ymm)[32]) {
    (void)ymm;
    bb_frame_pacer_mode(r[12]);
    return 1;
}
// The `je` over `mov eax, [r12 + 0x10]` goes while the hooks are on.
static int site_pacer_late(uint64_t r[16], uint8_t (*ymm)[32]) {
    (void)r; (void)ymm;
    return !bb_frame_unlocked;
}
// The run's wall check: vdivss xmm0, xmm0, [rbp - 0x74] in place of vmulss by 30.
static int site_run_speed(uint64_t r[16], uint8_t (*ymm)[32]) {
    if (!bb_frame_unlocked) return 1;
    set_xmm0_float(ymm, xmm0_float(ymm) / guest_float(r[5] - 0x74));
    return 0;
}
// Havok's cloth stiffness factor at its exit (r15 the constraint set): x the frame's scale, then
// the instruction (add rsp, 8).
static int site_cloth(uint64_t r[16], uint8_t (*ymm)[32]) {
    if (!bb_frame_unlocked) return 1;
    uint32_t type;
    memcpy(&type, (const void *)(uintptr_t)(r[15] + 0x18), sizeof(type));
    r[0] = bb_frame_cloth_scale(type);
    set_xmm0_float(ymm, xmm0_float(ymm) * guest_float(r[0]));
    return 1;
}

static int image_has(uintptr_t image, uint64_t offset, const char *hex) {
    const uint8_t *at = (const uint8_t *)(image + offset);
    for (size_t i = 0; hex[i] && hex[i + 1]; i += 3)
        if (*at++ != (uint8_t)strtoul((char[3]){hex[i], hex[i + 1], 0}, NULL, 16)) return 0;
    return 1;
}

static void register_sites(uintptr_t image) {
    if (!bbcpu_jit_set_sites) return;
    // optional: where a patch moves the instruction (Enemy Control's rewrite of its function), used
    // only when the instruction is there.
    static const struct { uint64_t at, expect_at; const char *expect; int (*call)(uint64_t *, uint8_t (*)[32]); int optional; } calls[] = {
        {0x2018e36, 0x2018e36, "c7 45 c8 89 88 08 3d", site_step, 0},
        {0x17f9b71, 0x17f9b71, "c7 45 b8 89 88 08 3d", site_fixed_b8, 0},
        {0x1572a7d, 0x1572a7d, "c7 45 d0 89 88 08 3d", site_fixed_d0, 0},
        {0x1572a8d, 0x1572a8d, "c7 45 d0 89 88 08 3d", site_fixed_d0, 1},
        {0x203493d, 0x203493d, "4d 8d bc 24 68 02 00 00", site_pacer_mode, 0},
        {0x2034d98, 0x2034d96, "84 d2 74 05 41 8b 44 24 10", site_pacer_late, 0},
        {0x1514c24, 0x1514c24, "c5 fa 59 05", site_run_speed, 0},
        {0x1167b1b, 0x1167b1b, "48 83 c4 08", site_cloth, 0},
    };
    // An instruction's rip-relative constant read from bb_frame_live[index] while the hooks are on
    // (the translator checks the instruction's operand is `from`).
    static const struct { uint64_t at, from; int index; } operands[] = {
        {0xab9f0d, 0x47efdcc, 0}, {0xdca3ed, 0x4888688, 0}, {0xee596a, 0x48ad65c, 0},
        {0xee5a8a, 0x48ad660, 0}, {0xee5baa, 0x48ad664, 0}, {0xef06f1, 0x48adc08, 0},
        {0xef6992, 0x48add28, 0}, {0x1044943, 0x48cc3f4, 0}, {0x12a4416, 0x492577c, 0},
        {0x15dc1f7, 0x4926c9c, 0}, {0x173456e, 0x49270e4, 0}, {0x17f9d26, 0x4927554, 0},
        {0x180f647, 0x49275f4, 0}, {0x18bc4f7, 0x4927c4c, 0}, {0x18bc50d, 0x4927c4c, 0},
        {0x1dbc308, 0x4928e98, 0}, {0x1f77d4a, 0x4929170, 0}, {0x227784b, 0x4929b80, 0},
        {0x2277892, 0x4929b80, 0}, {0x2313dad, 0x4929e70, 0}, {0x2313db7, 0x4929e74, 0},
        {0x2315d71, 0x4929e74, 0}, {0x1515fab, 0x4926364, 0}, {0x1516030, 0x4926364, 0},
        {0x19084f5, 0x4927fd4, 10}, {0x1908522, 0x4927fd4, 10}, {0x1908518, 0x4927fe0, 11},
        {0x190854c, 0x4927fe0, 11}, {0x143e2b2, 0x4925e94, 8}, {0x143af8c, 0x4925e68, 9},
        {0x1a4abca, 0x490b5b0, 4}, {0x1514c4d, 0x4926334, 12},
    };
    enum { CALLS = sizeof(calls) / sizeof(calls[0]), OPERANDS = sizeof(operands) / sizeof(operands[0]) };
    BbJitSite sites[CALLS + OPERANDS];
    size_t count = 0, skipped = 0;
    for (size_t i = 0; i < CALLS; ++i) {
        // The cloth site's function also starts as expected (frame-sites.txt).
        if (!image_has(image, calls[i].expect_at, calls[i].expect) ||
            (calls[i].call == site_cloth && !image_has(image, 0x1167a80, "55 48 89 e5 41 57"))) {
            skipped += !calls[i].optional;
            continue;
        }
        sites[count++] = (BbJitSite){image + calls[i].at, calls[i].call, NULL, 0, 0};
    }
    for (size_t i = 0; i < OPERANDS; ++i)
        sites[count++] = (BbJitSite){image + operands[i].at, NULL, &bb_frame_unlocked, image + operands[i].from,
                                     (uint64_t)(uintptr_t)&bb_frame_live[operands[i].index]};
    bbcpu_jit_set_sites(sites, count);
    if (g_report) g_report("Frame rate: %zu translator sites (%zu left out: the game's bytes differ)\n", count, skipped);
}

// `key`'s value in the settings file (config.ini: key = value lines, '#' comments, later
// lines win), copied to `value`; 0 if it has none.
static int setting(const char *path, const char *key, char *value, size_t size) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        char *k_end = eq;
        while (k_end > p && (k_end[-1] == ' ' || k_end[-1] == '\t')) --k_end;
        if ((size_t)(k_end - p) != strlen(key) || strncmp(p, key, (size_t)(k_end - p))) continue;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') ++v;
        char *end = v + strlen(v);
        while (end > v && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        snprintf(value, size, "%s", v);
        found = 1;
    }
    fclose(f);
    return found;
}

// Before the game's code runs. `settings`: config.ini (its fps: 30 the game's own pacing, a
// number up to 480 the most frames a second, uncap 480; 60 when unset). `image`: where the
// game's image is loaded. `report`: the log.
void bb_frame_rate_init(const char *settings, uintptr_t image, void (*report)(const char *format, ...)) {
    static char from_settings[32];
    g_image = image;
    g_report = report;
    float damping;
    memcpy(&damping, (const void *)(image + 0x490b5b0), sizeof(damping));
    if (isfinite(damping) && damping > 0.0f && damping <= 1.0f) g_damping = bb_frame_live[4] = damping;
    register_sites(image);
    if (!getenv("BB_FPS") && setting(settings, "fps", from_settings, sizeof(from_settings)) && *from_settings) {
        setenv("BB_FPS", from_settings, 1);
        report("Frame rate: config.ini fps=%s\n", from_settings);
    }
    char hold[16];
    if (setting(settings, "cutscene_30fps", hold, sizeof(hold)) && (!strcasecmp(hold, "off") || !strcmp(hold, "0"))) {
        g_cutscene_hold = 0;
        report("Frame rate: cutscenes at the frame rate, not 30 FPS (config.ini cutscene_30fps = off)\n");
    }
    // sdmc:/switch/sm_ps4/dev/env.txt (the renderer reads the rest of it later, bb_switch_bbgpu.c): its
    // BB_FPS and BB_FPS_LIMIT lines here, before the game runs (tests: they win over config.ini).
    FILE *env = fopen("sdmc:/switch/sm_ps4/dev/env.txt", "rb");
    if (env) {
        char line[256];
        while (fgets(line, sizeof(line), env)) {
            char *end = line + strlen(line);
            while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            if (!strcmp(line, "BB_FPS") || !strcmp(line, "BB_FPS_LIMIT") || !strcmp(line, "BB_PACER_SLEEP"))
                setenv(line, eq + 1, 1);
        }
        fclose(env);
    }
    const char *sleep = getenv("BB_PACER_SLEEP");
    if (sleep && sleep[0] == '0') bb_pacer_sleep = 0;
    float *const margin = image ? (float *)(image + 0x4929394) : NULL;
    if (bb_pacer_sleep && margin) {
        if (margin[0] == 0.005f && margin[1] == -0.005f) {
            margin[0] = 0.002f;
            margin[1] = -0.002f;
        } else {
            report("Frame rate: the pacer's margin is not the game's 5 ms: left as it is\n");
        }
    }
    report("Frame rate: the pacer %s\n", !bb_pacer_sleep ? "spins the whole wait (BB_PACER_SLEEP=0)"
                                         : margin && margin[0] == 0.002f ? "sleeps until 2 ms before each frame's time"
                                                                         : "sleeps until 5 ms before each frame's time");
    // fps: unset 60; 30 or "locked" the game's own pacing; a number from 31 to 480 the most frames
    // a second; "uncap" 480 (bbport's most); "unlocked" 60.
    const char *fps = getenv("BB_FPS");
    int rate = 60;
    if (fps && *fps) {
        char *end = NULL;
        const long n = strtol(fps, &end, 10);
        if (!strcmp(fps, "uncap")) rate = MAX_RATE;
        else if (!strcmp(fps, "unlocked")) rate = 60;
        else if (!strcmp(fps, "locked")) rate = 30;
        else if (end != fps && !*end && n > 0) rate = n > MAX_RATE ? MAX_RATE : (int)n;
        else report("Frame rate: fps=%s is not 30, a number, locked, unlocked or uncap: %d\n", fps, rate);
    }
    // BB_FPS_LIMIT (env.txt, tests): a lower limit still.
    const char *limit = getenv("BB_FPS_LIMIT");
    const long cap = limit && *limit ? strtol(limit, NULL, 10) : 0;
    if (cap > 0 && cap < rate) rate = cap < 30 ? 30 : (int)cap;
    if (rate <= 30) {
        bb_frame_unlocked = 0;
        report("Frame rate: locked at 30 FPS (the game's own pacing)\n");
        return;
    }
    bb_frame_live[1] = 1.0f / (float)rate;
    bb_frame_unlocked = 1;
    if (bb_display_rate_apply) bb_display_rate_apply(rate); // the window was set up at 30 before this
    report("Frame rate: free (recompiled hooks): the game steps by each frame's time (1/%d..1/30 s), "
           "at most %d FPS\n", rate, rate);
}
