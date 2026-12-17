/* SPDX-License-Identifier: MIT */
#include "uk_decor.h"

#include <string.h>

#include "uk_textdraw.h"

#define B UK_DECOR_BORDER

static uk_chrome metrics(const uk_chrome *c)
{
    return c ? *c : uk_chrome_for_line(0);
}

/* Palette: Indigo Magic-like greys, the focused window slightly blue. */
#define C_OUTLINE      0x1E1E1Eu
#define C_HIGHLIGHT    0xE6E6E6u
#define C_SHADOW       0x5A5A5Au
#define C_FACE         0xAAAAAAu
#define C_FACE_FOCUSED 0xB8C2D6u
#define C_GLYPH        0x202020u
#define C_TEXT         0x000000u
#define C_TEXT_DIM     0x3C3C3Cu
#define C_SHADOW_DOT   0x000000u

/* Title bar gradients, top to bottom. */
#define C_TITLE_TOP          0xC8C8C8u
#define C_TITLE_BOTTOM       0x9C9C9Cu
#define C_TITLE_TOP_FOCUS    0xD6DEEEu
#define C_TITLE_BOTTOM_FOCUS 0x98A6C6u
#define C_MENUBAR_TOP        0xCACACAu
#define C_MENUBAR_BOTTOM     0xB0B0B0u

uk_box uk_decor_frame(const uk_chrome *ch, uk_box c, int32_t mb)
{
    int32_t T = metrics(ch).title;
    uk_box f = { c.x0 - B, c.y0 - B - T - mb, c.x1 + B, c.y1 + B };
    return f;
}

uk_box uk_decor_client(const uk_chrome *ch, uk_box f, int32_t mb)
{
    int32_t T = metrics(ch).title;
    uk_box c = { f.x0 + B, f.y0 + B + T + mb, f.x1 - B, f.y1 - B };
    return c;
}

uk_box uk_decor_menubar(const uk_decor *d)
{
    uk_box c = d->client;
    uk_box m = { c.x0, c.y0 - d->menubar, c.x1, c.y0 };
    return m;
}

/* Title bar buttons, left to right as drawn. ty0 is the title bar top. */
static uk_box button_box(uk_box c, int32_t ty0, uk_hit which, int32_t S)
{
    int32_t by = ty0 + 1;
    int32_t bx;
    switch (which) {
    case UK_HIT_MENU:     bx = c.x0 + 1; break;
    case UK_HIT_CLOSE:    bx = c.x1 - 1 - S; break;
    case UK_HIT_MAXIMIZE: bx = c.x1 - 1 - S - (S + 1); break;
    default:              bx = c.x1 - 1 - S - 2 * (S + 1); break;
    }
    uk_box b = { bx, by, bx + S, by + S };
    return b;
}

static bool in_box(uk_box b, int32_t x, int32_t y)
{
    return x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1;
}

uk_hit uk_decor_hit(const uk_decor *d, int32_t x, int32_t y)
{
    uk_box c = d->client;
    uk_chrome m = metrics(d->chrome);
    int32_t T = m.title;
    uk_box f = uk_decor_frame(d->chrome, c, d->menubar);
    if (!in_box(f, x, y))
        return UK_HIT_NONE;
    if (in_box(c, x, y))
        return UK_HIT_CLIENT;
    if (d->menubar && in_box(uk_decor_menubar(d), x, y))
        return UK_HIT_MENUBAR;

    int32_t ty0 = c.y0 - d->menubar - T;
    uk_box title = { c.x0, ty0, c.x1, ty0 + T };
    if (in_box(title, x, y)) {
        static const uk_hit buttons[] = { UK_HIT_MENU, UK_HIT_MINIMIZE,
                                          UK_HIT_MAXIMIZE, UK_HIT_CLOSE };
        for (int i = 0; i < 4; i++)
            if (in_box(button_box(c, ty0, buttons[i], m.button), x, y))
                return buttons[i];
        return UK_HIT_TITLE;
    }

    bool top = y < f.y0 + B, bottom = y >= f.y1 - B;
    bool left = x < f.x0 + B, right = x >= f.x1 - B;
    bool near_top = y < f.y0 + m.corner;
    bool near_bottom = y >= f.y1 - m.corner;
    bool near_left = x < f.x0 + m.corner;
    bool near_right = x >= f.x1 - m.corner;

    if ((top || left) && near_top && near_left)
        return UK_HIT_NW;
    if ((top || right) && near_top && near_right)
        return UK_HIT_NE;
    if ((bottom || left) && near_bottom && near_left)
        return UK_HIT_SW;
    if ((bottom || right) && near_bottom && near_right)
        return UK_HIT_SE;
    if (top)
        return UK_HIT_N;
    if (bottom)
        return UK_HIT_S;
    if (left)
        return UK_HIT_W;
    if (right)
        return UK_HIT_E;
    /* The 1-pixel ring between the border and the title/client. */
    return UK_HIT_TITLE;
}

bool uk_decor_resize_edges(uk_hit h, int *dx, int *dy)
{
    *dx = *dy = 0;
    switch (h) {
    case UK_HIT_N:  *dy = -1; return true;
    case UK_HIT_S:  *dy = 1; return true;
    case UK_HIT_W:  *dx = -1; return true;
    case UK_HIT_E:  *dx = 1; return true;
    case UK_HIT_NW: *dx = -1; *dy = -1; return true;
    case UK_HIT_NE: *dx = 1; *dy = -1; return true;
    case UK_HIT_SW: *dx = -1; *dy = 1; return true;
    case UK_HIT_SE: *dx = 1; *dy = 1; return true;
    default: return false;
    }
}

/* ---- Drawing ------------------------------------------------------------------- */

static void fill(const uk_surface *s, int32_t x0, int32_t y0, int32_t x1,
                 int32_t y1, uint32_t c)
{
    uk_box b = { x0, y0, x1, y1 };
    uk_raster_fill(s, b, c);
}

/* 1-pixel bevel on the edges of box: light top/left, dark bottom/right. */
static void bevel(const uk_surface *s, uk_box b, uint32_t light,
                  uint32_t dark)
{
    fill(s, b.x0, b.y0, b.x1, b.y0 + 1, light);
    fill(s, b.x0, b.y0, b.x0 + 1, b.y1, light);
    fill(s, b.x0, b.y1 - 1, b.x1, b.y1, dark);
    fill(s, b.x1 - 1, b.y0 + 1, b.x1, b.y1, dark);
}

/* Lighten (d > 0) or darken a colour, per channel, clamped. */
static uint32_t shade(uint32_t c, int d)
{
    uint32_t r = 0;
    for (int sh = 16; sh >= 0; sh -= 8) {
        int v = (int)((c >> sh) & 0xFF) + d;
        v = v < 0 ? 0 : v > 255 ? 255 : v;
        r |= (uint32_t)v << sh;
    }
    return r;
}

/* A bevelled face with a soft vertical gradient; pressed, the gradient
 * and the bevel are reversed. */
static void raised(const uk_surface *s, uk_box b, uint32_t face, bool down)
{
    uint32_t hi = shade(face, 26), lo = shade(face, -22);
    uk_raster_vgradient(s, b, down ? lo : hi, down ? hi : lo);
    if (down)
        bevel(s, b, C_SHADOW, C_HIGHLIGHT);
    else
        bevel(s, b, C_HIGHLIGHT, C_SHADOW);
}

static void draw_button(const uk_surface *s, uk_box b, uk_hit which,
                        uint32_t face, bool down)
{
    raised(s, b, face, down);
    int32_t o = down ? 1 : 0;
    int32_t S = b.x1 - b.x0;
    int32_t cx = b.x0 + S / 2 + o, cy = b.y0 + S / 2 + o;

    switch (which) {
    case UK_HIT_MENU: {
        /* A raised bar, as on 4Dwm's window menu button. */
        uk_box bar = { cx - 5, cy - 1, cx + 6, cy + 2 };
        raised(s, bar, face, false);
        fill(s, bar.x0 - 1, bar.y1, bar.x1, bar.y1 + 1, C_GLYPH);
        break;
    }
    case UK_HIT_MINIMIZE: {
        uk_box sq = { cx - 2, cy - 2, cx + 3, cy + 3 };
        raised(s, sq, face, false);
        bevel(s, (uk_box){ sq.x0 - 1, sq.y0 - 1, sq.x1 + 1, sq.y1 + 1 },
              C_SHADOW, C_GLYPH);
        break;
    }
    case UK_HIT_MAXIMIZE: {
        uk_box sq = { cx - 5, cy - 5, cx + 6, cy + 6 };
        raised(s, sq, face, false);
        bevel(s, (uk_box){ sq.x0 - 1, sq.y0 - 1, sq.x1 + 1, sq.y1 + 1 },
              C_SHADOW, C_GLYPH);
        break;
    }
    case UK_HIT_CLOSE:
        /* Two diagonal strokes, two pixels thick. */
        for (int32_t i = -4; i <= 4; i++) {
            fill(s, cx + i, cy + i, cx + i + 2, cy + i + 1, C_GLYPH);
            fill(s, cx - i, cy + i, cx - i + 2, cy + i + 1, C_GLYPH);
        }
        break;
    default:
        break;
    }
}

void uk_decor_draw(const uk_surface *s, const uk_fontset *fonts,
                   const uk_decor *d)
{
    uk_box c = d->client;
    uk_chrome m = metrics(d->chrome);
    int32_t T = m.title;
    uk_box f = uk_decor_frame(d->chrome, c, d->menubar);
    uint32_t face = d->focused ? C_FACE_FOCUSED : C_FACE;
    int32_t ty0 = c.y0 - d->menubar - T;
    int32_t ty1 = ty0 + T; /* title bar bottom (exclusive) */

    /* Stippled drop shadow, right and below: every other pixel, so what
     * is underneath shows through without any blending. */
    if (!d->maximized) {
        int32_t o = UK_DECOR_SHADOW;
        uk_raster_stipple(s, (uk_box){ f.x1, f.y0 + o, f.x1 + o, f.y1 + o },
                          C_SHADOW_DOT);
        uk_raster_stipple(s, (uk_box){ f.x0 + o, f.y1, f.x1, f.y1 + o },
                          C_SHADOW_DOT);
    }

    /* Border ring and title band (the client area is drawn by replay). */
    fill(s, f.x0, f.y0, f.x1, ty0, face);
    fill(s, f.x0, c.y1, f.x1, f.y1, face);
    fill(s, f.x0, ty0, c.x0, c.y1, face);
    fill(s, c.x1, ty0, f.x1, c.y1, face);
    uk_raster_vgradient(s, (uk_box){ c.x0, ty0, c.x1, ty1 - 1 },
                        d->focused ? C_TITLE_TOP_FOCUS : C_TITLE_TOP,
                        d->focused ? C_TITLE_BOTTOM_FOCUS : C_TITLE_BOTTOM);
    if (d->menubar) {
        /* The menu bar band; its titles are drawn by the menu engine. */
        uk_raster_vgradient(s, (uk_box){ c.x0, ty1, c.x1, c.y0 - 1 },
                            C_MENUBAR_TOP, C_MENUBAR_BOTTOM);
        fill(s, c.x0, c.y0 - 1, c.x1, c.y0, C_SHADOW);
    }

    /* Outline, outer raised bevel, inner sunken bevel. */
    bevel(s, f, C_OUTLINE, C_OUTLINE);
    bevel(s, (uk_box){ f.x0 + 1, f.y0 + 1, f.x1 - 1, f.y1 - 1 }, C_HIGHLIGHT,
          C_SHADOW);
    bevel(s, (uk_box){ c.x0 - 1, ty0 - 1, c.x1 + 1, c.y1 + 1 }, C_SHADOW,
          C_HIGHLIGHT);

    /* Corner notches mark where two-way resizing starts. */
    int32_t xs[2] = { f.x0 + m.corner, f.x1 - m.corner - 1 };
    int32_t ys[2] = { f.y0 + m.corner, f.y1 - m.corner - 1 };
    for (int i = 0; i < 2; i++) {
        fill(s, xs[i], f.y0 + 1, xs[i] + 1, f.y0 + B - 1, C_SHADOW);
        fill(s, xs[i] + 1, f.y0 + 1, xs[i] + 2, f.y0 + B - 1, C_HIGHLIGHT);
        fill(s, xs[i], f.y1 - B + 1, xs[i] + 1, f.y1 - 1, C_SHADOW);
        fill(s, xs[i] + 1, f.y1 - B + 1, xs[i] + 2, f.y1 - 1, C_HIGHLIGHT);
        fill(s, f.x0 + 1, ys[i], f.x0 + B - 1, ys[i] + 1, C_SHADOW);
        fill(s, f.x0 + 1, ys[i] + 1, f.x0 + B - 1, ys[i] + 2, C_HIGHLIGHT);
        fill(s, f.x1 - B + 1, ys[i], f.x1 - 1, ys[i] + 1, C_SHADOW);
        fill(s, f.x1 - B + 1, ys[i] + 1, f.x1 - 1, ys[i] + 2, C_HIGHLIGHT);
    }

    /* Separator below the title bar. */
    fill(s, c.x0, ty1 - 1, c.x1, ty1, C_SHADOW);

    static const uk_hit buttons[] = { UK_HIT_MENU, UK_HIT_MINIMIZE,
                                      UK_HIT_MAXIMIZE, UK_HIT_CLOSE };
    for (int i = 0; i < 4; i++)
        draw_button(s, button_box(c, ty0, buttons[i], m.button), buttons[i],
                    face, d->pressed == buttons[i]);

    /* Title text between the menu button and the minimize button. */
    uk_box clip = { button_box(c, ty0, UK_HIT_MENU, m.button).x1 + 6, ty0,
                    button_box(c, ty0, UK_HIT_MINIMIZE, m.button).x0 - 4,
                    ty1 - 1 };
    uk_box surf = { 0, 0, s->width, s->height };
    if (clip.x0 < surf.x0) clip.x0 = surf.x0;
    if (clip.y0 < surf.y0) clip.y0 = surf.y0;
    if (clip.x1 > surf.x1) clip.x1 = surf.x1;
    if (clip.y1 > surf.y1) clip.y1 = surf.y1;
    if (d->title && clip.x0 < clip.x1 && clip.y0 < clip.y1)
        uk_textdraw((void *)fonts, s, clip, clip.x0,
                    ty0 + (T - 1 - uk_text_line_height(fonts) + 1) / 2,
                    d->focused ? C_TEXT : C_TEXT_DIM,
                    (const uint8_t *)d->title, (uint32_t)strlen(d->title));
}

void uk_decor_draw_outline(const uk_surface *s, uk_box f)
{
    bevel(s, f, 0x000000u, 0x000000u);
    bevel(s, (uk_box){ f.x0 + 1, f.y0 + 1, f.x1 - 1, f.y1 - 1 }, 0xFFFFFFu,
          0xFFFFFFu);
    bevel(s, (uk_box){ f.x0 + 2, f.y0 + 2, f.x1 - 2, f.y1 - 2 }, 0x000000u,
          0x000000u);
}
