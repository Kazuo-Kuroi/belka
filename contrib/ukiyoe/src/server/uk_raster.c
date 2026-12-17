/* SPDX-License-Identifier: MIT */
/*
 * uk_raster.c - software rasterizer.
 *
 * All geometry is computed in int64 after adding the client origin. The
 * validator bounds every coordinate to +-2^24 and every ellipse dimension
 * to 2^14, which keeps every intermediate product below 2^60.
 *
 * Every primitive is clipped analytically to the clip box before any
 * per-pixel loop, so the work per command is bounded by the clip size,
 * not by the coordinates the client sent.
 */
#include "uk_raster.h"

#include <stdlib.h>

#include "../common/uk_dl_format.h"

static int64_t max64(int64_t a, int64_t b) { return a > b ? a : b; }
static int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }

/* floor(a / b) and ceil(a / b) for b > 0. */
static int64_t floordiv(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b) != 0 && a < 0)
        q--;
    return q;
}

static int64_t ceildiv(int64_t a, int64_t b) { return -floordiv(-a, b); }

static uint64_t isqrt64(uint64_t n)
{
    uint64_t res = 0, bit = (uint64_t)1 << 62;
    while (bit > n)
        bit >>= 2;
    while (bit) {
        if (n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

static uk_box box_intersect(uk_box a, uk_box b)
{
    uk_box r;
    r.x0 = a.x0 > b.x0 ? a.x0 : b.x0;
    r.y0 = a.y0 > b.y0 ? a.y0 : b.y0;
    r.x1 = a.x1 < b.x1 ? a.x1 : b.x1;
    r.y1 = a.y1 < b.y1 ? a.y1 : b.y1;
    return r;
}

static int box_empty(uk_box b) { return b.x0 >= b.x1 || b.y0 >= b.y1; }

/* Fill [xa, xb) x [ya, yb), clipped. */
static void fill_box(const uk_surface *s, uk_box c, int64_t xa, int64_t ya,
                     int64_t xb, int64_t yb, uint32_t col)
{
    xa = max64(xa, c.x0);
    ya = max64(ya, c.y0);
    xb = min64(xb, c.x1);
    yb = min64(yb, c.y1);
    if (xa >= xb || ya >= yb)
        return;
    for (int64_t y = ya; y < yb; y++) {
        uint32_t *row = s->px + y * s->stride;
        for (int64_t x = xa; x < xb; x++)
            row[x] = col;
    }
}

static void hspan(const uk_surface *s, uk_box c, int64_t y, int64_t xa,
                  int64_t xb, uint32_t col)
{
    fill_box(s, c, xa, y, xb, y + 1, col);
}

static void put(const uk_surface *s, uk_box c, int64_t x, int64_t y,
                uint32_t col)
{
    if (x >= c.x0 && x < c.x1 && y >= c.y0 && y < c.y1)
        s->px[y * s->stride + x] = col;
}

void uk_raster_fill(const uk_surface *s, uk_box box, uint32_t color)
{
    uk_box surf = { 0, 0, s->width, s->height };
    uk_box c = box_intersect(box, surf);
    if (!box_empty(c))
        fill_box(s, c, c.x0, c.y0, c.x1, c.y1, color);
}

/* Gradient over rows [y0, y1) of [x0, x1), drawn only inside clip c (a
 * box within the surface). Row colours depend on the full rectangle, so
 * clipping never changes them. */
static void vgradient(const uk_surface *s, uk_box c, int64_t x0, int64_t y0,
                      int64_t x1, int64_t y1, uint32_t top, uint32_t bottom)
{
    int64_t xa = max64(x0, c.x0), xb = min64(x1, c.x1);
    int64_t ya = max64(y0, c.y0), yb = min64(y1, c.y1);
    if (xa >= xb || ya >= yb)
        return;
    int64_t den = y1 - y0 - 1;
    for (int64_t y = ya; y < yb; y++) {
        uint32_t col = top;
        if (den > 0) {
            int64_t i = y - y0;
            col = 0;
            for (int sh = 16; sh >= 0; sh -= 8) {
                int64_t a = (top >> sh) & 0xFF, b = (bottom >> sh) & 0xFF;
                int64_t v = (2 * a * (den - i) + 2 * b * i + den) / (2 * den);
                col |= (uint32_t)v << sh;
            }
        }
        uint32_t *row = s->px + y * s->stride;
        for (int64_t x = xa; x < xb; x++)
            row[x] = col;
    }
}

void uk_raster_vgradient(const uk_surface *s, uk_box box, uint32_t top,
                         uint32_t bottom)
{
    uk_box surf = { 0, 0, s->width, s->height };
    vgradient(s, surf, box.x0, box.y0, box.x1, box.y1, top, bottom);
}

void uk_raster_stipple(const uk_surface *s, uk_box box, uint32_t color)
{
    uk_box surf = { 0, 0, s->width, s->height };
    uk_box c = box_intersect(box, surf);
    if (box_empty(c))
        return;
    for (int32_t y = c.y0; y < c.y1; y++) {
        uint32_t *row = s->px + (int64_t)y * s->stride;
        for (int32_t x = c.x0 + ((c.x0 + y) & 1); x < c.x1; x += 2)
            row[x] = color;
    }
}

/*
 * Lines. Both endpoints are drawn. With major axis length d and minor
 * axis length m, step i (0..d) is at
 *     major = a0 + sa * i
 *     minor = b0 + sb * floor((2*i*m + d) / (2*d))
 * i.e. the ideal line rounded to the nearest pixel, ties away from the
 * start point. This is what Bresenham's algorithm produces; stating it as
 * a formula lets us start directly at the first step inside the clip box.
 */
static void line(const uk_surface *s, uk_box c, int64_t x0, int64_t y0,
                 int64_t x1, int64_t y1, uint32_t col)
{
    int64_t dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int64_t dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int64_t sx = x1 >= x0 ? 1 : -1;
    int64_t sy = y1 >= y0 ? 1 : -1;

    if (dx == 0 && dy == 0) {
        put(s, c, x0, y0, col);
        return;
    }

    int xmajor = dx >= dy;
    int64_t d = xmajor ? dx : dy, m = xmajor ? dy : dx;
    int64_t a0 = xmajor ? x0 : y0, b0 = xmajor ? y0 : x0;
    int64_t sa = xmajor ? sx : sy, sb = xmajor ? sy : sx;
    int64_t lo = xmajor ? c.x0 : c.y0, hi = (xmajor ? c.x1 : c.y1) - 1;

    /* Steps whose major coordinate lies within [lo, hi]. */
    int64_t i0, i1;
    if (sa > 0) {
        i0 = lo - a0;
        i1 = hi - a0;
    } else {
        i0 = a0 - hi;
        i1 = a0 - lo;
    }
    i0 = max64(i0, 0);
    i1 = min64(i1, d);

    for (int64_t i = i0; i <= i1; i++) {
        int64_t a = a0 + sa * i;
        int64_t b = b0 + sb * ((2 * i * m + d) / (2 * d));
        if (xmajor)
            put(s, c, a, b, col);
        else
            put(s, c, b, a, col);
    }
}

/* Rectangle outline: the 1-pixel border of [x, x+w) x [y, y+h). */
static void rect_outline(const uk_surface *s, uk_box c, int64_t x, int64_t y,
                         int64_t w, int64_t h, uint32_t col)
{
    if (w <= 0 || h <= 0)
        return;
    fill_box(s, c, x, y, x + w, y + 1, col);
    fill_box(s, c, x, y + h - 1, x + w, y + h, col);
    fill_box(s, c, x, y + 1, x + 1, y + h - 1, col);
    fill_box(s, c, x + w - 1, y + 1, x + w, y + h - 1, col);
}

/*
 * Ellipses. A pixel belongs to the filled ellipse inscribed in
 * [x, x+w) x [y, y+h) when its centre lies inside or on the ellipse.
 * In doubled coordinates, with u = 2px + 1 - (2x + w) and
 * v = 2py + 1 - (2y + h), the test is  u^2 h^2 + v^2 w^2 <= w^2 h^2.
 *
 * ellipse_span() returns the inclusive pixel range [l, r] of row py,
 * or 0 if the row is empty.
 */
static int ellipse_span(int64_t x, int64_t y, int64_t w, int64_t h,
                        int64_t py, int64_t *l, int64_t *r)
{
    if (w <= 0 || h <= 0 || py < y || py >= y + h)
        return 0;
    int64_t v = 2 * py + 1 - (2 * y + h);
    uint64_t rr = (uint64_t)(w * w) * (uint64_t)(h * h - v * v);
    int64_t umax = (int64_t)(isqrt64(rr) / (uint64_t)h);
    *l = ceildiv(2 * x + w - 1 - umax, 2);
    *r = floordiv(2 * x + w - 1 + umax, 2);
    return *l <= *r;
}

static void fill_ellipse(const uk_surface *s, uk_box c, int64_t x, int64_t y,
                         int64_t w, int64_t h, uint32_t col)
{
    int64_t ya = max64(y, c.y0), yb = min64(y + h, c.y1);
    for (int64_t py = ya; py < yb; py++) {
        int64_t l, r;
        if (ellipse_span(x, y, w, h, py, &l, &r))
            hspan(s, c, py, l, r + 1, col);
    }
}

/* Draw [l, r] minus [nl, nr] (inclusive ranges) on row py. */
static void span_minus(const uk_surface *s, uk_box c, int64_t py, int64_t l,
                       int64_t r, int has_n, int64_t nl, int64_t nr,
                       uint32_t col)
{
    if (!has_n || nl > r || nr < l) {
        hspan(s, c, py, l, r + 1, col);
        return;
    }
    if (nl > l)
        hspan(s, c, py, l, nl, col);
    if (nr < r)
        hspan(s, c, py, nr + 1, r + 1, col);
}

/*
 * Ellipse outline: the pixels of the filled ellipse that are at the end of
 * their row's span or have a 4-neighbour above or below outside the fill.
 */
static void ellipse_outline(const uk_surface *s, uk_box c, int64_t x,
                            int64_t y, int64_t w, int64_t h, uint32_t col)
{
    int64_t ya = max64(y, c.y0), yb = min64(y + h, c.y1);
    for (int64_t py = ya; py < yb; py++) {
        int64_t l, r, la = 0, ra = 0, lb = 0, rb = 0;
        if (!ellipse_span(x, y, w, h, py, &l, &r))
            continue;
        int ha = ellipse_span(x, y, w, h, py - 1, &la, &ra);
        int hb = ellipse_span(x, y, w, h, py + 1, &lb, &rb);
        put(s, c, l, py, col);
        put(s, c, r, py, col);
        span_minus(s, c, py, l, r, ha, la, ra, col);
        span_minus(s, c, py, l, r, hb, lb, rb, col);
    }
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/*
 * Polygon fill, even-odd rule, sampled at pixel centres. Row py samples
 * the line y = py + 0.5. An edge from (xa, ya) to (xb, yb) with ya < yb
 * crosses it when ya <= py < yb (horizontal edges never do). A pixel is
 * filled when its centre lies in [left crossing, right crossing), which
 * gives the top-left rule for centres that fall exactly on an edge.
 *
 * The first pixel at or right of a crossing at X is ceil(X - 0.5); it is
 * computed exactly in integers, and spans are filled between sorted pairs.
 */
static void fill_polygon(const uk_surface *s, uk_box c, const uint8_t *pts,
                         uint32_t n, int64_t ox, int64_t oy, uint32_t col)
{
    int64_t cross[LK_POLY_MAX];
    int64_t ymin = INT64_MAX, ymax = INT64_MIN;

    for (uint32_t i = 0; i < n; i++) {
        int64_t py = oy + uk_rd_i32(pts + 8 * i + 4);
        ymin = min64(ymin, py);
        ymax = max64(ymax, py);
    }
    int64_t ya = max64(ymin, c.y0), yb = min64(ymax, c.y1);

    for (int64_t py = ya; py < yb; py++) {
        uint32_t k = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t j = (i + 1 == n) ? 0 : i + 1;
            int64_t x0 = ox + uk_rd_i32(pts + 8 * i);
            int64_t y0 = oy + uk_rd_i32(pts + 8 * i + 4);
            int64_t x1 = ox + uk_rd_i32(pts + 8 * j);
            int64_t y1 = oy + uk_rd_i32(pts + 8 * j + 4);
            if (y0 == y1)
                continue;
            if (y0 > y1) {
                int64_t t;
                t = x0; x0 = x1; x1 = t;
                t = y0; y0 = y1; y1 = t;
            }
            if (py < y0 || py >= y1)
                continue;
            /* 2 * X = N / D */
            int64_t D = y1 - y0;
            int64_t N = 2 * x0 * D + (x1 - x0) * (2 * (py - y0) + 1);
            cross[k++] = ceildiv(N - D, 2 * D);
        }
        qsort(cross, k, sizeof cross[0], cmp_i64);
        for (uint32_t i = 0; i + 1 < k; i += 2)
            hspan(s, c, py, cross[i], cross[i + 1], col);
    }
}

static void draw_bitmap(const uk_surface *s, uk_box c, const uk_bitmap *bm,
                        int64_t x, int64_t y)
{
    int64_t xa = max64(x, c.x0), ya = max64(y, c.y0);
    int64_t xb = min64(x + bm->width, c.x1), yb = min64(y + bm->height, c.y1);
    for (int64_t py = ya; py < yb; py++) {
        int64_t by = py - y;
        const uint32_t *src = bm->px + by * bm->stride;
        const uint8_t *mrow = bm->mask ? bm->mask + by * bm->mask_stride
                                       : NULL;
        uint32_t *dst = s->px + py * s->stride;
        for (int64_t px = xa; px < xb; px++) {
            int64_t bx = px - x;
            if (mrow && !((mrow[bx >> 3] >> (7 - (bx & 7))) & 1))
                continue;
            dst[px] = src[bx] & 0x00FFFFFFu;
        }
    }
}

void uk_raster_replay(const uk_surface *s, uk_box client, uint32_t bg,
                      const void *list, size_t len,
                      const uk_raster_hooks *hooks)
{
    const uint8_t *b = list;
    uk_box surf = { 0, 0, s->width, s->height };
    uk_box base = box_intersect(client, surf); /* the client area */
    if (box_empty(base))
        return;
    uk_box c = base; /* the current clip: base, or base and a CLIP */
    uint32_t face = UK_DL_FACE_REGULAR, px = UK_DL_SIZE_DEFAULT;

    /* Rule: the client area is always filled before replay, so nothing
     * from windows below can show through. */
    fill_box(s, c, c.x0, c.y0, c.x1, c.y1, bg);

    if (!b || len < UK_DL_HEADER_SIZE)
        return;

    int64_t ox = client.x0, oy = client.y0;
    uint32_t count = uk_rd_u32(b + 8);
    size_t off = UK_DL_HEADER_SIZE;

    for (uint32_t k = 0; k < count && off + UK_DL_CMD_HEADER <= len; k++) {
        const uint8_t *p = b + off;
        const uint8_t *a = p + UK_DL_CMD_HEADER;
        uint16_t op = uk_rd_u16(p);
        uint16_t size = uk_rd_u16(p + 2);

        switch ((uk_dl_op)op) {
        case UK_OP_CLIP: {
            /* One rectangle, no stack: always relative to the client area. */
            int64_t x0 = ox + uk_rd_i32(a), y0 = oy + uk_rd_i32(a + 4);
            int64_t x1 = x0 + uk_rd_i32(a + 8), y1 = y0 + uk_rd_i32(a + 12);
            c.x0 = (int32_t)max64(x0, base.x0);
            c.y0 = (int32_t)max64(y0, base.y0);
            c.x1 = (int32_t)min64(x1, base.x1);
            c.y1 = (int32_t)min64(y1, base.y1);
            if (box_empty(c))
                c = (uk_box){ base.x0, base.y0, base.x0, base.y0 };
            break;
        }
        case UK_OP_FONT:
            face = uk_rd_u32(a);
            break;
        case UK_OP_FONT_SIZE:
            px = uk_rd_u32(a);
            break;
        case UK_OP_FILL_RECT_VGRADIENT: {
            int64_t x = ox + uk_rd_i32(a), y = oy + uk_rd_i32(a + 4);
            vgradient(s, c, x, y, x + uk_rd_i32(a + 8), y + uk_rd_i32(a + 12),
                      uk_rd_u32(a + 16), uk_rd_u32(a + 20));
            break;
        }
        case UK_OP_CLEAR:
            fill_box(s, c, c.x0, c.y0, c.x1, c.y1, uk_rd_u32(a));
            break;
        case UK_OP_PIXEL:
            put(s, c, ox + uk_rd_i32(a), oy + uk_rd_i32(a + 4),
                uk_rd_u32(a + 8));
            break;
        case UK_OP_LINE:
            line(s, c, ox + uk_rd_i32(a), oy + uk_rd_i32(a + 4),
                 ox + uk_rd_i32(a + 8), oy + uk_rd_i32(a + 12),
                 uk_rd_u32(a + 16));
            break;
        case UK_OP_RECT:
        case UK_OP_FILL_RECT:
        case UK_OP_ELLIPSE:
        case UK_OP_FILL_ELLIPSE: {
            int64_t x = ox + uk_rd_i32(a), y = oy + uk_rd_i32(a + 4);
            int64_t w = uk_rd_i32(a + 8), h = uk_rd_i32(a + 12);
            uint32_t col = uk_rd_u32(a + 16);
            if (op == UK_OP_RECT)
                rect_outline(s, c, x, y, w, h, col);
            else if (op == UK_OP_FILL_RECT)
                fill_box(s, c, x, y, x + w, y + h, col);
            else if (op == UK_OP_ELLIPSE)
                ellipse_outline(s, c, x, y, w, h, col);
            else
                fill_ellipse(s, c, x, y, w, h, col);
            break;
        }
        case UK_OP_POLYGON: {
            uint32_t col = uk_rd_u32(a), n = uk_rd_u32(a + 4);
            const uint8_t *pts = a + 8;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t j = (i + 1 == n) ? 0 : i + 1;
                line(s, c, ox + uk_rd_i32(pts + 8 * i),
                     oy + uk_rd_i32(pts + 8 * i + 4),
                     ox + uk_rd_i32(pts + 8 * j),
                     oy + uk_rd_i32(pts + 8 * j + 4), col);
            }
            break;
        }
        case UK_OP_FILL_POLYGON:
            fill_polygon(s, c, a + 8, uk_rd_u32(a + 4), ox, oy,
                         uk_rd_u32(a));
            break;
        case UK_OP_BITMAP:
            if (hooks && hooks->bitmap) {
                const uk_bitmap *bm = hooks->bitmap(hooks->ud, uk_rd_u32(a));
                if (bm)
                    draw_bitmap(s, c, bm, ox + uk_rd_i32(a + 4),
                                oy + uk_rd_i32(a + 8));
            }
            break;
        case UK_OP_TEXT: {
            if (!hooks || !hooks->text)
                break;
            void *tud = hooks->font ? hooks->font(hooks->ud, face, px)
                        : face == UK_DL_FACE_BOLD && hooks->bold_ud
                            ? hooks->bold_ud
                            : hooks->ud;
            if (tud)
                hooks->text(tud, s, c, ox + uk_rd_i32(a),
                            oy + uk_rd_i32(a + 4), uk_rd_u32(a + 8), a + 16,
                            uk_rd_u32(a + 12));
            break;
        }
        }
        off += size;
    }
}
