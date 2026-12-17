/* SPDX-License-Identifier: MIT */
#include "uk_shell.h"

#include <string.h>

#include "uk_textdraw.h"

#define MARGIN   4
#define GAP      3

/* Sizes that follow the chrome font (uk_chrome.h); at the design line
 * height: bar 28, buttons 22, clock 56, narrowest task 64, list 24. */
typedef struct {
    int32_t h;        /* the bar */
    int32_t btn_h;    /* its buttons */
    int32_t clock_w;
    int32_t min_task; /* narrowest task button before overflowing */
    int32_t ovf_w;    /* the window list button */
    int32_t task_max; /* widest task button */
} dims;

static dims dims_of(const uk_fontset *fonts)
{
    uk_chrome c = uk_chrome_for(fonts);
    int32_t l = c.shell - 10; /* the line height, at least the design's */
    dims d = { c.shell, c.shell - 6, 56 * l / UK_CHROME_DESIGN_LINE,
               64 * l / UK_CHROME_DESIGN_LINE, l + 6, c.task_max };
    return d;
}

#define C_OUTLINE   0x1E1E1Eu
#define C_HIGHLIGHT 0xE6E6E6u
#define C_SHADOW    0x5A5A5Au
#define C_FACE      0xAAAAAAu
#define C_ACTIVE    0xB8C2D6u
#define C_ICONIC    0x9C9C9Cu
#define C_TEXT      0x000000u
#define C_TEXT_DIM  0x3C3C3Cu
#define C_BAR_TOP   0xC6C6C6u
#define C_BAR_BOT   0x9A9A9Au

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

uk_box uk_shell_work_area(const uk_fontset *fonts, int32_t width,
                          int32_t height)
{
    int32_t H = dims_of(fonts).h;
    uk_box b = { 0, 0, width, height - H > 0 ? height - H : 0 };
    return b;
}

typedef struct {
    uint32_t visible;  /* task buttons shown */
    int32_t  w;        /* their width */
    bool     overflow; /* a window list button follows them */
    int32_t  ovf_x;
} layout;

static layout lay_out(const dims *d, int32_t width, uint32_t n, bool clock)
{
    layout l = { 0, 0, false, 0 };
    int32_t avail = width - 2 * MARGIN - (clock ? d->clock_w + GAP : 0);
    if (n == 0 || avail <= 0)
        return l;
    if ((int64_t)n * (d->min_task + GAP) - GAP <= avail) {
        l.visible = n;
    } else {
        /* Too many: as many as fit at the minimum width, then the list. */
        l.overflow = true;
        avail -= d->ovf_w + GAP;
        l.visible = avail > 0
                        ? (uint32_t)((avail + GAP) / (d->min_task + GAP))
                        : 0;
        l.ovf_x = MARGIN + (avail > 0 ? avail : 0) + GAP;
        if (l.visible == 0) {
            l.ovf_x = MARGIN;
            return l;
        }
    }
    l.w = (avail - (int32_t)(l.visible - 1) * GAP) / (int32_t)l.visible;
    if (l.w > d->task_max)
        l.w = d->task_max;
    if (l.overflow)
        l.ovf_x = MARGIN + (int32_t)l.visible * (l.w + GAP);
    return l;
}

static int32_t button_y(const dims *d, int32_t height)
{
    return height - d->h + (d->h - d->btn_h) / 2 + 1;
}

/* Button i; false if it is not shown. */
static bool task_box(const dims *d, int32_t width, int32_t height,
                     uint32_t n, bool clock, uint32_t i, uk_box *out)
{
    layout l = lay_out(d, width, n, clock);
    if (i >= l.visible)
        return false;
    int32_t x = MARGIN + (int32_t)i * (l.w + GAP), y = button_y(d, height);
    *out = (uk_box){ x, y, x + l.w, y + d->btn_h };
    return true;
}

uint32_t uk_shell_visible(const uk_fontset *fonts, int32_t width,
                          uint32_t ntasks, bool clock)
{
    dims d = dims_of(fonts);
    return lay_out(&d, width, ntasks, clock).visible;
}

uk_box uk_shell_overflow_box(const uk_fontset *fonts, int32_t width,
                             int32_t height, uint32_t ntasks, bool clock)
{
    dims d = dims_of(fonts);
    layout l = lay_out(&d, width, ntasks, clock);
    if (!l.overflow)
        return (uk_box){ 0, 0, 0, 0 };
    int32_t y = button_y(&d, height);
    return (uk_box){ l.ovf_x, y, l.ovf_x + d.ovf_w, y + d.btn_h };
}

int uk_shell_task_at(const uk_fontset *fonts, int32_t width, int32_t height,
                     uint32_t ntasks, bool clock, int32_t x, int32_t y)
{
    dims d = dims_of(fonts);
    for (uint32_t i = 0; i < ntasks; i++) {
        uk_box b;
        if (!task_box(&d, width, height, ntasks, clock, i, &b))
            break;
        if (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1)
            return (int)i;
    }
    uk_box o = uk_shell_overflow_box(fonts, width, height, ntasks, clock);
    if (x >= o.x0 && x < o.x1 && y >= o.y0 && y < o.y1)
        return UK_SHELL_OVERFLOW;
    return -1;
}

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

static void label(const uk_surface *s, const uk_fontset *fonts, uk_box b,
                  int32_t pad, const char *text, uint32_t color)
{
    uk_box clip = { b.x0 + pad, b.y0 + 1, b.x1 - pad, b.y1 - 1 };
    uk_box surf = { 0, 0, s->width, s->height };
    if (clip.x0 < surf.x0) clip.x0 = surf.x0;
    if (clip.y0 < surf.y0) clip.y0 = surf.y0;
    if (clip.x1 > surf.x1) clip.x1 = surf.x1;
    if (clip.y1 > surf.y1) clip.y1 = surf.y1;
    if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1 || !text)
        return;
    int32_t lh = uk_text_line_height(fonts);
    uk_textdraw((void *)fonts, s, clip, clip.x0,
                b.y0 + (b.y1 - b.y0 - lh) / 2, color,
                (const uint8_t *)text, (uint32_t)strlen(text));
}

void uk_shell_draw(const uk_surface *s, const uk_fontset *fonts,
                   const uk_task *tasks, uint32_t ntasks, const char *clock,
                   const uk_shell_state *state)
{
    dims d = dims_of(fonts);
    int32_t W = s->width, top = s->height - d.h;

    uk_raster_vgradient(s, (uk_box){ 0, top, W, s->height }, C_BAR_TOP,
                        C_BAR_BOT);
    fill(s, 0, top, W, top + 1, C_OUTLINE);
    fill(s, 0, top + 1, W, top + 2, C_HIGHLIGHT);

    for (uint32_t i = 0; i < ntasks; i++) {
        uk_box b;
        if (!task_box(&d, W, s->height, ntasks, clock != NULL, i, &b))
            break;
        const uk_task *t = &tasks[i];
        bool down = t->pressed || (t->focused && !t->minimized);
        uint32_t face = t->minimized ? C_ICONIC
                      : t->focused   ? C_ACTIVE : C_FACE;
        uint32_t hi = shade(face, 26), lo = shade(face, -22);
        uk_raster_vgradient(s, b, down ? lo : hi, down ? hi : lo);
        if (down)
            bevel(s, b, C_SHADOW, C_HIGHLIGHT);
        else
            bevel(s, b, C_HIGHLIGHT, C_SHADOW);

        /* A small window glyph: outlined when minimized, solid title
         * stripe when open. */
        int32_t o = down ? 1 : 0;
        int32_t gy = b.y0 + (d.btn_h - 9) / 2 + o; /* 6 at the design */
        uk_box g = { b.x0 + 5 + o, gy, b.x0 + 15 + o, gy + 9 };
        bevel(s, g, C_TEXT_DIM, C_TEXT_DIM);
        if (!t->minimized)
            fill(s, g.x0, g.y0, g.x1, g.y0 + 3, C_TEXT_DIM);

        label(s, fonts, (uk_box){ b.x0 + o, b.y0 + o, b.x1 + o, b.y1 + o }, 19,
              t->title, t->minimized ? C_TEXT_DIM : C_TEXT);
    }

    uk_box o = uk_shell_overflow_box(fonts, W, s->height, ntasks,
                                     clock != NULL);
    if (o.x1 > o.x0) {
        /* The window list button: a bevelled button with an up arrow. */
        bool down = state && state->overflow_open;
        uk_raster_vgradient(s, o, shade(C_FACE, down ? -22 : 26),
                            shade(C_FACE, down ? 26 : -22));
        if (down)
            bevel(s, o, C_SHADOW, C_HIGHLIGHT);
        else
            bevel(s, o, C_HIGHLIGHT, C_SHADOW);
        int32_t cx = (o.x0 + o.x1) / 2 + (down ? 1 : 0);
        int32_t cy = (o.y0 + o.y1) / 2 - 3 + (down ? 1 : 0);
        for (int32_t i = 0; i < 5; i++)
            fill(s, cx - i, cy + i, cx + i + 1, cy + i + 1, C_TEXT);
    }

    if (clock) {
        int32_t cy = top + (d.h - d.btn_h) / 2 + 1;
        uk_box c = { W - MARGIN - d.clock_w, cy, W - MARGIN, cy + d.btn_h };
        uk_raster_vgradient(s, c, shade(C_FACE, -16), shade(C_FACE, 16));
        bevel(s, c, C_SHADOW, C_HIGHLIGHT);
        int32_t tw = (int32_t)uk_text_layout(fonts, (const uint8_t *)clock,
                                             (uint32_t)strlen(clock), 0, 0,
                                             NULL, NULL);
        label(s, fonts, c, (d.clock_w - tw) / 2, clock, C_TEXT);
    }
}
