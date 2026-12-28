/* SPDX-License-Identifier: MIT */
/*
 * lk_builder.c - builds display lists in the wire format described in
 * uk_dl_format.h. The builder enforces the same format limits as the
 * server's validator, so errors are reported where the call was made.
 */
#include "ukiyoe/lk.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../common/uk_dl_format.h"
#include "../common/uk_utf8.h"

struct lk_ctx {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    uint32_t count;
    int      err;
    uint16_t version; /* newest version a command needs (1-4) */
};

lk_ctx *lk_ctx_create(void)
{
    lk_ctx *ctx = calloc(1, sizeof *ctx);
    if (!ctx)
        return NULL;
    ctx->cap = 1024;
    ctx->buf = malloc(ctx->cap);
    if (!ctx->buf) {
        free(ctx);
        return NULL;
    }
    lk_ctx_reset(ctx);
    return ctx;
}

void lk_ctx_destroy(lk_ctx *ctx)
{
    if (!ctx)
        return;
    free(ctx->buf);
    free(ctx);
}

void lk_ctx_reset(lk_ctx *ctx)
{
    ctx->len = UK_DL_HEADER_SIZE;
    ctx->count = 0;
    ctx->err = LK_OK;
    ctx->version = 1;
}

int lk_ctx_error(const lk_ctx *ctx) { return ctx->err; }

static void wr_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, sizeof v); }
static void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof v); }
static void wr_i32(uint8_t *p, int32_t v) { memcpy(p, &v, sizeof v); }

const void *lk_ctx_data(lk_ctx *ctx, size_t *len)
{
    if (ctx->err != LK_OK) {
        if (len)
            *len = 0;
        return NULL;
    }
    wr_u32(ctx->buf + 0, UK_DL_MAGIC);
    /* A list is the oldest version that has all its commands. */
    wr_u16(ctx->buf + 4, ctx->version);
    wr_u16(ctx->buf + 6, 0);
    wr_u32(ctx->buf + 8, ctx->count);
    wr_u32(ctx->buf + 12, (uint32_t)ctx->len);
    if (len)
        *len = ctx->len;
    return ctx->buf;
}

static int fail(lk_ctx *ctx, int e)
{
    ctx->err = e;
    return e;
}

/* Reserve a command of `size` bytes (header included) and return a pointer
 * to its payload, or NULL with ctx->err set. */
static uint8_t *begin(lk_ctx *ctx, uk_dl_op op, uint32_t size)
{
    if (ctx->err != LK_OK)
        return NULL;
    if (size > UK_DL_CMD_MAX || ctx->count == UINT32_MAX ||
        ctx->len > UINT32_MAX - size) {
        fail(ctx, LK_ELIMIT);
        return NULL;
    }
    if (ctx->len + size > ctx->cap) {
        size_t cap = ctx->cap;
        while (cap < ctx->len + size)
            cap *= 2;
        uint8_t *nb = realloc(ctx->buf, cap);
        if (!nb) {
            fail(ctx, LK_ENOMEM);
            return NULL;
        }
        ctx->buf = nb;
        ctx->cap = cap;
    }
    uint8_t *p = ctx->buf + ctx->len;
    memset(p, 0, size);
    wr_u16(p, (uint16_t)op);
    wr_u16(p + 2, (uint16_t)size);
    ctx->len += size;
    ctx->count++;
    return p + UK_DL_CMD_HEADER;
}

static int coord_ok(int32_t v)
{
    return v >= -LK_COORD_MAX && v <= LK_COORD_MAX;
}

static int color_ok(lk_color c) { return (c & 0xFF000000u) == 0; }

#define CHECK(ctx, cond) \
    do { \
        if ((ctx)->err != LK_OK) \
            return (ctx)->err; \
        if (!(cond)) \
            return fail((ctx), LK_EINVAL); \
    } while (0)

int lk_clear(lk_ctx *ctx, lk_color color)
{
    CHECK(ctx, color_ok(color));
    uint8_t *p = begin(ctx, UK_OP_CLEAR, 8);
    if (!p)
        return ctx->err;
    wr_u32(p, color);
    return LK_OK;
}

int lk_pixel(lk_ctx *ctx, int32_t x, int32_t y, lk_color color)
{
    CHECK(ctx, coord_ok(x) && coord_ok(y) && color_ok(color));
    uint8_t *p = begin(ctx, UK_OP_PIXEL, 16);
    if (!p)
        return ctx->err;
    wr_i32(p, x);
    wr_i32(p + 4, y);
    wr_u32(p + 8, color);
    return LK_OK;
}

int lk_line(lk_ctx *ctx, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
            lk_color color)
{
    CHECK(ctx, coord_ok(x0) && coord_ok(y0) && coord_ok(x1) &&
                   coord_ok(y1) && color_ok(color));
    uint8_t *p = begin(ctx, UK_OP_LINE, 24);
    if (!p)
        return ctx->err;
    wr_i32(p, x0);
    wr_i32(p + 4, y0);
    wr_i32(p + 8, x1);
    wr_i32(p + 12, y1);
    wr_u32(p + 16, color);
    return LK_OK;
}

static int box_cmd(lk_ctx *ctx, uk_dl_op op, int32_t x, int32_t y,
                   int32_t w, int32_t h, lk_color color, int32_t dmax)
{
    CHECK(ctx, coord_ok(x) && coord_ok(y) && w >= 0 && h >= 0 &&
                   w <= dmax && h <= dmax && color_ok(color));
    uint8_t *p = begin(ctx, op, 24);
    if (!p)
        return ctx->err;
    wr_i32(p, x);
    wr_i32(p + 4, y);
    wr_i32(p + 8, w);
    wr_i32(p + 12, h);
    wr_u32(p + 16, color);
    return LK_OK;
}

int lk_rect(lk_ctx *ctx, int32_t x, int32_t y, int32_t w, int32_t h,
            lk_color color)
{
    return box_cmd(ctx, UK_OP_RECT, x, y, w, h, color, LK_SIZE_MAX);
}

int lk_fill_rect(lk_ctx *ctx, int32_t x, int32_t y, int32_t w, int32_t h,
                 lk_color color)
{
    return box_cmd(ctx, UK_OP_FILL_RECT, x, y, w, h, color, LK_SIZE_MAX);
}

int lk_ellipse(lk_ctx *ctx, int32_t x, int32_t y, int32_t w, int32_t h,
               lk_color color)
{
    return box_cmd(ctx, UK_OP_ELLIPSE, x, y, w, h, color, LK_ELLIPSE_MAX);
}

int lk_fill_ellipse(lk_ctx *ctx, int32_t x, int32_t y, int32_t w, int32_t h,
                    lk_color color)
{
    return box_cmd(ctx, UK_OP_FILL_ELLIPSE, x, y, w, h, color,
                   LK_ELLIPSE_MAX);
}

static int poly_cmd(lk_ctx *ctx, uk_dl_op op, const lk_point *pts,
                    uint32_t n, uint32_t nmin, lk_color color)
{
    CHECK(ctx, pts && n >= nmin && n <= LK_POLY_MAX && color_ok(color));
    for (uint32_t i = 0; i < n; i++)
        CHECK(ctx, coord_ok(pts[i].x) && coord_ok(pts[i].y));
    uint8_t *p = begin(ctx, op, 12u + 8u * n);
    if (!p)
        return ctx->err;
    wr_u32(p, color);
    wr_u32(p + 4, n);
    for (uint32_t i = 0; i < n; i++) {
        wr_i32(p + 8 + 8 * i, pts[i].x);
        wr_i32(p + 12 + 8 * i, pts[i].y);
    }
    return LK_OK;
}

int lk_polygon(lk_ctx *ctx, const lk_point *pts, uint32_t n, lk_color color)
{
    return poly_cmd(ctx, UK_OP_POLYGON, pts, n, 2, color);
}

int lk_fill_polygon(lk_ctx *ctx, const lk_point *pts, uint32_t n,
                    lk_color color)
{
    return poly_cmd(ctx, UK_OP_FILL_POLYGON, pts, n, 3, color);
}

int lk_bitmap(lk_ctx *ctx, lk_handle bitmap, int32_t x, int32_t y)
{
    CHECK(ctx, coord_ok(x) && coord_ok(y));
    uint8_t *p = begin(ctx, UK_OP_BITMAP, 16);
    if (!p)
        return ctx->err;
    wr_u32(p, bitmap);
    wr_i32(p + 4, x);
    wr_i32(p + 8, y);
    return LK_OK;
}

int lk_text(lk_ctx *ctx, int32_t x, int32_t y, lk_color color,
            const char *utf8, size_t len)
{
    CHECK(ctx, coord_ok(x) && coord_ok(y) && color_ok(color) &&
                   (utf8 || len == 0) && len <= LK_TEXT_MAX &&
                   uk_utf8_valid((const uint8_t *)utf8, len));
    uint32_t n = (uint32_t)len;
    uint8_t *p = begin(ctx, UK_OP_TEXT, 20u + uk_pad4(n));
    if (!p)
        return ctx->err;
    wr_i32(p, x);
    wr_i32(p + 4, y);
    wr_u32(p + 8, color);
    wr_u32(p + 12, n);
    if (n)
        memcpy(p + 16, utf8, n);
    return LK_OK;
}

static void need(lk_ctx *ctx, uint16_t version)
{
    if (ctx->version < version)
        ctx->version = version;
}

int lk_clip(lk_ctx *ctx, int32_t x, int32_t y, int32_t w, int32_t h)
{
    CHECK(ctx, coord_ok(x) && coord_ok(y) && w >= 0 && h >= 0 &&
                   w <= LK_SIZE_MAX && h <= LK_SIZE_MAX);
    uint8_t *p = begin(ctx, UK_OP_CLIP, 20);
    if (!p)
        return ctx->err;
    wr_i32(p, x);
    wr_i32(p + 4, y);
    wr_i32(p + 8, w);
    wr_i32(p + 12, h);
    need(ctx, 2);
    return LK_OK;
}

int lk_unclip(lk_ctx *ctx)
{
    /* Client areas start at 0,0 and are far smaller than this. */
    return lk_clip(ctx, 0, 0, LK_SIZE_MAX, LK_SIZE_MAX);
}

int lk_fill_rect_gradient(lk_ctx *ctx, int32_t x, int32_t y, int32_t w,
                          int32_t h, lk_color top, lk_color bottom)
{
    CHECK(ctx, coord_ok(x) && coord_ok(y) && w >= 0 && h >= 0 &&
                   w <= LK_SIZE_MAX && h <= LK_SIZE_MAX && color_ok(top) &&
                   color_ok(bottom));
    uint8_t *p = begin(ctx, UK_OP_FILL_RECT_VGRADIENT, 28);
    if (!p)
        return ctx->err;
    wr_i32(p, x);
    wr_i32(p + 4, y);
    wr_i32(p + 8, w);
    wr_i32(p + 12, h);
    wr_u32(p + 16, top);
    wr_u32(p + 20, bottom);
    need(ctx, 2);
    return LK_OK;
}

int lk_font_size(lk_ctx *ctx, uint32_t px)
{
    CHECK(ctx, px <= LK_FONT_PX_MAX);
    uint8_t *p = begin(ctx, UK_OP_FONT_SIZE, 8);
    if (!p)
        return ctx->err;
    wr_u32(p, px);
    need(ctx, 4);
    return LK_OK;
}

int lk_font(lk_ctx *ctx, uint32_t face)
{
    CHECK(ctx, face < UK_DL_FACE_COUNT);
    uint8_t *p = begin(ctx, UK_OP_FONT, 8);
    if (!p)
        return ctx->err;
    wr_u32(p, face);
    need(ctx, face >= UK_DL_FACE_COUNT_V4 ? 5 : 3);
    return LK_OK;
}
