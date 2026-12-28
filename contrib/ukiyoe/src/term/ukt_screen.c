/* SPDX-License-Identifier: MIT */
/* ukt_screen.c - the terminal emulator's screen (ukt_screen.h). */
#include "ukt_screen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uk_text.h"

#define MAX_PARAMS 16
#define OSC_MAX    512

typedef struct line {
    ukt_cell *cells;
    int       width;
    bool      wrapped;
} line;

typedef struct pen {
    uint32_t fg, bg;
    uint16_t attr;
} pen;

typedef struct saved {
    int  x, y;
    pen  pen;
    char g[2];        /* G0, G1: 'B' ASCII or '0' DEC graphics */
    int  gl;          /* 0: G0, 1: G1 */
    bool origin;
    bool pending;
} saved;

enum state {
    S_GROUND,
    S_ESC,
    S_ESC_INT,  /* ESC and intermediates, waiting for the final */
    S_CSI,
    S_OSC,
    S_OSC_ESC,  /* ESC inside OSC: '\' ends it */
    S_STR,      /* DCS, SOS, PM, APC: skipped */
    S_STR_ESC
};

struct ukt_screen {
    int   cols, rows;
    line *main_lines, *alt_lines;   /* rows each */
    line *grid;                     /* one of them */
    bool  alt;

    /* The scrollback: a ring of sb_cap lines, sb_n used, the oldest at
     * sb_head. */
    line *sb;
    int   sb_cap, sb_n, sb_head;
    int   scrolled;                 /* ukt_screen_take_scrolled */

    int   cx, cy;
    bool  pending;                  /* past the last column: wrap first */
    pen   pen;
    char  g[2];
    int   gl;
    saved save_main, save_alt;
    int   top, bottom;              /* scroll region, inclusive */
    bool *tabs;

    /* Modes. */
    bool  autowrap, origin, insert, newline, cursor_keys, keypad;
    bool  cursor_visible, reverse, bracketed;

    uint32_t last_char;             /* for REP */
    bool  dirty;

    /* Parser. */
    enum state st;
    uint32_t utf8_cp;
    int      utf8_need;
    int      params[MAX_PARAMS];
    bool     colon[MAX_PARAMS];     /* the separator before params[i] */
    int      nparams;
    char     priv;                  /* '?', '>', '<', '=' or 0 */
    char     inter;                 /* last intermediate or 0 */
    char     esc_inter;
    char     osc[OSC_MAX];
    size_t   osc_len;

    ukt_callbacks cb;
};

/* ---- Widths ---------------------------------------------------------------- */

/* East Asian Wide and Fullwidth ranges, and the emoji blocks that
 * terminals draw two cells wide (as the C library's wcwidth does). */
static const uint32_t wide[][2] = {
    { 0x1100, 0x115F },   { 0x231A, 0x231B },   { 0x2329, 0x232A },
    { 0x23E9, 0x23EC },   { 0x23F0, 0x23F0 },   { 0x23F3, 0x23F3 },
    { 0x25FD, 0x25FE },   { 0x2614, 0x2615 },   { 0x2648, 0x2653 },
    { 0x267F, 0x267F },   { 0x2693, 0x2693 },   { 0x26A1, 0x26A1 },
    { 0x26AA, 0x26AB },   { 0x26BD, 0x26BE },   { 0x26C4, 0x26C5 },
    { 0x26CE, 0x26CE },   { 0x26D4, 0x26D4 },   { 0x26EA, 0x26EA },
    { 0x26F2, 0x26F3 },   { 0x26F5, 0x26F5 },   { 0x26FA, 0x26FA },
    { 0x26FD, 0x26FD },   { 0x2705, 0x2705 },   { 0x270A, 0x270B },
    { 0x2728, 0x2728 },   { 0x274C, 0x274C },   { 0x274E, 0x274E },
    { 0x2753, 0x2755 },   { 0x2757, 0x2757 },   { 0x2795, 0x2797 },
    { 0x27B0, 0x27B0 },   { 0x27BF, 0x27BF },   { 0x2B1B, 0x2B1C },
    { 0x2B50, 0x2B50 },   { 0x2B55, 0x2B55 },   { 0x2E80, 0x303E },
    { 0x3041, 0x33FF },   { 0x3400, 0x4DBF },   { 0x4E00, 0x9FFF },
    { 0xA000, 0xA4CF },   { 0xA960, 0xA97F },   { 0xAC00, 0xD7A3 },
    { 0xF900, 0xFAFF },   { 0xFE10, 0xFE19 },   { 0xFE30, 0xFE6F },
    { 0xFF00, 0xFF60 },   { 0xFFE0, 0xFFE6 },   { 0x16FE0, 0x16FE4 },
    { 0x17000, 0x18CFF }, { 0x1B000, 0x1B2FF }, { 0x1F004, 0x1F004 },
    { 0x1F0CF, 0x1F0CF }, { 0x1F18E, 0x1F18E }, { 0x1F191, 0x1F19A },
    { 0x1F200, 0x1F251 }, { 0x1F300, 0x1F320 }, { 0x1F32D, 0x1F335 },
    { 0x1F337, 0x1F37C }, { 0x1F37E, 0x1F393 }, { 0x1F3A0, 0x1F3CA },
    { 0x1F3CF, 0x1F3D3 }, { 0x1F3E0, 0x1F3F0 }, { 0x1F3F4, 0x1F3F4 },
    { 0x1F3F8, 0x1F43E }, { 0x1F440, 0x1F440 }, { 0x1F442, 0x1F4FC },
    { 0x1F4FF, 0x1F53D }, { 0x1F54B, 0x1F54E }, { 0x1F550, 0x1F567 },
    { 0x1F57A, 0x1F57A }, { 0x1F595, 0x1F596 }, { 0x1F5A4, 0x1F5A4 },
    { 0x1F5FB, 0x1F64F }, { 0x1F680, 0x1F6C5 }, { 0x1F6CC, 0x1F6CC },
    { 0x1F6D0, 0x1F6D2 }, { 0x1F6D5, 0x1F6D7 }, { 0x1F6EB, 0x1F6EC },
    { 0x1F6F4, 0x1F6FC }, { 0x1F7E0, 0x1F7EB }, { 0x1F90C, 0x1F93A },
    { 0x1F93C, 0x1F945 }, { 0x1F947, 0x1F9FF }, { 0x1FA70, 0x1FAFF },
    { 0x20000, 0x2FFFD }, { 0x30000, 0x3FFFD },
};

int ukt_char_width(uint32_t cp)
{
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0))
        return 0;
    if (cp < 0x300)
        return 1;
    if (cp == 0x200B || (cp >= 0x200C && cp <= 0x200F) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) || uk_text_is_mark(cp))
        return 0;
    if (cp >= 0x1160 && cp <= 0x11FF) /* Hangul medial vowels, finals */
        return 0;
    size_t lo = 0, hi = sizeof wide / sizeof wide[0];
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (cp < wide[mid][0])
            hi = mid;
        else if (cp > wide[mid][1])
            lo = mid + 1;
        else
            return 2;
    }
    return 1;
}

/* ---- Lines ------------------------------------------------------------------- */

static ukt_cell blank_cell(const ukt_screen *s)
{
    /* Erasing paints the pen's background (xterm's bce). */
    ukt_cell c = { 0, 0, UKT_COLOR_DEFAULT, s->pen.bg, 0 };
    return c;
}

static void fill(ukt_cell *c, int n, ukt_cell v)
{
    for (int i = 0; i < n; i++)
        c[i] = v;
}

static bool line_init(line *l, int width, ukt_cell v)
{
    l->cells = malloc((size_t)(width > 0 ? width : 1) * sizeof *l->cells);
    if (!l->cells)
        return false;
    l->width = width;
    l->wrapped = false;
    fill(l->cells, width, v);
    return true;
}

static void line_clear(line *l, ukt_cell v)
{
    fill(l->cells, l->width, v);
    l->wrapped = false;
}

/* The line at y on the screen. */
static line *L(ukt_screen *s, int y) { return &s->grid[y]; }

/* ---- Scrolling -------------------------------------------------------------- */

/* Move *l into the scrollback; *l gets fresh storage of the screen's
 * width. With no scrollback, or no memory for that, *l is left as it
 * was (the line is then simply lost when it is cleared). */
static void push_scrollback(ukt_screen *s, line *l)
{
    if (s->sb_cap == 0)
        return;
    line fresh;
    line *oldest = &s->sb[s->sb_head];
    if (s->sb_n == s->sb_cap && oldest->width == s->cols) {
        fresh = *oldest; /* full: the oldest line's storage is reused */
    } else if (!line_init(&fresh, s->cols, blank_cell(s))) {
        return;
    } else if (s->sb_n == s->sb_cap) {
        free(oldest->cells);
    }
    if (s->sb_n == s->sb_cap) {
        *oldest = *l;
        s->sb_head = (s->sb_head + 1) % s->sb_cap;
    } else {
        s->sb[(s->sb_head + s->sb_n) % s->sb_cap] = *l;
        s->sb_n++;
    }
    s->scrolled++;
    *l = fresh;
}

/* Scroll [top, bottom] up by n. With history, on the main screen, a
 * region starting at the top line sends its lines to the scrollback. */
static void scroll_up(ukt_screen *s, int top, int bottom, int n,
                      bool history)
{
    if (n <= 0 || top > bottom)
        return;
    if (n > bottom - top + 1)
        n = bottom - top + 1;
    for (int k = 0; k < n; k++) {
        line first = s->grid[top];
        if (history && !s->alt && top == 0)
            push_scrollback(s, &first);
        memmove(&s->grid[top], &s->grid[top + 1],
                (size_t)(bottom - top) * sizeof(line));
        s->grid[bottom] = first;
        line_clear(&s->grid[bottom], blank_cell(s));
    }
    s->dirty = true;
}

static void scroll_down(ukt_screen *s, int top, int bottom, int n)
{
    if (n <= 0 || top > bottom)
        return;
    if (n > bottom - top + 1)
        n = bottom - top + 1;
    for (int k = 0; k < n; k++) {
        line last = s->grid[bottom];
        memmove(&s->grid[top + 1], &s->grid[top],
                (size_t)(bottom - top) * sizeof(line));
        s->grid[top] = last;
        line_clear(&s->grid[top], blank_cell(s));
    }
    s->dirty = true;
}

/* ---- Creating ------------------------------------------------------------- */

static void reset_tabs(ukt_screen *s)
{
    for (int x = 0; x < s->cols; x++)
        s->tabs[x] = x > 0 && x % 8 == 0;
}

static void reset_state(ukt_screen *s)
{
    s->cx = s->cy = 0;
    s->pending = false;
    s->pen = (pen){ UKT_COLOR_DEFAULT, UKT_COLOR_DEFAULT, 0 };
    s->g[0] = s->g[1] = 'B';
    s->gl = 0;
    s->top = 0;
    s->bottom = s->rows - 1;
    s->autowrap = true;
    s->origin = s->insert = s->newline = s->cursor_keys = s->keypad = false;
    s->cursor_visible = true;
    s->reverse = s->bracketed = false;
    s->save_main = s->save_alt = (saved){ 0, 0, s->pen, { 'B', 'B' }, 0,
                                          false, false };
    s->st = S_GROUND;
    s->utf8_need = 0;
    s->last_char = 0;
    reset_tabs(s);
}

static void free_lines(line *l, int n)
{
    for (int i = 0; l && i < n; i++)
        free(l[i].cells);
    free(l);
}

static line *new_lines(int n, int width, ukt_cell v)
{
    line *l = calloc((size_t)n, sizeof *l);
    if (!l)
        return NULL;
    for (int i = 0; i < n; i++)
        if (!line_init(&l[i], width, v)) {
            free_lines(l, i);
            return NULL;
        }
    return l;
}

ukt_screen *ukt_screen_new(int cols, int rows, int scrollback,
                           const ukt_callbacks *cb)
{
    if (cols < 1 || rows < 1 || cols > 4096 || rows > 4096)
        return NULL;
    ukt_screen *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->cols = cols;
    s->rows = rows;
    if (cb)
        s->cb = *cb;
    ukt_cell b = { 0, 0, 0, 0, 0 };
    s->main_lines = new_lines(rows, cols, b);
    s->alt_lines = new_lines(rows, cols, b);
    s->tabs = calloc((size_t)cols, sizeof *s->tabs);
    if (scrollback < 0)
        scrollback = 0;
    s->sb_cap = scrollback;
    s->sb = scrollback ? calloc((size_t)scrollback, sizeof *s->sb) : NULL;
    if (!s->main_lines || !s->alt_lines || !s->tabs ||
        (scrollback && !s->sb)) {
        ukt_screen_free(s);
        return NULL;
    }
    s->grid = s->main_lines;
    reset_state(s);
    s->dirty = true;
    return s;
}

static void free_scrollback(ukt_screen *s)
{
    for (int i = 0; i < s->sb_n; i++)
        free(s->sb[(s->sb_head + i) % s->sb_cap].cells);
    s->sb_n = s->sb_head = 0;
}

void ukt_screen_free(ukt_screen *s)
{
    if (!s)
        return;
    free_lines(s->main_lines, s->rows);
    free_lines(s->alt_lines, s->rows);
    if (s->sb)
        free_scrollback(s);
    free(s->sb);
    free(s->tabs);
    free(s);
}

void ukt_screen_clear_scrollback(ukt_screen *s)
{
    if (s->sb)
        free_scrollback(s);
    s->dirty = true;
}

void ukt_screen_set_scrollback(ukt_screen *s, int lines)
{
    if (lines < 0)
        lines = 0;
    if (lines == s->sb_cap)
        return;
    line *nsb = lines ? calloc((size_t)lines, sizeof *nsb) : NULL;
    if (lines && !nsb)
        return;
    /* Keep the newest lines that fit. */
    int keep = s->sb_n < lines ? s->sb_n : lines;
    for (int i = 0; i < s->sb_n; i++) {
        line *l = &s->sb[(s->sb_head + i) % s->sb_cap];
        if (i >= s->sb_n - keep)
            nsb[i - (s->sb_n - keep)] = *l;
        else
            free(l->cells);
    }
    free(s->sb);
    s->sb = nsb;
    s->sb_cap = lines;
    s->sb_n = keep;
    s->sb_head = 0;
    s->dirty = true;
}

void ukt_screen_reset(ukt_screen *s)
{
    s->grid = s->main_lines;
    s->alt = false;
    reset_state(s);
    for (int y = 0; y < s->rows; y++) {
        line_clear(&s->main_lines[y], blank_cell(s));
        line_clear(&s->alt_lines[y], blank_cell(s));
    }
    s->dirty = true;
}

/* Resize one screen's lines to cols x rows. On the main screen, lines
 * pushed off the top go to the scrollback; *cy follows its line. */
static bool resize_lines(ukt_screen *s, line **lines, int cols, int rows,
                         bool main_screen, int *cy)
{
    line *old = *lines;
    ukt_cell b = { 0, 0, 0, 0, 0 };
    /* Width first, in place. */
    for (int y = 0; y < s->rows; y++) {
        line *l = &old[y];
        if (l->width == cols)
            continue;
        ukt_cell *c = realloc(l->cells, (size_t)cols * sizeof *c);
        if (!c)
            return false;
        if (cols > l->width)
            fill(c + l->width, cols - l->width, b);
        /* Never leave half a wide character at the edge. */
        if (cols < l->width && cols > 0 && (c[cols - 1].attr & UKT_ATTR_WIDE))
            c[cols - 1] = b;
        l->cells = c;
        l->width = cols;
    }
    if (rows == s->rows)
        return true;
    line *nl = calloc((size_t)rows, sizeof *nl);
    if (!nl)
        return false;
    int from = 0, n = s->rows;
    if (rows < s->rows) {
        /* Drop blank lines below the cursor first, then lines at the
         * top (into the scrollback). */
        int extra = s->rows - rows;
        while (extra > 0 && n - 1 > *cy) {
            line *l = &old[n - 1];
            bool blank = true;
            for (int x = 0; x < l->width && blank; x++)
                blank = l->cells[x].ch == 0 || l->cells[x].ch == ' ';
            if (!blank)
                break;
            free(l->cells);
            n--;
            extra--;
        }
        for (; extra > 0; extra--, from++) {
            line l = old[from];
            /* Into the scrollback; what comes back (fresh storage, or
             * the line itself if it could not go) is not needed. */
            if (main_screen)
                push_scrollback(s, &l);
            free(l.cells);
            (*cy)--;
        }
    }
    int k = 0;
    for (int y = from; y < n && k < rows; y++)
        nl[k++] = old[y];
    for (; k < rows; k++)
        if (!line_init(&nl[k], cols, b)) {
            free_lines(nl, k);
            return false;
        }
    free(old);
    *lines = nl;
    if (*cy < 0)
        *cy = 0;
    return true;
}

bool ukt_screen_resize(ukt_screen *s, int cols, int rows)
{
    if (cols < 1 || rows < 1 || cols > 4096 || rows > 4096)
        return false;
    if (cols == s->cols && rows == s->rows)
        return true;
    bool *tabs = realloc(s->tabs, (size_t)cols * sizeof *tabs);
    if (!tabs)
        return false;
    s->tabs = tabs;
    /* On the alternate screen, the main screen's cursor is the one
     * saved when switching. */
    int main_cy = s->alt ? s->save_main.y : s->cy;
    int alt_cy = s->alt ? s->cy : 0;
    int r_main = main_cy;
    if (!resize_lines(s, &s->main_lines, cols, rows, true, &r_main) ||
        !resize_lines(s, &s->alt_lines, cols, rows, false, &alt_cy))
        return false;
    s->grid = s->alt ? s->alt_lines : s->main_lines;
    s->cols = cols;
    s->rows = rows;
    if (s->alt) {
        s->cy = alt_cy;
        s->save_main.y = r_main;
    } else {
        s->cy = r_main;
    }
    if (s->cx >= cols)
        s->cx = cols - 1;
    if (s->cy >= rows)
        s->cy = rows - 1;
    s->pending = false;
    s->top = 0;
    s->bottom = rows - 1;
    saved *sv[2] = { &s->save_main, &s->save_alt };
    for (int i = 0; i < 2; i++) {
        if (sv[i]->x >= cols)
            sv[i]->x = cols - 1;
        if (sv[i]->y >= rows)
            sv[i]->y = rows - 1;
    }
    reset_tabs(s);
    s->dirty = true;
    return true;
}

void ukt_screen_size(const ukt_screen *s, int *cols, int *rows)
{
    if (cols)
        *cols = s->cols;
    if (rows)
        *rows = s->rows;
}

/* ---- Cursor and editing --------------------------------------------------- */

static void move_to(ukt_screen *s, int x, int y)
{
    int lo = s->origin ? s->top : 0, hi = s->origin ? s->bottom : s->rows - 1;
    if (s->origin)
        y += s->top;
    s->cx = x < 0 ? 0 : x >= s->cols ? s->cols - 1 : x;
    s->cy = y < lo ? lo : y > hi ? hi : y;
    s->pending = false;
    s->dirty = true;
}

static void index_down(ukt_screen *s)
{
    if (s->cy == s->bottom)
        scroll_up(s, s->top, s->bottom, 1, true);
    else if (s->cy < s->rows - 1)
        s->cy++;
    s->dirty = true;
}

static void index_up(ukt_screen *s)
{
    if (s->cy == s->top)
        scroll_down(s, s->top, s->bottom, 1);
    else if (s->cy > 0)
        s->cy--;
    s->dirty = true;
}

/* Blank cells [x0, x1) of line y, splitting no wide character. */
static void erase(ukt_screen *s, int y, int x0, int x1)
{
    line *l = L(s, y);
    if (x0 < 0)
        x0 = 0;
    if (x1 > l->width)
        x1 = l->width;
    if (x0 >= x1)
        return;
    if (x0 > 0 && (l->cells[x0].attr & UKT_ATTR_WIDE_TAIL))
        l->cells[x0 - 1] = blank_cell(s);
    if (x1 < l->width && (l->cells[x1].attr & UKT_ATTR_WIDE_TAIL))
        l->cells[x1] = blank_cell(s);
    fill(l->cells + x0, x1 - x0, blank_cell(s));
    s->dirty = true;
}

static void erase_display(ukt_screen *s, int mode)
{
    switch (mode) {
    case 0:
        erase(s, s->cy, s->cx, s->cols);
        for (int y = s->cy + 1; y < s->rows; y++)
            erase(s, y, 0, s->cols);
        break;
    case 1:
        for (int y = 0; y < s->cy; y++)
            erase(s, y, 0, s->cols);
        erase(s, s->cy, 0, s->cx + 1);
        break;
    case 2:
        for (int y = 0; y < s->rows; y++)
            erase(s, y, 0, s->cols);
        break;
    case 3:
        ukt_screen_clear_scrollback(s);
        break;
    }
    if (mode != 3)
        for (int y = mode == 0 ? s->cy + 1 : 0;
             y < (mode == 1 ? s->cy : s->rows); y++)
            L(s, y)->wrapped = false;
}

static void insert_chars(ukt_screen *s, int n)
{
    line *l = L(s, s->cy);
    if (n > s->cols - s->cx)
        n = s->cols - s->cx;
    if (n <= 0)
        return;
    memmove(l->cells + s->cx + n, l->cells + s->cx,
            (size_t)(s->cols - s->cx - n) * sizeof(ukt_cell));
    fill(l->cells + s->cx, n, blank_cell(s));
    /* A wide character cut at the edge. */
    if (l->cells[s->cols - 1].attr & UKT_ATTR_WIDE)
        l->cells[s->cols - 1] = blank_cell(s);
    s->dirty = true;
}

static void delete_chars(ukt_screen *s, int n)
{
    line *l = L(s, s->cy);
    if (n > s->cols - s->cx)
        n = s->cols - s->cx;
    if (n <= 0)
        return;
    if (l->cells[s->cx].attr & UKT_ATTR_WIDE_TAIL && s->cx > 0)
        l->cells[s->cx - 1] = blank_cell(s);
    memmove(l->cells + s->cx, l->cells + s->cx + n,
            (size_t)(s->cols - s->cx - n) * sizeof(ukt_cell));
    fill(l->cells + s->cols - n, n, blank_cell(s));
    if (l->cells[s->cx].attr & UKT_ATTR_WIDE_TAIL)
        l->cells[s->cx] = blank_cell(s);
    s->dirty = true;
}

/* DEC special graphics for 0x5F..0x7E. */
static const uint16_t dec_graphics[32] = {
    0x00A0, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0,
    0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C,
    0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534,
    0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7,
};

static void put_char(ukt_screen *s, uint32_t cp)
{
    if (s->g[s->gl] == '0' && cp >= 0x5F && cp <= 0x7E)
        cp = dec_graphics[cp - 0x5F];
    int w = ukt_char_width(cp);
    if (w == 0) {
        /* A combining mark goes on the character before the cursor. */
        if (!uk_text_is_mark(cp))
            return;
        int x = s->pending ? s->cx : s->cx - 1;
        line *l = L(s, s->cy);
        if (x >= 0 && (l->cells[x].attr & UKT_ATTR_WIDE_TAIL) && x > 0)
            x--;
        if (x >= 0 && l->cells[x].ch && !l->cells[x].mark) {
            l->cells[x].mark = cp;
            s->dirty = true;
        }
        return;
    }
    if (s->pending && s->autowrap) {
        L(s, s->cy)->wrapped = true;
        index_down(s);
        s->cx = 0;
    }
    s->pending = false;
    if (w == 2 && s->cx == s->cols - 1) {
        if (s->autowrap) {
            erase(s, s->cy, s->cx, s->cols);
            L(s, s->cy)->wrapped = true;
            index_down(s);
            s->cx = 0;
        } else {
            s->cx = s->cols >= 2 ? s->cols - 2 : 0;
        }
    }
    if (w > s->cols)
        w = 1; /* a one-column screen */
    if (s->insert)
        insert_chars(s, w);
    line *l = L(s, s->cy);
    /* Overwriting half of a wide character blanks its other half. */
    if (l->cells[s->cx].attr & UKT_ATTR_WIDE_TAIL && s->cx > 0)
        l->cells[s->cx - 1] = blank_cell(s);
    int end = s->cx + w - 1;
    if (l->cells[end].attr & UKT_ATTR_WIDE && end + 1 < s->cols)
        l->cells[end + 1] = blank_cell(s);
    ukt_cell c = { cp, 0, s->pen.fg, s->pen.bg, s->pen.attr };
    if (w == 2) {
        c.attr |= UKT_ATTR_WIDE;
        l->cells[s->cx] = c;
        c.ch = 0;
        c.attr = (uint16_t)((c.attr & ~UKT_ATTR_WIDE) | UKT_ATTR_WIDE_TAIL);
        l->cells[s->cx + 1] = c;
    } else {
        l->cells[s->cx] = c;
    }
    s->last_char = cp;
    s->cx += w;
    if (s->cx >= s->cols) {
        s->cx = s->cols - 1;
        s->pending = s->autowrap;
    }
    s->dirty = true;
}

static void tab_forward(ukt_screen *s, int n)
{
    while (n-- > 0) {
        int x = s->cx + 1;
        while (x < s->cols - 1 && !s->tabs[x])
            x++;
        s->cx = x < s->cols ? x : s->cols - 1;
    }
    s->pending = false;
}

static void tab_back(ukt_screen *s, int n)
{
    while (n-- > 0 && s->cx > 0) {
        int x = s->cx - 1;
        while (x > 0 && !s->tabs[x])
            x--;
        s->cx = x;
    }
    s->pending = false;
}

/* ---- Saving the cursor; the alternate screen -------------------------------- */

static void save_cursor(ukt_screen *s)
{
    saved *v = s->alt ? &s->save_alt : &s->save_main;
    *v = (saved){ s->cx, s->cy, s->pen, { s->g[0], s->g[1] }, s->gl,
                  s->origin, s->pending };
}

static void restore_cursor(ukt_screen *s)
{
    saved *v = s->alt ? &s->save_alt : &s->save_main;
    s->cx = v->x < s->cols ? v->x : s->cols - 1;
    s->cy = v->y < s->rows ? v->y : s->rows - 1;
    s->pen = v->pen;
    s->g[0] = v->g[0];
    s->g[1] = v->g[1];
    s->gl = v->gl;
    s->origin = v->origin;
    s->pending = v->pending && s->cx == s->cols - 1;
    s->dirty = true;
}

static void use_alternate(ukt_screen *s, bool on, bool clear)
{
    if (on == s->alt)
        return;
    s->alt = on;
    s->grid = on ? s->alt_lines : s->main_lines;
    if (on && clear)
        for (int y = 0; y < s->rows; y++)
            line_clear(&s->alt_lines[y], blank_cell(s));
    s->dirty = true;
}

/* ---- Replies --------------------------------------------------------------- */

static void reply(ukt_screen *s, const char *fmt, int a, int b)
{
    char buf[64];
    int n = snprintf(buf, sizeof buf, fmt, a, b);
    if (s->cb.reply && n > 0 && n < (int)sizeof buf)
        s->cb.reply(s->cb.ud, buf, (size_t)n);
}

/* ---- Control sequences ------------------------------------------------------- */

static int P(const ukt_screen *s, int i, int def)
{
    return i < s->nparams && s->params[i] > 0 ? s->params[i] : def;
}

/* The raw parameter (0 when omitted). */
static int P0(const ukt_screen *s, int i)
{
    return i < s->nparams && s->params[i] > 0 ? s->params[i] : 0;
}

/* SGR 38/48: an extended color from params[*i + 1 ...]. */
static bool ext_color(const ukt_screen *s, int *i, uint32_t *out)
{
    int k = *i + 1;
    if (k >= s->nparams)
        return false;
    int kind = P0(s, k);
    if (kind == 5 && k + 1 < s->nparams) {
        *out = UKT_COLOR_INDEXED | (uint32_t)(P0(s, k + 1) & 0xFF);
        *i = k + 1;
        return true;
    }
    if (kind == 2) {
        /* 38;2;r;g;b, or 38:2:cs:r:g:b with a color space id. */
        int first = k + 1;
        if (s->colon[k + 1 < MAX_PARAMS ? k + 1 : k] && k + 4 < s->nparams &&
            s->colon[k + 4 < MAX_PARAMS ? k + 4 : k])
            first = k + 2;
        if (first + 2 >= s->nparams)
            return false;
        *out = UKT_COLOR_RGB | ((uint32_t)(P0(s, first) & 0xFF) << 16) |
               ((uint32_t)(P0(s, first + 1) & 0xFF) << 8) |
               (uint32_t)(P0(s, first + 2) & 0xFF);
        *i = first + 2;
        return true;
    }
    return false;
}

static void sgr(ukt_screen *s)
{
    if (s->nparams == 0) {
        s->pen = (pen){ UKT_COLOR_DEFAULT, UKT_COLOR_DEFAULT, 0 };
        return;
    }
    for (int i = 0; i < s->nparams; i++) {
        int p = P0(s, i);
        /* Colon sub-parameters belong to the one before (4:3 etc.). */
        if (s->colon[i] && i > 0)
            continue;
        uint32_t c;
        switch (p) {
        case 0: s->pen = (pen){ UKT_COLOR_DEFAULT, UKT_COLOR_DEFAULT, 0 };
                break;
        case 1: s->pen.attr |= UKT_ATTR_BOLD; break;
        case 2: s->pen.attr |= UKT_ATTR_FAINT; break;
        case 3: s->pen.attr |= UKT_ATTR_ITALIC; break;
        case 4:
            if (i + 1 < s->nparams && s->colon[i + 1] && P0(s, i + 1) == 0)
                s->pen.attr &= (uint16_t)~UKT_ATTR_UNDERLINE;
            else
                s->pen.attr |= UKT_ATTR_UNDERLINE;
            break;
        case 5: case 6: s->pen.attr |= UKT_ATTR_BLINK; break;
        case 7: s->pen.attr |= UKT_ATTR_REVERSE; break;
        case 8: s->pen.attr |= UKT_ATTR_INVISIBLE; break;
        case 9: s->pen.attr |= UKT_ATTR_STRIKE; break;
        case 21: s->pen.attr |= UKT_ATTR_UNDERLINE; break;
        case 22: s->pen.attr &= (uint16_t)~(UKT_ATTR_BOLD | UKT_ATTR_FAINT);
                 break;
        case 23: s->pen.attr &= (uint16_t)~UKT_ATTR_ITALIC; break;
        case 24: s->pen.attr &= (uint16_t)~UKT_ATTR_UNDERLINE; break;
        case 25: s->pen.attr &= (uint16_t)~UKT_ATTR_BLINK; break;
        case 27: s->pen.attr &= (uint16_t)~UKT_ATTR_REVERSE; break;
        case 28: s->pen.attr &= (uint16_t)~UKT_ATTR_INVISIBLE; break;
        case 29: s->pen.attr &= (uint16_t)~UKT_ATTR_STRIKE; break;
        case 38: if (ext_color(s, &i, &c)) s->pen.fg = c; break;
        case 39: s->pen.fg = UKT_COLOR_DEFAULT; break;
        case 48: if (ext_color(s, &i, &c)) s->pen.bg = c; break;
        case 49: s->pen.bg = UKT_COLOR_DEFAULT; break;
        default:
            if (p >= 30 && p <= 37)
                s->pen.fg = UKT_COLOR_INDEXED | (uint32_t)(p - 30);
            else if (p >= 40 && p <= 47)
                s->pen.bg = UKT_COLOR_INDEXED | (uint32_t)(p - 40);
            else if (p >= 90 && p <= 97)
                s->pen.fg = UKT_COLOR_INDEXED | (uint32_t)(p - 90 + 8);
            else if (p >= 100 && p <= 107)
                s->pen.bg = UKT_COLOR_INDEXED | (uint32_t)(p - 100 + 8);
            break;
        }
    }
}

static void set_mode(ukt_screen *s, bool on)
{
    for (int i = 0; i < s->nparams || i == 0; i++) {
        int p = P0(s, i);
        if (!s->priv) {
            if (p == 4)
                s->insert = on;
            else if (p == 20)
                s->newline = on;
            continue;
        }
        if (s->priv != '?')
            continue;
        switch (p) {
        case 1: s->cursor_keys = on; break;
        case 5: s->reverse = on; s->dirty = true; break;
        case 6: s->origin = on; move_to(s, 0, 0); break;
        case 7: s->autowrap = on; if (!on) s->pending = false; break;
        case 25: s->cursor_visible = on; s->dirty = true; break;
        case 47: use_alternate(s, on, false); break;
        case 1047:
            if (!on && s->alt)
                for (int y = 0; y < s->rows; y++)
                    line_clear(&s->alt_lines[y], blank_cell(s));
            use_alternate(s, on, false);
            break;
        case 1048: if (on) save_cursor(s); else restore_cursor(s); break;
        case 1049:
            if (on) {
                save_cursor(s);
                use_alternate(s, true, true);
                s->save_alt = s->save_main;
            } else {
                use_alternate(s, false, false);
                restore_cursor(s);
            }
            break;
        case 2004: s->bracketed = on; break;
        default: break; /* 3 (DECCOLM), 12, mouse modes: not handled */
        }
    }
}

static void csi_dispatch(ukt_screen *s, char f)
{
    if (s->inter == '!' && f == 'p') { /* DECSTR: soft reset */
        s->pen = (pen){ UKT_COLOR_DEFAULT, UKT_COLOR_DEFAULT, 0 };
        s->insert = s->origin = s->cursor_keys = s->keypad = false;
        s->autowrap = s->cursor_visible = true;
        s->top = 0;
        s->bottom = s->rows - 1;
        s->g[0] = s->g[1] = 'B';
        s->gl = 0;
        s->save_main.x = s->save_main.y = 0;
        return;
    }
    if (s->inter)
        return; /* DECSCUSR (SP q) and the like */
    if (s->priv == '>' && f == 'c') {
        reply(s, "\033[>1;10;0c", 0, 0);
        return;
    }
    if (s->priv && s->priv != '?')
        return;
    if (s->priv == '?' && f != 'h' && f != 'l' && f != 'J' && f != 'K' &&
        f != 'n')
        return;
    int n = P(s, 0, 1);
    switch (f) {
    case '@': insert_chars(s, n); break;
    case 'A': move_to(s, s->cx, s->cy - n - (s->origin ? s->top : 0)); break;
    case 'B': case 'e':
        move_to(s, s->cx, s->cy + n - (s->origin ? s->top : 0)); break;
    case 'C': case 'a':
        move_to(s, s->cx + n, s->cy - (s->origin ? s->top : 0)); break;
    case 'D': move_to(s, s->cx - n, s->cy - (s->origin ? s->top : 0)); break;
    case 'E': move_to(s, 0, s->cy + n - (s->origin ? s->top : 0)); break;
    case 'F': move_to(s, 0, s->cy - n - (s->origin ? s->top : 0)); break;
    case 'G': case '`':
        move_to(s, n - 1, s->cy - (s->origin ? s->top : 0)); break;
    case 'H': case 'f': move_to(s, P(s, 1, 1) - 1, n - 1); break;
    case 'I': tab_forward(s, n); break;
    case 'J': erase_display(s, P0(s, 0)); break;
    case 'K': {
        int m = P0(s, 0);
        erase(s, s->cy, m == 0 ? s->cx : 0, m == 1 ? s->cx + 1 : s->cols);
        if (m != 1)
            L(s, s->cy)->wrapped = false;
        break;
    }
    case 'L':
        if (s->cy >= s->top && s->cy <= s->bottom) {
            scroll_down(s, s->cy, s->bottom, n);
            s->cx = 0;
            s->pending = false;
        }
        break;
    case 'M':
        if (s->cy >= s->top && s->cy <= s->bottom) {
            /* Deleted lines never go to the scrollback. */
            scroll_up(s, s->cy, s->bottom, n, false);
            s->cx = 0;
            s->pending = false;
        }
        break;
    case 'P': delete_chars(s, n); break;
    case 'S': scroll_up(s, s->top, s->bottom, n, true); break;
    case 'T': if (s->nparams <= 1) scroll_down(s, s->top, s->bottom, n);
              break;
    case 'X': erase(s, s->cy, s->cx, s->cx + n); break;
    case 'Z': tab_back(s, n); break;
    case 'b':
        if (s->last_char)
            for (int i = 0; i < n && i < 65536; i++)
                put_char(s, s->last_char);
        break;
    case 'c': if (P0(s, 0) == 0) reply(s, "\033[?62;22c", 0, 0); break;
    case 'd':
        move_to(s, s->cx, n - 1); break;
    case 'g':
        if (P0(s, 0) == 0)
            s->tabs[s->cx] = false;
        else if (P0(s, 0) == 3)
            for (int x = 0; x < s->cols; x++)
                s->tabs[x] = false;
        break;
    case 'h': set_mode(s, true); break;
    case 'l': set_mode(s, false); break;
    case 'm': sgr(s); break;
    case 'n':
        if (P0(s, 0) == 5)
            reply(s, "\033[0n", 0, 0);
        else if (P0(s, 0) == 6)
            reply(s, s->priv == '?' ? "\033[?%d;%dR" : "\033[%d;%dR",
                  s->cy + 1 - (s->origin ? s->top : 0), s->cx + 1);
        break;
    case 'r': {
        int t = P(s, 0, 1) - 1, b = P(s, 1, s->rows) - 1;
        if (b >= s->rows)
            b = s->rows - 1;
        if (t < b) {
            s->top = t;
            s->bottom = b;
            move_to(s, 0, 0);
        }
        break;
    }
    case 's': save_cursor(s); break;
    case 'u': restore_cursor(s); break;
    default: break;
    }
}

static void esc_dispatch(ukt_screen *s, char f)
{
    if (s->esc_inter == '(' || s->esc_inter == ')') {
        s->g[s->esc_inter == ')'] = f == '0' ? '0' : 'B';
        return;
    }
    if (s->esc_inter == '#') {
        if (f == '8') /* DECALN: fill with E */
            for (int y = 0; y < s->rows; y++)
                for (int x = 0; x < s->cols; x++)
                    L(s, y)->cells[x] = (ukt_cell){ 'E', 0, 0, 0, 0 };
        s->dirty = true;
        return;
    }
    if (s->esc_inter)
        return;
    switch (f) {
    case '7': save_cursor(s); break;
    case '8': restore_cursor(s); break;
    case 'D': index_down(s); break;
    case 'E': index_down(s); s->cx = 0; s->pending = false; break;
    case 'H': s->tabs[s->cx] = true; break;
    case 'M': index_up(s); break;
    case 'c': ukt_screen_reset(s); break;
    case '=': s->keypad = true; break;
    case '>': s->keypad = false; break;
    default: break;
    }
}

static void osc_dispatch(ukt_screen *s)
{
    s->osc[s->osc_len < OSC_MAX ? s->osc_len : OSC_MAX - 1] = '\0';
    char *semi = strchr(s->osc, ';');
    if (!semi)
        return;
    *semi = '\0';
    int code = atoi(s->osc);
    const char *arg = semi + 1;
    if ((code == 0 || code == 2) && s->cb.title)
        s->cb.title(s->cb.ud, arg);
    if ((code == 10 || code == 11) && !strcmp(arg, "?") && s->cb.color &&
        s->cb.reply) {
        uint32_t c = s->cb.color(s->cb.ud, code);
        char buf[64];
        int r = (int)((c >> 16) & 0xFF), g = (int)((c >> 8) & 0xFF),
            b = (int)(c & 0xFF);
        int n = snprintf(buf, sizeof buf,
                         "\033]%d;rgb:%02x%02x/%02x%02x/%02x%02x\033\\", code,
                         r, r, g, g, b, b);
        if (n > 0 && n < (int)sizeof buf)
            s->cb.reply(s->cb.ud, buf, (size_t)n);
    }
}

/* ---- The parser --------------------------------------------------------------- */

static void control(ukt_screen *s, uint8_t c)
{
    switch (c) {
    case 0x07: if (s->cb.bell) s->cb.bell(s->cb.ud); break;
    case 0x08:
        if (s->cx > 0)
            s->cx--;
        s->pending = false;
        s->dirty = true;
        break;
    case 0x09: tab_forward(s, 1); s->dirty = true; break;
    case 0x0A: case 0x0B: case 0x0C:
        index_down(s);
        if (s->newline)
            s->cx = 0;
        s->pending = false;
        break;
    case 0x0D: s->cx = 0; s->pending = false; s->dirty = true; break;
    case 0x0E: s->gl = 1; break;
    case 0x0F: s->gl = 0; break;
    default: break;
    }
}

static void start_csi(ukt_screen *s)
{
    s->st = S_CSI;
    s->nparams = 0;
    s->priv = s->inter = 0;
    memset(s->params, 0, sizeof s->params);
    memset(s->colon, 0, sizeof s->colon);
}

static void feed_byte(ukt_screen *s, uint8_t c)
{
    /* CAN and SUB abort a sequence; ESC starts a new one (except inside
     * strings, where it may be the start of ST). */
    if (c == 0x18 || c == 0x1A) {
        s->st = S_GROUND;
        s->utf8_need = 0;
        return;
    }
    switch (s->st) {
    case S_GROUND:
        if (s->utf8_need) {
            if ((c & 0xC0) == 0x80) {
                s->utf8_cp = (s->utf8_cp << 6) | (c & 0x3F);
                if (--s->utf8_need == 0) {
                    uint32_t cp = s->utf8_cp;
                    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                        cp = 0xFFFD;
                    put_char(s, cp);
                }
                return;
            }
            s->utf8_need = 0;
            put_char(s, 0xFFFD);
        }
        if (c == 0x1B) {
            s->st = S_ESC;
            s->esc_inter = 0;
        } else if (c < 0x20 || c == 0x7F) {
            control(s, c);
        } else if (c < 0x80) {
            put_char(s, c);
        } else if (c >= 0xC2 && c <= 0xDF) {
            s->utf8_cp = c & 0x1F;
            s->utf8_need = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            s->utf8_cp = c & 0x0F;
            s->utf8_need = 2;
        } else if (c >= 0xF0 && c <= 0xF4) {
            s->utf8_cp = c & 0x07;
            s->utf8_need = 3;
        } else {
            put_char(s, 0xFFFD);
        }
        return;

    case S_ESC:
    case S_ESC_INT:
        if (c == 0x1B) {
            s->st = S_ESC;
            s->esc_inter = 0;
            return;
        }
        if (c < 0x20) {
            control(s, c);
            return;
        }
        if (c >= 0x20 && c <= 0x2F) {
            s->esc_inter = (char)c;
            s->st = S_ESC_INT;
            return;
        }
        if (s->st == S_ESC) {
            if (c == '[') {
                start_csi(s);
                return;
            }
            if (c == ']') {
                s->st = S_OSC;
                s->osc_len = 0;
                return;
            }
            if (c == 'P' || c == 'X' || c == '^' || c == '_') {
                s->st = S_STR;
                return;
            }
        }
        s->st = S_GROUND;
        esc_dispatch(s, (char)c);
        return;

    case S_CSI:
        if (c == 0x1B) {
            s->st = S_ESC;
            s->esc_inter = 0;
            return;
        }
        if (c < 0x20) {
            control(s, c);
            return;
        }
        if (c >= '0' && c <= '9') {
            if (s->nparams == 0)
                s->nparams = 1;
            int *p = &s->params[s->nparams - 1];
            if (*p < 100000)
                *p = *p * 10 + (c - '0');
            return;
        }
        if (c == ';' || c == ':') {
            if (s->nparams == 0)
                s->nparams = 1;
            if (s->nparams < MAX_PARAMS) {
                s->colon[s->nparams] = c == ':';
                s->params[s->nparams++] = 0;
            }
            return;
        }
        if (c >= '<' && c <= '?') {
            if (s->nparams == 0 && !s->priv)
                s->priv = (char)c;
            return;
        }
        if (c >= 0x20 && c <= 0x2F) {
            s->inter = (char)c;
            return;
        }
        s->st = S_GROUND;
        if (c >= 0x40 && c <= 0x7E)
            csi_dispatch(s, (char)c);
        return;

    case S_OSC:
        if (c == 0x07) {
            osc_dispatch(s);
            s->st = S_GROUND;
        } else if (c == 0x1B) {
            s->st = S_OSC_ESC;
        } else if (s->osc_len < OSC_MAX - 1) {
            s->osc[s->osc_len++] = (char)c;
        }
        return;
    case S_OSC_ESC:
        if (c == '\\')
            osc_dispatch(s);
        s->st = S_GROUND;
        if (c != '\\')
            feed_byte(s, c);
        return;

    case S_STR:
        if (c == 0x1B)
            s->st = S_STR_ESC;
        return;
    case S_STR_ESC:
        s->st = c == '\\' ? S_GROUND : S_STR;
        return;
    }
}

void ukt_screen_feed(ukt_screen *s, const char *bytes, size_t len)
{
    for (size_t i = 0; i < len; i++)
        feed_byte(s, (uint8_t)bytes[i]);
}

/* ---- Reading it back ----------------------------------------------------------- */

int ukt_screen_history(const ukt_screen *s) { return s->alt ? 0 : s->sb_n; }

static const line *line_at(const ukt_screen *s, int y)
{
    if (y >= 0)
        return y < s->rows ? &s->grid[y] : NULL;
    int h = ukt_screen_history(s);
    if (-y > h)
        return NULL;
    return &s->sb[(s->sb_head + s->sb_n + y) % s->sb_cap];
}

const ukt_cell *ukt_screen_line(const ukt_screen *s, int y, int *width)
{
    const line *l = line_at(s, y);
    if (width)
        *width = l ? l->width : 0;
    return l ? l->cells : NULL;
}

bool ukt_screen_line_wrapped(const ukt_screen *s, int y)
{
    const line *l = line_at(s, y);
    return l && l->wrapped;
}

void ukt_screen_cursor(const ukt_screen *s, int *x, int *y, bool *visible)
{
    if (x)
        *x = s->cx;
    if (y)
        *y = s->cy;
    if (visible)
        *visible = s->cursor_visible;
}

bool ukt_screen_reverse(const ukt_screen *s) { return s->reverse; }
bool ukt_screen_alternate(const ukt_screen *s) { return s->alt; }
bool ukt_screen_bracketed_paste(const ukt_screen *s) { return s->bracketed; }

bool ukt_screen_take_dirty(ukt_screen *s)
{
    bool d = s->dirty;
    s->dirty = false;
    return d;
}

int ukt_screen_take_scrolled(ukt_screen *s)
{
    int n = s->scrolled;
    s->scrolled = 0;
    return n;
}

typedef struct {
    char  *p;
    size_t len, cap;
    bool   failed;
} sbuf;

static void put(sbuf *b, const char *t, size_t n)
{
    if (b->failed)
        return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 256;
        while (cap < b->len + n + 1)
            cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p) {
            b->failed = true;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->len, t, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void put_cp(sbuf *b, uint32_t cp)
{
    char u[4];
    size_t n;
    if (cp < 0x80) {
        u[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        u[0] = (char)(0xC0 | (cp >> 6));
        u[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        u[0] = (char)(0xE0 | (cp >> 12));
        u[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        u[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        u[0] = (char)(0xF0 | (cp >> 18));
        u[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        u[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        u[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    put(b, u, n);
}

char *ukt_screen_text(const ukt_screen *s, int x0, int y0, int x1, int y1)
{
    sbuf b = { NULL, 0, 0, false };
    put(&b, "", 0);
    for (int y = y0; y <= y1; y++) {
        const line *l = line_at(s, y);
        if (!l)
            continue;
        int from = y == y0 ? x0 : 0, to = y == y1 ? x1 : l->width - 1;
        if (from < 0)
            from = 0;
        if (to >= l->width)
            to = l->width - 1;
        size_t start = b.len, keep = b.len;
        for (int x = from; x <= to; x++) {
            const ukt_cell *c = &l->cells[x];
            if (c->attr & UKT_ATTR_WIDE_TAIL)
                continue;
            put_cp(&b, c->ch ? c->ch : ' ');
            if (c->mark)
                put_cp(&b, c->mark);
            if (c->ch && c->ch != ' ')
                keep = b.len;
        }
        bool joins = y < y1 && l->wrapped && to == l->width - 1;
        if (!joins) {
            /* Trailing blanks go (but not ones before a wrap). */
            (void)start;
            b.len = keep;
            if (b.p)
                b.p[b.len] = '\0';
            if (y < y1)
                put(&b, "\n", 1);
        }
    }
    if (b.failed) {
        free(b.p);
        return NULL;
    }
    return b.p;
}

static bool is_delim(uint32_t ch)
{
    return ch == 0 || ch == ' ' || ch == '\t' ||
           (ch < 0x80 && strchr("\"'`()[]{}<>|;,", (int)ch));
}

void ukt_screen_word(const ukt_screen *s, int x, int y, int *x0, int *x1)
{
    const line *l = line_at(s, y);
    *x0 = *x1 = x;
    if (!l || x < 0 || x >= l->width)
        return;
    if (l->cells[x].attr & UKT_ATTR_WIDE_TAIL && x > 0)
        x--;
    bool d = is_delim(l->cells[x].ch);
    int a = x, z = x;
    while (a > 0 && (l->cells[a - 1].attr & UKT_ATTR_WIDE_TAIL ||
                     is_delim(l->cells[a - 1].ch) == d))
        a--;
    while (z + 1 < l->width && (l->cells[z + 1].attr & UKT_ATTR_WIDE_TAIL ||
                                is_delim(l->cells[z + 1].ch) == d))
        z++;
    *x0 = a;
    *x1 = z;
}

/* ---- Input ------------------------------------------------------------------- */

/* HID usages not named in lk_display.h. */
enum {
    HID_INSERT = 0x49,
    HID_F1 = 0x3A,
    HID_KP_ENTER = 0x58,
    HID_MINUS = 0x2D, HID_EQUAL, HID_LBRACKET, HID_RBRACKET, HID_BACKSLASH,
    HID_NONUS_HASH, HID_SEMICOLON, HID_APOSTROPHE, HID_GRAVE, HID_COMMA,
    HID_PERIOD, HID_SLASH
};

/* The character a key types on a US layout, for Alt+key (which brings
 * no text), or 0. */
static char us_char(uint32_t key, bool shift)
{
    static const char digits[] = "1234567890", sdigits[] = "!@#$%^&*()";
    static const char punct[] = "-=[]\\#;'`,./", spunct[] = "_+{}|~:\"~<>?";
    if (key >= 0x04 && key <= 0x1D)
        return (char)((shift ? 'A' : 'a') + (int)(key - 0x04));
    if (key >= 0x1E && key <= 0x27)
        return (shift ? sdigits : digits)[key - 0x1E];
    if (key >= HID_MINUS && key <= HID_SLASH)
        return (shift ? spunct : punct)[key - HID_MINUS];
    if (key == 0x2C)
        return ' ';
    return 0;
}

/* The control character Ctrl+key makes, or -1. */
static int ctrl_char(uint32_t key)
{
    if (key >= 0x04 && key <= 0x1D)
        return (int)(key - 0x04 + 1);
    switch (key) {
    case 0x2C: case 0x1F /* 2 */: return 0x00;
    case HID_LBRACKET: case 0x20 /* 3 */: return 0x1B;
    case HID_BACKSLASH: case 0x21 /* 4 */: return 0x1C;
    case HID_RBRACKET: case 0x22 /* 5 */: return 0x1D;
    case 0x23 /* 6 */: case HID_GRAVE: return 0x1E;
    case HID_MINUS: case HID_SLASH: case 0x24 /* 7 */: return 0x1F;
    case 0x25 /* 8 */: return 0x7F;
    default: return -1;
    }
}

size_t ukt_screen_key(const ukt_screen *s, uint32_t key, uint32_t mods,
                      bool backspace_del, char out[32])
{
    enum { SHIFT = 1, CTRL = 2, ALT = 4 }; /* as LK_MOD_* */
    bool shift = mods & SHIFT, ctrl = mods & CTRL, alt = mods & ALT;
    int m = 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0);
    size_t n = 0;
    char ss3 = s->cursor_keys ? 'O' : '[';
    char final = 0;
    int tilde = 0;
    switch (key) {
    case 0x52: final = 'A'; break; /* Up */
    case 0x51: final = 'B'; break; /* Down */
    case 0x4F: final = 'C'; break; /* Right */
    case 0x50: final = 'D'; break; /* Left */
    case 0x4A: final = 'H'; break; /* Home */
    case 0x4D: final = 'F'; break; /* End */
    case HID_INSERT: tilde = 2; break;
    case 0x4C: tilde = 3; break;   /* Delete */
    case 0x4B: tilde = 5; break;   /* Page Up */
    case 0x4E: tilde = 6; break;   /* Page Down */
    default:
        if (key >= HID_F1 && key <= HID_F1 + 3) {
            final = (char)('P' + (key - HID_F1));
            ss3 = 'O';
        } else if (key >= HID_F1 + 4 && key <= HID_F1 + 11) {
            static const int codes[] = { 15, 17, 18, 19, 20, 21, 23, 24 };
            tilde = codes[key - HID_F1 - 4];
        }
        break;
    }
    if (final) {
        if (m > 1)
            n = (size_t)snprintf(out, 32, "\033[1;%d%c", m, final);
        else
            n = (size_t)snprintf(out, 32, "\033%c%c", ss3, final);
        return n;
    }
    if (tilde) {
        if (m > 1)
            n = (size_t)snprintf(out, 32, "\033[%d;%d~", tilde, m);
        else
            n = (size_t)snprintf(out, 32, "\033[%d~", tilde);
        return n;
    }

    if (alt)
        out[n++] = '\033';
    switch (key) {
    case 0x28: case HID_KP_ENTER: /* Return */
        out[n++] = '\r';
        if (s->newline)
            out[n++] = '\n';
        return n;
    case 0x29: /* Escape */
        out[n++] = '\033';
        return n;
    case 0x2A: /* Backspace: Ctrl sends the other one */
        out[n++] = (backspace_del != ctrl) ? 0x7F : 0x08;
        return n;
    case 0x2B: /* Tab */
        if (shift) {
            memcpy(out + n, "\033[Z", 3);
            return n + 3;
        }
        out[n++] = '\t';
        return n;
    default:
        break;
    }
    if (ctrl) {
        int c = ctrl_char(key);
        if (c < 0)
            return 0;
        out[n++] = (char)c;
        return n;
    }
    if (alt) {
        char c = us_char(key, shift);
        if (!c)
            return 0;
        out[n++] = c;
        return n;
    }
    return 0; /* typed text comes as text */
}

char *ukt_screen_paste(const ukt_screen *s, const char *text, size_t *len)
{
    sbuf b = { NULL, 0, 0, false };
    put(&b, "", 0);
    if (s->bracketed)
        put(&b, "\033[200~", 6);
    for (const char *p = text; *p; p++) {
        if (*p == '\r' && p[1] == '\n')
            continue; /* CR LF: one CR */
        if (*p == '\n')
            put(&b, "\r", 1);
        else if (s->bracketed && *p == '\033')
            continue; /* no way out of the brackets */
        else
            put(&b, p, 1);
    }
    if (s->bracketed)
        put(&b, "\033[201~", 6);
    if (b.failed) {
        free(b.p);
        return NULL;
    }
    *len = b.len;
    return b.p;
}
