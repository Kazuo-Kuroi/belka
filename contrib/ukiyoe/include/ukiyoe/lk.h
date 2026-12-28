/* SPDX-License-Identifier: MIT */
/*
 * lk.h - Ukiyo-e display list builder (client side).
 *
 * A display list is data describing a window's client area. It is built
 * with the lk_ functions below and submitted to the server, which replaces
 * the window's previous list atomically.
 *
 * Coordinates are relative to the client area, signed 32-bit, with
 * half-open bounds for rectangles. Colors are 0x00RRGGBB.
 */
#ifndef UKIYOE_LK_H
#define UKIYOE_LK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define LK_API __attribute__((visibility("default")))
#else
#define LK_API
#endif

/* ---- Format limits (part of the protocol contract) -------------------- */

/* Every coordinate must lie in [-LK_COORD_MAX, LK_COORD_MAX]. */
#define LK_COORD_MAX        (1 << 24)
/* Rectangle width/height must lie in [0, LK_COORD_MAX]. */
#define LK_SIZE_MAX         (1 << 24)
/* Ellipse bounding box width/height must lie in [0, LK_ELLIPSE_MAX]. */
#define LK_ELLIPSE_MAX      16384
/* Polygons: 2..LK_POLY_MAX points for outlines, 3..LK_POLY_MAX for fills. */
#define LK_POLY_MAX         4096
/* TEXT: at most LK_TEXT_MAX bytes of UTF-8 per command. */
#define LK_TEXT_MAX         4096

/* ---- Types -------------------------------------------------------------- */

typedef uint32_t lk_color;
typedef uint32_t lk_handle;

#define LK_RGB(r, g, b) \
    ((lk_color)((((uint32_t)(r) & 0xFFu) << 16) | \
                (((uint32_t)(g) & 0xFFu) << 8) | \
                 ((uint32_t)(b) & 0xFFu)))

typedef struct lk_point {
    int32_t x;
    int32_t y;
} lk_point;

typedef struct lk_ctx lk_ctx;

/* Return codes. Errors are sticky: after the first error every further
 * call on the context returns that error until lk_ctx_reset(). */
enum {
    LK_OK      = 0,
    LK_ENOMEM  = -1, /* allocation failed */
    LK_EINVAL  = -2, /* argument outside the format limits */
    LK_ELIMIT  = -3  /* list grew past what the format can represent */
};

/* ---- Context -------------------------------------------------------------- */

LK_API lk_ctx *lk_ctx_create(void);
LK_API void    lk_ctx_destroy(lk_ctx *ctx);
/* Discard all commands and clear any error. Keeps the allocation. */
LK_API void    lk_ctx_reset(lk_ctx *ctx);
LK_API int     lk_ctx_error(const lk_ctx *ctx);
/* Finished list bytes, or NULL if the context is in an error state.
 * Valid until the next call that modifies ctx. */
LK_API const void *lk_ctx_data(lk_ctx *ctx, size_t *len);

/* ---- Commands ------------------------------------------------------------ */

LK_API int lk_clear(lk_ctx *ctx, lk_color color);
LK_API int lk_pixel(lk_ctx *ctx, int32_t x, int32_t y, lk_color color);
LK_API int lk_line(lk_ctx *ctx, int32_t x0, int32_t y0,
                   int32_t x1, int32_t y1, lk_color color);
LK_API int lk_rect(lk_ctx *ctx, int32_t x, int32_t y,
                   int32_t w, int32_t h, lk_color color);
LK_API int lk_fill_rect(lk_ctx *ctx, int32_t x, int32_t y,
                        int32_t w, int32_t h, lk_color color);
/* Ellipses are given by their bounding rectangle. */
LK_API int lk_ellipse(lk_ctx *ctx, int32_t x, int32_t y,
                      int32_t w, int32_t h, lk_color color);
LK_API int lk_fill_ellipse(lk_ctx *ctx, int32_t x, int32_t y,
                           int32_t w, int32_t h, lk_color color);
/* Outlines are closed: the last point connects back to the first. */
LK_API int lk_polygon(lk_ctx *ctx, const lk_point *pts, uint32_t n,
                      lk_color color);
/* Even-odd fill rule. */
LK_API int lk_fill_polygon(lk_ctx *ctx, const lk_point *pts, uint32_t n,
                           lk_color color);
/* Draw a bitmap resource previously uploaded by this client. */
LK_API int lk_bitmap(lk_ctx *ctx, lk_handle bitmap, int32_t x, int32_t y);
/* Draw UTF-8 text with its top-left corner at x,y. */
LK_API int lk_text(lk_ctx *ctx, int32_t x, int32_t y, lk_color color,
                   const char *utf8, size_t len);
/* Later commands draw only inside this rectangle (and the client area).
 * There is one clip rectangle, not a stack: a new one replaces the old. */
LK_API int lk_clip(lk_ctx *ctx, int32_t x, int32_t y, int32_t w, int32_t h);
/* Back to the whole client area. */
LK_API int lk_unclip(lk_ctx *ctx);
/* Font faces for lk_font: each is a fallback chain the server provides
 * (the bold chain falls back to the regular fonts where it has no glyph,
 * or entirely if the server has no bold font). */
#define LK_FACE_REGULAR 0u
#define LK_FACE_BOLD    1u
/* Monospace (servers since protocol 0.15; check lk_mono_cell): every
 * character is one cell wide, or two for wide ones (CJK). One size: the
 * font size does not change it. The bold face is the same fonts drawn
 * emboldened, so it keeps the cells. */
#define LK_FACE_MONO      2u
#define LK_FACE_MONO_BOLD 3u
/* Later lk_text commands use this face. Every list starts regular. */
LK_API int lk_font(lk_ctx *ctx, uint32_t face);
/* Later lk_text commands use the font size named px: one the server
 * offers (lk_font_sizes), or LK_FONT_SIZE_DEFAULT for its default size.
 * Every list starts at the default size. The face is kept. A size the
 * server does not offer makes it reject the list (LK_ERR_BAD_LIST). */
#define LK_FONT_SIZE_DEFAULT 0u
#define LK_FONT_PX_MAX       255u
LK_API int lk_font_size(lk_ctx *ctx, uint32_t px);
/* Fill a rectangle with a vertical gradient: the first row is `top`, the
 * last `bottom`, rows between interpolated (exactly, per channel). */
LK_API int lk_fill_rect_gradient(lk_ctx *ctx, int32_t x, int32_t y, int32_t w,
                                 int32_t h, lk_color top, lk_color bottom);

#ifdef __cplusplus
}
#endif

#endif /* UKIYOE_LK_H */
