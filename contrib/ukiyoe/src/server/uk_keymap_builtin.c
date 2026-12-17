/* SPDX-License-Identifier: MIT */
/*
 * uk_keymap_builtin.c - a US keyboard layout of its own, for backends
 * that read evdev key codes where xkbcommon is not available (Belka).
 * It implements uk_keymap.h: the HID usage, the modifiers (Shift, Ctrl,
 * Alt, Super; Caps Lock and Num Lock) and the text a key types, with no
 * dead keys or compose sequences. A layout other than "us" is refused
 * with a warning, and the US layout used.
 */
#include "uk_keymap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__belka__)
#include <sys/input-event-codes.h>
#else
#include <linux/input-event-codes.h>
#endif

#include "uk_backend.h"
#include "uk_hid.h"

/* The text of the keys from KEY_1 (2) to KEY_SPACE (57), plain and with
 * Shift; '\0' where a key types nothing. */
static const char plain[] =
    "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`"
    "\0" "\\zxcvbnm,./" "\0" "*" "\0" " ";
static const char shifted[] =
    "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0" "ASDFGHJKL:\"~"
    "\0" "|ZXCVBNM<>?" "\0" "*" "\0" " ";

struct uk_keymap {
    bool lshift, rshift, lctrl, rctrl, lalt, ralt, lsuper, rsuper;
    bool caps, num;
};

uk_keymap *uk_keymap_create(const uk_keymap_config *cfg)
{
    if (cfg && cfg->layout && *cfg->layout && strcmp(cfg->layout, "us"))
        fprintf(stderr, "ukiyoe: only the US keyboard layout is built in; "
                        "using it rather than \"%s\"\n", cfg->layout);
    uk_keymap *k = calloc(1, sizeof *k);
    if (k)
        k->num = true;
    return k;
}

void uk_keymap_destroy(uk_keymap *k)
{
    free(k);
}

void uk_keymap_reset(uk_keymap *k)
{
    bool caps = k->caps, num = k->num;
    memset(k, 0, sizeof *k);
    k->caps = caps; /* locks are not held keys */
    k->num = num;
}

bool uk_keymap_has_compose(const uk_keymap *k)
{
    (void)k;
    return false;
}

static uint32_t mods_now(const uk_keymap *k)
{
    uint32_t m = 0;
    if (k->lshift || k->rshift)
        m |= UK_MOD_SHIFT;
    if (k->lctrl || k->rctrl)
        m |= UK_MOD_CTRL;
    if (k->lalt || k->ralt)
        m |= UK_MOD_ALT;
    if (k->lsuper || k->rsuper)
        m |= UK_MOD_SUPER;
    return m;
}

/* The held-key flag for a modifier, or NULL. */
static bool *modifier(uk_keymap *k, uint32_t code)
{
    switch (code) {
    case KEY_LEFTSHIFT:  return &k->lshift;
    case KEY_RIGHTSHIFT: return &k->rshift;
    case KEY_LEFTCTRL:   return &k->lctrl;
    case KEY_RIGHTCTRL:  return &k->rctrl;
    case KEY_LEFTALT:    return &k->lalt;
    case KEY_RIGHTALT:   return &k->ralt;
    case KEY_LEFTMETA:   return &k->lsuper;
    case KEY_RIGHTMETA:  return &k->rsuper;
    default:             return NULL;
    }
}

/* The character a key types with the current state, or 0. */
static char typed(const uk_keymap *k, uint32_t code)
{
    bool shift = k->lshift || k->rshift;
    if (code >= KEY_1 && code <= KEY_SPACE) {
        char c = plain[code];
        if (c >= 'a' && c <= 'z')
            return (shift != k->caps) ? shifted[code] : c;
        return shift ? shifted[code] : c;
    }
    switch (code) {
    case KEY_KPSLASH:    return '/';
    case KEY_KPASTERISK: return '*';
    case KEY_KPMINUS:    return '-';
    case KEY_KPPLUS:     return '+';
    default:             break;
    }
    if (!k->num || shift)
        return 0; /* the keypad's other keys move the cursor */
    switch (code) {
    case KEY_KP0:   return '0';
    case KEY_KP1:   return '1';
    case KEY_KP2:   return '2';
    case KEY_KP3:   return '3';
    case KEY_KP4:   return '4';
    case KEY_KP5:   return '5';
    case KEY_KP6:   return '6';
    case KEY_KP7:   return '7';
    case KEY_KP8:   return '8';
    case KEY_KP9:   return '9';
    case KEY_KPDOT: return '.';
    default:        return 0;
    }
}

void uk_keymap_key(uk_keymap *k, uint32_t evdev, bool pressed,
                   uk_keyresult *out)
{
    memset(out, 0, sizeof *out);
    out->key = uk_hid_from_evdev(evdev);
    out->pressed = pressed;
    bool *held = modifier(k, evdev);
    out->repeats = !held && evdev != KEY_CAPSLOCK && evdev != KEY_NUMLOCK;
    if (pressed && !held) {
        /* With Ctrl, Alt or Super held the key is a shortcut, not text;
         * the text is the key's before this key changes the state. */
        uint32_t m = mods_now(k);
        char c = (m & (UK_MOD_CTRL | UK_MOD_ALT | UK_MOD_SUPER)) ? 0
                 : typed(k, evdev);
        if (c)
            out->text[0] = c;
    }
    if (held)
        *held = pressed;
    else if (pressed && evdev == KEY_CAPSLOCK)
        k->caps = !k->caps;
    else if (pressed && evdev == KEY_NUMLOCK)
        k->num = !k->num;
    out->mods = mods_now(k);
}
