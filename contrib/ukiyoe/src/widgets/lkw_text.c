/* SPDX-License-Identifier: MIT */
/*
 * lkw_text.c - the single-line text field: caret and selection by mouse
 * and keyboard, the clipboard, horizontal scrolling, password mode, a
 * length limit and input method composition (preedit).
 *
 * Positions are byte offsets into the UTF-8 text, always on a character
 * boundary. The caret moves by clusters: a character with the combining
 * marks that follow it.
 */
#include <stdlib.h>
#include <string.h>

#include "lkw_internal.h"

#define TF_PAD       4      /* text inset from the field's edge */
#define TF_BYTES_MAX 4000   /* fits one display-list text command */
#define BLINK_MS     530
#define DCLICK_MS    400
#define BULLET       "\xE2\x80\xA2"

enum { KEY_A = 0x04, KEY_C = 0x06, KEY_V = 0x19, KEY_X = 0x1B, KEY_KP_ENTER = 0x58 };

typedef struct {
    lkw_widget   base;
    char        *buf;           /* NUL terminated */
    size_t       len, cap;
    size_t       caret, anchor; /* selection: [min, max) of the two */
    int32_t      scroll;        /* pixels hidden on the left */
    bool         password, editable;
    int32_t      max_chars;     /* 0 = no limit */
    char        *pre;           /* preedit, or NULL */
    int32_t      pre_cursor;    /* byte offset in pre, -1 = none */
    /* Mouse */
    bool         dragging;
    int          mode;          /* 1 characters, 2 words, 3 everything */
    size_t       word_lo, word_hi;
    uint64_t     last_click;
    int32_t      last_x, last_y;
    int          clicks;
    /* Caret blink */
    lkw_app     *blink_app;
    lkw_timer    blink;
    bool         caret_on;
    lkw_callback change_fn, act_fn;
    void        *change_ud, *act_ud;
    /* lkw__text_field_filter: sees every event first. */
    bool       (*filter)(lkw_widget *w, const lkw_event *ev, void *ud);
    void        *filter_ud;
} field;

static size_t min_sz(size_t a, size_t b) { return a < b ? a : b; }
static size_t max_sz(size_t a, size_t b) { return a > b ? a : b; }

/* ---- UTF-8 ------------------------------------------------------------------------ */

/* Shared helpers (lkw_utf8.c). */
#define cont(c)                 lkw__utf8_cont(c)
#define next_cp(s, len, i)      lkw__utf8_next(s, len, i)
#define prev_cp(s, i)           lkw__utf8_prev(s, i)
#define decode(s, len, i)       lkw__utf8_decode(s, len, i)
#define is_mark(c)              lkw__is_mark(c)
#define word_char(c)            lkw__word_char(c)
#define clean(in, n, out)       lkw__clean_text(in, n, out, false)

static size_t next_cluster(const field *f, size_t i)
{
    i = next_cp(f->buf, f->len, i);
    while (i < f->len && is_mark(decode(f->buf, f->len, i)))
        i = next_cp(f->buf, f->len, i);
    return i;
}

static size_t prev_cluster(const field *f, size_t i)
{
    i = prev_cp(f->buf, i);
    while (i > 0 && is_mark(decode(f->buf, f->len, i)))
        i = prev_cp(f->buf, i);
    return i;
}

static bool word_at_pos(const field *f, size_t i)
{
    return i < f->len && word_char(decode(f->buf, f->len, i));
}

static size_t word_left(const field *f, size_t i)
{
    while (i > 0 && !word_at_pos(f, prev_cluster(f, i)))
        i = prev_cluster(f, i);
    while (i > 0 && word_at_pos(f, prev_cluster(f, i)))
        i = prev_cluster(f, i);
    return i;
}

static size_t word_right(const field *f, size_t i)
{
    while (i < f->len && !word_at_pos(f, i))
        i = next_cluster(f, i);
    while (i < f->len && word_at_pos(f, i))
        i = next_cluster(f, i);
    return i;
}

/* The word (or run of other characters) around position i. */
static void word_around(const field *f, size_t i, size_t *lo, size_t *hi)
{
    if (i >= f->len && i > 0)
        i = prev_cluster(f, i);
    bool w = word_at_pos(f, i);
    size_t a = i, b = i;
    while (a > 0 && word_at_pos(f, prev_cluster(f, a)) == w)
        a = prev_cluster(f, a);
    while (b < f->len && word_at_pos(f, b) == w)
        b = next_cluster(f, b);
    *lo = a;
    *hi = b;
}

static int32_t count_chars(const char *s, size_t len)
{
    int32_t n = 0;
    for (size_t i = 0; i < len; i++)
        n += !cont((unsigned char)s[i]);
    return n;
}

/* ---- Display text ---------------------------------------------------------------- */

/* What is drawn: the text (or one bullet per cluster in password mode)
 * with the preedit at the caret. */
typedef struct {
    char   s[TF_BYTES_MAX * 3 + 512];
    size_t len;
    size_t caret;        /* caret position in s */
    size_t pre0, pre1;   /* preedit range in s */
} display;

/* Display offset of text position pos (no preedit). */
static size_t disp_of(const field *f, size_t pos)
{
    if (!f->password)
        return pos;
    size_t n = 0;
    for (size_t i = 0; i < pos; i = next_cluster(f, i))
        n += 3;
    return n;
}

static void disp_append(display *d, const field *f, size_t from, size_t to)
{
    if (!f->password) {
        memcpy(d->s + d->len, f->buf + from, to - from);
        d->len += to - from;
        return;
    }
    for (size_t i = from; i < to; i = next_cluster(f, i)) {
        memcpy(d->s + d->len, BULLET, 3);
        d->len += 3;
    }
}

static void build_display(const field *f, display *d)
{
    d->len = 0;
    disp_append(d, f, 0, f->caret);
    d->pre0 = d->pre1 = d->caret = d->len;
    if (f->pre) {
        size_t n = strlen(f->pre);
        memcpy(d->s + d->len, f->pre, n);
        d->len += n;
        d->pre1 = d->len;
        d->caret = d->pre0 + (f->pre_cursor >= 0 ? min_sz((size_t)f->pre_cursor, n) : n);
    }
    disp_append(d, f, f->caret, f->len);
    d->s[d->len] = '\0';
}

static int32_t width(const field *f, const char *s, size_t n)
{
    lk_display *dp = lkw_widget_display(&f->base);
    int32_t w = dp ? lk_text_width_sized(dp, LK_FACE_REGULAR,
                                         lkw_widget_font_size(&f->base), s, n)
                   : -1;
    return w >= 0 ? w : (int32_t)count_chars(s, n) * 8;
}

/* Where the glyph at byte n of the display text starts: the prefix's
 * width, less the kerning the prefix's last glyph gets from the next one
 * (layout adds pair kerning before the right-hand glyph). */
static int32_t x_at(const field *f, const display *d, size_t n)
{
    if (n >= d->len)
        return width(f, d->s, d->len);
    size_t m = lkw__utf8_next(d->s, d->len, n);
    while (m < d->len && is_mark(lkw__utf8_decode(d->s, d->len, m)))
        m = lkw__utf8_next(d->s, d->len, m);
    return width(f, d->s, m) - width(f, d->s + n, m - n);
}

static lkw_rect text_area(const field *f)
{
    lkw_rect r = f->base.rect;
    return (lkw_rect){ r.x + TF_PAD, r.y, r.w - 2 * TF_PAD > 0 ? r.w - 2 * TF_PAD : 0,
                       r.h };
}

/* Keep the caret in view, and no empty space at the right that text
 * could fill. */
static void fix_scroll(field *f, const display *d)
{
    int32_t area = text_area(f).w;
    int32_t cx = x_at(f, d, d->caret), total = width(f, d->s, d->len);
    if (cx - f->scroll > area - 1)
        f->scroll = cx - area + 1;
    if (total - f->scroll < area - 1)
        f->scroll = total - area + 1;
    if (cx < f->scroll)
        f->scroll = cx;
    if (f->scroll < 0)
        f->scroll = 0;
}

/* The text position nearest to window x. */
static size_t pos_at(field *f, int32_t x)
{
    display *d = malloc(sizeof *d);
    if (!d)
        return f->caret;
    char *saved_pre = f->pre;
    f->pre = NULL; /* hit testing ignores composition */
    build_display(f, d);
    f->pre = saved_pre;
    int32_t rel = x - (text_area(f).x - f->scroll);
    size_t best = 0;
    int32_t best_d = rel < 0 ? -rel : rel;
    for (size_t i = next_cluster(f, 0); i <= f->len;) {
        size_t di = disp_of(f, i);
        int32_t w = x_at(f, d, di), dd = w - rel < 0 ? rel - w : w - rel;
        if (dd < best_d) {
            best_d = dd;
            best = i;
        }
        if (w > rel || i == f->len)
            break;
        i = next_cluster(f, i);
    }
    free(d);
    return best;
}

/* ---- Editing ---------------------------------------------------------------------- */

static void caret_visible(field *f)
{
    f->caret_on = true;
    lkw_widget_redraw(&f->base);
}

static bool has_sel(const field *f) { return f->caret != f->anchor; }
static size_t sel_lo(const field *f) { return min_sz(f->caret, f->anchor); }
static size_t sel_hi(const field *f) { return max_sz(f->caret, f->anchor); }

static void changed(field *f)
{
    caret_visible(f);
    if (f->change_fn)
        f->change_fn(&f->base, f->change_ud);
}

static void delete_range(field *f, size_t lo, size_t hi)
{
    memmove(f->buf + lo, f->buf + hi, f->len - hi + 1);
    f->len -= hi - lo;
    f->caret = f->anchor = lo;
}

/* Replace the selection with text (cleaned, cut to the limits). */
static bool insert(field *f, const char *text, size_t n)
{
    char *c = malloc(n + 1);
    if (!c)
        return false;
    n = clean(text, n, c);
    bool had = has_sel(f);
    if (had)
        delete_range(f, sel_lo(f), sel_hi(f));
    size_t room = TF_BYTES_MAX - f->len;
    if (f->max_chars > 0) {
        int32_t left = f->max_chars - count_chars(f->buf, f->len);
        size_t k = 0;
        for (int32_t i = 0; i < left && k < n; i++)
            k = next_cp(c, n, k);
        room = min_sz(room, left > 0 ? k : 0);
    }
    if (n > room) { /* cut at a character boundary */
        n = room;
        while (n > 0 && n < room + 1 && cont((unsigned char)c[n]))
            n--;
    }
    if (n == 0) {
        free(c);
        if (had)
            changed(f);
        return had;
    }
    if (f->len + n + 1 > f->cap) {
        size_t cap = max_sz(f->cap * 2, f->len + n + 1);
        char *b = realloc(f->buf, cap);
        if (!b) {
            free(c);
            return had;
        }
        f->buf = b;
        f->cap = cap;
    }
    memmove(f->buf + f->caret + n, f->buf + f->caret, f->len - f->caret + 1);
    memcpy(f->buf + f->caret, c, n);
    f->len += n;
    f->caret += n;
    f->anchor = f->caret;
    free(c);
    changed(f);
    return true;
}

static void move_to(field *f, size_t pos, bool extend)
{
    f->caret = pos;
    if (!extend)
        f->anchor = pos;
    caret_visible(f);
}

static void copy_sel(field *f)
{
    if (has_sel(f) && !f->password && f->base.window)
        lkw__clipboard_set(f->base.window, f->buf + sel_lo(f),
                           sel_hi(f) - sel_lo(f));
}

static void paste(field *f)
{
    if (!f->base.window)
        return;
    char *t = lkw__clipboard_get(f->base.window);
    if (t) {
        insert(f, t, strlen(t));
        free(t);
    }
}

/* ---- Caret blink ------------------------------------------------------------------ */

static void blink(void *ud)
{
    field *f = ud;
    f->caret_on = !f->caret_on;
    lkw_widget_redraw(&f->base);
}

static void blink_stop(field *f)
{
    if (f->blink_app) {
        lkw_timer_remove(f->blink_app, f->blink);
        f->blink_app = NULL;
    }
}

static void blink_start(field *f)
{
    blink_stop(f);
    if (f->base.window && f->editable) {
        f->blink_app = f->base.window->app;
        f->blink = lkw_timer_add(f->blink_app, BLINK_MS, true, blink, f);
        if (!f->blink)
            f->blink_app = NULL;
    }
    caret_visible(f);
}

/* ---- Class --------------------------------------------------------------------------- */

static void field_destroy(lkw_widget *w)
{
    field *f = (field *)w;
    blink_stop(f);
    free(f->buf);
    free(f->pre);
}

static void field_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    int32_t zero = lkw_widget_text_width(w, LK_FACE_REGULAR, "0", 1);
    int32_t lh = lkw_widget_line_height(w);
    *mn = (lkw_size){ 4 * zero + 2 * TF_PAD, lh + 8 };
    *nat = (lkw_size){ 20 * zero + 2 * TF_PAD, lh + 8 };
}

static void field_draw(lkw_widget *w, lkw_painter *p)
{
    field *f = (field *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = w->rect;
    lk_fill_rect(ctx, r.x, r.y, r.w, r.h,
                 w->enabled ? LKW_COLOR_FIELD : LKW_COLOR_FACE_LIGHT);
    lkw_draw_bevel(p, r, true);
    if (w->focused)
        lkw_draw_focus(p, r);

    display *d = malloc(sizeof *d);
    if (!d)
        return;
    build_display(f, d);
    fix_scroll(f, d);
    lkw_rect area = text_area(f);
    int32_t lh = lkw_painter_line_height(p);
    int32_t x0 = area.x - f->scroll, y = r.y + (r.h - lh) / 2;
    lkw_rect saved = lkw_painter_clip(p, (lkw_rect){ r.x + 2, r.y + 2, r.w - 4, r.h - 4 });

    if (has_sel(f) && !f->pre) {
        int32_t a = x_at(f, d, disp_of(f, sel_lo(f)));
        int32_t b = x_at(f, d, disp_of(f, sel_hi(f)));
        lk_fill_rect(ctx, x0 + a, y, b - a, lh,
                     w->focused ? LKW_COLOR_SELECT : LKW_COLOR_SELECT_LIGHT);
    }
    if (d->len) {
        /* One text command holds at most LK_TEXT_MAX bytes. */
        size_t n = d->len;
        if (n > LK_TEXT_MAX) {
            n = LK_TEXT_MAX;
            while (n > 0 && cont((unsigned char)d->s[n]))
                n--;
        }
        char keep = d->s[n];
        d->s[n] = '\0';
        lkw_draw_text(p, x0, y, d->s, LKW_COLOR_TEXT, !w->enabled);
        d->s[n] = keep;
    }
    if (f->pre && d->pre1 > d->pre0) {
        int32_t a = x_at(f, d, d->pre0), b = x_at(f, d, d->pre1);
        lk_fill_rect(ctx, x0 + a, y + lh - 1, b - a, 1, LKW_COLOR_TEXT);
    }
    bool active = w->focused && w->enabled && f->editable && w->window &&
                  w->window->has_focus;
    int32_t cx = x0 + x_at(f, d, d->caret);
    if (active && f->caret_on) {
        /* An I-beam: a 1-pixel stem with short serifs. */
        lk_fill_rect(ctx, cx, y, 1, lh, LKW_COLOR_OUTLINE);
        lk_fill_rect(ctx, cx - 1, y, 3, 1, LKW_COLOR_OUTLINE);
        lk_fill_rect(ctx, cx - 1, y + lh - 1, 3, 1, LKW_COLOR_OUTLINE);
    }
    lkw_painter_restore(p, saved);
    if (active)
        lkw__text_input(w->window, w, true, (lkw_rect){ cx, y, 1, lh });
    free(d);
}

static bool field_key(field *f, const lkw_event *ev)
{
    bool shift = ev->mods & LK_MOD_SHIFT, ctrl = ev->mods & LK_MOD_CTRL;
    if (ev->mods & (LK_MOD_ALT | LK_MOD_SUPER))
        return false;
    bool ed = f->editable && f->base.enabled;
    switch (ev->key) {
    case LK_KEY_LEFT:
    case LK_KEY_RIGHT: {
        if (!ev->pressed)
            return true;
        bool left = ev->key == LK_KEY_LEFT;
        size_t pos;
        if (has_sel(f) && !shift)
            pos = left ? sel_lo(f) : sel_hi(f);
        else if (ctrl)
            pos = left ? word_left(f, f->caret) : word_right(f, f->caret);
        else
            pos = left ? prev_cluster(f, f->caret) : next_cluster(f, f->caret);
        move_to(f, pos, shift);
        return true;
    }
    case LK_KEY_HOME:
    case LK_KEY_END:
        if (ev->pressed)
            move_to(f, ev->key == LK_KEY_HOME ? 0 : f->len, shift);
        return true;
    case LK_KEY_BACKSPACE:
    case LK_KEY_DELETE:
        if (!ev->pressed || !ed)
            return true;
        if (has_sel(f)) {
            delete_range(f, sel_lo(f), sel_hi(f));
        } else {
            bool back = ev->key == LK_KEY_BACKSPACE;
            size_t to = back ? (ctrl ? word_left(f, f->caret) : prev_cluster(f, f->caret))
                             : (ctrl ? word_right(f, f->caret) : next_cluster(f, f->caret));
            if (to == f->caret)
                return true;
            delete_range(f, min_sz(to, f->caret), max_sz(to, f->caret));
        }
        changed(f);
        return true;
    case LK_KEY_RETURN:
    case KEY_KP_ENTER:
        if (!f->act_fn || ctrl || shift)
            return false;
        if (ev->pressed)
            f->act_fn(&f->base, f->act_ud);
        return true;
    default:
        break;
    }
    if (!ctrl || shift)
        return false;
    switch (ev->key) {
    case KEY_A:
        if (ev->pressed) {
            f->anchor = 0;
            move_to(f, f->len, true);
        }
        return true;
    case KEY_C:
        if (ev->pressed)
            copy_sel(f);
        return true;
    case KEY_X:
        if (ev->pressed && ed && has_sel(f) && !f->password) {
            copy_sel(f);
            delete_range(f, sel_lo(f), sel_hi(f));
            changed(f);
        }
        return true;
    case KEY_V:
        if (ev->pressed && ed)
            paste(f);
        return true;
    default:
        return false;
    }
}

static void select_range(field *f, size_t anchor, size_t caret)
{
    f->anchor = anchor;
    f->caret = caret;
    caret_visible(f);
}

static void drag_to(field *f, size_t pos)
{
    if (f->mode == 1) {
        move_to(f, pos, true);
    } else if (f->mode == 2) {
        size_t lo, hi;
        word_around(f, pos, &lo, &hi);
        if (pos < f->word_lo)
            select_range(f, f->word_hi, lo);
        else
            select_range(f, f->word_lo, max_sz(hi, f->word_hi));
    }
}

static bool field_event(lkw_widget *w, const lkw_event *ev)
{
    field *f = (field *)w;
    if (f->filter && f->filter(w, ev, f->filter_ud))
        return true;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS: {
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        uint64_t now = w->window ? lkw__now(w->window->app) : 0;
        int32_t dx = ev->x - f->last_x, dy = ev->y - f->last_y;
        bool again = f->clicks > 0 && now - f->last_click < DCLICK_MS &&
                     dx * dx + dy * dy <= 16;
        f->clicks = again ? (f->clicks % 3) + 1 : 1;
        f->last_click = now;
        f->last_x = ev->x;
        f->last_y = ev->y;
        f->mode = f->clicks;
        f->dragging = true;
        size_t pos = pos_at(f, ev->x);
        if (f->mode == 1) {
            move_to(f, pos, (ev->mods & LK_MOD_SHIFT) != 0);
        } else if (f->mode == 2) {
            word_around(f, pos, &f->word_lo, &f->word_hi);
            select_range(f, f->word_lo, f->word_hi);
        } else {
            select_range(f, 0, f->len);
        }
        return true;
    }
    case LKW_EV_POINTER_MOTION:
        if (f->dragging)
            drag_to(f, pos_at(f, ev->x));
        return f->dragging;
    case LKW_EV_POINTER_RELEASE:
        f->dragging = false;
        return true;
    case LKW_EV_KEY:
        return field_key(f, ev);
    case LKW_EV_TEXT:
        if (f->editable && ev->text && *ev->text) {
            free(f->pre);
            f->pre = NULL;
            insert(f, ev->text, strlen(ev->text));
        }
        return true;
    case LKW_EV_PREEDIT:
        free(f->pre);
        f->pre = NULL;
        if (f->editable && ev->text && *ev->text) {
            f->pre = lkw__strdup(ev->text);
            f->pre_cursor = ev->cursor;
            if (f->pre && strlen(f->pre) > 255)
                f->pre[255] = '\0';
        }
        caret_visible(f);
        return true;
    case LKW_EV_FOCUS_IN:
        blink_start(f);
        return true;
    case LKW_EV_FOCUS_OUT:
        blink_stop(f);
        free(f->pre);
        f->pre = NULL;
        f->dragging = false;
        lkw_widget_redraw(w);
        return true;
    default:
        return false;
    }
}

static const lkw_class field_class = {
    "text-field", sizeof(field), field_destroy, field_measure, NULL,
    field_draw, field_event, NULL,
};

/* ---- API ---------------------------------------------------------------------------- */

static field *as_field(const lkw_widget *w)
{
    return w && w->cls == &field_class ? (field *)w : NULL;
}

lkw_widget *lkw_text_field_new(lkw_widget *parent, const char *text)
{
    field *f = (field *)lkw_widget_new(&field_class, parent);
    if (!f)
        return NULL;
    f->buf = calloc(1, 64);
    if (!f->buf) {
        lkw_widget_destroy(&f->base);
        return NULL;
    }
    f->cap = 64;
    f->editable = true;
    f->base.focusable = true;
    lkw_text_field_set(&f->base, text);
    return &f->base;
}

const char *lkw_text_field_get(const lkw_widget *w)
{
    field *f = as_field(w);
    return f ? f->buf : "";
}

void lkw_text_field_set(lkw_widget *w, const char *text)
{
    field *f = as_field(w);
    if (!f)
        return;
    f->len = 0;
    f->buf[0] = '\0';
    f->caret = f->anchor = 0;
    f->scroll = 0;
    lkw_callback fn = f->change_fn;
    f->change_fn = NULL; /* program changes do not call back */
    if (text)
        insert(f, text, strlen(text));
    f->change_fn = fn;
    lkw_widget_redraw(w);
}

/* A byte offset made valid: within the text, on a character boundary. */
static size_t boundary(const field *f, int32_t pos)
{
    size_t p = pos < 0 || (size_t)pos > f->len ? f->len : (size_t)pos;
    while (p > 0 && p < f->len && cont((unsigned char)f->buf[p]))
        p--;
    return p;
}

void lkw_text_field_select(lkw_widget *w, int32_t start, int32_t end)
{
    field *f = as_field(w);
    if (f)
        select_range(f, boundary(f, start), boundary(f, end));
}

void lkw_text_field_selection(const lkw_widget *w, int32_t *start,
                              int32_t *end)
{
    field *f = as_field(w);
    *start = f ? (int32_t)sel_lo(f) : 0;
    *end = f ? (int32_t)sel_hi(f) : 0;
}

int32_t lkw_text_field_caret(const lkw_widget *w)
{
    field *f = as_field(w);
    return f ? (int32_t)f->caret : 0;
}

void lkw_text_field_set_password(lkw_widget *w, bool password)
{
    field *f = as_field(w);
    if (f) {
        f->password = password;
        lkw_widget_redraw(w);
    }
}

void lkw_text_field_set_max_length(lkw_widget *w, int32_t chars)
{
    field *f = as_field(w);
    if (f)
        f->max_chars = chars > 0 ? chars : 0;
}

void lkw_text_field_set_editable(lkw_widget *w, bool editable)
{
    field *f = as_field(w);
    if (!f)
        return;
    f->editable = editable;
    if (!editable) {
        blink_stop(f);
        if (w->window)
            lkw__text_input(w->window, w, false, (lkw_rect){ 0, 0, 0, 0 });
    } else if (w->focused) {
        blink_start(f);
    }
    lkw_widget_redraw(w);
}

void lkw_text_field_on_change(lkw_widget *w, lkw_callback fn, void *ud)
{
    field *f = as_field(w);
    if (f) {
        f->change_fn = fn;
        f->change_ud = ud;
    }
}

void lkw_text_field_on_activate(lkw_widget *w, lkw_callback fn, void *ud)
{
    field *f = as_field(w);
    if (f) {
        f->act_fn = fn;
        f->act_ud = ud;
    }
}

void lkw__text_field_filter(lkw_widget *w,
                            bool (*fn)(lkw_widget *w, const lkw_event *ev,
                                       void *ud),
                            void *ud)
{
    if (w && w->cls == &field_class) {
        ((field *)w)->filter = fn;
        ((field *)w)->filter_ud = ud;
    }
}
