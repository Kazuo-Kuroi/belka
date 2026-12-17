/* SPDX-License-Identifier: MIT */
/*
 * uk_chrome.h - the sizes of the server's own UI (title bars, menu bars,
 * menus, the taskbar), which follow the line height of the font it draws
 * with.
 *
 * The sizes were designed for 13 px Noto Sans (line height 18) and never
 * get smaller than that design: a smaller font keeps the same bars with
 * smaller text, a larger one gets taller bars, menus and taskbar.
 */
#ifndef UKIYOE_UK_CHROME_H
#define UKIYOE_UK_CHROME_H

#include <stdint.h>

#include "../common/uk_text.h"

#define UK_CHROME_DESIGN_LINE 18 /* the line height the minimums are for */

typedef struct uk_chrome {
    int32_t line;      /* line height of the chrome font */
    int32_t title;     /* title bar height, separator included */
    int32_t button;    /* title bar button size */
    int32_t corner;    /* resize corner length along each edge */
    int32_t menubar;   /* menu bar height, separator included */
    int32_t item;      /* menu item height */
    int32_t shell;     /* taskbar height */
    int32_t task_max;  /* widest a task button gets */
    int32_t min_w;     /* smallest client width: the title bar's buttons */
} uk_chrome;

static inline int32_t uk_chrome_max_(int32_t a, int32_t b)
{
    return a > b ? a : b;
}

/* The sizes for a line height (0 or less: the design's). */
static inline uk_chrome uk_chrome_for_line(int32_t line)
{
    uk_chrome c;
    int32_t l = uk_chrome_max_(line, UK_CHROME_DESIGN_LINE);
    c.line = line > 0 ? line : UK_CHROME_DESIGN_LINE;
    c.title = l + 4;
    c.button = c.title - 3;
    c.corner = c.title + 6; /* + UK_DECOR_BORDER */
    c.menubar = l + 4;
    c.item = l + 2;
    c.shell = l + 10;
    c.task_max = 10 * l;
    c.min_w = 4 * (c.button + 1) + 24;
    return c;
}

/* The sizes for drawing with fonts (NULL: the design's). */
static inline uk_chrome uk_chrome_for(const uk_fontset *fonts)
{
    return uk_chrome_for_line(fonts ? uk_text_line_height(fonts) : 0);
}

#endif /* UKIYOE_UK_CHROME_H */
