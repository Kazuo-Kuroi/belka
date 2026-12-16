/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-16
 * SPDX-License-Identifier: MIT
 */

/*
 * The greeter: a bevelled panel in the middle of the screen, with the
 * host's name, a login field and a password field (shown as stars), and
 * a line for a message; the hardware cursor an arrow. The font is the
 * console's, misc-fixed 8x13, drawn twice its size on a screen 1400
 * lines or taller.
 *
 * It draws the whole screen into the buffer not shown, the first time
 * each buffer is drawn presenting it whole and after that the panel
 * alone, and draws again only once the last present is shown.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "ukdm.h"

#include "../../../sys/external/misc-fixed/ascii8x13.h"

#define FW              8               /* the font's cell */
#define FH              13

#define C_DESK          0x2f4f6fu
#define C_PANEL         0xb4b4b4u
#define C_LIGHT         0xe8e8e8u
#define C_DARK          0x5c5c5cu
#define C_TEXT          0x000000u
#define C_FIELD         0xffffffu
#define C_MSG           0x8c0000u

#define PANEL_COLS      44              /* the panel's width in cells */
#define PANEL_ROWS      10
#define FIELD_COL       12              /* where the fields begin */
#define FIELD_COLS      29

static void
fill(struct dsp_buf *b, int x, int y, int w, int h, uint32_t c)
{
        uint32_t stride = b->pitch / 4;

        if (x < 0) {
                w += x;
                x = 0;
        }
        if (y < 0) {
                h += y;
                y = 0;
        }
        if (x + w > (int)b->width)
                w = (int)b->width - x;
        if (y + h > (int)b->height)
                h = (int)b->height - y;
        for (int j = 0; j < h; j++) {
                uint32_t *p = b->pixels + (size_t)(y + j) * stride + x;

                for (int i = 0; i < w; i++)
                        p[i] = c;
        }
}

/* A raised (or, sunken, a sunken) bevel s pixels wide round a box. */
static void
bevel(struct dsp_buf *b, int x, int y, int w, int h, int s, int sunken)
{
        uint32_t tl = sunken ? C_DARK : C_LIGHT;
        uint32_t br = sunken ? C_LIGHT : C_DARK;

        for (int k = 0; k < s; k++) {
                fill(b, x + k, y + k, w - 2 * k, 1, tl);
                fill(b, x + k, y + k, 1, h - 2 * k, tl);
                fill(b, x + k, y + h - 1 - k, w - 2 * k, 1, br);
                fill(b, x + w - 1 - k, y + k, 1, h - 2 * k, br);
        }
}

static void
text(struct dsp_buf *b, int x, int y, int scale, const char *s, uint32_t c)
{
        for (; *s != '\0'; s++, x += FW * scale) {
                unsigned char ch = (unsigned char)*s;
                const uint8_t *g;

                if (ch < 32 || ch > 126)
                        ch = '?';
                g = ascii8x13[ch - 32];
                for (int r = 0; r < FH; r++)
                        for (int k = 0; k < FW; k++)
                                if ((g[r] & (0x80 >> k)) != 0)
                                        fill(b, x + k * scale, y + r * scale,
                                            scale, scale, c);
        }
}

/* The arrow: white, edged in black, its tip the hot spot. */
static void
arrow(uint32_t *a)
{
        static const char *const shape[] = {
                "X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X",
                "X......X", "X.......X", "X........X", "X.........X",
                "X......XXXX", "X...X..X", "X..XX..X", "X.X  X..X",
                "XX   X..X", "X     X..X", "      X..X", "       XX",
        };

        memset(a, 0, DSP_CURSOR_SIZE * DSP_CURSOR_SIZE * sizeof(*a));
        for (size_t y = 0; y < sizeof(shape) / sizeof(shape[0]); y++)
                for (size_t x = 0; shape[y][x] != '\0'; x++)
                        if (shape[y][x] != ' ')
                                a[y * DSP_CURSOR_SIZE + x] =
                                    shape[y][x] == 'X' ? 0xff000000u :
                                    0xffffffffu;
}

static void
field_box(const struct greeter *g, int row, int *x, int *y, int *w, int *h)
{
        int cw = FW * g->scale, lh = FH * g->scale;

        *x = g->px + FIELD_COL * cw;
        *y = g->py + row * lh - 2 * g->scale;
        *w = FIELD_COLS * cw;
        *h = lh + 4 * g->scale;
}

static void
draw(struct greeter *g, struct dsp_buf *b)
{
        int cw = FW * g->scale, lh = FH * g->scale, s = g->scale;
        char stars[FIELD_COLS];
        const char *shown;
        size_t n;
        int x, y, w, h;

        fill(b, 0, 0, (int)b->width, (int)b->height, C_DESK);
        fill(b, g->px, g->py, g->pw, g->ph, C_PANEL);
        bevel(b, g->px, g->py, g->pw, g->ph, 2 * s, 0);
        n = strlen(g->host);
        text(b, g->px + (g->pw - (int)n * cw) / 2, g->py + lh, s, g->host,
            C_TEXT);
        for (int f = 0; f < 2; f++) {
                int row = 3 + 2 * f;

                text(b, g->px + 2 * cw, g->py + row * lh, s,
                    f == 0 ? "Login:" : "Password:", C_TEXT);
                field_box(g, row, &x, &y, &w, &h);
                fill(b, x, y, w, h, C_FIELD);
                bevel(b, x, y, w, h, s, 1);
                if (f == 0) {
                        shown = g->login;
                } else {
                        n = strlen(g->pass);
                        if (n > sizeof(stars) - 2)
                                n = sizeof(stars) - 2;
                        memset(stars, '*', n);
                        stars[n] = '\0';
                        shown = stars;
                }
                n = strlen(shown);
                if (n > FIELD_COLS - 2)         /* its end, if long */
                        shown += n - (FIELD_COLS - 2);
                text(b, x + 2 * s, g->py + row * lh, s, shown, C_TEXT);
                if (g->focus == f)              /* the text cursor */
                        fill(b, x + 2 * s + (int)strlen(shown) * cw,
                            g->py + row * lh, s, lh, C_TEXT);
        }
        if (g->msg[0] != '\0') {
                n = strlen(g->msg);
                text(b, g->px + (g->pw - (int)n * cw) / 2, g->py + 8 * lh, s,
                    g->msg, C_MSG);
        }
}

int
greet_open(struct greeter *g, struct dsp *d, const char *host)
{
        static struct dsp_mode modes[DSP_MAXOUTPUTS * DSP_MAXMODES];
        static uint32_t cur[DSP_CURSOR_SIZE * DSP_CURSOR_SIZE];
        struct dsp_output outs[DSP_MAXOUTPUTS];
        struct dsp_size sz;
        int n, m = -1;

        memset(g, 0, sizeof(*g));
        g->d = d;
        snprintf(g->host, sizeof(g->host), "%s", host);
        if ((n = dsp_outputs(d, outs, modes, DSP_MAXOUTPUTS)) < 1) {
                if (n == 0)
                        errno = ENXIO;
                return -1;
        }
        for (uint32_t i = 0; i < outs[0].nmodes; i++)
                if ((modes[i].flags & DSP_MODE_CURRENT) != 0)
                        m = (int)i;
        if (m < 0 || dsp_setmode(d, 0, (uint32_t)m, &sz) != 0) {
                if (m < 0)
                        errno = ENXIO;
                return -1;
        }
        g->w = sz.width;
        g->h = sz.height;
        g->scale = g->h >= 1400 ? 2 : 1;
        g->pw = PANEL_COLS * FW * g->scale;
        g->ph = PANEL_ROWS * FH * g->scale;
        g->px = ((int)g->w - g->pw) / 2;
        g->py = ((int)g->h - g->ph) / 2;
        for (g->nbuf = 0; g->nbuf < 2; g->nbuf++)
                if (dsp_create(d, g->w, g->h, &g->buf[g->nbuf]) != 0) {
                        greet_close(g);
                        return -1;
                }
        g->curx = (int)g->w / 2;
        g->cury = (int)g->h / 2 + g->ph;
        arrow(cur);
        if (dsp_cursor_image(d, cur, 0, 0) != 0 ||
            dsp_cursor_move(d, g->curx, g->cury, 1) != 0) {
                greet_close(g);
                return -1;
        }
        g->dirty = 1;
        return 0;
}

void
greet_close(struct greeter *g)
{
        struct dsp_state st;

        if (g->d == NULL)
                return;
        (void)dsp_cursor_move(g->d, 0, 0, 0);
        while (g->nbuf > 0)
                (void)dsp_destroy(g->d, &g->buf[--g->nbuf]);
        (void)dsp_state(g->d, &st);     /* the events before it read */
        memset(g->pass, 0, sizeof(g->pass));
        g->d = NULL;
}

int
greet_draw(struct greeter *g)
{
        struct dsp_buf *b = &g->buf[g->back];
        struct dsp_rect r = { g->px, g->py, (uint32_t)g->pw,
            (uint32_t)g->ph };
        int whole = !g->drawn[g->back];

        if (!g->dirty || g->busy)
                return 0;
        draw(g, b);
        if (dsp_present(g->d, b, &r, whole ? 0 : 1) != 0)
                return -1;
        g->drawn[g->back] = 1;
        g->back ^= 1;
        g->busy = 1;
        g->dirty = 0;
        return 0;
}

int
greet_events(struct greeter *g)
{
        struct dsp_event ev;
        int r;

        while ((r = dsp_event(g->d, &ev, 0)) > 0)
                if (ev.type == DSP_EV_PRESENTED)
                        g->busy = 0;
        return r < 0 ? -1 : 0;
}

int
greet_key(struct greeter *g, const struct key *k)
{
        char *f = g->focus == 0 ? g->login : g->pass;
        size_t max = g->focus == 0 ? UKDM_LOGINMAX : UKDM_PASSMAX;
        size_t n = strlen(f);

        g->dirty = 1;
        switch (k->k) {
        case K_CHAR:
                if (n < max) {
                        f[n] = k->ch;
                        f[n + 1] = '\0';
                }
                break;
        case K_BACKSPACE:
                if (n > 0)
                        f[n - 1] = '\0';
                break;
        case K_CLEAR:
                memset(f, 0, max + 1);
                break;
        case K_TAB:
        case K_BACKTAB:
                g->focus ^= 1;
                break;
        case K_ENTER:
                if (g->focus == 0) {
                        if (g->login[0] != '\0')
                                g->focus = 1;
                        break;
                }
                if (g->login[0] == '\0') {
                        g->focus = 0;
                        break;
                }
                return 1;
        default:
                break;
        }
        return 0;
}

void
greet_pointer(struct greeter *g, int dx, int dy, int click)
{
        int x, y, w, h;

        if (dx != 0 || dy != 0) {
                g->curx += dx;
                g->cury += dy;
                if (g->curx < 0)
                        g->curx = 0;
                if (g->cury < 0)
                        g->cury = 0;
                if (g->curx >= (int)g->w)
                        g->curx = (int)g->w - 1;
                if (g->cury >= (int)g->h)
                        g->cury = (int)g->h - 1;
                (void)dsp_cursor_move(g->d, g->curx, g->cury, 1);
        }
        if (click == 0)
                return;
        for (int f = 0; f < 2; f++) {
                field_box(g, 3 + 2 * f, &x, &y, &w, &h);
                if (g->curx >= x && g->curx < x + w && g->cury >= y &&
                    g->cury < y + h && g->focus != f) {
                        g->focus = f;
                        g->dirty = 1;
                }
        }
}

void
greet_message(struct greeter *g, const char *m)
{
        snprintf(g->msg, sizeof(g->msg), "%s", m);
        g->dirty = 1;
}

/* The password forgotten; with all, the login too and the message. */
void
greet_clear(struct greeter *g, int all)
{
        memset(g->pass, 0, sizeof(g->pass));
        if (all) {
                memset(g->login, 0, sizeof(g->login));
                g->msg[0] = '\0';
        }
        g->focus = all ? 0 : 1;
        g->dirty = 1;
}
