/* SPDX-License-Identifier: MIT */
/*
 * uk_keymap.h - keyboard layouts through xkbcommon, for backends that get
 * raw key codes (KMS/libinput). Turns evdev key codes into the HID usage
 * clients see, the modifier state, and the text the layout produces,
 * including dead keys and compose sequences.
 */
#ifndef UKIYOE_UK_KEYMAP_H
#define UKIYOE_UK_KEYMAP_H

#include <stdbool.h>
#include <stdint.h>

typedef struct uk_keymap_config {
    /* xkb rule names; NULL means the default ($XKB_DEFAULT_* or "us"). */
    const char *rules, *model, *layout, *variant, *options;
    /* Locale for compose sequences; NULL: $LC_ALL, $LC_CTYPE, $LANG. */
    const char *locale;
} uk_keymap_config;

typedef struct uk_keyresult {
    uint32_t key;      /* USB HID usage (0 if the key has none) */
    uint32_t mods;     /* UK_MOD_* after the key */
    bool     pressed;
    bool     repeats;  /* the layout wants this key to auto-repeat */
    char     text[32]; /* UTF-8 typed by a press; "" if none */
} uk_keyresult;

typedef struct uk_keymap uk_keymap;

/* NULL if the layout cannot be loaded (reason on stderr). */
uk_keymap *uk_keymap_create(const uk_keymap_config *cfg);
void       uk_keymap_destroy(uk_keymap *k);
/* Feed one key event (evdev code). */
void       uk_keymap_key(uk_keymap *k, uint32_t evdev, bool pressed,
                         uk_keyresult *out);
/* Forget held keys, locks and any compose sequence (e.g. after a VT
 * switch, when key releases were missed). */
void       uk_keymap_reset(uk_keymap *k);
/* True if compose sequences (dead keys) are available. */
bool       uk_keymap_has_compose(const uk_keymap *k);

#endif /* UKIYOE_UK_KEYMAP_H */
