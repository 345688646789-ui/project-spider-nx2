// SPDX-License-Identifier: GPL-2.0-or-later
// libScePad bridge for the supported Bloodborne 1.09 image.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define BB_SWITCH_PAD_ERR_DEVICE_NOT_CONNECTED ((int32_t)0x80920007)
#define BB_SWITCH_PAD_ERR_DEVICE_NO_HANDLE ((int32_t)0x80920008)
#define BB_SWITCH_PAD_ERR_FATAL ((int32_t)0x809200ff)
#define BB_SWITCH_PAD_ERR_NOT_PERMITTED ((int32_t)0x80920101)

// These bit positions match libnx's HidNpadButton values. Keeping the core
// independent of switch.h lets its report conversion run in host tests.
#define BB_SWITCH_A       (UINT64_C(1) << 0)
#define BB_SWITCH_B       (UINT64_C(1) << 1)
#define BB_SWITCH_X       (UINT64_C(1) << 2)
#define BB_SWITCH_Y       (UINT64_C(1) << 3)
#define BB_SWITCH_L3      (UINT64_C(1) << 4)
#define BB_SWITCH_R3      (UINT64_C(1) << 5)
#define BB_SWITCH_L       (UINT64_C(1) << 6)
#define BB_SWITCH_R       (UINT64_C(1) << 7)
#define BB_SWITCH_ZL      (UINT64_C(1) << 8)
#define BB_SWITCH_ZR      (UINT64_C(1) << 9)
#define BB_SWITCH_PLUS    (UINT64_C(1) << 10)
#define BB_SWITCH_MINUS   (UINT64_C(1) << 11)
#define BB_SWITCH_LEFT    (UINT64_C(1) << 12)
#define BB_SWITCH_UP      (UINT64_C(1) << 13)
#define BB_SWITCH_RIGHT   (UINT64_C(1) << 14)
#define BB_SWITCH_DOWN    (UINT64_C(1) << 15)

typedef struct {
    uint64_t buttons;
    int32_t left_x, left_y, right_x, right_y; // HID units: -32768..32767, +Y up.
    uint8_t l2, r2; // Optional analog triggers; digital ZL/ZR force 255.
    uint8_t connected;
    uint64_t timestamp_us; // Monotonic host time.
} BbSwitchPadInput;

typedef struct { uint16_t x, y; uint8_t id, reserve[3]; } BbSwitchPadTouch;
typedef struct {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y;
    uint8_t l2, r2, analog_padding[2];
    float orientation[4], acceleration[3], angular_velocity[3];
    uint8_t touch_count, touch_reserve[3];
    uint32_t touch_held_time;
    BbSwitchPadTouch touches[2];
    uint8_t connected, pad0[3];
    uint64_t timestamp;
    uint8_t extension[16];
    uint8_t connected_count, reserve[2], unique_length, unique[12];
} BbSwitchPadData;

typedef struct {
    float pixel_density;
    uint16_t resolution_x, resolution_y;
    uint8_t dead_zone_left, dead_zone_right, connection_type, connected_count;
    uint8_t connected, pad[3];
    int32_t device_class;
    uint8_t reserve[8];
} BbSwitchPadControllerInfo;

// Poll returns 0 on success or a PS4 error code. Rumble returns 0 only if
// vibration was actually accepted by the HID device, else a PS4 error code.
typedef int32_t (*BbSwitchPadPoll)(BbSwitchPadInput *out, void *opaque);
typedef int32_t (*BbSwitchPadRumble)(uint8_t low, uint8_t high,
                                     void *opaque);
typedef struct {
    BbSwitchPadPoll poll;
    BbSwitchPadRumble rumble;
    void *opaque;
    unsigned guest_initialized, opened, was_connected;
    uint8_t connected_count, next_touch_id, touch_id, was_touch_down;
    uint64_t touch_since;
} BbSwitchPad;

int bb_switch_pad_init(BbSwitchPad *pad, BbSwitchPadPoll poll,
                       BbSwitchPadRumble rumble, void *opaque);
// Configures libnx HID for one full controller or handheld controls.
int bb_switch_pad_init_switch(BbSwitchPad *pad);
// Stops any vibration (before the port relaunches itself for the launcher).
void bb_switch_pad_rumble_off(void);
void bb_switch_pad_map(const BbSwitchPadInput *input, uint8_t connected_count,
                       BbSwitchPadData *out);
// config.ini swap_ab_xy. On: A is the game's cross (confirm) and B its circle, X is
// square and Y triangle. Set before the game reads the pad.
void bb_switch_pad_set_swap_faces(int on);
uintptr_t bb_switch_pad_resolve(const char *nid, int is_data, void *context);
