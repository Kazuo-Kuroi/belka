/* SPDX-License-Identifier: MIT */
#include "uk_textdraw.h"

typedef struct {
    const uk_surface *s;
    uk_box            clip;
    uint32_t          color;
    int               strikes;   /* 2: emboldened */
} draw_ctx;

static void draw_glyph(void *ud, const uk_glyph *g, int64_t x,
                       int64_t baseline)
{
    const draw_ctx *d = ud;
    int64_t left = x + g->xoff;
    int64_t top = baseline - g->yoff - g->height;
    uk_box c = d->clip;

    /* Reject whole glyphs outside the clip before touching bits. */
    if (left >= c.x1 || top >= c.y1 || left + g->width + 1 <= c.x0 ||
        top + g->height <= c.y0)
        return;

    int bpr = (g->width + 7) / 8;
    for (int r = 0; r < g->height; r++) {
        int64_t py = top + r;
        if (py < c.y0 || py >= c.y1)
            continue;
        const uint8_t *row = g->bits + r * bpr;
        uint32_t *dst = d->s->px + py * d->s->stride;
        for (int col = 0; col < g->width; col++) {
            if (!((row[col >> 3] >> (7 - (col & 7))) & 1))
                continue;
            for (int k = 0; k < d->strikes; k++) {
                int64_t px = left + col + k;
                if (px >= c.x0 && px < c.x1)
                    dst[px] = d->color;
            }
        }
    }
}

void uk_textdraw(void *ud, const uk_surface *s, uk_box clip, int64_t x,
                 int64_t y, uint32_t color, const uint8_t *utf8,
                 uint32_t len)
{
    const uk_fontset *fs = ud;
    draw_ctx d = { s, clip, color, fs && fs->embolden ? 2 : 1 };
    uk_text_layout(ud, utf8, len, x, y, draw_glyph, &d);
}
