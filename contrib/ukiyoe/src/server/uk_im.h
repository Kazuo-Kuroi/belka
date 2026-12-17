/* SPDX-License-Identifier: MIT */
/*
 * uk_im.h - the server's input method interface.
 *
 * While the focused window has text input on (SET_TEXT_INPUT), its key
 * presses and typed text go to the input method first. The input method
 * may consume them, show text being composed (preedit) at the caret, and
 * commit finished text. A CJK input method plugs in here; Ukiyo-e ships
 * only the pass-through one, which consumes nothing.
 *
 * All calls happen on the server's thread. The input method reports back
 * through the sink it was created with; preedit and commit always go to
 * the window that currently has text input focus.
 */
#ifndef UKIYOE_UK_IM_H
#define UKIYOE_UK_IM_H

#include <stdbool.h>
#include <stdint.h>

#include "uk_backend.h"
#include "uk_raster.h"

typedef struct uk_im_sink {
    void *ud;
    /* Finished text: delivered to the window as UK_EV_TEXT. */
    void (*commit)(void *ud, const char *utf8);
    /* Text being composed, with the cursor as a byte offset (-1: none);
     * "" clears it. Delivered as UK_EV_PREEDIT. */
    void (*preedit)(void *ud, const char *utf8, int32_t cursor);
} uk_im_sink;

typedef struct uk_im uk_im;

struct uk_im {
    /* A key press or release while active. Return true to consume it
     * (the window does not see it as UK_EV_KEY). */
    bool (*key)(uk_im *im, const uk_input_event *ev);
    /* Typed text from the backend while active. Return true to consume
     * it; otherwise it is delivered as UK_EV_TEXT unchanged. */
    bool (*text)(uk_im *im, const char *utf8);
    /* Text input became active (a window with text input on got the
     * focus, or turned it on) or inactive. Deactivation must drop any
     * composition; the server clears the old window's preedit itself. */
    void (*activate)(uk_im *im, bool active);
    /* Where the caret is, in desktop coordinates (for a candidate list). */
    void (*caret)(uk_im *im, uk_box caret);
    void (*destroy)(uk_im *im);
};

/* Creates an input method reporting to sink (copied). */
typedef uk_im *(*uk_im_create_fn)(const uk_im_sink *sink);

/* The default: consumes nothing, composes nothing. */
uk_im *uk_im_passthrough_create(const uk_im_sink *sink);

#endif /* UKIYOE_UK_IM_H */
