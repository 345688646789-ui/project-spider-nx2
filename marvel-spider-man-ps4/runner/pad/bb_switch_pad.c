#include "bb_nid.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from bloodborne-runtime/src/runtime_pad.c (bloodborne-native,
// GPL-2.0-or-later). The input source here is libnx HID instead of SDL.
#include "bb_switch_pad.h"
#include "bb_switch_pad_bindings.h"

#include <pthread.h>
#include <string.h>

#define PAD_INVALID_ARG ((int32_t)0x80920001)
#define PAD_INVALID_HANDLE ((int32_t)0x80920003)
#define PAD_ALREADY_OPENED ((int32_t)0x80920004)
#define PAD_NOT_INITIALIZED ((int32_t)0x80920005)
#define PAD_HANDLE 1

// libScePad error values for device-not-connected and no-handle are also
// listed in shadPS4's pad_errors.h (GPL-2.0-or-later).
const BbSwitchPadBinding bb_switch_pad_bindings[] = {
    {"cross",    BB_SWITCH_B,     BB_PS4_BUTTON_CROSS},
    {"circle",   BB_SWITCH_A,     BB_PS4_BUTTON_CIRCLE},
    {"square",   BB_SWITCH_Y,     BB_PS4_BUTTON_SQUARE},
    {"triangle", BB_SWITCH_X,     BB_PS4_BUTTON_TRIANGLE},
    {"l1",       BB_SWITCH_L,     BB_PS4_BUTTON_L1},
    {"r1",       BB_SWITCH_R,     BB_PS4_BUTTON_R1},
    {"l2",       BB_SWITCH_ZL,    BB_PS4_BUTTON_L2},
    {"r2",       BB_SWITCH_ZR,    BB_PS4_BUTTON_R2},
    {"l3",       BB_SWITCH_L3,    BB_PS4_BUTTON_L3},
    {"r3",       BB_SWITCH_R3,    BB_PS4_BUTTON_R3},
    {"options",  BB_SWITCH_PLUS,  BB_PS4_BUTTON_OPTIONS},
    {"touchpad", BB_SWITCH_MINUS, BB_PS4_BUTTON_TOUCHPAD},
    {"up",       BB_SWITCH_UP,    BB_PS4_BUTTON_UP},
    {"down",     BB_SWITCH_DOWN,  BB_PS4_BUTTON_DOWN},
    {"left",     BB_SWITCH_LEFT,  BB_PS4_BUTTON_LEFT},
    {"right",    BB_SWITCH_RIGHT, BB_PS4_BUTTON_RIGHT},
};
const size_t bb_switch_pad_binding_count =
    sizeof(bb_switch_pad_bindings) / sizeof(bb_switch_pad_bindings[0]);

_Static_assert(sizeof(BbSwitchPadData)==120,"OrbisPadData layout");
_Static_assert(sizeof(BbSwitchPadTouch)==8,"OrbisPadTouch layout");
_Static_assert(offsetof(BbSwitchPadData,touches)==60,"OrbisPadData touch offset");
_Static_assert(offsetof(BbSwitchPadData,timestamp)==80,"OrbisPadData timestamp offset");
_Static_assert(sizeof(BbSwitchPadControllerInfo)==28,"OrbisPadControllerInformation layout");

static BbSwitchPad *active;
static int swap_faces; // config.ini swap_ab_xy (A confirms, B goes back; X and Y traded)

void bb_switch_pad_set_swap_faces(int on)
{
    swap_faces = !!on;
}

// The Switch buttons as the game sees them: A and B, and X and Y, traded when swap_faces is on.
static uint64_t faces(uint64_t b)
{
    if (!swap_faces) return b;
    const uint64_t pairs = BB_SWITCH_A | BB_SWITCH_B | BB_SWITCH_X | BB_SWITCH_Y;
    uint64_t out = b & ~pairs;
    if (b & BB_SWITCH_A) out |= BB_SWITCH_B;
    if (b & BB_SWITCH_B) out |= BB_SWITCH_A;
    if (b & BB_SWITCH_X) out |= BB_SWITCH_Y;
    if (b & BB_SWITCH_Y) out |= BB_SWITCH_X;
    return out;
}
static pthread_mutex_t pad_lock = PTHREAD_MUTEX_INITIALIZER;

int bb_switch_pad_init(BbSwitchPad *pad, BbSwitchPadPoll poll,
                       BbSwitchPadRumble rumble, void *opaque)
{
    if (!pad || !poll || active) return -1;
    memset(pad, 0, sizeof(*pad));
    pad->poll = poll;
    pad->rumble = rumble;
    pad->opaque = opaque;
    pad->next_touch_id = 1;
    active = pad;
    return 0;
}

// Equivalent to the upstream default inner/outer dead zone (5/127). libnx
// HID already reports a calibrated neutral, so SDL's clone recalibration is
// not needed here. Switch +Y is up, while Orbis 0 is up.
static uint8_t stick_axis(int32_t raw, int invert)
{
    if (invert) raw = -raw;
    if (raw < -32768) raw = -32768;
    if (raw > 32767) raw = 32767;
    int v = (int)((int64_t)raw * 128 / 32768);
    if (v > 127) v = 127;
    if (v < -128) v = -128;
    const int magnitude = v < 0 ? -v : v;
    if (magnitude <= 5) return 128;
    int scaled = 128 * (magnitude - 5) / (127 - 5);
    if (scaled > 128) scaled = 128;
    int result = 128 + (v < 0 ? -scaled : scaled);
    return (uint8_t)(result > 255 ? 255 : result < 0 ? 0 : result);
}

void bb_switch_pad_map(const BbSwitchPadInput *input, uint8_t connected_count,
                       BbSwitchPadData *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->left_x = out->left_y = out->right_x = out->right_y = 128;
    out->orientation[3] = 1.0f;
    out->acceleration[1] = 1.0f;
    out->connected_count = connected_count;
    if (!input) return;
    out->timestamp = input->timestamp_us;
    if (!input->connected) return;
    out->connected = 1;
    const uint64_t b = faces(input->buttons);
    for (size_t i = 0; i < bb_switch_pad_binding_count; ++i)
        if (b & bb_switch_pad_bindings[i].switch_button)
            out->buttons |= bb_switch_pad_bindings[i].guest_button;
    out->l2 = b & BB_SWITCH_ZL ? 255 : input->l2;
    out->r2 = b & BB_SWITCH_ZR ? 255 : input->r2;
    if (out->l2 > 30) out->buttons |= BB_PS4_BUTTON_L2;
    if (out->r2 > 30) out->buttons |= BB_PS4_BUTTON_R2;
    out->left_x = stick_axis(input->left_x, 0);
    out->left_y = stick_axis(input->left_y, 1);
    out->right_x = stick_axis(input->right_x, 0);
    out->right_y = stick_axis(input->right_y, 1);
    if (b & BB_SWITCH_MINUS) {
        // Minus is a virtual left touchpad click for the gesture menu.
        out->touch_count = 1;
        out->touches[0] = (BbSwitchPadTouch){.x=480, .y=471};
    }
}

static void note_connection(const BbSwitchPadInput *input)
{
    const unsigned connected = !!input->connected;
    if (connected && !active->was_connected && active->connected_count < 255)
        ++active->connected_count;
    active->was_connected = connected;
}

static void note_touch(BbSwitchPadData *data)
{
    if (!data->touch_count) {
        active->was_touch_down = 0;
        active->touch_since = 0;
        return;
    }
    if (!active->was_touch_down) {
        active->touch_id = active->next_touch_id;
        active->next_touch_id = active->next_touch_id == 127 ? 1 :
                                active->next_touch_id + 1;
        active->touch_since = data->timestamp;
    }
    active->was_touch_down = 1;
    data->touches[0].id = active->touch_id;
    data->touch_held_time = (uint32_t)(data->timestamp - active->touch_since);
}

static int32_t guest_pad_init(void)
{
    pthread_mutex_lock(&pad_lock);
    active->guest_initialized = 1;
    pthread_mutex_unlock(&pad_lock);
    return 0;
}

static int32_t guest_pad_open(int32_t user, int32_t type, int32_t index,
                              const void *param)
{
    (void)param;
    pthread_mutex_lock(&pad_lock);
    int32_t result;
    if (!active->guest_initialized) result = PAD_NOT_INITIALIZED;
    else if (user != 1 || (type != 0 && type != 2) || index)
        result = PAD_INVALID_ARG;
    else if (active->opened) result = PAD_ALREADY_OPENED;
    else { active->opened = 1; result = PAD_HANDLE; }
    pthread_mutex_unlock(&pad_lock);
    return result;
}

static int32_t guest_pad_close(int32_t handle)
{
    pthread_mutex_lock(&pad_lock);
    int32_t result = handle == PAD_HANDLE && active->opened ? 0 :
                     PAD_INVALID_HANDLE;
    if (!result) active->opened = 0;
    pthread_mutex_unlock(&pad_lock);
    return result;
}

static int32_t guest_pad_read_state(int32_t handle, BbSwitchPadData *out)
{
    pthread_mutex_lock(&pad_lock);
    int32_t result = 0;
    if (handle != PAD_HANDLE || !active->opened) result = PAD_INVALID_HANDLE;
    else if (!out) result = PAD_INVALID_ARG;
    else {
        BbSwitchPadInput input = {0};
        result = active->poll(&input, active->opaque);
        if (!result) {
            note_connection(&input);
            bb_switch_pad_map(&input, active->connected_count, out);
            note_touch(out);
        }
    }
    pthread_mutex_unlock(&pad_lock);
    return result;
}

static int32_t guest_pad_info(int32_t handle, BbSwitchPadControllerInfo *out)
{
    pthread_mutex_lock(&pad_lock);
    int32_t result = 0;
    if (handle != PAD_HANDLE || !active->opened) result = PAD_INVALID_HANDLE;
    else if (!out) result = PAD_INVALID_ARG;
    else {
        BbSwitchPadInput input = {0};
        result = active->poll(&input, active->opaque);
        if (!result) {
            note_connection(&input);
            memset(out, 0, sizeof(*out));
            out->pixel_density = 44.86f;
            out->resolution_x = 1920;
            out->resolution_y = 943;
            out->dead_zone_left = out->dead_zone_right = 2;
            out->connected = !!input.connected;
            out->connected_count = active->connected_count;
        }
    }
    pthread_mutex_unlock(&pad_lock);
    return result;
}

static int32_t guest_pad_vibration(int32_t handle, const uint8_t *motors)
{
    pthread_mutex_lock(&pad_lock);
    int32_t result;
    if (handle != PAD_HANDLE || !active->opened) result = PAD_INVALID_HANDLE;
    else if (!motors) result = PAD_INVALID_ARG;
    else if (!active->rumble) result = BB_SWITCH_PAD_ERR_DEVICE_NO_HANDLE;
    else result = active->rumble(motors[0], motors[1], active->opaque);
    pthread_mutex_unlock(&pad_lock);
    return result;
}

#define EXPORT(nid, function) if (bb_nid_eq(name, nid)) return (uintptr_t)(function)

static int32_t pad_get_handle(int32_t user_id, int32_t type, int32_t index)
{
    (void)user_id; (void)type; (void)index;
    return active && active->guest_initialized ? PAD_HANDLE : PAD_NOT_INITIALIZED;
}

uintptr_t bb_switch_pad_resolve(const char *name, int is_data, void *context)
{
    if (!name || is_data || context != active) return 0;
    EXPORT("hv1luiJrqQM#A#B", guest_pad_init);
    EXPORT("xk0AcarP3V4#A#B", guest_pad_open);
    EXPORT("6ncge5+l5Qs#A#B", guest_pad_close);
    EXPORT("YndgXqQVV7c#A#B", guest_pad_read_state);
    EXPORT("gjP9-KQzoUk#A#B", guest_pad_info);
    EXPORT("yFVnOdGxvZY#A#B", guest_pad_vibration);
    EXPORT("u1GRHp+oWoY", pad_get_handle);
    return 0;
}
#undef EXPORT
