/* SPDX-License-Identifier: MIT */
/*
 * uk_tooltip.h - tooltips: one line of text in a small bevelled panel
 * with a stippled shadow, drawn by the server above everything but menus.
 */
#ifndef UKIYOE_UK_TOOLTIP_H
#define UKIYOE_UK_TOOLTIP_H

#include <stdint.h>

#include "../common/uk_text.h"
#include "uk_raster.h"

#define UK_TOOLTIP_MAX_W  480 /* longer text is cut */
#define UK_TOOLTIP_BELOW  20  /* gap from the pointer to the panel */
#define UK_TOOLTIP_SHADOW 3

/* Where a tip for the pointer at (px, py) goes: below and right of it,
 * or above it when there is no room below, always inside area. */
uk_box uk_tooltip_place(const uk_fontset *fonts, const char *text,
                        uint32_t len, int32_t px, int32_t py, uk_box area);
void   uk_tooltip_draw(const uk_surface *s, const uk_fontset *fonts,
                       uk_box box, const char *text, uint32_t len);

#endif /* UKIYOE_UK_TOOLTIP_H */
