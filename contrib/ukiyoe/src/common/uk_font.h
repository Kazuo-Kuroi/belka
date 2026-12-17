/* SPDX-License-Identifier: MIT */
/*
 * uk_font.h - compiled bitmap fonts (.ukf).
 *
 * Fonts are compiled at build time by tools/ukfontc from BDF. A .ukf file
 * is little-endian:
 *
 *   Header (32 bytes)
 *     u32 magic         UK_FONT_MAGIC ("UKF1")
 *     u16 version       UK_FONT_VERSION
 *     u16 flags         0
 *     u16 ascent        pixels above the baseline
 *     u16 descent       pixels below the baseline
 *     u32 glyph_count
 *     u32 kern_count
 *     u32 bitmap_size   bytes
 *     u32 reserved[2]   0
 *
 *   Glyphs (glyph_count x 16 bytes, sorted by code point, unique)
 *     u32 cp
 *     u32 bitmap_off    into the bitmap block
 *     u8  width, height bitmap size in pixels
 *     i8  xoff          left edge relative to the pen
 *     i8  yoff          bottom edge relative to the baseline (BDF sense,
 *                       positive is up)
 *     u8  advance       pen advance; 0 for combining marks
 *     u8  flags         UK_GLYPH_MARK
 *     u16 reserved      0
 *
 *   Kerning pairs (kern_count x 12 bytes, sorted by (left, right), unique)
 *     u32 left, u32 right
 *     i16 adjust        added to the advance of `left` when followed by
 *                       `right`; |adjust| <= UK_FONT_MAX_KERN
 *     u16 reserved      0
 *
 *   Bitmap block: per glyph, height rows of ceil(width / 8) bytes, MSB
 *   first, 1 = ink.
 */
#ifndef UKIYOE_UK_FONT_H
#define UKIYOE_UK_FONT_H

#include <stddef.h>
#include <stdint.h>

#define UK_FONT_MAGIC       0x31464B55u /* "UKF1" */
#define UK_FONT_VERSION     1u
#define UK_FONT_HEADER_SIZE 32u
#define UK_FONT_GLYPH_SIZE  16u
#define UK_FONT_KERN_SIZE   12u
#define UK_FONT_MAX_GLYPH   64 /* max glyph width/height */
#define UK_FONT_MAX_KERN    64 /* max |kerning adjustment| */

#define UK_GLYPH_MARK       0x01u

typedef struct uk_glyph {
    uint32_t       cp;
    const uint8_t *bits;
    uint8_t        width;
    uint8_t        height;
    int8_t         xoff;
    int8_t         yoff;
    uint8_t        advance;
    uint8_t        flags;
} uk_glyph;

typedef struct uk_font uk_font;

/*
 * Load and fully validate a font. Returns NULL on any error. The file is
 * mapped read-only where possible (shared between processes, read on
 * demand), so it must be replaced by renaming a new file over it, never
 * rewritten in place, while anything has it loaded.
 */
uk_font *uk_font_load_file(const char *path);
/* Validate and take ownership of a malloc'd buffer (freed on failure). */
uk_font *uk_font_load_buffer(uint8_t *buf, size_t len);
void     uk_font_free(uk_font *f);

int      uk_font_ascent(const uk_font *f);
int      uk_font_descent(const uk_font *f);
uint32_t uk_font_glyph_count(const uk_font *f);

/* Look up a glyph. Returns 0 if the font has no glyph for cp. */
int uk_font_glyph(const uk_font *f, uint32_t cp, uk_glyph *out);
/* Kerning adjustment for the pair, 0 if none. */
int uk_font_kern(const uk_font *f, uint32_t left, uint32_t right);

#endif /* UKIYOE_UK_FONT_H */
