/* SPDX-License-Identifier: MIT */
/* The pass-through input method: keys and text reach the window as is. */
#include <stdlib.h>

#include "uk_im.h"

static bool pt_key(uk_im *im, const uk_input_event *ev)
{
    (void)im;
    (void)ev;
    return false;
}

static bool pt_text(uk_im *im, const char *utf8)
{
    (void)im;
    (void)utf8;
    return false;
}

static void pt_activate(uk_im *im, bool active)
{
    (void)im;
    (void)active;
}

static void pt_caret(uk_im *im, uk_box caret)
{
    (void)im;
    (void)caret;
}

static void pt_destroy(uk_im *im) { free(im); }

uk_im *uk_im_passthrough_create(const uk_im_sink *sink)
{
    (void)sink;
    uk_im *im = calloc(1, sizeof *im);
    if (!im)
        return NULL;
    im->key = pt_key;
    im->text = pt_text;
    im->activate = pt_activate;
    im->caret = pt_caret;
    im->destroy = pt_destroy;
    return im;
}
