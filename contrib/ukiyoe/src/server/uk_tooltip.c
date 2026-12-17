/* SPDX-License-Identifier: MIT */
#include "uk_tooltip.h"

#include "uk_textdraw.h"

#define C_OUTLINE   0x1E1E1Eu
#define C_FACE      0xF2EBC8u /* pale cream */
#define C_HIGHLIGHT 0xFFFCEAu
#define C_SHADOW    0xB4AC88u
#define C_TEXT      0x000000u
#define PAD_X       5 /* inside the 2-pixel frame */
#define PAD_Y       1

static void fill(const uk_surface *s, int32_t x0, int32_t y0, int32_t x1,
                 int32_t y1, uint32_t c)
{
    uk_raster_fill(s, (uk_box){ x0, y0, x1, y1 }, c);
}

static void bevel(const uk_surface *s, uk_box b, uint32_t light, uint32_t dark)
{
    fill(s, b.x0, b.y0, b.x1, b.y0 + 1, light);
    fill(s, b.x0, b.y0, b.x0 + 1, b.y1, light);
    fill(s, b.x0, b.y1 - 1, b.x1, b.y1, dark);
    fill(s, b.x1 - 1, b.y0 + 1, b.x1, b.y1, dark);
}

uk_box uk_tooltip_place(const uk_fontset *fonts, const char *text,
                        uint32_t len, int32_t px, int32_t py, uk_box area)
{
    int64_t tw = uk_text_layout(fonts, (const uint8_t *)text, len, 0, 0, NULL,
                                NULL);
    if (tw > UK_TOOLTIP_MAX_W)
        tw = UK_TOOLTIP_MAX_W;
    int32_t w = (int32_t)tw + 2 * (2 + PAD_X);
    int32_t h = uk_text_line_height(fonts) + 2 * (2 + PAD_Y);
    int32_t x = px, y = py + UK_TOOLTIP_BELOW;
    /* Room for the shadow too. */
    int32_t sw = w + UK_TOOLTIP_SHADOW, sh = h + UK_TOOLTIP_SHADOW;
    if (y + sh > area.y1)
        y = py - 4 - sh;
    if (x + sw > area.x1)
        x = area.x1 - sw;
    if (x < area.x0)
        x = area.x0;
    if (y < area.y0)
        y = area.y0;
    return (uk_box){ x, y, x + w, y + h };
}

void uk_tooltip_draw(const uk_surface *s, const uk_fontset *fonts, uk_box b,
                     const char *text, uint32_t len)
{
    int32_t sh = UK_TOOLTIP_SHADOW;
    uk_raster_stipple(s, (uk_box){ b.x1, b.y0 + sh, b.x1 + sh, b.y1 + sh }, 0);
    uk_raster_stipple(s, (uk_box){ b.x0 + sh, b.y1, b.x1, b.y1 + sh }, 0);
    uk_raster_fill(s, b, C_FACE);
    bevel(s, b, C_OUTLINE, C_OUTLINE);
    bevel(s, (uk_box){ b.x0 + 1, b.y0 + 1, b.x1 - 1, b.y1 - 1 }, C_HIGHLIGHT,
          C_SHADOW);
    uk_box clip = { b.x0 + 2, b.y0 + 2, b.x1 - 2, b.y1 - 2 };
    uk_box surf = { 0, 0, s->width, s->height };
    if (clip.x0 < surf.x0) clip.x0 = surf.x0;
    if (clip.y0 < surf.y0) clip.y0 = surf.y0;
    if (clip.x1 > surf.x1) clip.x1 = surf.x1;
    if (clip.y1 > surf.y1) clip.y1 = surf.y1;
    if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1)
        return;
    uk_textdraw((void *)fonts, s, clip, b.x0 + 2 + PAD_X, b.y0 + 2 + PAD_Y,
                C_TEXT, (const uint8_t *)text, len);
}
