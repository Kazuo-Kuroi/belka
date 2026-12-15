/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-26
 * SPDX-License-Identifier: MIT
 */

/*
 * Bitmap output for the system console: a VT100 (the console's TERM,
 * etc/ttys) drawn on the boot framebuffer, 80 by 24. The character grid
 * lives in ordinary RAM, a character and its attributes in each cell,
 * so scrolling never reads display memory, and a cell is drawn again
 * only when it changes. The print lock serializes this output with the
 * primary console.
 *
 * What curses and the shell send a VT100 is understood:
 *
 *   C0          BS, HT, LF (and VT, FF), CR, SO and SI, CAN and SUB
 *   ESC         7 8 (save, restore), D (index), M (reverse index),
 *               E (next line), c (reset), ( and ) with 0, A or B
 *               (character sets), = > (keypad, ignored), # (ignored)
 *   CSI         A B C D E F G H f d (cursor), J K X (erase), L M
 *               (lines), @ P (characters), r (scroll region), m (bold,
 *               underline, reverse, the 8 ANSI colors), s u (save,
 *               restore), ? 1 (cursor keys, which the console's own
 *               keyboard follows), ? 7 (autowrap) and ? 25 (cursor)
 *
 * The DEC special graphics set (ESC ( 0, or SO after ESC ) 0) draws its
 * line pieces as lines; its other characters as the nearest ASCII.
 * Everything else, OSC strings among it, is passed over.
 *
 * The terminal is a struct fbterm, so that the self-test can drive one
 * of its own, which draws nothing (no origin).
 */

#include <sys/cons.h>
#include <sys/errno.h>
#include <sys/fbcons.h>
#include <sys/systm.h>

#include <machine/atomic.h>

#include <vm/hat.h>
#include <vm/kva.h>

#include <misc-fixed/ascii8x13.h>

#define FB_COLS         80
#define FB_ROWS         24
#define CELL_WIDTH      8
#define CELL_HEIGHT     16
#define FB_MAXARGS      8

/* Attributes. */
#define A_BOLD          0x01
#define A_UNDER         0x02
#define A_REVERSE       0x04
#define A_FG(a)         (((a) >> 4) & 0xf)      /* 0: default, 1-8: ANSI */
#define A_BG(a)         (((a) >> 8) & 0xf)
#define A_SETFG(a, c)   (((a) & ~0x0f0u) | (unsigned int)(c) << 4)
#define A_SETBG(a, c)   (((a) & ~0xf00u) | (unsigned int)(c) << 8)

/* A character from the graphics set: its line pieces, above ASCII. */
#define G_UP            0x01
#define G_DOWN          0x02
#define G_LEFT          0x04
#define G_RIGHT         0x08
#define G_CELL          0x80            /* cell value: 0x80 | pieces */

enum fb_escape {
        FB_TEXT, FB_ESC, FB_CSI, FB_IGNORE_CSI, FB_OSC, FB_OSC_ESC,
        FB_CHARSET, FB_HASH
};

struct fbcell {
        uint8_t         c;              /* ASCII, or G_CELL | pieces */
        uint16_t        a;
};

struct fbterm {
        volatile uint32_t *origin;      /* top left of the grid, or NULL */
        size_t          stride;         /* pixels between scanlines */
        unsigned int    scale;
        uint32_t        palette[2][9];  /* [bold][0: default, 1-8 ANSI] */
        uint32_t        background[9];
        unsigned int    row, col;
        int             wrap;           /* the next character wraps */
        unsigned int    top, bottom;    /* the scroll region, inclusive */
        uint16_t        attr;
        int             g[2];           /* G0, G1: 1 if graphics */
        int             shift;          /* SO: G1 in use */
        int             autowrap;
        int             cursor;         /* the cursor shown */
        int             appcursor;
        int             publish;        /* the console's: says appcursor */
        struct {
                unsigned int row, col;
                uint16_t attr;
                int g[2], shift;
        } saved;
        enum fb_escape  esc;
        int             esc_g;          /* which set ESC ( or ESC ) names */
        int             private;        /* CSI ? */
        unsigned int    args[FB_MAXARGS];
        unsigned int    narg;
        struct fbcell   cells[FB_ROWS][FB_COLS];
};

static struct fbterm fb;
static int fb_started;                  /* fb's grid set up */

/*
 * The displays: the boot framebuffer (fb_boot), and one a driver has
 * lent (fb_lent); fd_pixels is NULL for none. The console draws on the
 * lent one if there is one, else on the boot one. Changed under the
 * print lock.
 */
struct fbdisp {
        volatile uint32_t *fd_pixels;
        size_t          fd_width, fd_height;
        size_t          fd_stride;      /* pixels between scanlines */
        unsigned int    fd_shift[3];    /* red, green, blue */
        void            (*fd_show)(void *);
        void            *fd_arg;
};

static struct fbdisp fb_boot, fb_lent;

/* The boot display's physical range, and its length; 0 once let go. */
static uint64_t fb_pa;
static size_t fb_len;
static size_t fb_kept;                 /* its length, let go: for a restore */

/* The graphics set's characters: line pieces, or an ASCII stand-in. */
static unsigned int
fb_graphic(int c)
{
        switch (c) {
        case 'j':
                return G_CELL | G_UP | G_LEFT;
        case 'k':
                return G_CELL | G_DOWN | G_LEFT;
        case 'l':
                return G_CELL | G_DOWN | G_RIGHT;
        case 'm':
                return G_CELL | G_UP | G_RIGHT;
        case 'n':
                return G_CELL | G_UP | G_DOWN | G_LEFT | G_RIGHT;
        case 'q':
                return G_CELL | G_LEFT | G_RIGHT;
        case 'x':
                return G_CELL | G_UP | G_DOWN;
        case 't':
                return G_CELL | G_UP | G_DOWN | G_RIGHT;
        case 'u':
                return G_CELL | G_UP | G_DOWN | G_LEFT;
        case 'v':
                return G_CELL | G_UP | G_LEFT | G_RIGHT;
        case 'w':
                return G_CELL | G_DOWN | G_LEFT | G_RIGHT;
        case 'a':
                return '#';
        case '`':
                return '*';
        case 'f':
                return '\'';
        case 'g':
                return '#';
        case '~':
                return 'o';
        case 'o': case 'p': case 'r': case 's':
                return '-';
        case 'y':
                return '<';
        case 'z':
                return '>';
        case '{':
                return '*';
        case '|':
                return '!';
        case '}':
                return 'f';
        default:
                return (unsigned int)c;
        }
}

static void
fb_draw(struct fbterm *t, unsigned int row, unsigned int col)
{
        const struct fbcell *cell = &t->cells[row][col];
        unsigned int s = t->scale, a = cell->a;
        unsigned int fgi = A_FG(a), bgi = A_BG(a);
        uint32_t fg = t->palette[(a & A_BOLD) != 0][fgi];
        uint32_t bg = t->background[bgi];
        volatile uint32_t *dst;

        if (t->origin == NULL)
                return;
        if ((a & A_REVERSE) != 0) {
                uint32_t x = fg;

                fg = bg;
                bg = x;
        }
        dst = t->origin + row * CELL_HEIGHT * s * t->stride +
            col * CELL_WIDTH * s;
        for (unsigned int y = 0; y < CELL_HEIGHT; y++) {
                unsigned int bits = 0;

                if ((cell->c & G_CELL) != 0) {
                        unsigned int p = cell->c;

                        /* The pieces meet at row 7, column 3. */
                        if (y == 7)
                                bits = ((p & G_LEFT) != 0 ? 0xf0 : 0) |
                                    ((p & G_RIGHT) != 0 ? 0x1f : 0) | 0x10;
                        else if ((y < 7 && (p & G_UP) != 0) ||
                            (y > 7 && (p & G_DOWN) != 0))
                                bits = 0x10;
                        if (y == 7 && (p & (G_LEFT | G_RIGHT)) == 0 &&
                            (p & (G_UP | G_DOWN)) == 0)
                                bits = 0;
                } else if (y < 13) {
                        bits = ascii8x13[cell->c - ' '][y];
                }
                if ((a & A_UNDER) != 0 && y == 13)
                        bits = 0xff;
                for (unsigned int dy = 0; dy < s; dy++) {
                        for (unsigned int x = 0; x < CELL_WIDTH; x++) {
                                uint32_t pixel = (bits & (0x80U >> x)) != 0 ?
                                    fg : bg;

                                for (unsigned int dx = 0; dx < s; dx++)
                                        dst[x * s + dx] = pixel;
                        }
                        dst += t->stride;
                }
        }
}

/* The cursor: an underline below the glyph, or the cell drawn again. */
static void
fb_showcursor(struct fbterm *t, int visible)
{
        unsigned int s = t->scale;
        volatile uint32_t *dst;
        uint32_t color;

        if (t->origin == NULL)
                return;
        if (!visible || !t->cursor) {
                fb_draw(t, t->row, t->col);
                return;
        }
        color = t->palette[0][0];
        dst = t->origin + (t->row * CELL_HEIGHT + CELL_HEIGHT - 2) * s *
            t->stride + t->col * CELL_WIDTH * s;
        for (unsigned int y = 0; y < 2 * s; y++) {
                for (unsigned int x = 0; x < CELL_WIDTH * s; x++)
                        dst[x] = color;
                dst += t->stride;
        }
}

static void
fb_set(struct fbterm *t, unsigned int row, unsigned int col, unsigned int c,
    uint16_t a)
{
        struct fbcell *cell = &t->cells[row][col];

        if (cell->c != c || cell->a != a) {
                cell->c = (uint8_t)c;
                cell->a = a;
                fb_draw(t, row, col);
        }
}

/* Blank cells from..to (linear, to excluded): spaces in the background. */
static void
fb_erase(struct fbterm *t, unsigned int from, unsigned int to)
{
        uint16_t a = A_SETBG(0, A_BG(t->attr));

        for (unsigned int i = from; i < to; i++)
                fb_set(t, i / FB_COLS, i % FB_COLS, ' ', a);
}

/* Move rows src.. onto dst.. (n of them), as the cells say. */
static void
fb_moverows(struct fbterm *t, unsigned int dst, unsigned int src,
    unsigned int n)
{
        if (dst < src) {
                for (unsigned int i = 0; i < n; i++)
                        for (unsigned int c = 0; c < FB_COLS; c++)
                                fb_set(t, dst + i, c, t->cells[src + i][c].c,
                                    t->cells[src + i][c].a);
        } else {
                for (unsigned int i = n; i-- > 0;)
                        for (unsigned int c = 0; c < FB_COLS; c++)
                                fb_set(t, dst + i, c, t->cells[src + i][c].c,
                                    t->cells[src + i][c].a);
        }
}

/* Scroll rows top..bottom up (n > 0) or down by n. */
static void
fb_scroll(struct fbterm *t, unsigned int top, unsigned int bottom, int n)
{
        unsigned int height = bottom - top + 1;
        unsigned int k = (unsigned int)(n < 0 ? -n : n);

        if (k > height)
                k = height;
        if (n > 0) {
                fb_moverows(t, top, top + k, height - k);
                fb_erase(t, (bottom + 1 - k) * FB_COLS, (bottom + 1) * FB_COLS);
        } else {
                fb_moverows(t, top + k, top, height - k);
                fb_erase(t, top * FB_COLS, (top + k) * FB_COLS);
        }
}

static void
fb_index(struct fbterm *t)
{
        t->wrap = 0;
        if (t->row == t->bottom)
                fb_scroll(t, t->top, t->bottom, 1);
        else if (t->row + 1 < FB_ROWS)
                t->row++;
}

static void
fb_revindex(struct fbterm *t)
{
        t->wrap = 0;
        if (t->row == t->top)
                fb_scroll(t, t->top, t->bottom, -1);
        else if (t->row > 0)
                t->row--;
}

static unsigned int
fb_limit(unsigned int value, unsigned int last)
{
        return value < last ? value : last;
}

static void
fb_reset(struct fbterm *t)
{
        t->row = t->col = 0;
        t->wrap = 0;
        t->top = 0;
        t->bottom = FB_ROWS - 1;
        t->attr = 0;
        t->g[0] = t->g[1] = 0;
        t->shift = 0;
        t->autowrap = 1;
        t->cursor = 1;
        t->appcursor = 0;
        if (t->publish)
                cons_set_appcursor(0);
        t->saved.row = t->saved.col = 0;
        t->saved.attr = 0;
        t->saved.g[0] = t->saved.g[1] = t->saved.shift = 0;
        t->esc = FB_TEXT;
        fb_erase(t, 0, FB_ROWS * FB_COLS);
}

static void
fb_save(struct fbterm *t)
{
        t->saved.row = t->row;
        t->saved.col = t->col;
        t->saved.attr = t->attr;
        t->saved.g[0] = t->g[0];
        t->saved.g[1] = t->g[1];
        t->saved.shift = t->shift;
}

static void
fb_restore(struct fbterm *t)
{
        t->row = t->saved.row;
        t->col = t->saved.col;
        t->attr = t->saved.attr;
        t->g[0] = t->saved.g[0];
        t->g[1] = t->saved.g[1];
        t->shift = t->saved.shift;
        t->wrap = 0;
}

/* SGR: the attributes for the characters to come. */
static void
fb_sgr(struct fbterm *t)
{
        unsigned int n = t->narg == 0 ? 1 : t->narg;

        for (unsigned int i = 0; i < n; i++) {
                unsigned int p = t->args[i];

                if (p == 0)
                        t->attr = 0;
                else if (p == 1)
                        t->attr |= A_BOLD;
                else if (p == 4)
                        t->attr |= A_UNDER;
                else if (p == 7)
                        t->attr |= A_REVERSE;
                else if (p == 22)
                        t->attr &= ~A_BOLD;
                else if (p == 24)
                        t->attr &= ~A_UNDER;
                else if (p == 27)
                        t->attr &= ~A_REVERSE;
                else if (p >= 30 && p <= 37)
                        t->attr = (uint16_t)A_SETFG(t->attr, p - 30 + 1);
                else if (p == 39)
                        t->attr = (uint16_t)A_SETFG(t->attr, 0);
                else if (p >= 40 && p <= 47)
                        t->attr = (uint16_t)A_SETBG(t->attr, p - 40 + 1);
                else if (p == 49)
                        t->attr = (uint16_t)A_SETBG(t->attr, 0);
        }
}

/* DEC private modes, set (on) or reset. */
static void
fb_mode(struct fbterm *t, int on)
{
        for (unsigned int i = 0; i < t->narg; i++) {
                switch (t->args[i]) {
                case 1:
                        t->appcursor = on;
                        if (t->publish)
                                cons_set_appcursor(on);
                        break;
                case 7:
                        t->autowrap = on;
                        if (!on)
                                t->wrap = 0;
                        break;
                case 25:
                        t->cursor = on;
                        break;
                default:
                        break;
                }
        }
}

static void
fb_csi(struct fbterm *t, int c)
{
        unsigned int a = t->args[0], b = t->narg > 1 ? t->args[1] : 0;
        unsigned int n = a != 0 ? a : 1;
        unsigned int here = t->row * FB_COLS + t->col;
        unsigned int top, bottom;

        if (t->private) {
                if (c == 'h' || c == 'l')
                        fb_mode(t, c == 'h');
                return;
        }
        /* Within the scroll region, vertical motion stays in it. */
        top = t->row >= t->top && t->row <= t->bottom ? t->top : 0;
        bottom = t->row >= t->top && t->row <= t->bottom ? t->bottom :
            FB_ROWS - 1;
        switch (c) {
        case 'A':
                t->row = t->row - fb_limit(n, t->row - top);
                break;
        case 'B':
                t->row = fb_limit(t->row + n, bottom);
                break;
        case 'C':
                t->col = fb_limit(t->col + n, FB_COLS - 1);
                break;
        case 'D':
                t->col -= fb_limit(n, t->col);
                break;
        case 'E':
                t->row = fb_limit(t->row + n, bottom);
                t->col = 0;
                break;
        case 'F':
                t->row = t->row - fb_limit(n, t->row - top);
                t->col = 0;
                break;
        case 'G':
                t->col = fb_limit(n - 1, FB_COLS - 1);
                break;
        case 'd':
                t->row = fb_limit(n - 1, FB_ROWS - 1);
                break;
        case 'H':
        case 'f':
                t->row = fb_limit(n - 1, FB_ROWS - 1);
                t->col = fb_limit(b == 0 ? 0 : b - 1, FB_COLS - 1);
                break;
        case 'J':
                if (a == 0)
                        fb_erase(t, here, FB_ROWS * FB_COLS);
                else if (a == 1)
                        fb_erase(t, 0, here + 1);
                else if (a == 2)
                        fb_erase(t, 0, FB_ROWS * FB_COLS);
                break;
        case 'K':
                if (a == 0)
                        fb_erase(t, here, (t->row + 1) * FB_COLS);
                else if (a == 1)
                        fb_erase(t, t->row * FB_COLS, here + 1);
                else if (a == 2)
                        fb_erase(t, t->row * FB_COLS, (t->row + 1) * FB_COLS);
                break;
        case 'X':
                fb_erase(t, here, here + fb_limit(n, FB_COLS - t->col));
                break;
        case 'L':
        case 'M':
                /* Lines inserted or deleted at the cursor, in the region. */
                if (t->row < t->top || t->row > t->bottom)
                        break;
                fb_scroll(t, t->row, t->bottom, c == 'L' ? -(int)n : (int)n);
                t->col = 0;
                break;
        case '@':
        case 'P': {
                unsigned int k = fb_limit(n, FB_COLS - t->col);
                unsigned int r = t->row;

                if (c == 'P') {
                        for (unsigned int i = t->col; i + k < FB_COLS; i++)
                                fb_set(t, r, i, t->cells[r][i + k].c,
                                    t->cells[r][i + k].a);
                        fb_erase(t, r * FB_COLS + FB_COLS - k,
                            (r + 1) * FB_COLS);
                } else {
                        for (unsigned int i = FB_COLS; i-- > t->col + k;)
                                fb_set(t, r, i, t->cells[r][i - k].c,
                                    t->cells[r][i - k].a);
                        fb_erase(t, here, here + k);
                }
                break;
        }
        case 'r':
                top = a == 0 ? 0 : a - 1;
                bottom = b == 0 ? FB_ROWS - 1 : fb_limit(b - 1, FB_ROWS - 1);
                if (top < bottom) {
                        t->top = top;
                        t->bottom = bottom;
                        t->row = t->col = 0;
                }
                break;
        case 'm':
                fb_sgr(t);
                return;
        case 's':
                fb_save(t);
                return;
        case 'u':
                fb_restore(t);
                return;
        default:
                return;
        }
        t->wrap = 0;
}

/* Return nonzero if the byte belongs to an escape sequence. */
static int
fb_escape_byte(struct fbterm *t, int c)
{
        if (c == 24 || c == 26) {               /* CAN, SUB: abandon it */
                t->esc = FB_TEXT;
                return 1;
        }
        if (t->esc == FB_OSC || t->esc == FB_OSC_ESC) {
                if (c == '\a' || (t->esc == FB_OSC_ESC && c == '\\'))
                        t->esc = FB_TEXT;
                else
                        t->esc = c == 27 ? FB_OSC_ESC : FB_OSC;
                return 1;
        }
        if (c == 27) {
                t->esc = FB_ESC;
                return 1;
        }
        /* Other controls act at once, even in the middle of a sequence. */
        if (c < ' ' && t->esc != FB_TEXT)
                return 0;
        switch (t->esc) {
        case FB_ESC:
                t->esc = FB_TEXT;
                switch (c) {
                case '[':
                        t->esc = FB_CSI;
                        t->private = 0;
                        t->narg = 0;
                        for (unsigned int i = 0; i < FB_MAXARGS; i++)
                                t->args[i] = 0;
                        break;
                case ']':
                        t->esc = FB_OSC;
                        break;
                case '(':
                case ')':
                        t->esc = FB_CHARSET;
                        t->esc_g = c == ')';
                        break;
                case '#':
                        t->esc = FB_HASH;
                        break;
                case '7':
                        fb_save(t);
                        break;
                case '8':
                        fb_restore(t);
                        break;
                case 'D':
                        fb_index(t);
                        break;
                case 'M':
                        fb_revindex(t);
                        break;
                case 'E':
                        t->col = 0;
                        fb_index(t);
                        break;
                case 'c':
                        fb_reset(t);
                        break;
                default:                        /* = > H and the rest */
                        break;
                }
                break;
        case FB_CHARSET:
                t->g[t->esc_g] = c == '0';
                t->esc = FB_TEXT;
                break;
        case FB_HASH:
                t->esc = FB_TEXT;
                break;
        case FB_CSI:
                if (c == '?' && t->narg == 0 && t->args[0] == 0 &&
                    !t->private) {
                        t->private = 1;
                } else if (c >= '0' && c <= '9') {
                        if (t->narg == 0)
                                t->narg = 1;
                        t->args[t->narg - 1] = fb_limit(
                            t->args[t->narg - 1] * 10 +
                            (unsigned int)(c - '0'), 999);
                } else if (c == ';') {
                        if (t->narg == 0)
                                t->narg = 1;
                        if (t->narg < FB_MAXARGS)
                                t->narg++;
                        else
                                t->esc = FB_IGNORE_CSI;
                } else if (c >= 0x40 && c <= 0x7e) {
                        t->esc = FB_TEXT;
                        fb_csi(t, c);
                } else {
                        t->esc = FB_IGNORE_CSI; /* intermediates */
                }
                break;
        case FB_IGNORE_CSI:
                if (c >= 0x40 && c <= 0x7e)
                        t->esc = FB_TEXT;
                break;
        case FB_TEXT:
                return 0;
        default:
                break;
        }
        return 1;
}

static void
fb_text(struct fbterm *t, int c)
{
        unsigned int glyph;

        switch (c) {
        case '\r':
                t->col = 0;
                t->wrap = 0;
                return;
        case '\n':
        case 11:                                /* VT */
        case 12:                                /* FF */
                fb_index(t);
                return;
        case '\b':
                if (!t->wrap && t->col != 0)
                        t->col--;
                t->wrap = 0;
                return;
        case '\t':
                t->col = fb_limit((t->col + 8) & ~7U, FB_COLS - 1);
                t->wrap = 0;
                return;
        case 14:                                /* SO */
                t->shift = 1;
                return;
        case 15:                                /* SI */
                t->shift = 0;
                return;
        default:
                break;
        }
        if (c < ' ' || c == 127)
                return;
        if (c > 127)
                glyph = '?';
        else if (t->g[t->shift])
                glyph = fb_graphic(c);
        else
                glyph = (unsigned int)c;
        if (t->wrap) {
                t->col = 0;
                fb_index(t);
        }
        fb_set(t, t->row, t->col, glyph, t->attr);
        if (t->col + 1 < FB_COLS)
                t->col++;
        else if (t->autowrap)
                t->wrap = 1;
}

static void
fb_byte(struct fbterm *t, int c)
{
        fb_showcursor(t, 0);
        if (!fb_escape_byte(t, c))
                fb_text(t, c);
        fb_showcursor(t, 1);
}

static void
fb_putc(struct consdev *cp __unused, int c)
{
        fb_byte(&fb, c);
        /* Drain writes to the WC mapping before another CPU can print. */
        membar_sync();
}

/* A color's channels, 0-255 each, at the framebuffer's shifts. */
static uint32_t
fb_rgb(const unsigned int *shift, unsigned int r, unsigned int g,
    unsigned int b)
{
        return (uint32_t)r << shift[0] | (uint32_t)g << shift[1] |
            (uint32_t)b << shift[2];
}

/* The grid's place and colors on display d: centred, doubled if it fits. */
static void
fb_geometry(struct fbterm *t, const struct fbdisp *d)
{
        static const uint8_t ansi[8][3] = {
                { 0x00, 0x00, 0x00 }, { 0xcd, 0x31, 0x31 },
                { 0x0d, 0xbc, 0x79 }, { 0xe5, 0xe5, 0x10 },
                { 0x24, 0x72, 0xc8 }, { 0xbc, 0x3f, 0xbc },
                { 0x11, 0xa8, 0xcd }, { 0xe5, 0xe5, 0xe5 },
        };
        const unsigned int *shift = d->fd_shift;
        size_t x, y;

        t->stride = d->fd_stride;
        t->scale = d->fd_width >= 2 * FB_COLS * CELL_WIDTH &&
            d->fd_height >= 2 * FB_ROWS * CELL_HEIGHT ? 2 : 1;
        x = (d->fd_width - FB_COLS * CELL_WIDTH * t->scale) / 2;
        y = (d->fd_height - FB_ROWS * CELL_HEIGHT * t->scale) / 2;
        t->palette[0][0] = fb_rgb(shift, 0xd8, 0xe5, 0xf0);
        t->palette[1][0] = fb_rgb(shift, 0xff, 0xff, 0xff);
        t->background[0] = fb_rgb(shift, 0x10, 0x18, 0x20);
        for (unsigned int i = 0; i < 8; i++) {
                unsigned int r = ansi[i][0], g = ansi[i][1], b = ansi[i][2];

                t->palette[0][i + 1] = fb_rgb(shift, r, g, b);
                t->palette[1][i + 1] = fb_rgb(shift, r + (255 - r) / 3,
                    g + (255 - g) / 3, b + (255 - b) / 3);
                t->background[i + 1] = t->palette[0][i + 1];
        }
        t->origin = d->fd_pixels + y * t->stride + x;
}

/* All of display d in the background color. */
static void
fb_clear(const struct fbdisp *d)
{
        uint32_t bg = fb_rgb(d->fd_shift, 0x10, 0x18, 0x20);

        for (size_t row = 0; row < d->fd_height; row++)
                for (size_t col = 0; col < d->fd_width; col++)
                        d->fd_pixels[row * d->fd_stride + col] = bg;
}

static void
fb_panic(struct consdev *cp __unused)
{
        if (fb_lent.fd_pixels != NULL && fb_lent.fd_show != NULL)
                fb_lent.fd_show(fb_lent.fd_arg);
}

static struct consdev fb_dev = {
        fb_putc, NULL, NULL, "framebuffer", fb_panic
};

/*
 * The console onto whichever display it has now (the print lock held,
 * or before there are other processors): every cell drawn again, or
 * no mirror if it has none.
 */
static void
fb_switch(void *arg __unused)
{
        const struct fbdisp *d = fb_lent.fd_pixels != NULL ? &fb_lent :
            fb_boot.fd_pixels != NULL ? &fb_boot : NULL;

        if (d == NULL) {
                fb.origin = NULL;
                cnmirror(NULL);
                return;
        }
        fb_geometry(&fb, d);
        if (!fb_started) {
                /* Every cell drawn once: they differ from fb_erase's. */
                for (unsigned int r = 0; r < FB_ROWS; r++)
                        for (unsigned int c = 0; c < FB_COLS; c++)
                                fb.cells[r][c].c = 0xff;
                fb.publish = 1;
                fb_reset(&fb);
                fb_started = 1;
        } else {
                for (unsigned int r = 0; r < FB_ROWS; r++)
                        for (unsigned int c = 0; c < FB_COLS; c++)
                                fb_draw(&fb, r, c);
        }
        fb_showcursor(&fb, 1);
        membar_sync();
        cnmirror(&fb_dev);
}

void
fbcons_init(volatile uint32_t *pixels, size_t width, size_t height,
    size_t pitch, unsigned int rshift, unsigned int gshift,
    unsigned int bshift, uint64_t pa, size_t len)
{
        fb_boot.fd_pixels = pixels;
        fb_boot.fd_width = width;
        fb_boot.fd_height = height;
        fb_boot.fd_stride = pitch / sizeof(*pixels);
        fb_boot.fd_shift[0] = rshift;
        fb_boot.fd_shift[1] = gshift;
        fb_boot.fd_shift[2] = bshift;
        fb_clear(&fb_boot);
        fb_pa = pa;
        fb_len = len;
        fb_switch(NULL);                /* one processor yet */
}

int
fbcons_within(uint64_t base, uint64_t size)
{
        return fb_len != 0 && base < fb_pa + fb_len && fb_pa < base + size;
}

static void
fb_drop_boot(void *arg __unused)
{
        fb_boot.fd_pixels = NULL;
        if (fb_lent.fd_pixels == NULL)
                fb_switch(NULL);
}

void
fbcons_release(void)
{
        volatile uint32_t *pixels = fb_boot.fd_pixels;
        size_t len = fb_len;

        if (len == 0)
                return;
        cons_locked(fb_drop_boot, NULL);  /* not drawn on, from here */
        fb_kept = len;
        fb_len = 0;
        kva_unmap_phys((void *)(uintptr_t)pixels, len);
        printf("fbcons: the display is taken; the console goes on "
            "without it\n");
}

static void
fb_take_boot(void *arg)
{
        fb_boot.fd_pixels = arg;
        if (fb_lent.fd_pixels == NULL)
                fb_switch(NULL);
}

int
fbcons_restore(uint64_t base, uint64_t size)
{
        struct fbdisp d = fb_boot;
        size_t len = fb_kept;

        if (len == 0 || fb_len != 0 || base >= fb_pa + len ||
            fb_pa >= base + size)
                return 0;
        d.fd_pixels = kva_map_phys(fb_pa, len, HAT_WRITE | HAT_WCOMBINE);
        if (d.fd_pixels == NULL)
                return 0;
        fb_clear(&d);                   /* no one draws on it yet */
        fb_kept = 0;
        fb_len = len;
        cons_locked(fb_take_boot, (void *)(uintptr_t)d.fd_pixels);
        printf("fbcons: the display is back\n");
        return 1;
}

static void
fb_take_lent(void *arg)
{
        fb_lent = *(const struct fbdisp *)arg;
        fb_switch(NULL);
}

int
fbcons_lend(volatile uint32_t *pixels, size_t width, size_t height,
    size_t pitch, const unsigned int *shift, void (*show)(void *),
    void *arg)
{
        struct fbdisp d;

        if (fb_lent.fd_pixels != NULL)
                return EBUSY;
        if (width < FB_COLS * CELL_WIDTH || height < FB_ROWS * CELL_HEIGHT ||
            pitch < width * sizeof(*pixels) || pitch % sizeof(*pixels) != 0)
                return EINVAL;
        d.fd_pixels = pixels;
        d.fd_width = width;
        d.fd_height = height;
        d.fd_stride = pitch / sizeof(*pixels);
        for (int i = 0; i < 3; i++)
                d.fd_shift[i] = shift[i];
        d.fd_show = show;
        d.fd_arg = arg;
        fb_clear(&d);                   /* no one draws on it yet */
        cons_locked(fb_take_lent, &d);
        return 0;
}

static void
fb_drop_lent(void *arg __unused)
{
        fb_lent.fd_pixels = NULL;
        fb_lent.fd_show = NULL;
        fb_switch(NULL);
}

void
fbcons_reclaim(void)
{
        if (fb_lent.fd_pixels != NULL)
                cons_locked(fb_drop_lent, NULL);
}

/* --- The self-test: a terminal of its own, drawing nothing. --- */

static struct fbterm fbtest;

static void
fbt_puts(const char *s)
{
        while (*s != '\0')
                fb_byte(&fbtest, (unsigned char)*s++);
}

/* Whether row r of the test terminal begins with s (then spaces). */
static int
fbt_row(unsigned int r, const char *s)
{
        unsigned int c = 0;

        for (; s[c] != '\0'; c++)
                if (fbtest.cells[r][c].c != (unsigned char)s[c])
                        return 0;
        for (; c < FB_COLS; c++)
                if (fbtest.cells[r][c].c != ' ')
                        return 0;
        return 1;
}

int
fbcons_selftest(void)
{
        int bad = 0;

#define FBT(x)  do { if (!(x)) { printf("selftest: fbcons: %d: %s\n", \
                    __LINE__, #x); bad++; } } while (0)
        memset(&fbtest, 0, sizeof(fbtest));
        fb_reset(&fbtest);
        fbt_puts("one\r\ntwo");
        FBT(fbt_row(0, "one") && fbt_row(1, "two") && fbtest.row == 1 &&
            fbtest.col == 3);

        /* Autowrap: the 81st character starts the next row. */
        fbt_puts("\033[H\033[2J");
        for (int i = 0; i < FB_COLS; i++)
                fbt_puts("x");
        FBT(fbtest.row == 0 && fbtest.wrap);
        fbt_puts("y");
        FBT(fbtest.cells[1][0].c == 'y' && fbtest.row == 1);

        /* A scroll region: LF at its bottom scrolls it alone. */
        fbt_puts("\033[H\033[2Jtop\033[24;1Hlast");
        fbt_puts("\033[2;5r");                  /* rows 2-5 */
        FBT(fbtest.top == 1 && fbtest.bottom == 4 && fbtest.row == 0);
        fbt_puts("\033[2;1Ha\r\nb\r\nc\r\nd\r\ne");
        FBT(fbt_row(0, "top") && fbt_row(1, "b") && fbt_row(4, "e") &&
            fbt_row(23, "last"));
        /* Reverse index at its top scrolls it down. */
        fbt_puts("\033[2;1H\033M");
        FBT(fbt_row(1, "") && fbt_row(2, "b") && fbt_row(4, "d"));
        /* Lines inserted and deleted in it. */
        fbt_puts("\033[3;1H\033[M");
        FBT(fbt_row(2, "c") && fbt_row(4, ""));
        fbt_puts("\033[3;1H\033[2L");
        FBT(fbt_row(2, "") && fbt_row(3, "") && fbt_row(4, "c"));
        fbt_puts("\033[r");
        FBT(fbtest.top == 0 && fbtest.bottom == FB_ROWS - 1);

        /* Characters inserted, deleted, erased. */
        fbt_puts("\033[H\033[2Jabcdef\033[1;3H\033[2P");
        FBT(fbt_row(0, "abef"));
        fbt_puts("\033[1;2H\033[2@");
        FBT(fbt_row(0, "a  bef"));
        fbt_puts("\033[1;1H\033[3X");
        FBT(fbt_row(0, "   bef"));

        /* Save and restore, attributes, graphics, modes. */
        fbt_puts("\033[5;7H\0337\033[H\0338Z");
        FBT(fbtest.cells[4][6].c == 'Z');
        fbt_puts("\033[1;7mR\033[m");
        FBT((fbtest.cells[4][7].a & (A_BOLD | A_REVERSE)) ==
            (A_BOLD | A_REVERSE) && fbtest.attr == 0);
        fbt_puts("\033[31;44mC\033[39;49m");
        FBT(A_FG(fbtest.cells[4][8].a) == 2 && A_BG(fbtest.cells[4][8].a) == 5);
        fbt_puts("\033(0lqk\033(B");
        FBT(fbtest.cells[4][9].c == (G_CELL | G_DOWN | G_RIGHT) &&
            fbtest.cells[4][10].c == (G_CELL | G_LEFT | G_RIGHT) &&
            fbtest.g[0] == 0);
        fbt_puts("\033)0\016x\017x");
        FBT(fbtest.cells[4][12].c == (G_CELL | G_UP | G_DOWN) &&
            fbtest.cells[4][13].c == 'x');
        fbt_puts("\033[?1h");
        FBT(fbtest.appcursor == 1);
        fbt_puts("\033[?1l\033[?25l");
        FBT(fbtest.appcursor == 0 && fbtest.cursor == 0);
        /* An OSC string and unknown sequences leave no trace. */
        fbt_puts("\033[H\033[2J\033]0;title\007\033[>5c\033[?1049hok");
        FBT(fbt_row(0, "ok"));
        fbt_puts("\033c");
        FBT(fbt_row(0, "") && fbtest.cursor == 1 && fbtest.row == 0);
#undef FBT
        return bad;
}
