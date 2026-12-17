/* SPDX-License-Identifier: MIT */
/*
 * uk_textdraw.h - draws TEXT commands. Plug into uk_raster_hooks.text with
 * a uk_fontset as the hook's ud (or call directly).
 */
#ifndef UKIYOE_UK_TEXTDRAW_H
#define UKIYOE_UK_TEXTDRAW_H

#include <stdint.h>

#include "../common/uk_text.h"
#include "uk_raster.h"

/* ud must point to a const uk_fontset. */
void uk_textdraw(void *ud, const uk_surface *s, uk_box clip, int64_t x,
                 int64_t y, uint32_t color, const uint8_t *utf8,
                 uint32_t len);

#endif /* UKIYOE_UK_TEXTDRAW_H */
