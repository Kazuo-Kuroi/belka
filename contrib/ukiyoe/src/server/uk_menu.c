/* SPDX-License-Identifier: MIT */
#include "uk_menu.h"

#include <stdio.h>
#include <string.h>

#include "../common/uk_font.h"
#include "uk_textdraw.h"

#define B        UK_MENU_BORDER
#define CHECK_W  20   /* check/radio column, left of the labels */
#define ACCEL_GAP 24
#define ARROW_W  16   /* submenu arrow column, right */
#define SHADOW   5

#define C_OUTLINE   0x1E1E1Eu
#define C_HIGHLIGHT 0xE6E6E6u
#define C_SHADOW    0x5A5A5Au
#define C_FACE      0xBCBCBCu
#define C_HOVER_TOP 0xD6DEEEu
#define C_HOVER_BOT 0x98A6C6u
#define C_TEXT      0x000000u
#define C_DISABLED  0x7A7A7Au
#define C_MARK      0x202020u

static int32_t text_w(const uk_fontset *f, const char *s, size_t n)
{
    return (int32_t)uk_text_layout(f, (const uint8_t *)s, (uint32_t)n, 0, 0,
                                   NULL, NULL);
}

/* Items are as tall as the chrome's menu item (uk_chrome.h); separators
 * keep their height. */
static int32_t item_h(const uk_menu_item *it, const uk_fontset *fonts)
{
    return (it->flags & UK_MENU_SEPARATOR) ? UK_MENU_SEP_H
                                           : uk_chrome_for(fonts).item;
}

void uk_menu_size(const uk_menu *m, const uk_fontset *fonts, int32_t *w,
                  int32_t *h)
{
    int32_t lw = 0, aw = 0, hh = 2 * B;
    for (uint32_t i = 0; i < m->count; i++) {
        const uk_menu_item *it = &m->items[i];
        hh += item_h(it, fonts);
        if (it->flags & UK_MENU_SEPARATOR)
            continue;
        if (it->label) {
            int32_t t = text_w(fonts, it->label, strlen(it->label));
            if (t > lw)
                lw = t;
        }
        if (it->accel) {
            int32_t t = text_w(fonts, it->accel, strlen(it->accel));
            if (t > aw)
                aw = t;
        }
    }
    int32_t ww = 2 * B + CHECK_W + lw + (aw ? ACCEL_GAP + aw : 0) + ARROW_W;
    *w = ww < UK_MENU_MIN_W ? UK_MENU_MIN_W : ww;
    *h = hh;
}

uk_box uk_menu_place(const uk_menu *m, const uk_fontset *fonts, int32_t x,
                     int32_t y, int32_t flip_x, uk_box bounds)
{
    int32_t w, h;
    uk_menu_size(m, fonts, &w, &h);
    if (x + w > bounds.x1)
        x = flip_x - w;
    if (x + w > bounds.x1)
        x = bounds.x1 - w;
    if (x < bounds.x0)
        x = bounds.x0;
    if (y + h > bounds.y1)
        y = bounds.y1 - h;
    if (y < bounds.y0)
        y = bounds.y0;
    uk_box b = { x, y, x + w, y + h };
    return b;
}

uk_box uk_menu_item_box(const uk_menu *m, const uk_fontset *fonts,
                        uk_box box, uint32_t i)
{
    int32_t y = box.y0 + B;
    for (uint32_t k = 0; k < i && k < m->count; k++)
        y += item_h(&m->items[k], fonts);
    uk_box r = { box.x0 + B, y, box.x1 - B,
                 y + (i < m->count ? item_h(&m->items[i], fonts) : 0) };
    return r;
}

bool uk_menu_selectable(const uk_menu *m, int i)
{
    if (i < 0 || (uint32_t)i >= m->count)
        return false;
    return !(m->items[i].flags & (UK_MENU_SEPARATOR | UK_MENU_DISABLED));
}

int uk_menu_item_at(const uk_menu *m, const uk_fontset *fonts, uk_box box,
                    int32_t x, int32_t y)
{
    if (x < box.x0 + B || x >= box.x1 - B || y < box.y0 + B)
        return -1;
    int32_t top = box.y0 + B;
    for (uint32_t i = 0; i < m->count; i++) {
        int32_t h = item_h(&m->items[i], fonts);
        if (y < top + h)
            return uk_menu_selectable(m, (int)i) ? (int)i : -1;
        top += h;
    }
    return -1;
}

int uk_menu_next(const uk_menu *m, int from, int dir)
{
    int n = (int)m->count;
    if (n == 0)
        return -1;
    int i = from;
    if (i < 0)
        i = dir > 0 ? -1 : n;
    for (int k = 0; k < n; k++) {
        i += dir > 0 ? 1 : -1;
        if (i >= n)
            i = 0;
        if (i < 0)
            i = n - 1;
        if (uk_menu_selectable(m, i))
            return i;
    }
    return -1;
}

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

int uk_menu_mnemonic(const uk_menu *m, char c)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const uk_menu_item *it = &m->items[i];
        if (!uk_menu_selectable(m, (int)i) || !it->label || it->mnemonic < 0 ||
            (size_t)it->mnemonic >= strlen(it->label))
            continue;
        if (lower(it->label[it->mnemonic]) == lower(c))
            return (int)i;
    }
    return -1;
}

/* ---- Drawing ------------------------------------------------------------------- */

static void fill(const uk_surface *s, int32_t x0, int32_t y0, int32_t x1,
                 int32_t y1, uint32_t c)
{
    uk_box b = { x0, y0, x1, y1 };
    uk_raster_fill(s, b, c);
}

static void bevel(const uk_surface *s, uk_box b, uint32_t light,
                  uint32_t dark)
{
    fill(s, b.x0, b.y0, b.x1, b.y0 + 1, light);
    fill(s, b.x0, b.y0, b.x0 + 1, b.y1, light);
    fill(s, b.x0, b.y1 - 1, b.x1, b.y1, dark);
    fill(s, b.x1 - 1, b.y0 + 1, b.x1, b.y1, dark);
}

static void text(const uk_surface *s, const uk_fontset *f, uk_box clip,
                 int32_t x, int32_t y, uint32_t color, const char *t)
{
    uk_box surf = { 0, 0, s->width, s->height };
    if (clip.x0 < surf.x0) clip.x0 = surf.x0;
    if (clip.y0 < surf.y0) clip.y0 = surf.y0;
    if (clip.x1 > surf.x1) clip.x1 = surf.x1;
    if (clip.y1 > surf.y1) clip.y1 = surf.y1;
    if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1)
        return;
    uk_textdraw((void *)f, s, clip, x, y, color, (const uint8_t *)t,
                (uint32_t)strlen(t));
}

/* A diamond, the SGI radio mark: outlined, or filled when set. */
static void diamond(const uk_surface *s, int32_t cx, int32_t cy, bool set)
{
    for (int32_t dy = -5; dy <= 5; dy++) {
        int32_t half = 5 - (dy < 0 ? -dy : dy);
        if (set)
            fill(s, cx - half, cy + dy, cx + half + 1, cy + dy + 1, C_MARK);
        else {
            fill(s, cx - half, cy + dy, cx - half + 1, cy + dy + 1,
                 dy <= 0 ? C_SHADOW : C_HIGHLIGHT);
            fill(s, cx + half, cy + dy, cx + half + 1, cy + dy + 1,
                 dy < 0 ? C_SHADOW : C_HIGHLIGHT);
        }
    }
}

/* A label with its mnemonic underlined; disabled labels are etched (a
 * light copy one pixel down-right under grey text). */
static void draw_label(const uk_surface *s, const uk_fontset *f, uk_box clip,
                       int32_t x, int32_t y, const char *label,
                       int32_t mnemonic, bool disabled)
{
    uint32_t color = disabled ? C_DISABLED : C_TEXT;
    if (disabled)
        text(s, f, clip, x + 1, y + 1, C_HIGHLIGHT, label);
    text(s, f, clip, x, y, color, label);
    size_t len = strlen(label);
    if (mnemonic >= 0 && (size_t)mnemonic < len) {
        size_t off = (size_t)mnemonic, n = 1;
        while (off + n < len && ((uint8_t)label[off + n] & 0xC0) == 0x80)
            n++;
        int32_t ux = x + text_w(f, label, off);
        int32_t uw = text_w(f, label + off, n);
        int32_t asc = f && f->count ? uk_font_ascent(f->fonts[0]) : 10;
        uk_box u = { ux, y + asc + 1, ux + uw, y + asc + 2 };
        if (u.x0 < clip.x0) u.x0 = clip.x0;
        if (u.x1 > clip.x1) u.x1 = clip.x1;
        if (u.y0 >= clip.y0 && u.y1 <= clip.y1 && u.x0 < u.x1)
            fill(s, u.x0, u.y0, u.x1, u.y1, color);
    }
}

static void draw_item(const uk_surface *s, const uk_fontset *f,
                      const uk_menu_item *it, uk_box r, bool hover)
{
    if (it->flags & UK_MENU_SEPARATOR) {
        int32_t y = (r.y0 + r.y1) / 2 - 1;
        fill(s, r.x0 + 2, y, r.x1 - 2, y + 1, C_SHADOW);
        fill(s, r.x0 + 2, y + 1, r.x1 - 2, y + 2, C_HIGHLIGHT);
        return;
    }
    bool disabled = it->flags & UK_MENU_DISABLED;
    if (hover && !disabled) {
        uk_raster_vgradient(s, r, C_HOVER_TOP, C_HOVER_BOT);
        bevel(s, r, C_HIGHLIGHT, C_SHADOW);
    }

    int32_t lh = uk_text_line_height(f);
    int32_t ty = r.y0 + (r.y1 - r.y0 - lh) / 2;
    int32_t cy = (r.y0 + r.y1) / 2;
    int32_t lx = r.x0 + CHECK_W;
    uint32_t color = disabled ? C_DISABLED : C_TEXT;

    if (it->flags & UK_MENU_CHECK) {
        uk_box cb = { r.x0 + 5, cy - 5, r.x0 + 16, cy + 6 };
        bevel(s, cb, C_SHADOW, C_HIGHLIGHT);
        if (it->flags & UK_MENU_CHECKED)
            fill(s, cb.x0 + 3, cb.y0 + 3, cb.x1 - 3, cb.y1 - 3, C_MARK);
    } else if (it->flags & UK_MENU_RADIO) {
        diamond(s, r.x0 + 10, cy, it->flags & UK_MENU_CHECKED);
    }

    if (it->label)
        draw_label(s, f, r, lx, ty, it->label, it->mnemonic, disabled);
    if (it->accel) {
        int32_t aw = text_w(f, it->accel, strlen(it->accel));
        int32_t ax = r.x1 - ARROW_W - aw;
        if (disabled)
            text(s, f, r, ax + 1, ty + 1, C_HIGHLIGHT, it->accel);
        text(s, f, r, ax, ty, color, it->accel);
    }
    if (it->submenu) {
        int32_t ax = r.x1 - 12;
        for (int32_t i = 0; i < 5; i++)
            fill(s, ax + i, cy - (4 - i), ax + i + 1, cy + (4 - i) + 1, color);
    }
}

void uk_menu_draw(const uk_surface *s, const uk_fontset *fonts,
                  const uk_menu *m, uk_box box, int hover)
{
    /* Stippled shadow, as for windows. */
    uk_raster_stipple(s, (uk_box){ box.x1, box.y0 + SHADOW, box.x1 + SHADOW,
                                   box.y1 + SHADOW }, 0);
    uk_raster_stipple(s, (uk_box){ box.x0 + SHADOW, box.y1, box.x1,
                                   box.y1 + SHADOW }, 0);

    uk_raster_fill(s, box, C_FACE);
    bevel(s, box, C_OUTLINE, C_OUTLINE);
    bevel(s, (uk_box){ box.x0 + 1, box.y0 + 1, box.x1 - 1, box.y1 - 1 },
          C_HIGHLIGHT, C_SHADOW);
    for (uint32_t i = 0; i < m->count; i++)
        draw_item(s, fonts, &m->items[i], uk_menu_item_box(m, fonts, box, i),
                  (int)i == hover);
}

/* ---- Menu bars --------------------------------------------------------------- */

#define BAR_PAD 8

uk_box uk_menubar_title_box(const uk_menu *bar, const uk_fontset *fonts,
                            uk_box band, uint32_t i)
{
    int32_t x = band.x0 + 4;
    for (uint32_t k = 0; k < i && k < bar->count; k++)
        if (bar->items[k].label)
            x += text_w(fonts, bar->items[k].label,
                        strlen(bar->items[k].label)) + 2 * BAR_PAD;
    int32_t w = (i < bar->count && bar->items[i].label)
                    ? text_w(fonts, bar->items[i].label,
                             strlen(bar->items[i].label)) + 2 * BAR_PAD
                    : 0;
    uk_box b = { x, band.y0 + 1, x + w, band.y1 - 2 };
    return b;
}

int uk_menubar_title_at(const uk_menu *bar, const uk_fontset *fonts,
                        uk_box band, int32_t x, int32_t y)
{
    if (y < band.y0 || y >= band.y1)
        return -1;
    for (uint32_t i = 0; i < bar->count; i++) {
        uk_box b = uk_menubar_title_box(bar, fonts, band, i);
        if (b.x0 >= band.x1)
            break;
        if (x >= b.x0 && x < b.x1)
            return uk_menu_selectable(bar, (int)i) ? (int)i : -1;
    }
    return -1;
}

void uk_menubar_draw(const uk_surface *s, const uk_fontset *fonts,
                     const uk_menu *bar, uk_box band, int open)
{
    int32_t lh = uk_text_line_height(fonts);
    uk_box surf = { 0, 0, s->width, s->height };
    for (uint32_t i = 0; i < bar->count; i++) {
        const uk_menu_item *it = &bar->items[i];
        uk_box b = uk_menubar_title_box(bar, fonts, band, i);
        if (b.x0 >= band.x1 || !it->label)
            break;
        uk_box clip = b;
        if (clip.x1 > band.x1) clip.x1 = band.x1;
        if (clip.x0 < surf.x0) clip.x0 = surf.x0;
        if (clip.y0 < surf.y0) clip.y0 = surf.y0;
        if (clip.x1 > surf.x1) clip.x1 = surf.x1;
        if (clip.y1 > surf.y1) clip.y1 = surf.y1;
        if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1)
            continue;
        if ((int)i == open) {
            uk_raster_vgradient(s, b, C_HOVER_TOP, C_HOVER_BOT);
            bevel(s, b, C_HIGHLIGHT, C_SHADOW);
        }
        draw_label(s, fonts, clip, b.x0 + BAR_PAD,
                   b.y0 + (b.y1 - b.y0 - lh) / 2, it->label, it->mnemonic,
                   it->flags & UK_MENU_DISABLED);
    }
}

/* ---- The toolchest ------------------------------------------------------------ */

#define TC_INSET 3   /* between the bevel and the buttons */
#define TC_GAP   2   /* between buttons */

typedef struct {
    int32_t head;    /* heading band */
    int32_t btn;     /* button height */
    int32_t min_w;
} tc_dims;

static tc_dims tc_dims_of(const uk_fontset *fonts)
{
    uk_chrome c = uk_chrome_for(fonts);
    int32_t l = c.item - 2;   /* the line height, at least the design's */
    tc_dims d = { l + 2, c.item + 4, 120 * l / UK_CHROME_DESIGN_LINE };
    return d;
}

static int32_t tc_item_h(const uk_menu_item *it, const tc_dims *d)
{
    return (it->flags & UK_MENU_SEPARATOR) ? UK_MENU_SEP_H : d->btn;
}

uk_box uk_toolchest_box(const uk_menu *top, const uk_fontset *fonts,
                        int32_t x, int32_t y)
{
    tc_dims d = tc_dims_of(fonts);
    int32_t lw = text_w(fonts, "Toolchest", 9) + 2 * BAR_PAD;
    int32_t h = 2 * B + d.head + 2 * TC_INSET;
    for (uint32_t i = 0; i < top->count; i++) {
        const uk_menu_item *it = &top->items[i];
        h += tc_item_h(it, &d) + (i ? TC_GAP : 0);
        if (!(it->flags & UK_MENU_SEPARATOR) && it->label) {
            int32_t t = text_w(fonts, it->label, strlen(it->label)) +
                        2 * BAR_PAD + ARROW_W;
            if (t > lw)
                lw = t;
        }
    }
    int32_t w = 2 * (B + TC_INSET) + lw;
    if (w < d.min_w)
        w = d.min_w;
    uk_box b = { x, y, x + w, y + h };
    return b;
}

uk_box uk_toolchest_title_box(const uk_menu *top, const uk_fontset *fonts,
                              uk_box box, uint32_t i)
{
    tc_dims d = tc_dims_of(fonts);
    int32_t y = box.y0 + B + d.head + TC_INSET;
    for (uint32_t k = 0; k < i && k < top->count; k++)
        y += tc_item_h(&top->items[k], &d) + TC_GAP;
    int32_t h = i < top->count ? tc_item_h(&top->items[i], &d) : 0;
    uk_box r = { box.x0 + B + TC_INSET, y, box.x1 - B - TC_INSET, y + h };
    return r;
}

int uk_toolchest_title_at(const uk_menu *top, const uk_fontset *fonts,
                          uk_box box, int32_t x, int32_t y)
{
    for (uint32_t i = 0; i < top->count; i++) {
        uk_box b = uk_toolchest_title_box(top, fonts, box, i);
        if (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1)
            return uk_menu_selectable(top, (int)i) ? (int)i : -1;
    }
    return -1;
}

void uk_toolchest_draw(const uk_surface *s, const uk_fontset *fonts,
                       const uk_menu *top, uk_box box, int open, int pressed)
{
    tc_dims d = tc_dims_of(fonts);
    int32_t lh = uk_text_line_height(fonts);

    uk_raster_stipple(s, (uk_box){ box.x1, box.y0 + SHADOW, box.x1 + SHADOW,
                                   box.y1 + SHADOW }, 0);
    uk_raster_stipple(s, (uk_box){ box.x0 + SHADOW, box.y1, box.x1,
                                   box.y1 + SHADOW }, 0);
    uk_raster_fill(s, box, C_FACE);
    bevel(s, box, C_OUTLINE, C_OUTLINE);
    bevel(s, (uk_box){ box.x0 + 1, box.y0 + 1, box.x1 - 1, box.y1 - 1 },
          C_HIGHLIGHT, C_SHADOW);

    /* The heading, as on the server's dialogs. */
    uk_box head = { box.x0 + B, box.y0 + B, box.x1 - B, box.y0 + B + d.head };
    uk_raster_vgradient(s, head, C_HOVER_TOP, C_HOVER_BOT);
    fill(s, head.x0, head.y1, head.x1, head.y1 + 1, C_SHADOW);
    text(s, fonts, head, head.x0 + BAR_PAD, head.y0 + (d.head - lh) / 2,
         C_TEXT, "Toolchest");

    for (uint32_t i = 0; i < top->count; i++) {
        const uk_menu_item *it = &top->items[i];
        uk_box b = uk_toolchest_title_box(top, fonts, box, i);
        if (it->flags & UK_MENU_SEPARATOR) {
            int32_t y = (b.y0 + b.y1) / 2 - 1;
            fill(s, b.x0 + 2, y, b.x1 - 2, y + 1, C_SHADOW);
            fill(s, b.x0 + 2, y + 1, b.x1 - 2, y + 2, C_HIGHLIGHT);
            continue;
        }
        bool disabled = it->flags & UK_MENU_DISABLED;
        bool down = !disabled && ((int)i == open || (int)i == pressed);
        if ((int)i == open)
            uk_raster_vgradient(s, b, C_HOVER_BOT, C_HOVER_TOP);
        else
            uk_raster_vgradient(s, b, down ? 0xA0A0A0u : 0xD0D0D0u,
                                down ? 0xD0D0D0u : 0xA8A8A8u);
        bevel(s, b, down ? C_SHADOW : C_HIGHLIGHT,
              down ? C_HIGHLIGHT : C_SHADOW);
        int32_t o = down ? 1 : 0;
        uk_box clip = { b.x0 + 1, b.y0 + 1, b.x1 - 1, b.y1 - 1 };
        if (it->label)
            draw_label(s, fonts, clip, b.x0 + BAR_PAD + o,
                       b.y0 + (b.y1 - b.y0 - lh) / 2 + o, it->label,
                       it->mnemonic, disabled);
        if (it->submenu) {
            int32_t ax = b.x1 - 12 + o, cy = (b.y0 + b.y1) / 2 + o;
            uint32_t color = disabled ? C_DISABLED : C_TEXT;
            for (int32_t k = 0; k < 5; k++)
                fill(s, ax + k, cy - (4 - k), ax + k + 1, cy + (4 - k) + 1,
                     color);
        }
    }
}

/* ---- Accelerator text --------------------------------------------------------- */

static const char *key_name(uint32_t key, char *tmp, size_t cap)
{
    static const char *const named[] = {
        [0x28] = "Enter", [0x29] = "Esc", [0x2A] = "Backspace",
        [0x2B] = "Tab", [0x2C] = "Space", [0x2D] = "-", [0x2E] = "=",
        [0x2F] = "[", [0x30] = "]", [0x31] = "\\", [0x33] = ";",
        [0x34] = "'", [0x35] = "`", [0x36] = ",", [0x37] = ".",
        [0x38] = "/", [0x49] = "Ins", [0x4A] = "Home", [0x4B] = "PgUp",
        [0x4C] = "Del", [0x4D] = "End", [0x4E] = "PgDn", [0x4F] = "Right",
        [0x50] = "Left", [0x51] = "Down", [0x52] = "Up",
    };
    if (key >= 0x04 && key <= 0x1D) {
        snprintf(tmp, cap, "%c", (char)('A' + (key - 0x04)));
        return tmp;
    }
    if (key >= 0x1E && key <= 0x27) {
        snprintf(tmp, cap, "%c", key == 0x27 ? '0' : (char)('1' + (key - 0x1E)));
        return tmp;
    }
    if (key >= 0x3A && key <= 0x45) {
        snprintf(tmp, cap, "F%u", (unsigned)(key - 0x3A + 1));
        return tmp;
    }
    if (key < sizeof named / sizeof named[0] && named[key])
        return named[key];
    return NULL;
}

size_t uk_accel_text(uint32_t key, uint32_t mods, char *buf, size_t cap)
{
    char tmp[8];
    const char *k = key_name(key, tmp, sizeof tmp);
    if (cap == 0)
        return 0;
    buf[0] = '\0';
    if (!k)
        return 0;
    int n = snprintf(buf, cap, "%s%s%s%s%s",
                     (mods & 2u) ? "Ctrl+" : "", (mods & 1u) ? "Shift+" : "",
                     (mods & 4u) ? "Alt+" : "", (mods & 8u) ? "Super+" : "", k);
    if (n < 0 || (size_t)n >= cap) {
        buf[0] = '\0';
        return 0;
    }
    return (size_t)n;
}

/* ---- The window menu -------------------------------------------------------------- */

void uk_window_menu_build(uk_menu_item *it, bool maximized, bool sizable,
                          bool maximizable)
{
    uint32_t fixed = maximized ? UK_MENU_DISABLED : 0;
    uint32_t size = maximized || !sizable ? UK_MENU_DISABLED : 0;
    uint32_t max = maximized || !maximizable ? UK_MENU_DISABLED : 0;
    uk_menu_item items[UK_WMENU_ITEMS] = {
        { UK_WMENU_RESTORE,  "Restore",  0, NULL, maximized ? 0 : UK_MENU_DISABLED, NULL },
        { UK_WMENU_MOVE,     "Move",     0, NULL, fixed, NULL },
        { UK_WMENU_SIZE,     "Size",     0, NULL, size, NULL },
        { UK_WMENU_MINIMIZE, "Minimize", 2, NULL, 0, NULL },
        { UK_WMENU_MAXIMIZE, "Maximize", 2, NULL, max, NULL },
        { 0, NULL, -1, NULL, UK_MENU_SEPARATOR, NULL },
        { UK_WMENU_RAISE,    "Raise",    1, NULL, 0, NULL },
        { UK_WMENU_LOWER,    "Lower",    0, NULL, 0, NULL },
        { 0, NULL, -1, NULL, UK_MENU_SEPARATOR, NULL },
        { UK_WMENU_CLOSE,    "Close",    0, "Alt+F4", 0, NULL },
    };
    memcpy(it, items, sizeof items);
}
