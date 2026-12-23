// SPDX-License-Identifier: GPL-2.0-or-later
// libounce/libnx HID backend. Vibration setup follows switchbrew's
// switch-examples/hid/vibration (MIT) for two handles and explicit stop values.
#include "bb_switch_pad.h"
#include "../thread/bb_leave.h"

#include <switch.h>
#include <stdio.h>
#include <string.h>

_Static_assert(BB_SWITCH_A == HidNpadButton_A,"HID button A mapping");
_Static_assert(BB_SWITCH_MINUS == HidNpadButton_Minus,"HID Minus mapping");
_Static_assert(BB_SWITCH_DOWN == HidNpadButton_Down,"HID D-pad mapping");

typedef struct {
    PadState pad;
    HidVibrationDeviceHandle vibration[2];
    HidNpadIdType vibration_id;
    HidNpadStyleTag vibration_style;
    uint64_t vibration_until_us;
    int vibration_ready;
    uint8_t last_low, last_high; // the values last sent, and when
    uint64_t last_sent_us;
} SwitchPadBackend;

static SwitchPadBackend backend;

static uint64_t now_us(void)
{
    return armTicksToNs(armGetSystemTick()) / 1000;
}

static HidVibrationValue vibration_value(uint8_t low, uint8_t high)
{
    return (HidVibrationValue){
        .amp_low = low / 255.0f, .freq_low = 160.0f,
        .amp_high = high / 255.0f, .freq_high = 320.0f,
    };
}

static void stop_expired_vibration(SwitchPadBackend *state, uint64_t now)
{
    if (!state->vibration_ready || !state->vibration_until_us ||
        now < state->vibration_until_us) return;
    HidVibrationValue stop[2] = {
        vibration_value(0, 0), vibration_value(0, 0)};
    Result rc = hidSendVibrationValues(state->vibration, stop, 2);
    if (R_FAILED(rc)) {
        printf("Pad: vibration stop failed: 0x%08x\n", (unsigned)rc);
        state->vibration_ready = 0;
    }
    state->vibration_until_us = 0;
}

// Hold + and - together for 2 s to leave the game. While both are held the game sees neither,
// and the renderer's overlay shows the bar (bb_switch_close_hold;
// renderer/bridge/bb_switch_perf_overlay.cpp). The game's saves are written whole or not at all
// (a temporary file, then a rename), so this is safe for them.
enum { CLOSE_HOLD_US = 2000000 };
static uint64_t close_since_us;   // when both were first held together; 0 when not
static volatile float close_hold; // 0 to 1
static volatile int closing;

float bb_switch_close_hold(void)
{
    return closing ? 1.0f : close_hold;
}

// Under the pad lock (every poll): the hold, and + and - kept from the game while it runs.
static void close_on_hold(BbSwitchPadInput *out)
{
    const uint64_t both = HidNpadButton_Plus | HidNpadButton_Minus;
    if (closing) {
        out->buttons &= ~both;
        return;
    }
    if ((out->buttons & both) != both) {
        close_since_us = 0;
        close_hold = 0.0f;
        return;
    }
    out->buttons &= ~both;
    if (!close_since_us) close_since_us = out->timestamp_us ? out->timestamp_us : 1;
    const uint64_t held = out->timestamp_us - close_since_us;
    close_hold = held >= CLOSE_HOLD_US ? 1.0f : (float)held / CLOSE_HOLD_US;
    if (held < CLOSE_HOLD_US) return;
    closing = 1;
    // Back to the launcher: main.c ends the game's threads and the renderer, then the port
    // relaunches itself with the launcher open (thread/bb_leave.h).
    bb_leave_request();
}

// + and - tapped together (both down, then both let go before the hold above completes) opens
// the in-game menu (launcher/bb_ingame_switch.c). From the moment both are down until both are up
// the game sees neither, so letting one go first does not open the game's own menu. While the menu
// is up, and after it closes until every button is let go, the game gets no input at all.
void bb_ingame_menu_request(void) __attribute__((weak));
int bb_ingame_menu_shown(void) __attribute__((weak));
static int tap_armed;     // both were down together
static int menu_withheld; // the menu was up: nothing reaches the game until every button is up

static void menu_tap(BbSwitchPadInput *out, uint64_t raw)
{
    const uint64_t both = HidNpadButton_Plus | HidNpadButton_Minus;
    if ((raw & both) == both) tap_armed = 1;
    if (!tap_armed) return;
    out->buttons &= ~both;
    if (raw & both) return;
    tap_armed = 0;
    if (!closing && bb_ingame_menu_request) bb_ingame_menu_request();
}

static int32_t switch_poll(BbSwitchPadInput *out, void *opaque)
{
    SwitchPadBackend *state = opaque;
    padUpdate(&state->pad);
    memset(out, 0, sizeof(*out));
    out->timestamp_us = now_us();
    out->connected = padIsConnected(&state->pad);
    if (!out->connected) {
        state->vibration_ready = 0;
        state->vibration_until_us = 0;
        return 0;
    }
    stop_expired_vibration(state, out->timestamp_us);
    out->buttons = padGetButtons(&state->pad);
    const uint64_t raw = out->buttons;
    close_on_hold(out);
    menu_tap(out, raw);
    if (bb_ingame_menu_shown && bb_ingame_menu_shown()) menu_withheld = 1;
    else if (menu_withheld && !raw) menu_withheld = 0;
    if (menu_withheld) {
        out->buttons = 0; // sticks stay centred (0)
        return 0;
    }
    HidAnalogStickState left = padGetStickPos(&state->pad, 0);
    HidAnalogStickState right = padGetStickPos(&state->pad, 1);
    out->left_x = left.x;
    out->left_y = left.y;
    out->right_x = right.x;
    out->right_y = right.y;
    return 0;
}

static HidNpadStyleTag vibration_style(HidNpadIdType id)
{
    const uint32_t styles = hidGetNpadStyleSet(id);
    if (styles & HidNpadStyleTag_NpadFullKey)
        return HidNpadStyleTag_NpadFullKey;
    if (styles & HidNpadStyleTag_NpadHandheld)
        return HidNpadStyleTag_NpadHandheld;
    if (styles & HidNpadStyleTag_NpadJoyDual)
        return HidNpadStyleTag_NpadJoyDual;
    return 0;
}

static int32_t switch_rumble(uint8_t low, uint8_t high, void *opaque)
{
    SwitchPadBackend *state = opaque;
    // The game sets the same values about 20 times a second, and each send costs ~0.2 ms in
    // HID calls. A repeat is skipped; a running rumble (1 s long) is renewed every half second.
    const uint64_t now = now_us();
    if (state->vibration_ready && low == state->last_low && high == state->last_high &&
        ((!low && !high) || now - state->last_sent_us < UINT64_C(500000)))
        return 0;
    padUpdate(&state->pad);
    if (!padIsConnected(&state->pad))
        return BB_SWITCH_PAD_ERR_DEVICE_NOT_CONNECTED;
    bool permitted = false;
    Result rc = hidIsVibrationPermitted(&permitted);
    if (R_FAILED(rc)) {
        printf("Pad: vibration permission query failed: 0x%08x\n", (unsigned)rc);
        return BB_SWITCH_PAD_ERR_FATAL;
    }
    if (!permitted) return BB_SWITCH_PAD_ERR_NOT_PERMITTED;
    HidNpadIdType id = padIsHandheld(&state->pad) ?
        HidNpadIdType_Handheld : HidNpadIdType_No1;
    HidNpadStyleTag style = vibration_style(id);
    if (!style) return BB_SWITCH_PAD_ERR_DEVICE_NO_HANDLE;
    if (!state->vibration_ready || state->vibration_id != id ||
        state->vibration_style != style) {
        rc = hidInitializeVibrationDevices(state->vibration, 2, id, style);
        if (R_FAILED(rc)) {
            printf("Pad: vibration device init failed: 0x%08x\n", (unsigned)rc);
            state->vibration_ready = 0;
            return BB_SWITCH_PAD_ERR_DEVICE_NO_HANDLE;
        }
        state->vibration_id = id;
        state->vibration_style = style;
        state->vibration_ready = 1;
    }
    const HidVibrationValue value = vibration_value(low, high);
    const HidVibrationValue values[2] = {value, value};
    rc = hidSendVibrationValues(state->vibration, values, 2);
    if (R_FAILED(rc)) {
        printf("Pad: vibration send failed: 0x%08x\n", (unsigned)rc);
        state->vibration_ready = 0;
        return BB_SWITCH_PAD_ERR_FATAL;
    }
    state->vibration_until_us = low || high ? now + UINT64_C(1000000) : 0;
    state->last_low = low;
    state->last_high = high;
    state->last_sent_us = now;
    return 0;
}

// No vibration left running when the port relaunches itself for the launcher.
void bb_switch_pad_rumble_off(void)
{
    switch_rumble(0, 0, &backend);
}

int bb_switch_pad_init_switch(BbSwitchPad *pad)
{
    if (!pad) return -1;
    memset(&backend, 0, sizeof(backend));
    padConfigureInput(1, HidNpadStyleSet_NpadFullCtrl);
    padInitializeDefault(&backend.pad);
    return bb_switch_pad_init(pad, switch_poll, switch_rumble, &backend);
}
