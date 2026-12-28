/* SPDX-License-Identifier: MIT */
/*
 * uk_text.h - text layout. Shared by client and server so that text a
 * client measures is exactly the text the server draws.
 *
 * Layout is a single left-to-right line:
 *   1. UTF-8 is decoded; C0/C1 controls and format characters (Cf) are
 *      skipped.
 *   2. Code points are grouped into clusters: a base followed by its
 *      combining marks.
 *   3. A cluster with more than UK_TEXT_MAX_MARKS marks, or containing a
 *      code point outside the supported scripts, becomes U+FFFD.
 *   4. Leading marks are composed into the base while a canonical
 *      composition exists and some font has the composed glyph
 *      (n + U+0303 -> U+00F1).
 *   5. Each glyph is taken from the first font in the fallback chain that
 *      has it; otherwise U+FFFD from the chain; otherwise a built-in box.
 *   6. Kerning is applied between consecutive bases from the same font.
 *   7. Remaining marks are drawn over the base: marks flagged as
 *      combining in the font use their own offset from the pen after the
 *      base; other glyphs are centered on the base. Marks never advance.
 */
#ifndef UKIYOE_UK_TEXT_H
#define UKIYOE_UK_TEXT_H

#include <stdbool.h>
#include <stdint.h>

#include "uk_font.h"

#define UK_FONTSET_MAX    8
#define UK_FONT_SIZES_MAX 8   /* font sizes a server offers */
#define UK_FONT_PX_MAX    255 /* largest size name, in pixels */
#define UK_TEXT_MAX_MARKS 2

typedef struct uk_fontset {
    const uk_font *fonts[UK_FONTSET_MAX]; /* fallback chain, in order */
    uint32_t       count;
    /* Draw every glyph twice, one pixel apart (a synthetic bold that
     * keeps the advances): the monospace bold face. Layout ignores it. */
    bool           embolden;
} uk_fontset;

/* The bold face's chain: the bold fonts, then the regular chain, as far
 * as UK_FONTSET_MAX allows. */
void uk_fontset_bold(uk_fontset *out, const uk_font *const *bold,
                     uint32_t nbold, const uk_fontset *regular);

/* Called for every glyph to draw. (x, baseline) is the glyph origin; the
 * bitmap's top-left is (x + g->xoff, baseline - g->yoff - g->height). */
typedef void (*uk_text_emit_fn)(void *ud, const uk_glyph *g, int64_t x,
                                int64_t baseline);

/* Height of a line of text: ascent + descent of the first font. */
int uk_text_line_height(const uk_fontset *fs);

/* Lay out one line with its top-left corner at (x, top). emit may be NULL
 * to only measure. Returns the advance width in pixels. */
int64_t uk_text_layout(const uk_fontset *fs, const uint8_t *utf8,
                       uint32_t len, int64_t x, int64_t top,
                       uk_text_emit_fn emit, void *ud);

/* Exposed for tests. */
bool     uk_text_is_mark(uint32_t cp);
bool     uk_text_is_supported(uint32_t cp);
uint32_t uk_text_compose(uint32_t base, uint32_t mark);

#endif /* UKIYOE_UK_TEXT_H */
