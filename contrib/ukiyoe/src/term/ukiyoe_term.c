/* SPDX-License-Identifier: MIT */
/*
 * ukiyoe_term.c - ukiyoe-term, the terminal.
 *
 *   ukiyoe-term [--display NAME] [--config PATH] [-fg COLOR] [-bg COLOR]
 *               [-cr COLOR] [--geometry COLSxROWS] [--title TITLE]
 *               [--login] [-e PROGRAM [ARGS...]]
 *   ukiyoe-term --check PATH
 *   ukiyoe-term [--display NAME] --selftest
 *
 * Each window runs a program (the user's shell unless -e names one) on
 * a pty of its own, and closes when the program ends. The screen, keys
 * and pty are ukt_screen.h and ukt_pty.h; this file is the window: it
 * draws the screen in the server's monospace face, scrolls back, selects
 * and copies, pastes, and reads the termrc settings (ukt_config.h).
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ukiyoe/lk.h"
#include "ukiyoe/lk_display.h"
#include "ukiyoe/lkw.h"
#include "ukt_config.h"
#include "ukt_pty.h"
#include "ukt_screen.h"

#ifndef UKIYOE_INSTALLED_TERMRC
#define UKIYOE_INSTALLED_TERMRC "/usr/local/share/ukiyoe/termrc"
#endif

#define PAD        3      /* pixels around the character cells */
#define READ_MAX   (256 * 1024) /* bytes read from a pty per wake */
#define FLASH_MS   120

enum {
    CMD_NEW = 1,
    CMD_CLOSE,
    CMD_COPY,
    CMD_PASTE,
    CMD_SELECT_ALL,
    CMD_CLEAR_SCROLLBACK,
    CMD_RELOAD,
    CMD_RESET
};
enum { MENU_SHELL = 1, MENU_EDIT, MENU_OPTIONS };

/* ---- Settings shared by every window -------------------------------------- */

typedef struct app_state app_state;
typedef struct term term;

struct app_state {
    lkw_app    *app;
    ukt_config  cfg;
    /* Where the settings came from, to read them again. */
    const char *config_path;     /* --config, else the user's termrc */
    char        user_path[UKT_PATH_MAX];
    /* Command-line colors win over the files, also after a reload. */
    bool        has_fg, has_bg, has_cr;
    uint32_t    fg, bg, cr;
    term       *terms;
    int         nterms;
    bool        selftest;
};

static void report(void *ud, const char *source, unsigned line, bool error,
                   const char *msg)
{
    (void)ud;
    if (line)
        fprintf(stderr, "%s:%u: %s: %s\n", source, line,
                error ? "error" : "warning", msg);
    else
        fprintf(stderr, "%s: %s: %s\n", source, error ? "error" : "warning",
                msg);
}

/* Defaults, the installed termrc, then the user's (or --config). */
static void load_settings(app_state *a)
{
    ukt_config_defaults(&a->cfg);
    ukt_config_load(&a->cfg, UKIYOE_INSTALLED_TERMRC, report, NULL);
    const char *user = a->config_path;
    if (!user && ukt_config_user_path(a->user_path, sizeof a->user_path))
        user = a->user_path;
    if (user && ukt_config_load(&a->cfg, user, report, NULL) < 0 &&
        a->config_path)
        fprintf(stderr, "ukiyoe-term: %s: %s\n", user, strerror(errno));
    if (a->has_fg)
        a->cfg.foreground = a->fg;
    if (a->has_bg)
        a->cfg.background = a->bg;
    if (a->has_cr)
        a->cfg.cursor = a->cr;
}

/* ---- One terminal window ---------------------------------------------------- */

struct term {
    app_state  *a;
    term       *next;
    lkw_window *win;
    lkw_widget *view, *bar;
    ukt_screen *scr;
    ukt_pty    *pty;
    lkw_watch   watch;
    int32_t     cw, ch;          /* cell size */
    int         scroll;          /* lines scrolled back; 0: the bottom */
    /* Selection, in screen line coordinates (negative: scrollback):
     * the anchor and the other end. */
    bool        selecting, has_sel;
    int         ax, ay, bx, by;
    int         sel_unit;        /* 1 characters, 2 words, 3 lines */
    uint32_t    last_click;
    int         clicks, click_x, click_y;
    /* Bytes for the program that it has not taken yet. */
    char       *out;
    size_t      out_len, out_cap;
    bool        flash;
    lkw_timer   flash_timer;
    bool        ended;           /* the program ended: closing */
    bool        backspace_del;   /* as the pty's erase character was set */
    char        title[256];
};

/* The view widget: the screen. */
typedef struct {
    lkw_widget base;
    term      *t;
    int        cols, rows;       /* as last laid out */
} view_widget;

static void term_close(term *t);

/* ---- Talking to the program ---------------------------------------------- */

static void flush_out(term *t)
{
    while (t->out_len && t->pty) {
        ssize_t n = write(ukt_pty_fd(t->pty), t->out, t->out_len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                t->out_len = 0; /* gone: the read side will notice */
            break;
        }
        memmove(t->out, t->out + n, t->out_len - (size_t)n);
        t->out_len -= (size_t)n;
    }
    if (t->pty && t->watch)
        lkw_watch_set_events(t->a->app, t->watch,
                             LKW_WATCH_READ |
                                 (t->out_len ? LKW_WATCH_WRITE : 0));
}

static void send_bytes(term *t, const char *b, size_t n)
{
    if (!t->pty || !n)
        return;
    if (t->out_len + n > t->out_cap) {
        size_t cap = t->out_cap ? t->out_cap : 1024;
        while (cap < t->out_len + n)
            cap *= 2;
        if (cap > (8u << 20))
            return; /* the program is not reading: drop it */
        char *o = realloc(t->out, cap);
        if (!o)
            return;
        t->out = o;
        t->out_cap = cap;
    }
    memcpy(t->out + t->out_len, b, n);
    t->out_len += n;
    flush_out(t);
}

static void on_reply(void *ud, const char *b, size_t n)
{
    send_bytes(ud, b, n);
}

static void on_title(void *ud, const char *title)
{
    term *t = ud;
    snprintf(t->title, sizeof t->title, "%s", *title ? title : "Terminal");
    lkw_window_set_title(t->win, t->title);
}

static void flash_off(void *ud)
{
    term *t = ud;
    t->flash = false;
    t->flash_timer = 0;
    lkw_widget_redraw(t->view);
}

static void on_bell(void *ud)
{
    term *t = ud;
    if (!t->a->cfg.visual_bell || t->flash)
        return;
    t->flash = true;
    t->flash_timer = lkw_timer_add(t->a->app, FLASH_MS, false, flash_off, t);
    lkw_widget_redraw(t->view);
}

static uint32_t on_color(void *ud, int which)
{
    term *t = ud;
    return which == 10 ? t->a->cfg.foreground : t->a->cfg.background;
}

/* ---- Scrolling ----------------------------------------------------------- */

static void update_bar(term *t)
{
    int rows;
    ukt_screen_size(t->scr, NULL, &rows);
    int h = ukt_screen_history(t->scr);
    if (t->scroll > h)
        t->scroll = h;
    lkw_scrollbar_set(t->bar, h - t->scroll, rows, h + rows);
}

static void scroll_to(term *t, int scroll)
{
    int h = ukt_screen_history(t->scr);
    scroll = scroll < 0 ? 0 : scroll > h ? h : scroll;
    if (scroll == t->scroll)
        return;
    t->scroll = scroll;
    update_bar(t);
    lkw_widget_redraw(t->view);
}

static void on_bar(lkw_widget *bar, void *ud)
{
    term *t = ud;
    t->scroll = ukt_screen_history(t->scr) - lkw_scrollbar_get(bar);
    lkw_widget_redraw(t->view);
}

/* After output: keep a scrolled-back view where it was, and the
 * selection on its text. */
static void after_output(term *t)
{
    int n = ukt_screen_take_scrolled(t->scr);
    if (n) {
        if (t->scroll)
            t->scroll += n;
        t->ay -= n;
        t->by -= n;
        if (t->has_sel && t->ay < -ukt_screen_history(t->scr) &&
            t->by < -ukt_screen_history(t->scr))
            t->has_sel = false;
    }
    if (ukt_screen_take_dirty(t->scr) || n) {
        update_bar(t);
        lkw_widget_redraw(t->view);
    }
}

static void on_pty(int fd, uint32_t rev, void *ud)
{
    term *t = ud;
    if (rev & LKW_WATCH_WRITE)
        flush_out(t);
    if (!(rev & LKW_WATCH_READ))
        return;
    char buf[8192];
    size_t total = 0;
    bool gone = false;
    while (total < READ_MAX) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n > 0) {
            ukt_screen_feed(t->scr, buf, (size_t)n);
            total += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        /* 0 or EIO: the program closed the terminal. */
        gone = n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
        break;
    }
    after_output(t);
    if (gone) {
        t->ended = true;
        lkw_watch_remove(t->a->app, t->watch);
        t->watch = 0;
        term_close(t);
    }
}

/* ---- Selection ------------------------------------------------------------- */

/* The selection's start and end, in reading order, with the unit
 * applied. */
static void sel_range(const term *t, int *x0, int *y0, int *x1, int *y1)
{
    int ax = t->ax, ay = t->ay, bx = t->bx, by = t->by;
    if (by < ay || (by == ay && bx < ax)) {
        int tx = ax, ty = ay;
        ax = bx, ay = by;
        bx = tx, by = ty;
    }
    if (t->sel_unit == 2) {
        int a0, a1, b0, b1;
        ukt_screen_word(t->scr, ax, ay, &a0, &a1);
        ukt_screen_word(t->scr, bx, by, &b0, &b1);
        ax = a0;
        bx = b1;
    } else if (t->sel_unit == 3) {
        int w;
        ax = 0;
        ukt_screen_line(t->scr, by, &w);
        bx = w - 1;
    }
    *x0 = ax, *y0 = ay, *x1 = bx, *y1 = by;
}

static bool selected(const term *t, int x, int y)
{
    if (!t->has_sel)
        return false;
    int x0, y0, x1, y1;
    sel_range(t, &x0, &y0, &x1, &y1);
    if (y < y0 || y > y1)
        return false;
    if (y == y0 && x < x0)
        return false;
    if (y == y1 && x > x1)
        return false;
    return true;
}

static char *selection_text(const term *t)
{
    if (!t->has_sel)
        return NULL;
    int x0, y0, x1, y1;
    sel_range(t, &x0, &y0, &x1, &y1);
    return ukt_screen_text(t->scr, x0, y0, x1, y1);
}

static void copy(term *t)
{
    char *s = selection_text(t);
    if (s && *s)
        lkw_clipboard_set(t->win, s);
    free(s);
}

static void paste_text(term *t, const char *text)
{
    size_t n;
    char *p = text ? ukt_screen_paste(t->scr, text, &n) : NULL;
    if (p) {
        send_bytes(t, p, n);
        scroll_to(t, 0);
    }
    free(p);
}

static void paste(term *t)
{
    char *s = lkw_clipboard_get(t->win);
    paste_text(t, s);
    free(s);
}

/* ---- Drawing ----------------------------------------------------------------- */

static uint32_t blend(uint32_t a, uint32_t b)
{
    return (((a >> 16 & 0xFF) + (b >> 16 & 0xFF)) / 2) << 16 |
           (((a >> 8 & 0xFF) + (b >> 8 & 0xFF)) / 2) << 8 |
           ((a & 0xFF) + (b & 0xFF)) / 2;
}

/* The colors a cell is drawn in. */
static void cell_colors(const term *t, const ukt_cell *c, bool sel,
                        bool cursor, uint32_t *fg, uint32_t *bg)
{
    const ukt_config *cf = &t->a->cfg;
    uint32_t f = c->fg;
    if (cf->bold_bright && (c->attr & UKT_ATTR_BOLD) &&
        UKT_COLOR_KIND(f) == UKT_COLOR_INDEXED && UKT_COLOR_VALUE(f) < 8)
        f += 8;
    uint32_t fc = ukt_config_rgb(cf, f, true);
    uint32_t bc = ukt_config_rgb(cf, c->bg, false);
    if ((c->attr & UKT_ATTR_BOLD) && cf->has_bold &&
        UKT_COLOR_KIND(f) == UKT_COLOR_DEFAULT)
        fc = cf->bold;
    bool rev = !!(c->attr & UKT_ATTR_REVERSE) != ukt_screen_reverse(t->scr);
    if (rev) {
        uint32_t x = fc;
        fc = bc;
        bc = x;
    }
    if (c->attr & UKT_ATTR_FAINT)
        fc = blend(fc, bc);
    if (c->attr & UKT_ATTR_INVISIBLE)
        fc = bc;
    if (sel) {
        fc = cf->selection_text;
        bc = cf->selection;
    }
    if (cursor) {
        fc = cf->cursor_text;
        bc = cf->cursor;
    }
    if (t->flash) {
        uint32_t x = fc;
        fc = bc;
        bc = x;
    }
    *fg = fc;
    *bg = bc;
}

static size_t put_utf8(char *o, uint32_t cp)
{
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Underline and strike-through for cells x0..x1-1 of a row at py. */
static void decorate(lk_ctx *ctx, const term *t, int32_t px, int32_t py,
                     int n, uint16_t attr, uint32_t color)
{
    if (attr & UKT_ATTR_UNDERLINE)
        lk_fill_rect(ctx, px, py + t->ch - 2, n * t->cw, 1, color);
    if (attr & UKT_ATTR_STRIKE)
        lk_fill_rect(ctx, px, py + t->ch / 2, n * t->cw, 1, color);
}

static void view_draw(lkw_widget *w, lkw_painter *p)
{
    view_widget *v = (view_widget *)w;
    term *t = v->t;
    lk_ctx *ctx = lkw_painter_ctx(p);
    const ukt_config *cf = &t->a->cfg;
    lkw_rect r = w->rect;
    uint32_t page = ukt_screen_reverse(t->scr) ? cf->foreground
                                               : cf->background;
    if (t->flash)
        page = ukt_screen_reverse(t->scr) ? cf->background : cf->foreground;
    lk_fill_rect(ctx, r.x, r.y, r.w, r.h, page);

    int cols, rows, cx, cy;
    bool cvis;
    ukt_screen_size(t->scr, &cols, &rows);
    ukt_screen_cursor(t->scr, &cx, &cy, &cvis);
    bool focused = lkw_window_has_focus(t->win);
    int32_t ox = r.x + PAD, oy = r.y + PAD;
    static char text[4 * 4096 + 8];

    for (int row = 0; row < rows; row++) {
        int y = row - t->scroll, width;
        const ukt_cell *cells = ukt_screen_line(t->scr, y, &width);
        if (!cells)
            continue;
        if (width > cols)
            width = cols;
        int32_t py = oy + row * t->ch;
        /* Backgrounds, in runs of one color. */
        for (int x = 0; x < width;) {
            uint32_t fg, bg;
            bool cur = focused && cvis && y == cy && x == cx && !t->scroll;
            cell_colors(t, &cells[x], selected(t, x, y), cur, &fg, &bg);
            int x1 = x + 1;
            for (; x1 < width; x1++) {
                uint32_t f2, b2;
                bool c2 = focused && cvis && y == cy && x1 == cx &&
                          !t->scroll;
                cell_colors(t, &cells[x1], selected(t, x1, y), c2, &f2, &b2);
                if (b2 != bg)
                    break;
            }
            if (bg != page)
                lk_fill_rect(ctx, ox + x * t->cw, py, (x1 - x) * t->cw, t->ch,
                             bg);
            x = x1;
        }
        /* Text, in runs of narrow characters of one color and face. */
        for (int x = 0; x < width;) {
            const ukt_cell *c = &cells[x];
            if (c->attr & UKT_ATTR_WIDE_TAIL) {
                x++;
                continue;
            }
            uint32_t fg, bg;
            bool cur = focused && cvis && y == cy && x == cx && !t->scroll;
            cell_colors(t, c, selected(t, x, y), cur, &fg, &bg);
            uint16_t deco = c->attr & (UKT_ATTR_UNDERLINE | UKT_ATTR_STRIKE);
            bool bold = c->attr & (UKT_ATTR_BOLD | UKT_ATTR_BLINK);
            bool single = (c->attr & UKT_ATTR_WIDE) || c->mark;
            int x1 = x;
            size_t len = 0;
            int lastink = -1;
            size_t lastlen = 0;
            for (; x1 < width; x1++) {
                const ukt_cell *d = &cells[x1];
                if (x1 > x) {
                    if (single || (d->attr & (UKT_ATTR_WIDE |
                                              UKT_ATTR_WIDE_TAIL)) ||
                        d->mark)
                        break;
                    uint32_t f2, b2;
                    bool c2 = focused && cvis && y == cy && x1 == cx &&
                              !t->scroll;
                    cell_colors(t, d, selected(t, x1, y), c2, &f2, &b2);
                    if (f2 != fg ||
                        (d->attr & (UKT_ATTR_UNDERLINE | UKT_ATTR_STRIKE)) !=
                            deco ||
                        !!(d->attr & (UKT_ATTR_BOLD | UKT_ATTR_BLINK)) != bold)
                        break;
                }
                uint32_t ch = d->ch ? d->ch : ' ';
                len += put_utf8(text + len, ch);
                if (d->mark)
                    len += put_utf8(text + len, d->mark);
                if (ch != ' ') {
                    lastink = x1;
                    lastlen = len;
                }
                if (single) {
                    x1++;
                    break;
                }
            }
            if (lastink >= 0) {
                lk_font(ctx, bold ? LK_FACE_MONO_BOLD : LK_FACE_MONO);
                lk_text(ctx, ox + x * t->cw, py, fg, text, lastlen);
            }
            if (deco)
                decorate(ctx, t, ox + x * t->cw, py, x1 - x, deco, fg);
            x = x1;
        }
        /* The cursor of an unfocused window: an outline. */
        if (!focused && cvis && y == cy && !t->scroll && cx < width) {
            int cwide = (cells[cx].attr & UKT_ATTR_WIDE) ? 2 : 1;
            lk_rect(ctx, ox + cx * t->cw, py, cwide * t->cw, t->ch,
                    cf->cursor);
        }
    }
    lk_font(ctx, LK_FACE_REGULAR);
}

/* ---- Layout: the window's size is the screen's -------------------------------- */

static void view_measure(lkw_widget *w, lkw_size *min, lkw_size *nat)
{
    view_widget *v = (view_widget *)w;
    term *t = v->t;
    int cols, rows;
    ukt_screen_size(t->scr, &cols, &rows);
    if (v->cols) /* the user's size once laid out; else the settings' */
        cols = v->cols, rows = v->rows;
    min->w = 2 * PAD + 10 * t->cw;
    min->h = 2 * PAD + 2 * t->ch;
    nat->w = 2 * PAD + cols * t->cw;
    nat->h = 2 * PAD + rows * t->ch;
}

static void view_layout(lkw_widget *w)
{
    view_widget *v = (view_widget *)w;
    term *t = v->t;
    int cols = (w->rect.w - 2 * PAD) / t->cw;
    int rows = (w->rect.h - 2 * PAD) / t->ch;
    if (cols < 2)
        cols = 2;
    if (rows < 1)
        rows = 1;
    int oc, orow;
    ukt_screen_size(t->scr, &oc, &orow);
    v->cols = cols;
    v->rows = rows;
    if (cols == oc && rows == orow)
        return;
    ukt_screen_resize(t->scr, cols, rows);
    if (t->pty)
        ukt_pty_resize(t->pty, cols, rows, cols * t->cw, rows * t->ch);
    after_output(t);
    update_bar(t);
}

/* ---- Input --------------------------------------------------------------------- */

static void cell_at(const term *t, int32_t px, int32_t py, int *x, int *y)
{
    const lkw_rect r = t->view->rect;
    int cols, rows;
    ukt_screen_size(t->scr, &cols, &rows);
    int cx = (px - r.x - PAD) / t->cw, cy = (py - r.y - PAD);
    cy = cy < 0 ? -1 : cy / t->ch;
    if (px - r.x - PAD < 0)
        cx = 0;
    cx = cx < 0 ? 0 : cx >= cols ? cols - 1 : cx;
    cy = cy < 0 ? 0 : cy >= rows ? rows - 1 : cy;
    *x = cx;
    *y = cy - t->scroll;
}

static void command(lkw_window *win, uint32_t id, void *ud);

static bool view_event(lkw_widget *w, const lkw_event *ev)
{
    view_widget *v = (view_widget *)w;
    term *t = v->t;
    char b[32];
    switch (ev->type) {
    case LKW_EV_KEY: {
        if (!ev->pressed)
            return true;
        uint32_t m = ev->mods & (LK_MOD_SHIFT | LK_MOD_CTRL | LK_MOD_ALT);
        int rows;
        ukt_screen_size(t->scr, NULL, &rows);
        /* Shift with the paging keys scrolls back. */
        if (m == LK_MOD_SHIFT) {
            if (ev->key == LK_KEY_PAGE_UP) {
                scroll_to(t, t->scroll + rows - 1);
                return true;
            }
            if (ev->key == LK_KEY_PAGE_DOWN) {
                scroll_to(t, t->scroll - (rows - 1));
                return true;
            }
            if (ev->key == LK_KEY_HOME) {
                scroll_to(t, ukt_screen_history(t->scr));
                return true;
            }
            if (ev->key == LK_KEY_END) {
                scroll_to(t, 0);
                return true;
            }
        }
        size_t n = ukt_screen_key(t->scr, ev->key, ev->mods,
                                  t->backspace_del, b);
        if (n) {
            send_bytes(t, b, n);
            scroll_to(t, 0);
        }
        return true; /* every key is the program's, Tab included */
    }
    case LKW_EV_TEXT:
        if (ev->text && *ev->text) {
            send_bytes(t, ev->text, strlen(ev->text));
            scroll_to(t, 0);
        }
        return true;
    case LKW_EV_POINTER_PRESS: {
        lkw_widget_focus(w);
        int x, y;
        cell_at(t, ev->x, ev->y, &x, &y);
        if (ev->button == LK_BUTTON_MIDDLE) {
            paste(t);
            return true;
        }
        if (ev->button == LK_BUTTON_RIGHT) {
            lkw_window_popup_menu(t->win, MENU_EDIT, ev->x, ev->y);
            return true;
        }
        if (ev->button != LK_BUTTON_LEFT)
            return true;
        /* Double and triple clicks select words and lines. */
        if (ev->time_ms - t->last_click < 400 && x == t->click_x &&
            y == t->click_y && t->clicks < 3)
            t->clicks++;
        else
            t->clicks = 1;
        t->last_click = ev->time_ms;
        t->click_x = x;
        t->click_y = y;
        t->sel_unit = t->clicks;
        t->ax = t->bx = x;
        t->ay = t->by = y;
        t->selecting = true;
        t->has_sel = t->clicks > 1;
        lkw_widget_redraw(w);
        return true;
    }
    case LKW_EV_POINTER_MOTION:
        if (t->selecting) {
            int x, y;
            cell_at(t, ev->x, ev->y, &x, &y);
            if (x != t->bx || y != t->by || !t->has_sel) {
                t->bx = x;
                t->by = y;
                t->has_sel = t->sel_unit > 1 || x != t->ax || y != t->ay;
                lkw_widget_redraw(w);
            }
        }
        return true;
    case LKW_EV_POINTER_RELEASE:
        if (t->selecting && ev->button == LK_BUTTON_LEFT) {
            t->selecting = false;
            /* As X terminals do: what is selected is copied. */
            if (t->has_sel)
                copy(t);
        }
        return true;
    case LKW_EV_SCROLL: {
        /* Three lines a notch. */
        int lines = ev->scroll_y * 3 / 120;
        if (!lines && ev->scroll_y)
            lines = ev->scroll_y > 0 ? 1 : -1;
        scroll_to(t, t->scroll - lines);
        return true;
    }
    case LKW_EV_FOCUS_IN:
    case LKW_EV_FOCUS_OUT:
        lkw_widget_redraw(w);
        return true;
    default:
        return false;
    }
}

static void view_destroy(lkw_widget *w) { (void)w; }

static const lkw_class view_class = {
    "terminal", sizeof(view_widget), view_destroy, view_measure,
    view_layout, view_draw, view_event, NULL
};

/* ---- Windows ---------------------------------------------------------------------- */

static void set_menus(term *t)
{
    lk_menus *m = lk_menus_create();
    if (!m)
        return;
    int shell = lk_menus_add_menu(m), edit = lk_menus_add_menu(m),
        opts = lk_menus_add_menu(m);
    const uint32_t cs = LK_MOD_CTRL | LK_MOD_SHIFT;
    lk_menus_add_item(m, 0, 0, "&Shell", 0, shell, 0, 0);
    lk_menus_add_item(m, 0, 0, "&Edit", 0, edit, 0, 0);
    lk_menus_add_item(m, 0, 0, "&Options", 0, opts, 0, 0);
    lk_menus_add_item(m, shell, CMD_NEW, "&New Window", 0, -1,
                      LK_KEY_A + ('n' - 'a'), cs);
    lk_menus_add_separator(m, shell);
    lk_menus_add_item(m, shell, CMD_CLOSE, "&Close", 0, -1,
                      LK_KEY_A + ('w' - 'a'), cs);
    lk_menus_add_item(m, edit, CMD_COPY, "&Copy", 0, -1,
                      LK_KEY_A + ('c' - 'a'), cs);
    lk_menus_add_item(m, edit, CMD_PASTE, "&Paste", 0, -1,
                      LK_KEY_A + ('v' - 'a'), cs);
    lk_menus_add_item(m, edit, CMD_SELECT_ALL, "Select &All", 0, -1,
                      LK_KEY_A + ('a' - 'a'), cs);
    lk_menus_add_separator(m, edit);
    lk_menus_add_item(m, edit, CMD_CLEAR_SCROLLBACK, "Clear &Scrollback", 0,
                      -1, 0, 0);
    lk_menus_add_item(m, opts, CMD_RELOAD, "&Reload Settings", 0, -1, 0, 0);
    lk_menus_add_item(m, opts, CMD_RESET, "Re&set Terminal", 0, -1, 0, 0);
    lkw_window_set_menus(t->win, m);
    lk_menus_destroy(m);
}

static void term_free(term *t)
{
    app_state *a = t->a;
    for (term **pp = &a->terms; *pp; pp = &(*pp)->next)
        if (*pp == t) {
            *pp = t->next;
            break;
        }
    a->nterms--;
    if (t->watch)
        lkw_watch_remove(a->app, t->watch);
    if (t->flash_timer)
        lkw_timer_remove(a->app, t->flash_timer);
    ukt_pty_close(t->pty);
    ukt_screen_free(t->scr);
    free(t->out);
    free(t);
}

/* Close the window (its program is hung up on). */
static void term_close(term *t)
{
    app_state *a = t->a;
    lkw_window *win = t->win;
    term_free(t);
    lkw_window_destroy(win);
    if (a->nterms == 0 && !a->selftest)
        lkw_app_quit(a->app);
}

static void on_close(lkw_window *win, void *ud)
{
    (void)win;
    term_close(ud);
}

static term *term_new(app_state *a, const char *const *argv, bool login);

static void apply_settings(term *t)
{
    ukt_screen_set_scrollback(t->scr, t->a->cfg.scrollback);
    update_bar(t);
    lkw_widget_redraw(t->view);
}

static void command(lkw_window *win, uint32_t id, void *ud)
{
    (void)win;
    term *t = ud;
    app_state *a = t->a;
    switch (id) {
    case CMD_NEW:
        term_new(a, NULL, a->cfg.login_shell);
        break;
    case CMD_CLOSE:
        term_close(t);
        break;
    case CMD_COPY:
        copy(t);
        break;
    case CMD_PASTE:
        paste(t);
        break;
    case CMD_SELECT_ALL: {
        int cols, rows;
        ukt_screen_size(t->scr, &cols, &rows);
        t->ax = 0;
        t->ay = -ukt_screen_history(t->scr);
        t->bx = cols - 1;
        t->by = rows - 1;
        t->sel_unit = 1;
        t->has_sel = true;
        copy(t);
        lkw_widget_redraw(t->view);
        break;
    }
    case CMD_CLEAR_SCROLLBACK:
        ukt_screen_clear_scrollback(t->scr);
        t->scroll = 0;
        t->has_sel = false;
        update_bar(t);
        lkw_widget_redraw(t->view);
        break;
    case CMD_RELOAD:
        load_settings(a);
        for (term *u = a->terms; u; u = u->next)
            apply_settings(u);
        break;
    case CMD_RESET:
        ukt_screen_reset(t->scr);
        t->has_sel = false;
        after_output(t);
        lkw_widget_redraw(t->view);
        break;
    default:
        break;
    }
}

/* Show why the program could not start, on the screen itself. */
static void show_error(term *t, const char *what, int err)
{
    char msg[512];
    snprintf(msg, sizeof msg, "\033[1mukiyoe-term: cannot run %s: %s\033[m\r\n",
             what, strerror(err));
    ukt_screen_feed(t->scr, msg, strlen(msg));
}

static term *term_new(app_state *a, const char *const *argv, bool login)
{
    lk_display *d = lkw_app_display(a->app);
    int32_t cw, ch;
    if (lk_mono_cell(d, &cw, &ch) < 0) {
        fprintf(stderr, "ukiyoe-term: the server has no monospace font "
                        "(it is older than this program)\n");
        return NULL;
    }
    term *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    t->a = a;
    t->cw = cw;
    t->ch = ch;
    t->backspace_del = a->cfg.backspace_del;
    snprintf(t->title, sizeof t->title, "%s", "Terminal");
    ukt_callbacks cb = { t, on_reply, on_title, on_bell, on_color };
    t->scr = ukt_screen_new(a->cfg.columns, a->cfg.rows, a->cfg.scrollback,
                            &cb);
    t->win = t->scr ? lkw_window_create(a->app, t->title, 0, 0, NULL) : NULL;
    if (!t->win) {
        ukt_screen_free(t->scr);
        free(t);
        return NULL;
    }
    t->next = a->terms;
    a->terms = t;
    a->nterms++;

    lkw_widget *root = lkw_window_root(t->win);
    lkw_widget *box = lkw_hbox_new(root, 0);
    lkw_widget_set_stretch(box, 1, 1);
    view_widget *v = (view_widget *)lkw_widget_new(&view_class, box);
    v->t = t;
    t->view = &v->base;
    t->view->focusable = true;
    lkw_widget_set_stretch(t->view, 1, 1);
    t->bar = lkw_scrollbar_new(box, true, on_bar, t);
    t->bar->focusable = false;
    lkw_scrollbar_set_step(t->bar, 1);
    lkw_window_set_limits(t->win, 0, 0, cw, ch);
    lkw_window_on_close(t->win, on_close, t);
    lkw_window_on_menu(t->win, command, t);
    /* F10 and Alt+S, E, O are the program's (mc, readline, Emacs). */
    lkw_window_set_menu_keys_to_client(t->win, true);
    set_menus(t);
    lkw_widget_focus(t->view);
    update_bar(t);

    /* The program. */
    const char *shell_argv[2] = { a->cfg.shell, NULL };
    const char *const *prog = argv ? argv : a->cfg.shell[0] ? shell_argv
                                                             : NULL;
    char display_var[UKT_PATH_MAX + 32], cols_var[32];
    const char *env[3] = { NULL, NULL, NULL };
    int ne = 0;
    const char *disp = getenv("UKIYOE_DISPLAY");
    if (disp) {
        snprintf(display_var, sizeof display_var, "UKIYOE_DISPLAY=%s", disp);
        env[ne++] = display_var;
    }
    snprintf(cols_var, sizeof cols_var, "COLORTERM=%s", "truecolor");
    env[ne++] = cols_var;
    ukt_pty_spec spec = { prog, login, a->cfg.term, env, NULL,
                          a->cfg.columns, a->cfg.rows,
                          a->cfg.columns * cw, a->cfg.rows * ch,
                          a->cfg.backspace_del ? 0x7F : 0x08 };
    t->pty = ukt_pty_spawn(&spec);
    if (!t->pty) {
        show_error(t, prog ? prog[0] : "the shell", errno);
    } else {
        t->watch = lkw_watch_add(a->app, ukt_pty_fd(t->pty), LKW_WATCH_READ,
                                 on_pty, t);
        if (!t->watch) {
            ukt_pty_close(t->pty);
            t->pty = NULL;
            show_error(t, prog ? prog[0] : "the shell", ENOMEM);
        }
    }
    return t;
}

/* ---- Self-test ---------------------------------------------------------------------- */

static bool wait_for(app_state *a, term *t, const char *text, int ms)
{
    for (int i = 0; i < ms / 20; i++) {
        int cols, rows;
        ukt_screen_size(t->scr, &cols, &rows);
        char *s = ukt_screen_text(t->scr, 0, -ukt_screen_history(t->scr),
                                  cols - 1, rows - 1);
        bool found = s && strstr(s, text);
        free(s);
        if (found)
            return true;
        if (lkw_app_step(a->app, 20) < 0)
            return false;
    }
    int cols, rows;
    ukt_screen_size(t->scr, &cols, &rows);
    char *all = ukt_screen_text(t->scr, 0, -ukt_screen_history(t->scr),
                                cols - 1, rows - 1);
    fprintf(stderr, "ukiyoe-term: selftest: no \"%s\" on the %dx%d "
            "screen:\n%s\n", text, cols, rows, all ? all : "");
    free(all);
    return false;
}

static void pump(app_state *a, int n)
{
    for (int i = 0; i < n && lkw_app_step(a->app, 10) > 0; i++) {
    }
}

/* A list command: does the rendered list hold one with these words? */
static bool list_has(const void *list, size_t len, uint16_t op,
                     const uint32_t *words, int nwords, int from)
{
    const uint8_t *b = list;
    for (size_t off = 16; off + 4 <= len;) {
        uint16_t o, size;
        memcpy(&o, b + off, 2);
        memcpy(&size, b + off + 2, 2);
        if (size < 4)
            return false;
        if (o == op && off + 4 + 4 * (size_t)(from + nwords) <= len) {
            bool same = true;
            for (int i = 0; i < nwords && same; i++) {
                uint32_t wd;
                memcpy(&wd, b + off + 4 + 4 * (size_t)(from + i), 4);
                same = wd == words[i];
            }
            if (same)
                return true;
        }
        off += size;
    }
    return false;
}

#define ST_CHECK(c)                                                       \
    do {                                                                   \
        if (!(c)) {                                                        \
            fprintf(stderr, "ukiyoe-term: selftest: line %d: %s\n",        \
                    __LINE__, #c);                                         \
            ok = false;                                                    \
        }                                                                  \
    } while (0)

enum { OP_FILL_RECT = 5, OP_TEXT = 11, OP_FONT = 14 };

static bool selftest(app_state *a, const char *tmpdir)
{
    bool ok = true;
    a->cfg.background = 0x102030;
    a->cfg.foreground = 0xE0D0C0;
    a->cfg.columns = 40;
    a->cfg.rows = 10;
    const char *argv[] = {
        "/bin/sh", "-c",
        "printf '\\033]2;st-title\\007'; stty size; echo \"T=$TERM\"; "
        "printf '\\033[31mred\\033[0m\\n'; read line; echo \"got:$line\"; "
        "read x; stty size; read y; printf 'bye\\a'; read z",
        NULL
    };
    term *t = term_new(a, argv, false);
    if (!t)
        return false;
    ST_CHECK(t->pty != NULL);
    ST_CHECK(wait_for(a, t, "T=xterm-256color", 3000));
    ST_CHECK(wait_for(a, t, "10 40", 1000));
    ST_CHECK(!strcmp(lkw_window_title(t->win), "st-title"));

    /* Drawn in the monospace face, in the settings' colors. */
    size_t len;
    const void *list = lkw_window_render(t->win, &len);
    uint32_t mono = LK_FACE_MONO, bg = 0x102030, red = a->cfg.palette[1];
    ST_CHECK(list && list_has(list, len, OP_FONT, &mono, 1, 0));
    ST_CHECK(list && list_has(list, len, OP_FILL_RECT, &bg, 1, 4));
    ST_CHECK(list && list_has(list, len, OP_TEXT, &red, 1, 2));

    /* Typing reaches the program through the line discipline. */
    lk_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = LK_EVENT_TEXT;
    snprintf(ev.text, sizeof ev.text, "%s", "abc");
    lkw_window_dispatch(t->win, &ev);
    memset(&ev, 0, sizeof ev);
    ev.type = LK_EVENT_KEY;
    ev.pressed = true;
    ev.key = LK_KEY_BACKSPACE;
    lkw_window_dispatch(t->win, &ev);
    ev.key = LK_KEY_RETURN;
    lkw_window_dispatch(t->win, &ev);
    ST_CHECK(wait_for(a, t, "got:ab", 3000));

    /* A bigger window: the program is told. */
    /* The server resizes the window to fixed size hints, as a user's
     * drag would, and its CONFIGURE reaches the screen and the pty. (A
     * client-side lkw_window_resize would be undone by the server's own
     * size.) Ask only once the new size has arrived. */
    int32_t nw = 2 * PAD + 60 * t->cw + t->bar->rect.w, nh = 2 * PAD + 12 * t->ch;
    ST_CHECK(lk_window_set_size_hints(lkw_window_lk(t->win), nw, nh, nw, nh,
                                      0, 0) == LK_OK);
    for (int i = 0; i < 150; i++) {
        int c, r;
        ukt_screen_size(t->scr, &c, &r);
        if (c == 60 && r == 12)
            break;
        if (lkw_app_step(a->app, 20) < 0)
            return false;
    }
    lkw_window_dispatch(t->win, &ev); /* Return */
    ST_CHECK(wait_for(a, t, "12 60", 3000));

    /* Selecting the word "red" with a double click. */
    int cols, rows;
    ukt_screen_size(t->scr, &cols, &rows);
    int ry = -1;
    for (int y = 0; y < rows && ry < 0; y++) {
        int w;
        const ukt_cell *c = ukt_screen_line(t->scr, y, &w);
        if (c && w > 2 && c[0].ch == 'r' && c[1].ch == 'e')
            ry = y;
    }
    ST_CHECK(ry >= 0);
    lkw_event pe;
    memset(&pe, 0, sizeof pe);
    pe.type = LKW_EV_POINTER_PRESS;
    pe.button = LK_BUTTON_LEFT;
    pe.x = t->view->rect.x + PAD + t->cw + 1;
    pe.y = t->view->rect.y + PAD + ry * t->ch + 1;
    pe.time_ms = 1000;
    view_event(t->view, &pe);
    pe.type = LKW_EV_POINTER_RELEASE;
    view_event(t->view, &pe);
    pe.type = LKW_EV_POINTER_PRESS;
    pe.time_ms = 1100;
    view_event(t->view, &pe);
    char *sel = selection_text(t);
    ST_CHECK(sel && !strcmp(sel, "red"));
    free(sel);

    /* New settings from a file, as Reload Settings reads them. */
    char path[UKT_PATH_MAX];
    snprintf(path, sizeof path, "%s/termrc", tmpdir);
    FILE *f = fopen(path, "w");
    ST_CHECK(f != NULL);
    if (f) {
        fputs("background #405060\nscrollback 5\n", f);
        fclose(f);
    }
    a->config_path = path;
    command(t->win, CMD_RELOAD, t);
    list = lkw_window_render(t->win, &len);
    bg = 0x405060;
    ST_CHECK(list && list_has(list, len, OP_FILL_RECT, &bg, 1, 4));
    unlink(path);

    /* The bell flashes. */
    lkw_window_dispatch(t->win, &ev); /* Return: "bye" and BEL */
    ST_CHECK(wait_for(a, t, "bye", 3000));
    ST_CHECK(t->flash);
    pump(a, 30);
    ST_CHECK(!t->flash);

    /* The program ends: the window closes. */
    lkw_window_dispatch(t->win, &ev);
    for (int i = 0; i < 150 && a->nterms; i++)
        lkw_app_step(a->app, 20);
    ST_CHECK(a->nterms == 0);
    return ok;
}

/* ---- Main ------------------------------------------------------------------------------ */

static int usage(void)
{
    fprintf(stderr,
            "usage: ukiyoe-term [--display NAME] [--config PATH] [-fg COLOR] "
            "[-bg COLOR]\n"
            "                   [-cr COLOR] [--geometry COLSxROWS] "
            "[--title TITLE] [--login]\n"
            "                   [-e PROGRAM [ARGS...]]\n"
            "       ukiyoe-term --check PATH\n"
            "       ukiyoe-term [--display NAME] --selftest\n");
    return 2;
}

static bool color_arg(const char *s, uint32_t *rgb)
{
    if (ukt_parse_color(s, rgb))
        return true;
    fprintf(stderr, "ukiyoe-term: not a color: %s\n", s);
    return false;
}

int main(int argc, char **argv)
{
    static app_state a;
    const char *display = NULL, *title = NULL, *check = NULL;
    const char *const *prog = NULL;
    int cols = 0, rows = 0;
    bool login = false, login_set = false;
    for (int i = 1; i < argc; i++) {
        const char *o = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(o, "-e") && v) {
            prog = (const char *const *)&argv[i + 1];
            break;
        } else if (!strcmp(o, "--display") && v) {
            display = v, i++;
        } else if (!strcmp(o, "--config") && v) {
            a.config_path = v, i++;
        } else if (!strcmp(o, "--check") && v) {
            check = v, i++;
        } else if ((!strcmp(o, "-fg") || !strcmp(o, "--foreground")) && v) {
            if (!color_arg(v, &a.fg))
                return 2;
            a.has_fg = true, i++;
        } else if ((!strcmp(o, "-bg") || !strcmp(o, "--background")) && v) {
            if (!color_arg(v, &a.bg))
                return 2;
            a.has_bg = true, i++;
        } else if ((!strcmp(o, "-cr") || !strcmp(o, "--cursor")) && v) {
            if (!color_arg(v, &a.cr))
                return 2;
            a.has_cr = true, i++;
        } else if (!strcmp(o, "--geometry") && v) {
            char x;
            if (sscanf(v, "%d%c%d", &cols, &x, &rows) != 3 || x != 'x' ||
                cols < 2 || rows < 1 || cols > 500 || rows > 500)
                return usage();
            i++;
        } else if (!strcmp(o, "--title") && v) {
            title = v, i++;
        } else if (!strcmp(o, "--login")) {
            login = login_set = true;
        } else if (!strcmp(o, "--pty-method") && v) {
            if (ukt_pty_use_method(v) < 0) {
                fprintf(stderr, "ukiyoe-term: no pty method %s\n", v);
                return 2;
            }
            i++;
        } else if (!strcmp(o, "--selftest")) {
            a.selftest = true;
        } else {
            return usage();
        }
    }
    if (check) {
        ukt_config c;
        ukt_config_defaults(&c);
        int e = ukt_config_load(&c, check, report, NULL);
        if (e < 0) {
            fprintf(stderr, "%s: error: %s\n", check, strerror(errno));
            return 1;
        }
        if (e == 0)
            printf("%s: ok\n", check);
        return e ? 1 : 0;
    }

    signal(SIGPIPE, SIG_IGN);
    load_settings(&a);
    if (cols)
        a.cfg.columns = cols, a.cfg.rows = rows;
    if (login_set)
        a.cfg.login_shell = login;
    a.app = lkw_app_create(display, "ukiyoe-term");
    if (!a.app) {
        fprintf(stderr, "ukiyoe-term: cannot connect to the server\n");
        return 1;
    }
    int rc = 0;
    if (a.selftest) {
        char tmp[] = "/tmp/ukiyoe-term-XXXXXX";
        bool ok = mkdtemp(tmp) && selftest(&a, tmp);
        rmdir(tmp);
        printf("ukiyoe-term: selftest %s\n", ok ? "ok" : "FAILED");
        rc = ok ? 0 : 1;
    } else {
        term *t = term_new(&a, prog, a.cfg.login_shell);
        if (!t) {
            rc = 1;
        } else {
            if (title) {
                snprintf(t->title, sizeof t->title, "%s", title);
                lkw_window_set_title(t->win, title);
            } else if (prog) {
                const char *base = strrchr(prog[0], '/');
                snprintf(t->title, sizeof t->title, "%s",
                         base ? base + 1 : prog[0]);
                lkw_window_set_title(t->win, t->title);
            }
            if (lkw_app_run(a.app) < 0) {
                fprintf(stderr, "ukiyoe-term: connection lost\n");
                rc = 1;
            }
        }
    }
    while (a.terms)
        term_free(a.terms);
    lkw_app_destroy(a.app);
    return rc;
}
