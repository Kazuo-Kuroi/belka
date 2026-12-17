/* SPDX-License-Identifier: MIT */
#include "uk_dialog.h"

#include <stdio.h>
#include <string.h>

#include "uk_chrome.h"
#include "uk_textdraw.h"

#define C_OUTLINE   0x1E1E1Eu
#define C_HIGHLIGHT 0xE6E6E6u
#define C_SHADOW    0x5A5A5Au
#define C_FACE      0xBCBCBCu
#define C_HEAD_TOP  0xD6DEEEu
#define C_HEAD_BOT  0x98A6C6u
#define C_TEXT      0x000000u
#define C_WARN      0xE8C020u

/* Sizes for the chrome's line height (the design's: 18). */
typedef struct {
    int32_t l, w, h, head, btn_w, btn_h;
} dims;

static dims dims_of(const uk_fontset *fonts)
{
    int32_t l = uk_chrome_for(fonts).item - 2;
    dims d = { l,
               UK_DIALOG_W * l / UK_CHROME_DESIGN_LINE,
               UK_DIALOG_H * l / UK_CHROME_DESIGN_LINE,
               l + 4,
               92 * l / UK_CHROME_DESIGN_LINE,
               l + 6 };
    return d;
}

uk_dialog_text uk_dialog_unresponsive(const char *title, char *buf,
                                      size_t cap)
{
    snprintf(buf, cap, "\xE2\x80\x9C%s\xE2\x80\x9D is not responding.",
             title && *title ? title : "This window");
    uk_dialog_text t = { "Not Responding",
                         { buf, "Wait for it, or terminate it?" },
                         { "Wait", "Terminate" } };
    return t;
}

uk_box uk_dialog_box(const uk_fontset *fonts, uk_box anchor, uk_box desk)
{
    dims d = dims_of(fonts);
    int32_t x = (anchor.x0 + anchor.x1) / 2 - d.w / 2;
    int32_t y = (anchor.y0 + anchor.y1) / 2 - d.h / 2;
    if (x + d.w > desk.x1)
        x = desk.x1 - d.w;
    if (y + d.h > desk.y1)
        y = desk.y1 - d.h;
    if (x < desk.x0)
        x = desk.x0;
    if (y < desk.y0)
        y = desk.y0;
    uk_box b = { x, y, x + d.w, y + d.h };
    return b;
}

uk_box uk_dialog_button(const uk_fontset *fonts, uk_box box, int which)
{
    /* The default on the right, the other left of it. */
    dims d = dims_of(fonts);
    int32_t x1 = box.x1 - 14 - (which == UK_DIALOG_DEFAULT ? 0 : d.btn_w + 12);
    uk_box b = { x1 - d.btn_w, box.y1 - 14 - d.btn_h, x1, box.y1 - 14 };
    return b;
}

int uk_dialog_hit(const uk_fontset *fonts, uk_box d, int32_t x, int32_t y)
{
    for (int i = 0; i < 2; i++) {
        uk_box b = uk_dialog_button(fonts, d, i);
        if (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1)
            return i;
    }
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

static void text(const uk_surface *s, const uk_fontset *f, uk_box clip,
                 int32_t x, int32_t y, const char *t)
{
    uk_box surf = { 0, 0, s->width, s->height };
    if (clip.x0 < surf.x0) clip.x0 = surf.x0;
    if (clip.y0 < surf.y0) clip.y0 = surf.y0;
    if (clip.x1 > surf.x1) clip.x1 = surf.x1;
    if (clip.y1 > surf.y1) clip.y1 = surf.y1;
    if (clip.x0 < clip.x1 && clip.y0 < clip.y1)
        uk_textdraw((void *)f, s, clip, x, y, C_TEXT, (const uint8_t *)t,
                    (uint32_t)strlen(t));
}

static int32_t width(const uk_fontset *f, const char *t)
{
    return (int32_t)uk_text_layout(f, (const uint8_t *)t, (uint32_t)strlen(t),
                                   0, 0, NULL, NULL);
}

void uk_dialog_draw(const uk_surface *s, const uk_fontset *f, uk_box d,
                    const uk_dialog_text *t, int pressed)
{
    int32_t lh = uk_text_line_height(f);
    dims dm = dims_of(f);
    const int32_t HEAD_H = dm.head, BTN_W = dm.btn_w, BTN_H = dm.btn_h;

    /* Shadow, panel, outline and bevel, as for menus. */
    uk_raster_stipple(s, (uk_box){ d.x1, d.y0 + 5, d.x1 + 5, d.y1 + 5 }, 0);
    uk_raster_stipple(s, (uk_box){ d.x0 + 5, d.y1, d.x1, d.y1 + 5 }, 0);
    uk_raster_fill(s, d, C_FACE);
    bevel(s, d, C_OUTLINE, C_OUTLINE);
    bevel(s, (uk_box){ d.x0 + 1, d.y0 + 1, d.x1 - 1, d.y1 - 1 }, C_HIGHLIGHT,
          C_SHADOW);

    /* Header band. */
    uk_box head = { d.x0 + 3, d.y0 + 3, d.x1 - 3, d.y0 + 3 + HEAD_H };
    uk_raster_vgradient(s, head, C_HEAD_TOP, C_HEAD_BOT);
    fill(s, head.x0, head.y1, head.x1, head.y1 + 1, C_SHADOW);
    text(s, f, head, head.x0 + 8, head.y0 + (HEAD_H - lh) / 2, t->heading);

    /* Warning sign: a yellow triangle with a "!". */
    int32_t cx = d.x0 + 34, top = head.y1 + 14;
    for (int32_t i = 0; i < 26; i++)
        fill(s, cx - i / 2 - 1, top + i, cx + i / 2 + 1, top + i + 1,
             i == 25 ? C_OUTLINE : C_WARN);
    for (int32_t i = 0; i < 26; i++) {
        fill(s, cx - i / 2 - 1, top + i, cx - i / 2, top + i + 1, C_OUTLINE);
        fill(s, cx + i / 2, top + i, cx + i / 2 + 1, top + i + 1, C_OUTLINE);
    }
    fill(s, cx - 1, top + 8, cx + 1, top + 18, C_OUTLINE);
    fill(s, cx - 1, top + 20, cx + 1, top + 22, C_OUTLINE);

    /* Message. */
    uk_box tc = { d.x0 + 64, head.y1, d.x1 - 10, d.y1 };
    for (int i = 0; i < 2; i++)
        if (t->lines[i])
            text(s, f, tc, tc.x0, head.y1 + 12 + i * lh, t->lines[i]);

    /* Buttons; the default has an extra outline. */
    const char *const *labels = t->buttons;
    for (int i = 0; i < 2; i++) {
        uk_box b = uk_dialog_button(f, d, i);
        bool down = pressed == i;
        uk_raster_vgradient(s, b, down ? 0xA0A0A0u : 0xD0D0D0u,
                            down ? 0xD0D0D0u : 0xA8A8A8u);
        bevel(s, b, down ? C_SHADOW : C_HIGHLIGHT,
              down ? C_HIGHLIGHT : C_SHADOW);
        if (i == UK_DIALOG_DEFAULT)
            bevel(s, (uk_box){ b.x0 - 2, b.y0 - 2, b.x1 + 2, b.y1 + 2 },
                  C_OUTLINE, C_OUTLINE);
        int32_t o = down ? 1 : 0;
        text(s, f, b, b.x0 + (BTN_W - width(f, labels[i])) / 2 + o,
             b.y0 + (BTN_H - lh) / 2 + o, labels[i]);
    }
}
