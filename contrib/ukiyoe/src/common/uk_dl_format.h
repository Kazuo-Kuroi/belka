/* SPDX-License-Identifier: MIT */
/*
 * uk_dl_format.h - display list wire format, shared by client and server.
 *
 * Ukiyo-e is local only, so all fields are in native byte order. Readers
 * must not assume the buffer is aligned and use the uk_rd_* helpers.
 *
 *   Header (16 bytes):
 *     u32 magic        UK_DL_MAGIC
 *     u16 version      1; 2 if the list uses CLIP or FILL_RECT_VGRADIENT;
 *                      3 if it uses FONT; 4 if it uses FONT_SIZE; 5 if
 *                      it uses a monospace face
 *     u16 flags        must be 0
 *     u32 cmd_count
 *     u32 total_size   size of the whole list in bytes, including header
 *
 *   Each command:
 *     u16 op           uk_dl_op
 *     u16 size         bytes, including this 4-byte header, multiple of 4
 *     payload          u32/i32 fields, see below
 *
 *   CLEAR         color                                   size 8
 *   PIXEL         x y color                               size 16
 *   LINE          x0 y0 x1 y1 color                       size 24
 *   RECT          x y w h color                           size 24
 *   FILL_RECT     x y w h color                           size 24
 *   ELLIPSE       x y w h color                           size 24
 *   FILL_ELLIPSE  x y w h color                           size 24
 *   POLYGON       color n (x y)*n                         size 12 + 8n
 *   FILL_POLYGON  color n (x y)*n                         size 12 + 8n
 *   BITMAP        handle x y                              size 16
 *   TEXT          x y color len bytes[len] zero-pad to 4  size 20 + pad4(len)
 *
 *   Version 2 adds:
 *   CLIP          x y w h                                 size 20
 *                 Later commands draw only inside this rectangle (and the
 *                 client area). One rectangle, no stack; a new CLIP
 *                 replaces the old one.
 *   FILL_RECT_VGRADIENT x y w h top bottom                size 28
 *                 Rows from top color to bottom color, interpolated per
 *                 channel with rounding (as uk_raster_vgradient).
 *
 *   Version 3 adds:
 *   FONT          face                                    size 8
 *                 Later TEXT commands use this face: UK_DL_FACE_REGULAR
 *                 or UK_DL_FACE_BOLD (each a fallback chain the server
 *                 announces in WELCOME). Every list starts regular.
 *
 *   Version 4 adds:
 *   FONT_SIZE     px                                      size 8
 *                 Later TEXT commands use the font size named px (one the
 *                 server announces in WELCOME), or the default size if px
 *                 is 0. Every list starts at the default size. Face and
 *                 size are independent: FONT keeps the size, FONT_SIZE
 *                 keeps the face.
 *
 *   Version 5 adds two faces to FONT:
 *                 UK_DL_FACE_MONO, the server's monospace chain (announced
 *                 in WELCOME since protocol 0.15), and UK_DL_FACE_MONO_BOLD,
 *                 the same chain drawn emboldened (each glyph twice, one
 *                 pixel apart, so the advance is unchanged). The monospace
 *                 faces have one size: FONT_SIZE does not change them.
 */
#ifndef UKIYOE_UK_DL_FORMAT_H
#define UKIYOE_UK_DL_FORMAT_H

#include <stdint.h>
#include <string.h>

#include "ukiyoe/lk.h"

#define UK_DL_MAGIC        0x4C444B55u /* "UKDL" in little-endian memory */
#define UK_DL_VERSION      5u   /* newest; 1 to 4 are still accepted */
#define UK_DL_HEADER_SIZE  16u
#define UK_DL_CMD_HEADER   4u
#define UK_DL_CMD_MAX      0xFFFCu

typedef enum uk_dl_op {
    UK_OP_CLEAR = 1,
    UK_OP_PIXEL,
    UK_OP_LINE,
    UK_OP_RECT,
    UK_OP_FILL_RECT,
    UK_OP_ELLIPSE,
    UK_OP_FILL_ELLIPSE,
    UK_OP_POLYGON,
    UK_OP_FILL_POLYGON,
    UK_OP_BITMAP,
    UK_OP_TEXT,
    UK_OP_LAST_V1_ = UK_OP_TEXT,
    UK_OP_CLIP,
    UK_OP_FILL_RECT_VGRADIENT,
    UK_OP_LAST_V2_ = UK_OP_FILL_RECT_VGRADIENT,
    UK_OP_FONT,
    UK_OP_LAST_V3_ = UK_OP_FONT,
    UK_OP_FONT_SIZE,
    UK_OP_LAST_ = UK_OP_FONT_SIZE
} uk_dl_op;

/* FONT faces. */
#define UK_DL_FACE_REGULAR 0u
#define UK_DL_FACE_BOLD    1u
#define UK_DL_FACE_MONO      2u /* version 5 */
#define UK_DL_FACE_MONO_BOLD 3u /* version 5 */
#define UK_DL_FACE_COUNT_V4  2u
#define UK_DL_FACE_COUNT     4u

/* FONT_SIZE: the default size. */
#define UK_DL_SIZE_DEFAULT 0u

static inline uint32_t uk_pad4(uint32_t n) { return (n + 3u) & ~3u; }

static inline uint16_t uk_rd_u16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static inline uint32_t uk_rd_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static inline int32_t uk_rd_i32(const uint8_t *p)
{
    int32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

#endif /* UKIYOE_UK_DL_FORMAT_H */
