// SPDX-License-Identifier: GPL-2.0-or-later
// Joy-Con/Pro Controller -> PS4 report bindings.
#pragma once

#include "bb_switch_pad.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    BB_PS4_BUTTON_L3 = 0x2,
    BB_PS4_BUTTON_R3 = 0x4,
    BB_PS4_BUTTON_OPTIONS = 0x8,
    BB_PS4_BUTTON_UP = 0x10,
    BB_PS4_BUTTON_RIGHT = 0x20,
    BB_PS4_BUTTON_DOWN = 0x40,
    BB_PS4_BUTTON_LEFT = 0x80,
    BB_PS4_BUTTON_L2 = 0x100,
    BB_PS4_BUTTON_R2 = 0x200,
    BB_PS4_BUTTON_L1 = 0x400,
    BB_PS4_BUTTON_R1 = 0x800,
    BB_PS4_BUTTON_TRIANGLE = 0x1000,
    BB_PS4_BUTTON_CIRCLE = 0x2000,
    BB_PS4_BUTTON_CROSS = 0x4000,
    BB_PS4_BUTTON_SQUARE = 0x8000,
    BB_PS4_BUTTON_TOUCHPAD = 0x100000,
};

typedef struct {
    const char *name;       // Upstream input_names spelling.
    uint64_t switch_button; // libnx HID bit.
    uint32_t guest_button;  // Bit emitted by bb_switch_pad_map.
} BbSwitchPadBinding;

extern const BbSwitchPadBinding bb_switch_pad_bindings[];
extern const size_t bb_switch_pad_binding_count;

#ifdef __cplusplus
}
#endif
