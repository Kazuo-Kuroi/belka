/* SPDX-License-Identifier: MIT */
/*
 * uk_shell.h - the desktop shell's taskbar, drawn on the root window.
 *
 * A bar along the bottom of the desktop with one button per top-level
 * window, in creation order, and an optional clock at the right. Windows
 * never overlap it: the work area is the desktop above the bar.
 *
 * Pure layout, hit testing and drawing; the server owns the behaviour.
 */
#ifndef UKIYOE_UK_SHELL_H
#define UKIYOE_UK_SHELL_H

#include <stdbool.h>
#include <stdint.h>

#include "../common/uk_text.h"
#include "uk_chrome.h"
#include "uk_raster.h"

/* The design sizes (13 px chrome); larger chrome fonts grow them, see
 * uk_chrome.h. Every function below takes the chrome fonts (NULL: the
 * design sizes). */
#define UK_SHELL_HEIGHT    28
#define UK_SHELL_TASK_MAX  180 /* widest a task button gets */

typedef struct uk_task {
    const char *title;     /* UTF-8, NUL terminated */
    bool        focused;
    bool        minimized;
    bool        pressed;   /* being clicked */
} uk_task;

/* Draw-time state of the window list button. */
typedef struct uk_shell_state {
    bool overflow_open;    /* its menu is open */
} uk_shell_state;

/* The part of a width x height desktop that windows may use. */
uk_box uk_shell_work_area(const uk_fontset *fonts, int32_t width,
                          int32_t height);

/* Index of the task button at (x, y), UK_SHELL_OVERFLOW for the window
 * list button, or -1. */
#define UK_SHELL_OVERFLOW (-2)
int uk_shell_task_at(const uk_fontset *fonts, int32_t width, int32_t height,
                     uint32_t ntasks, bool clock, int32_t x, int32_t y);
/* How many task buttons are shown; when fewer than ntasks, a window list
 * button (at uk_shell_overflow_box) shows the rest. */
uint32_t uk_shell_visible(const uk_fontset *fonts, int32_t width,
                          uint32_t ntasks, bool clock);
uk_box   uk_shell_overflow_box(const uk_fontset *fonts, int32_t width,
                               int32_t height, uint32_t ntasks, bool clock);

/* Draw the taskbar. clock is the text to show ("14:05"), or NULL. */
void uk_shell_draw(const uk_surface *s, const uk_fontset *fonts,
                   const uk_task *tasks, uint32_t ntasks, const char *clock,
                   const uk_shell_state *state);

#endif /* UKIYOE_UK_SHELL_H */
