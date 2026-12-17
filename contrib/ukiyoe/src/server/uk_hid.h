/* SPDX-License-Identifier: MIT */
/*
 * uk_hid.h - evdev key codes (Linux's, and Belka's, which are the
 * same) to USB HID usage IDs (keyboard page 0x07), the platform-neutral
 * key codes clients receive.
 */
#ifndef UKIYOE_UK_HID_H
#define UKIYOE_UK_HID_H

#include <stdint.h>

/* The HID usage for an evdev KEY_* code, or 0 if it has none. */
uint32_t uk_hid_from_evdev(uint32_t evdev);

#endif /* UKIYOE_UK_HID_H */
