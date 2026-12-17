/* SPDX-License-Identifier: MIT */
/*
 * uk_decor.h - server-side window decorations in the style of IRIX 4Dwm:
 * geometry, hit testing and drawing. Pure functions of the window state,
 * so they can be tested without a server.
 *
 *   +-------------------------------------------------+  <- frame
 *   | +---------------------------------------------+ |
 *   | |[-] Title                         [.] [O] [X]| |  <- title bar
 *   | +---------------------------------------------+ |
 *   | | File  Edit  Help                            | |  <- menu bar, if
 *   | +---------------------------------------------+ |     the client set one
 *   | |                                             | |
 *   | |              client area                    | |
 *   | |                                             | |
 *   | +---------------------------------------------+ |
 *   +-------------------------------------------------+
 *
 * The frame border is UK_DECOR_BORDER wide on every side. Its corners
 * (UK_DECOR_CORNER long along each edge, marked by notches) resize in
 * two directions; the rest of each edge resizes in one.
 */
#ifndef UKIYOE_UK_DECOR_H
#define UKIYOE_UK_DECOR_H

#include <stdbool.h>
#include <stdint.h>

#include "../common/uk_text.h"
#include "uk_chrome.h"
#include "uk_raster.h"

#define UK_DECOR_BORDER  6   /* frame border width */
#define UK_DECOR_SHADOW  5   /* stippled shadow offset, right and below */
/* The sizes at the design's line height (uk_chrome.h); a uk_chrome says
 * what they are for the font in use. */
#define UK_DECOR_TITLE   22  /* title bar height, separator included */
#define UK_DECOR_BUTTON  19  /* title bar button size */
#define UK_DECOR_CORNER  (UK_DECOR_TITLE + UK_DECOR_BORDER)
#define UK_DECOR_MENUBAR 22  /* menu bar height, separator included */

/* Smallest client area: the title bar must hold its four buttons. */
#define UK_DECOR_MIN_W   (4 * (UK_DECOR_BUTTON + 1) + 24)
#define UK_DECOR_MIN_H   16

typedef enum uk_hit {
    UK_HIT_NONE = 0,
    UK_HIT_CLIENT,
    UK_HIT_TITLE,
    UK_HIT_MENUBAR,   /* the application's menu bar */
    UK_HIT_MENU,      /* window menu button (left) */
    UK_HIT_MINIMIZE,
    UK_HIT_MAXIMIZE,
    UK_HIT_CLOSE,
    UK_HIT_N, UK_HIT_S, UK_HIT_E, UK_HIT_W,
    UK_HIT_NE, UK_HIT_NW, UK_HIT_SE, UK_HIT_SW
} uk_hit;

typedef struct uk_decor {
    uk_box      client;    /* client area on the desktop */
    const char *title;     /* UTF-8, NUL terminated */
    bool        focused;
    bool        maximized;
    uk_hit      pressed;   /* button drawn pressed, or UK_HIT_NONE */
    int32_t     menubar;   /* menu bar height: 0 or the chrome's menubar */
    const uk_chrome *chrome; /* sizes; NULL: the design's */
} uk_decor;

/* Frame box for a client box, and the inverse; menubar is the menu bar
 * height (0 when the window has none); chrome NULL is the design's. */
uk_box uk_decor_frame(const uk_chrome *chrome, uk_box client,
                      int32_t menubar);
uk_box uk_decor_client(const uk_chrome *chrome, uk_box frame,
                       int32_t menubar);
/* The menu bar band (empty box if none). */
uk_box uk_decor_menubar(const uk_decor *d);

/* Which part of the decorated window is at (x, y). */
uk_hit uk_decor_hit(const uk_decor *d, int32_t x, int32_t y);

/* True for the parts that resize; *dx and *dy say which edges move:
 * -1 = left/top, +1 = right/bottom, 0 = neither. */
bool uk_decor_resize_edges(uk_hit h, int *dx, int *dy);

/* Draw the frame, title bar and drop shadow (not the client area),
 * clipped to s. The shadow is not part of the window for hit testing. */
void uk_decor_draw(const uk_surface *s, const uk_fontset *fonts,
                   const uk_decor *d);

/* Draw a resize outline for a frame box, visible on any background. */
void uk_decor_draw_outline(const uk_surface *s, uk_box frame);

#endif /* UKIYOE_UK_DECOR_H */
