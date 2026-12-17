/* SPDX-License-Identifier: MIT */
#include "uk_keymap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#include "uk_backend.h"
#include "uk_hid.h"

struct uk_keymap {
    struct xkb_context       *ctx;
    struct xkb_keymap        *keymap;
    struct xkb_state         *state;
    struct xkb_compose_table *compose_table;
    struct xkb_compose_state *compose;
};

static const char *locale_from_env(void)
{
    static const char *const vars[] = { "LC_ALL", "LC_CTYPE", "LANG" };
    for (int i = 0; i < 3; i++) {
        const char *v = getenv(vars[i]);
        if (v && *v)
            return v;
    }
    return "C";
}

uk_keymap *uk_keymap_create(const uk_keymap_config *cfg)
{
    uk_keymap *k = calloc(1, sizeof *k);
    if (!k)
        return NULL;
    k->ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!k->ctx)
        goto fail;
    struct xkb_rule_names names = { 0 };
    if (cfg) {
        names.rules = cfg->rules;
        names.model = cfg->model;
        names.layout = cfg->layout;
        names.variant = cfg->variant;
        names.options = cfg->options;
    }
    k->keymap = xkb_keymap_new_from_names(k->ctx, &names,
                                          XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!k->keymap) {
        fprintf(stderr, "ukiyoe: cannot load keyboard layout %s\n",
                names.layout ? names.layout : "(default)");
        goto fail;
    }
    k->state = xkb_state_new(k->keymap);
    if (!k->state)
        goto fail;

    /* Compose (dead keys): the locale's table, or en_US's if the locale
     * has none (as "C" does). Without one, dead keys produce nothing. */
    const char *loc = cfg && cfg->locale ? cfg->locale : locale_from_env();
    k->compose_table = xkb_compose_table_new_from_locale(
        k->ctx, loc, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (!k->compose_table)
        k->compose_table = xkb_compose_table_new_from_locale(
            k->ctx, "en_US.UTF-8", XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (k->compose_table)
        k->compose = xkb_compose_state_new(k->compose_table,
                                           XKB_COMPOSE_STATE_NO_FLAGS);
    return k;

fail:
    uk_keymap_destroy(k);
    return NULL;
}

void uk_keymap_destroy(uk_keymap *k)
{
    if (!k)
        return;
    xkb_compose_state_unref(k->compose);
    xkb_compose_table_unref(k->compose_table);
    xkb_state_unref(k->state);
    xkb_keymap_unref(k->keymap);
    xkb_context_unref(k->ctx);
    free(k);
}

bool uk_keymap_has_compose(const uk_keymap *k) { return k->compose != NULL; }

void uk_keymap_reset(uk_keymap *k)
{
    struct xkb_state *s = xkb_state_new(k->keymap);
    if (s) {
        xkb_state_unref(k->state);
        k->state = s;
    }
    if (k->compose)
        xkb_compose_state_reset(k->compose);
}

static bool active(const uk_keymap *k, const char *mod)
{
    return xkb_state_mod_name_is_active(k->state, mod,
                                        XKB_STATE_MODS_EFFECTIVE) > 0;
}

static uint32_t mods_now(const uk_keymap *k)
{
    uint32_t m = 0;
    if (active(k, XKB_MOD_NAME_SHIFT))
        m |= UK_MOD_SHIFT;
    if (active(k, XKB_MOD_NAME_CTRL))
        m |= UK_MOD_CTRL;
    if (active(k, XKB_MOD_NAME_ALT))
        m |= UK_MOD_ALT;
    if (active(k, XKB_MOD_NAME_LOGO))
        m |= UK_MOD_SUPER;
    return m;
}

/* Keep printable text only: control characters (Return, Tab, Escape,
 * Backspace...) are keys, not text. */
static void keep_printable(char *t)
{
    for (const char *p = t; *p; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7F) {
            t[0] = '\0';
            return;
        }
}

void uk_keymap_key(uk_keymap *k, uint32_t evdev, bool pressed,
                   uk_keyresult *out)
{
    xkb_keycode_t code = evdev + 8; /* xkb keycodes are evdev + 8 */
    memset(out, 0, sizeof *out);
    out->key = uk_hid_from_evdev(evdev);
    out->pressed = pressed;
    out->repeats = xkb_keymap_key_repeats(k->keymap, code);

    if (pressed) {
        /* Text is computed with the state before this key, as typed. With
         * Ctrl, Alt or Super held the key is a shortcut, not text. */
        bool shortcut = active(k, XKB_MOD_NAME_CTRL) ||
                        active(k, XKB_MOD_NAME_ALT) ||
                        active(k, XKB_MOD_NAME_LOGO);
        xkb_keysym_t sym = xkb_state_key_get_one_sym(k->state, code);
        enum xkb_compose_status cs = XKB_COMPOSE_NOTHING;
        if (k->compose && !shortcut &&
            xkb_compose_state_feed(k->compose, sym) == XKB_COMPOSE_FEED_ACCEPTED)
            cs = xkb_compose_state_get_status(k->compose);
        switch (cs) {
        case XKB_COMPOSE_COMPOSING:
            break; /* a dead key: wait for the next one */
        case XKB_COMPOSE_COMPOSED:
            xkb_compose_state_get_utf8(k->compose, out->text,
                                       sizeof out->text);
            xkb_compose_state_reset(k->compose);
            break;
        case XKB_COMPOSE_CANCELLED:
            xkb_compose_state_reset(k->compose);
            break;
        case XKB_COMPOSE_NOTHING:
            if (!shortcut)
                xkb_state_key_get_utf8(k->state, code, out->text,
                                       sizeof out->text);
            break;
        }
        keep_printable(out->text);
    }
    xkb_state_update_key(k->state, code, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    out->mods = mods_now(k);
}
