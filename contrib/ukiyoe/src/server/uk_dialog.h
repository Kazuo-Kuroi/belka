/* SPDX-License-Identifier: MIT */
/*
 * uk_dialog.h - the server's own questions ("not responding", "log
 * out?"): layout, hit testing and drawing (pure functions; the server
 * owns the behaviour). Sizes follow the chrome font (uk_chrome.h).
 *
 *   +--------------------------------------------+
 *   | Not Responding                             |
 *   |  /!\  "Title" is not responding.           |
 *   |       Wait for it, or terminate it?        |
 *   |                     [Terminate]  [[Wait]]  |
 *   +--------------------------------------------+
 */
#ifndef UKIYOE_UK_DIALOG_H
#define UKIYOE_UK_DIALOG_H

#include <stddef.h>
#include <stdint.h>

#include "../common/uk_text.h"
#include "uk_raster.h"

/* At the design sizes (13 px chrome). */
#define UK_DIALOG_W 360
#define UK_DIALOG_H 128

/* The default button (right; Return), and the other (left). */
enum { UK_DIALOG_DEFAULT = 0, UK_DIALOG_OTHER = 1 };
enum { UK_DIALOG_WAIT = UK_DIALOG_DEFAULT, UK_DIALOG_TERMINATE = UK_DIALOG_OTHER };

typedef struct uk_dialog_text {
    const char *heading;
    const char *lines[2];     /* the message; NULL: none */
    const char *buttons[2];   /* [UK_DIALOG_DEFAULT], [UK_DIALOG_OTHER] */
} uk_dialog_text;

/* The text of the "not responding" dialog for a window title. buf holds
 * the first line. */
uk_dialog_text uk_dialog_unresponsive(const char *title, char *buf,
                                      size_t cap);

/* The dialog's box: centred on anchor (a window's frame, or the
 * desktop), kept on the desktop. fonts: the chrome fonts (NULL: the
 * design sizes). */
uk_box uk_dialog_box(const uk_fontset *fonts, uk_box anchor, uk_box desktop);
/* A button's box (UK_DIALOG_DEFAULT or UK_DIALOG_OTHER). */
uk_box uk_dialog_button(const uk_fontset *fonts, uk_box dialog, int which);
/* The button at (x, y), or -1. */
int    uk_dialog_hit(const uk_fontset *fonts, uk_box dialog, int32_t x,
                     int32_t y);
/* Draw it; `pressed` is the button drawn pressed, or -1. */
void   uk_dialog_draw(const uk_surface *s, const uk_fontset *fonts,
                      uk_box dialog, const uk_dialog_text *text, int pressed);

#endif /* UKIYOE_UK_DIALOG_H */
