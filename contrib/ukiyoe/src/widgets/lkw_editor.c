/* SPDX-License-Identifier: MIT */
/*
 * lkw_editor.c - the multi-line text editor.
 *
 * The text lives in a gap buffer (edits at the caret are cheap however
 * long the text). A table of visual lines (start, end, width) is kept up
 * to date: an edit re-wraps only the logical lines it touched and shifts
 * the rest. With wrapping on, lines break at the last space that fits,
 * or between clusters when a word is wider than the line.
 *
 * Positions are byte offsets on character boundaries; the caret moves by
 * clusters (a character and the combining marks after it). Widths are
 * the sum of the clusters' widths, so they can be measured piecewise.
 * Only the lines inside the clip are drawn: put the editor in a scrolled
 * view (lkw_scrolled_new) and the display list holds what is visible.
 */
#include <stdlib.h>
#include <string.h>

#include "lkw_internal.h"

#define ED_PAD        3          /* text inset */
#define ED_BYTES_MAX  (16u << 20)
#define ED_UNDO_MAX   500
#define BLINK_MS      530
#define DCLICK_MS     400
#define TAB_SPACES    "    "

enum { KEY_A = 0x04, KEY_C = 0x06, KEY_V = 0x19, KEY_X = 0x1B, KEY_Y = 0x1C,
       KEY_Z = 0x1D, KEY_KP_ENTER = 0x58 };

typedef struct {
    size_t  start, end;  /* [start, end); a hard line ends before its '\n' */
    int32_t w;
} vline;

/* Kinds of edit, for merging undo records. */
enum { U_NONE, U_TYPE, U_BACK, U_DEL, U_OTHER };

typedef struct {
    size_t pos;
    char  *del, *ins;
    size_t ndel, nins;
    size_t caret, anchor;  /* before the edit */
    int    kind;
} undo_rec;

typedef struct {
    lkw_widget   base;
    /* Gap buffer: text is g[0, gap0) and g[gap1, cap). */
    char        *g;
    size_t       cap, gap0, gap1;
    size_t       nl;            /* line breaks in the text */
    vline       *v;
    size_t       nv, capv;
    int32_t      max_w;         /* widest visual line */
    bool         wrap;
    int32_t      wrap_w;        /* width wrapped to; <= 0: not yet known */
    uint32_t     px;            /* font size the caches and lines are for */
    int16_t      ascii_w[128];  /* width cache, -1 = unknown */
    int8_t       ascii_k[128][128]; /* pair kerning cache, INT8_MIN unknown */
    size_t       caret, anchor;
    int32_t      goal_x;        /* for up/down; -1 = take the caret's */
    bool         editable;
    bool         show;          /* scroll the caret into view after the event */
    bool         show_pending;  /* ...at the next layout, when rects are known */
    char        *pre;           /* preedit, or NULL */
    int32_t      pre_cursor;
    /* Undo: recs[0, nrec) applied up to top; recs[top, nrec) can be redone. */
    undo_rec    *recs;
    size_t       nrec, top;
    bool         undo_break;    /* the next edit starts a new record */
    /* Mouse */
    bool         dragging;
    int          mode, clicks;
    size_t       word_lo, word_hi;
    uint64_t     last_click;
    int32_t      last_x, last_y;
    /* Caret blink */
    lkw_app     *blink_app;
    lkw_timer    blink;
    bool         caret_on;
    lkw_callback change_fn;
    void        *change_ud;
} editor;

static size_t min_sz(size_t a, size_t b) { return a < b ? a : b; }
static size_t max_sz(size_t a, size_t b) { return a > b ? a : b; }
static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }

/* ---- Gap buffer --------------------------------------------------------------------- */

static size_t tlen(const editor *e) { return e->cap - (e->gap1 - e->gap0); }

static unsigned char at(const editor *e, size_t i)
{
    return (unsigned char)(i < e->gap0 ? e->g[i] : e->g[i + e->gap1 - e->gap0]);
}

static void copy_out(const editor *e, size_t from, size_t to, char *dst)
{
    if (from < e->gap0) {
        size_t k = min_sz(to, e->gap0) - from;
        memcpy(dst, e->g + from, k);
        dst += k;
        from += k;
    }
    if (from < to)
        memcpy(dst, e->g + from + (e->gap1 - e->gap0), to - from);
}

static void move_gap(editor *e, size_t pos)
{
    if (pos < e->gap0) {
        size_t k = e->gap0 - pos;
        memmove(e->g + e->gap1 - k, e->g + pos, k);
        e->gap0 -= k;
        e->gap1 -= k;
    } else if (pos > e->gap0) {
        size_t k = pos - e->gap0;
        memmove(e->g + e->gap0, e->g + e->gap1, k);
        e->gap0 += k;
        e->gap1 += k;
    }
}

static bool grow_gap(editor *e, size_t n)
{
    if (e->gap1 - e->gap0 >= n)
        return true;
    size_t len = tlen(e), cap = max_sz(e->cap * 2, len + n + 4096);
    char *g = malloc(cap);
    if (!g)
        return false;
    size_t tail = e->cap - e->gap1;
    memcpy(g, e->g, e->gap0);
    memcpy(g + cap - tail, e->g + e->gap1, tail);
    free(e->g);
    e->g = g;
    e->gap1 = cap - tail;
    e->cap = cap;
    return true;
}

/* ---- Characters ------------------------------------------------------------------- */

static size_t next_cp(const editor *e, size_t i)
{
    size_t n = tlen(e);
    if (i >= n)
        return n;
    i++;
    while (i < n && lkw__utf8_cont(at(e, i)))
        i++;
    return i;
}

static size_t prev_cp(const editor *e, size_t i)
{
    if (i == 0)
        return 0;
    i--;
    while (i > 0 && lkw__utf8_cont(at(e, i)))
        i--;
    return i;
}

static uint32_t cp_at(const editor *e, size_t i)
{
    size_t n = tlen(e);
    if (i >= n)
        return 0;
    char tmp[4];
    size_t k = 0;
    do
        tmp[k++] = (char)at(e, i++);
    while (k < 4 && i < n && lkw__utf8_cont(at(e, i)));
    return lkw__utf8_decode(tmp, k, 0);
}

static size_t next_cluster(const editor *e, size_t i)
{
    size_t n = tlen(e);
    i = next_cp(e, i);
    while (i < n && lkw__is_mark(cp_at(e, i)))
        i = next_cp(e, i);
    return i;
}

static size_t prev_cluster(const editor *e, size_t i)
{
    i = prev_cp(e, i);
    while (i > 0 && lkw__is_mark(cp_at(e, i)))
        i = prev_cp(e, i);
    return i;
}

static bool word_at(const editor *e, size_t i)
{
    return i < tlen(e) && lkw__word_char(cp_at(e, i));
}

static size_t word_left(const editor *e, size_t i)
{
    while (i > 0 && !word_at(e, prev_cluster(e, i)))
        i = prev_cluster(e, i);
    while (i > 0 && word_at(e, prev_cluster(e, i)))
        i = prev_cluster(e, i);
    return i;
}

static size_t word_right(const editor *e, size_t i)
{
    size_t n = tlen(e);
    while (i < n && !word_at(e, i))
        i = next_cluster(e, i);
    while (i < n && word_at(e, i))
        i = next_cluster(e, i);
    return i;
}

/* The word, or run of other characters on the line, around i. */
static void word_around(const editor *e, size_t i, size_t *lo, size_t *hi)
{
    size_t n = tlen(e);
    if ((i >= n || at(e, i) == '\n') && i > 0 && at(e, i - 1) != '\n')
        i = prev_cluster(e, i);
    bool w = word_at(e, i);
    size_t a = i, b = i;
    while (a > 0 && at(e, a - 1) != '\n' && word_at(e, prev_cluster(e, a)) == w)
        a = prev_cluster(e, a);
    while (b < n && at(e, b) != '\n' && word_at(e, b) == w)
        b = next_cluster(e, b);
    *lo = a;
    *hi = b;
}

static size_t line_start_of(const editor *e, size_t i)
{
    while (i > 0 && at(e, i - 1) != '\n')
        i--;
    return i;
}

static size_t line_end_of(const editor *e, size_t i)
{
    size_t n = tlen(e);
    while (i < n && at(e, i) != '\n')
        i++;
    return i;
}

/* Width of the cluster [i, j) alone. */
static int32_t lone_w(editor *e, size_t i, size_t j)
{
    unsigned char c = at(e, i);
    if (j == i + 1 && c < 128 && e->ascii_w[c] >= 0)
        return e->ascii_w[c];
    char tmp[64];
    size_t k = min_sz(j - i, sizeof tmp);
    copy_out(e, i, i + k, tmp);
    lk_display *d = lkw_widget_display(&e->base);
    int32_t w = d ? lk_text_width_sized(d, LK_FACE_REGULAR, e->px, tmp, k)
                  : -1;
    if (w < 0)
        w = 8;
    if (j == i + 1 && c < 128)
        e->ascii_w[c] = (int16_t)w;
    return w;
}

/* Pair kerning between the clusters [i, j) and [j, k): what laying them
 * out together adds to their widths alone. */
static int32_t pair_k(editor *e, size_t i, size_t j, size_t k)
{
    unsigned char a = at(e, i), b = at(e, j);
    bool ascii = j == i + 1 && k == j + 1 && a < 128 && b < 128;
    if (ascii && e->ascii_k[a][b] != INT8_MIN)
        return e->ascii_k[a][b];
    lk_display *d = lkw_widget_display(&e->base);
    char tmp[128];
    size_t na = min_sz(j - i, 64), nb = min_sz(k - j, 64);
    copy_out(e, i, i + na, tmp);
    copy_out(e, j, j + nb, tmp + na);
    int32_t w = d ? lk_text_width_sized(d, LK_FACE_REGULAR, e->px, tmp,
                                        na + nb)
                  : -1;
    int32_t kern = w < 0 ? 0 : w - lone_w(e, i, j) - lone_w(e, j, k);
    if (kern < -64 || kern > 64)
        kern = 0; /* clusters cut at 64 bytes: not a pair adjustment */
    if (ascii)
        e->ascii_k[a][b] = (int8_t)kern;
    return kern;
}

/* Width of the cluster at i (which ends at *next) on a line ending at
 * end, including the kerning the next cluster on the line gives it.
 * Additive: the sum over a run is the run's width, and the sum up to a
 * cluster is where its glyph starts. */
static int32_t cluster_w(editor *e, size_t i, size_t *next, size_t end)
{
    size_t j = next_cluster(e, i);
    *next = j;
    int32_t w = lone_w(e, i, j);
    if (j < end && at(e, j) != '\n')
        w += pair_k(e, i, j, next_cluster(e, j));
    return w;
}

/* ---- Visual lines -------------------------------------------------------------- */

static int32_t line_h(const editor *e)
{
    return lkw_widget_line_height(&e->base);
}

static bool soft_end(const editor *e, size_t k)
{
    return k + 1 < e->nv && e->v[k].end == e->v[k + 1].start;
}

static bool push_line(vline **v, size_t *n, size_t *cap, vline l)
{
    if (*n == *cap) {
        size_t c = *cap ? *cap * 2 : 64;
        vline *nv = realloc(*v, c * sizeof *nv);
        if (!nv)
            return false;
        *v = nv;
        *cap = c;
    }
    (*v)[(*n)++] = l;
    return true;
}

/* The visual lines of the logical line [s, eol). */
static bool wrap_line(editor *e, size_t s, size_t eol, vline **out, size_t *n,
                      size_t *cap)
{
    int32_t lim = e->wrap ? e->wrap_w : 0;
    for (;;) {
        int32_t x = 0, x_brk = 0;
        size_t i = s, brk = 0;
        bool broke = false;
        while (i < eol) {
            size_t j;
            int32_t cw = cluster_w(e, i, &j, eol);
            if (lim > 0 && x + cw > lim && i > s) {
                if (brk > s) {
                    i = brk;
                    x = x_brk;
                }
                broke = true;
                break;
            }
            x += cw;
            if (at(e, i) == ' ') {
                brk = j;
                x_brk = x;
            }
            i = j;
        }
        if (!push_line(out, n, cap, (vline){ s, i, x }))
            return false;
        if (!broke)
            return true;
        s = i;
    }
}

/* Re-wrap the logical lines in [from, to) (to at a line break or the end
 * of the text) into a new table. */
static vline *wrap_range(editor *e, size_t from, size_t to, size_t *count)
{
    vline *out = NULL;
    size_t n = 0, cap = 0;
    for (size_t s = from;;) {
        size_t eol = line_end_of(e, s);
        if (eol > to)
            eol = to;
        if (!wrap_line(e, s, eol, &out, &n, &cap)) {
            free(out);
            return NULL;
        }
        if (eol >= to)
            break;
        s = eol + 1;
    }
    *count = n;
    return out;
}

/* The last line starting at or before pos. */
static size_t line_of(const editor *e, size_t pos)
{
    size_t lo = 0, hi = e->nv;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (e->v[mid].start <= pos)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

static void update_max(editor *e)
{
    int32_t m = 0;
    for (size_t k = 0; k < e->nv; k++)
        m = max32(m, e->v[k].w);
    e->max_w = m;
}

static void reflow_all(editor *e)
{
    size_t n;
    vline *v = wrap_range(e, 0, tlen(e), &n);
    if (!v)
        return; /* out of memory: keep the old table */
    free(e->v);
    e->v = v;
    e->nv = e->capv = n;
    update_max(e);
}

/* When the widget's font size changed (its own or an ancestor's): forget
 * the widths and lay the lines out again. Runs before every layout. */
static void sync_metrics(editor *e)
{
    uint32_t px = lkw_widget_font_size(&e->base);
    if (px == e->px)
        return;
    e->px = px;
    memset(e->ascii_w, 0xFF, sizeof e->ascii_w);
    memset(e->ascii_k, 0x80, sizeof e->ascii_k);
    reflow_all(e);
}

/* After [pos, pos + del) became ins bytes: re-wrap the logical lines
 * touched and shift the ones after them. */
static void reflow_edit(editor *e, size_t pos, size_t del, size_t ins)
{
    size_t a = line_of(e, pos);
    while (a > 0 && e->v[a - 1].end == e->v[a].start)
        a--;
    size_t b = line_of(e, pos + del);
    while (b + 1 < e->nv && e->v[b].end == e->v[b + 1].start)
        b++;
    size_t from = e->v[a].start, to = e->v[b].end + ins - del;
    size_t n;
    vline *nl = wrap_range(e, from, to, &n);
    if (!nl) {
        reflow_all(e);
        return;
    }
    size_t old = b - a + 1, total = e->nv - old + n;
    if (total > e->capv) {
        vline *v = realloc(e->v, total * sizeof *v);
        if (!v) {
            free(nl);
            reflow_all(e);
            return;
        }
        e->v = v;
        e->capv = total;
    }
    memmove(e->v + a + n, e->v + b + 1, (e->nv - b - 1) * sizeof *e->v);
    memcpy(e->v + a, nl, n * sizeof *nl);
    free(nl);
    e->nv = total;
    for (size_t k = a + n; k < e->nv; k++) {
        e->v[k].start = e->v[k].start + ins - del;
        e->v[k].end = e->v[k].end + ins - del;
    }
    update_max(e);
}

/* Last caret position on line k: before the break of a wrapped line (a
 * position there would show at the next line's start). */
static size_t line_limit(const editor *e, size_t k)
{
    return soft_end(e, k) ? prev_cluster(e, e->v[k].end) : e->v[k].end;
}

static int32_t x_in_line(editor *e, size_t k, size_t pos)
{
    int32_t x = 0;
    for (size_t i = e->v[k].start; i < pos && i < e->v[k].end;) {
        size_t j;
        x += cluster_w(e, i, &j, e->v[k].end);
        i = j;
    }
    return x;
}

/* The position on line k nearest to x (text coordinates). */
static size_t pos_in_line(editor *e, size_t k, int32_t x)
{
    size_t lim = line_limit(e, k), i = e->v[k].start;
    int32_t cx = 0;
    while (i < lim) {
        size_t j;
        int32_t cw = cluster_w(e, i, &j, e->v[k].end);
        if (x < cx + (cw + 1) / 2)
            break;
        cx += cw;
        i = j;
    }
    return i;
}

static int32_t text_x0(const editor *e) { return e->base.rect.x + ED_PAD; }
static int32_t text_y0(const editor *e) { return e->base.rect.y + ED_PAD; }

static size_t pos_at(editor *e, int32_t x, int32_t y)
{
    int32_t lh = line_h(e), dy = y - text_y0(e);
    size_t k = dy < 0 ? 0 : min_sz((size_t)(dy / lh), e->nv - 1);
    return pos_in_line(e, k, x - text_x0(e));
}

static lkw_rect caret_rect(editor *e)
{
    size_t k = line_of(e, e->caret);
    int32_t lh = line_h(e);
    return (lkw_rect){ text_x0(e) + x_in_line(e, k, e->caret) - 1,
                       text_y0(e) + (int32_t)k * lh, 3, lh };
}

static void show_caret_now(editor *e)
{
    lkw_rect r = caret_rect(e);
    /* With a little room around it. */
    lkw_widget_scroll_into_view(&e->base, (lkw_rect){ r.x - ED_PAD, r.y - ED_PAD,
                                                      r.w + 2 * ED_PAD,
                                                      r.h + 2 * ED_PAD });
}

/* Scrolling needs the lines' places, which the next layout settles
 * (wrapping may change with it): the caret is shown then. */
static void show_caret(editor *e)
{
    e->show_pending = true;
    lkw_widget_relayout(&e->base);
}

/* ---- Undo ------------------------------------------------------------------------- */

static void free_rec(undo_rec *r)
{
    free(r->del);
    free(r->ins);
}

static char *dup_bytes(const char *s, size_t n)
{
    char *d = malloc(n ? n : 1);
    if (d && n)
        memcpy(d, s, n);
    return d;
}

/* Join an edit to the last record when it continues it (typing on,
 * backspacing or deleting on); otherwise start a record. */
static void record(editor *e, size_t pos, size_t del, const char *ins, size_t n,
                   int kind)
{
    while (e->nrec > e->top)
        free_rec(&e->recs[--e->nrec]);
    undo_rec *last = e->top ? &e->recs[e->top - 1] : NULL;
    if (last && !e->undo_break && last->kind == kind) {
        if (kind == U_TYPE && del == 0 && pos == last->pos + last->nins &&
            !(n == 1 && ins[0] == '\n')) {
            char *s = realloc(last->ins, last->nins + n);
            if (s) {
                memcpy(s + last->nins, ins, n);
                last->ins = s;
                last->nins += n;
                return;
            }
        } else if ((kind == U_BACK && n == 0 && pos + del == last->pos) ||
                   (kind == U_DEL && n == 0 && pos == last->pos)) {
            char *s = realloc(last->del, last->ndel + del);
            if (s) {
                if (kind == U_BACK) {
                    memmove(s + del, s, last->ndel);
                    copy_out(e, pos, pos + del, s);
                    last->pos = pos;
                } else {
                    copy_out(e, pos, pos + del, s + last->ndel);
                }
                last->del = s;
                last->ndel += del;
                return;
            }
        }
    }
    if (e->nrec == ED_UNDO_MAX) {
        free_rec(&e->recs[0]);
        memmove(e->recs, e->recs + 1, (e->nrec - 1) * sizeof *e->recs);
        e->nrec--;
    } else if (!(e->nrec & (e->nrec - 1)) || !e->recs) {
        undo_rec *r = realloc(e->recs, max_sz(e->nrec * 2, 16) * sizeof *r);
        if (!r)
            return;
        e->recs = r;
    }
    undo_rec r = { pos, malloc(del ? del : 1), dup_bytes(ins, n), del, n,
                   e->caret, e->anchor, kind };
    if (!r.del || !r.ins) {
        free_rec(&r);
        return;
    }
    copy_out(e, pos, pos + del, r.del);
    e->recs[e->nrec++] = r;
    e->top = e->nrec;
    /* A line break closes a run of typing. */
    e->undo_break = kind == U_TYPE && n == 1 && ins[0] == '\n';
}

static void clear_undo(editor *e)
{
    for (size_t i = 0; i < e->nrec; i++)
        free_rec(&e->recs[i]);
    e->nrec = e->top = 0;
    e->undo_break = true;
}

/* ---- Editing ---------------------------------------------------------------------- */

static void caret_visible(editor *e)
{
    e->caret_on = true;
    lkw_widget_redraw(&e->base);
}

static bool has_sel(const editor *e) { return e->caret != e->anchor; }
static size_t sel_lo(const editor *e) { return min_sz(e->caret, e->anchor); }
static size_t sel_hi(const editor *e) { return max_sz(e->caret, e->anchor); }

/* Replace [pos, pos + del) with n bytes of clean text; the caret goes
 * after them. kind U_NONE leaves no undo record. */
static bool replace(editor *e, size_t pos, size_t del, const char *ins, size_t n,
                    int kind)
{
    if (tlen(e) - del + n > ED_BYTES_MAX || !grow_gap(e, n))
        return false;
    if (kind != U_NONE)
        record(e, pos, del, ins, n, kind);
    for (size_t i = pos; i < pos + del; i++)
        e->nl -= at(e, i) == '\n';
    for (size_t i = 0; i < n; i++)
        e->nl += ins[i] == '\n';
    move_gap(e, pos);
    e->gap1 += del;
    memcpy(e->g + e->gap0, ins, n);
    e->gap0 += n;
    size_t nv = e->nv;
    int32_t mw = e->max_w;
    reflow_edit(e, pos, del, n);
    e->caret = e->anchor = pos + n;
    e->goal_x = -1;
    e->show = true;
    if (e->nv != nv || e->max_w != mw)
        lkw_widget_relayout(&e->base);
    caret_visible(e);
    return true;
}

static void changed(editor *e)
{
    if (e->change_fn)
        e->change_fn(&e->base, e->change_ud);
}

/* Replace the selection with text from outside (cleaned). */
static bool insert_text(editor *e, const char *text, size_t n, int kind)
{
    if (n > ED_BYTES_MAX)
        return false;
    char *c = malloc(4 * n + 1);
    if (!c)
        return false;
    n = lkw__clean_text(text, n, c, true);
    bool ok = (n || has_sel(e)) &&
              replace(e, sel_lo(e), sel_hi(e) - sel_lo(e), c, n,
                      has_sel(e) ? U_OTHER : kind);
    free(c);
    return ok;
}

static void delete_sel(editor *e)
{
    replace(e, sel_lo(e), sel_hi(e) - sel_lo(e), "", 0, U_OTHER);
}

static void move_to(editor *e, size_t pos, bool extend)
{
    e->caret = pos;
    if (!extend)
        e->anchor = pos;
    e->undo_break = true;
    e->show = true;
    caret_visible(e);
}

static void select_range(editor *e, size_t anchor, size_t caret)
{
    e->anchor = anchor;
    e->caret = caret;
    e->undo_break = true;
    e->show = true;
    caret_visible(e);
}

static bool undo(editor *e)
{
    if (!e->top)
        return false;
    undo_rec *r = &e->recs[--e->top];
    replace(e, r->pos, r->nins, r->del, r->ndel, U_NONE);
    e->caret = r->caret;
    e->anchor = r->anchor;
    e->undo_break = true;
    return true;
}

static bool redo(editor *e)
{
    if (e->top == e->nrec)
        return false;
    undo_rec *r = &e->recs[e->top++];
    replace(e, r->pos, r->ndel, r->ins, r->nins, U_NONE);
    e->undo_break = true;
    return true;
}

static void copy_sel(editor *e)
{
    if (!has_sel(e) || !e->base.window)
        return;
    size_t lo = sel_lo(e), hi = sel_hi(e);
    char *s = malloc(hi - lo + 1);
    if (s) {
        copy_out(e, lo, hi, s);
        lkw__clipboard_set(e->base.window, s, hi - lo);
        free(s);
    }
}

static bool paste(editor *e)
{
    if (!e->base.window)
        return false;
    char *t = lkw__clipboard_get(e->base.window);
    bool ok = false;
    if (t) {
        ok = insert_text(e, t, strlen(t), U_OTHER);
        free(t);
    }
    return ok;
}

/* ---- Caret blink ------------------------------------------------------------------ */

static void blink(void *ud)
{
    editor *e = ud;
    e->caret_on = !e->caret_on;
    lkw_widget_redraw(&e->base);
}

static void blink_stop(editor *e)
{
    if (e->blink_app) {
        lkw_timer_remove(e->blink_app, e->blink);
        e->blink_app = NULL;
    }
}

static void blink_start(editor *e)
{
    blink_stop(e);
    if (e->base.window && e->editable) {
        e->blink_app = e->base.window->app;
        e->blink = lkw_timer_add(e->blink_app, BLINK_MS, true, blink, e);
        if (!e->blink)
            e->blink_app = NULL;
    }
    caret_visible(e);
}

/* ---- Class --------------------------------------------------------------------------- */

static void ed_destroy(lkw_widget *w)
{
    editor *e = (editor *)w;
    blink_stop(e);
    clear_undo(e);
    free(e->recs);
    free(e->g);
    free(e->v);
    free(e->pre);
}

static void ed_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    editor *e = (editor *)w;
    sync_metrics(e);
    int32_t lh = line_h(e);
    int32_t zero = lkw_widget_text_width(w, LK_FACE_REGULAR, "0", 1);
    *mn = (lkw_size){ 4 * zero + 2 * ED_PAD + 1, lh + 2 * ED_PAD };
    /* Wrapped text takes the width it is given (and its height follows
     * from it, on the next layout pass). */
    *nat = (lkw_size){ (e->wrap ? 0 : e->max_w) + 2 * ED_PAD + 1,
                       (int32_t)e->nv * lh + 2 * ED_PAD };
}

static void ed_layout(lkw_widget *w)
{
    editor *e = (editor *)w;
    sync_metrics(e);
    int32_t ww = max32(w->rect.w - 2 * ED_PAD - 1, 1);
    if (e->wrap && ww != e->wrap_w) {
        size_t nv = e->nv;
        e->wrap_w = ww;
        reflow_all(e);
        if (e->nv != nv) {
            lkw_widget_relayout(w); /* the height changed: another pass */
            return;
        }
    }
    if (e->show_pending) {
        e->show_pending = false;
        show_caret_now(e);
    }
}

/* Draw text [from, to) of line k starting at x, skipping what lies
 * outside [cl, cr) and cutting runs to fit a text command. */
static void draw_run(editor *e, lkw_painter *p, size_t from, size_t to, int32_t x,
                     int32_t y, int32_t cl, int32_t cr)
{
    char buf[LK_TEXT_MAX + 1];
    size_t n = 0;
    int32_t bx = x;
    for (size_t i = from; i < to && x < cr;) {
        size_t j;
        int32_t cw = cluster_w(e, i, &j, to);
        if (x + cw <= cl) {
            i = j;
            x += cw;
            bx = x;
            continue;
        }
        if (n + (j - i) > LK_TEXT_MAX) {
            buf[n] = '\0';
            lkw_draw_text(p, bx, y, buf, LKW_COLOR_TEXT, !e->base.enabled);
            n = 0;
            bx = x;
        }
        if (j - i <= LK_TEXT_MAX) {
            copy_out(e, i, j, buf + n);
            n += j - i;
        }
        x += cw;
        i = j;
    }
    if (n) {
        buf[n] = '\0';
        lkw_draw_text(p, bx, y, buf, LKW_COLOR_TEXT, !e->base.enabled);
    }
}

static void ed_draw(lkw_widget *w, lkw_painter *p)
{
    editor *e = (editor *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect c = p->clip;
    lk_fill_rect(ctx, c.x, c.y, c.w, c.h,
                 w->enabled ? LKW_COLOR_FIELD : LKW_COLOR_FACE_LIGHT);
    int32_t lh = line_h(e), x0 = text_x0(e), y0 = text_y0(e);
    if (c.h <= 0 || c.w <= 0)
        return;
    /* Only the lines inside the clip. */
    int32_t top = c.y - y0, bot = c.y + c.h - y0;
    size_t first = top <= 0 ? 0 : (size_t)(top / lh);
    size_t last = bot <= 0 ? 0 : min_sz((size_t)((bot + lh - 1) / lh), e->nv);
    size_t lo = sel_lo(e), hi = sel_hi(e);
    bool sel = has_sel(e) && !e->pre;
    uint32_t sel_col = w->focused ? LKW_COLOR_SELECT : LKW_COLOR_SELECT_LIGHT;
    int32_t space_w = lkw_painter_text_width(p, LK_FACE_REGULAR, " ", 1);
    for (size_t k = first; k < last; k++) {
        const vline *l = &e->v[k];
        int32_t y = y0 + (int32_t)k * lh;
        if (sel && lo <= l->end && hi > l->start) {
            size_t a = max_sz(lo, l->start), b = min_sz(hi, l->end);
            int32_t xa = x_in_line(e, k, a), xb = xa;
            for (size_t i = a; i < b;) {
                size_t j;
                xb += cluster_w(e, i, &j, l->end);
                i = j;
            }
            /* A selected line break shows as a space's width. */
            if (hi > l->end && l->end < tlen(e) && !soft_end(e, k))
                xb += space_w;
            if (xb > xa)
                lk_fill_rect(ctx, x0 + xa, y, xb - xa, lh, sel_col);
        }
        draw_run(e, p, l->start, l->end, x0, y, c.x, c.x + c.w);
    }

    bool active = w->focused && w->enabled && e->editable && w->window &&
                  w->window->has_focus;
    lkw_rect cr = caret_rect(e);
    int32_t cx = cr.x + 1, cy = cr.y;
    if (e->pre) {
        /* Composition: drawn over the text at the caret, underlined. */
        size_t n = strlen(e->pre);
        int32_t pw = lkw_painter_text_width(p, LK_FACE_REGULAR, e->pre, n);
        lk_fill_rect(ctx, cx, cy, pw, lh, LKW_COLOR_FIELD);
        lkw_draw_text(p, cx, cy, e->pre, LKW_COLOR_TEXT, false);
        lk_fill_rect(ctx, cx, cy + lh - 1, pw, 1, LKW_COLOR_TEXT);
        size_t pc = e->pre_cursor >= 0 ? min_sz((size_t)e->pre_cursor, n) : n;
        cx += lkw_painter_text_width(p, LK_FACE_REGULAR, e->pre, pc);
    }
    if (active && e->caret_on) {
        lk_fill_rect(ctx, cx, cy, 1, lh, LKW_COLOR_OUTLINE);
        lk_fill_rect(ctx, cx - 1, cy, 3, 1, LKW_COLOR_OUTLINE);
        lk_fill_rect(ctx, cx - 1, cy + lh - 1, 3, 1, LKW_COLOR_OUTLINE);
    }
    if (active)
        lkw__text_input(w->window, w, true, (lkw_rect){ cx, cy, 1, lh });
}

static size_t page_lines(editor *e)
{
    lkw_widget *sv = lkw__scrolled_ancestor(&e->base);
    int32_t h = sv ? lkw_scrolled_viewport(sv).h : e->base.rect.h;
    int32_t n = h / line_h(e) - 1;
    return n < 1 ? 1 : (size_t)n;
}

static void vertical(editor *e, bool down, size_t lines, bool extend)
{
    size_t k = line_of(e, e->caret);
    if (e->goal_x < 0)
        e->goal_x = x_in_line(e, k, e->caret);
    int32_t goal = e->goal_x;
    size_t pos;
    if (!down && k == 0)
        pos = 0;
    else if (down && k + 1 >= e->nv)
        pos = tlen(e);
    else
        pos = pos_in_line(e, down ? min_sz(k + lines, e->nv - 1)
                                  : (k > lines ? k - lines : 0), goal);
    move_to(e, pos, extend);
    e->goal_x = goal;
}

static bool ed_key(editor *e, const lkw_event *ev)
{
    bool shift = ev->mods & LK_MOD_SHIFT, ctrl = ev->mods & LK_MOD_CTRL;
    if (ev->mods & (LK_MOD_ALT | LK_MOD_SUPER))
        return false;
    bool ed = e->editable && e->base.enabled;
    size_t n = tlen(e);
    switch (ev->key) {
    case LK_KEY_LEFT:
    case LK_KEY_RIGHT: {
        if (!ev->pressed)
            return true;
        bool left = ev->key == LK_KEY_LEFT;
        size_t pos;
        if (has_sel(e) && !shift)
            pos = left ? sel_lo(e) : sel_hi(e);
        else if (ctrl)
            pos = left ? word_left(e, e->caret) : word_right(e, e->caret);
        else
            pos = left ? prev_cluster(e, e->caret) : next_cluster(e, e->caret);
        move_to(e, pos, shift);
        e->goal_x = -1;
        return true;
    }
    case LK_KEY_UP:
    case LK_KEY_DOWN:
        if (ev->pressed && !ctrl)
            vertical(e, ev->key == LK_KEY_DOWN, 1, shift);
        return !ctrl;
    case LK_KEY_PAGE_UP:
    case LK_KEY_PAGE_DOWN: {
        if (!ev->pressed || ctrl)
            return !ctrl;
        size_t lines = page_lines(e);
        bool down = ev->key == LK_KEY_PAGE_DOWN;
        size_t k0 = line_of(e, e->caret);
        vertical(e, down, lines, shift);
        /* The view moves by as many lines as the caret did, keeping the
         * caret where it was on screen. */
        lkw_widget *sv = lkw__scrolled_ancestor(&e->base);
        if (sv) {
            size_t k1 = line_of(e, e->caret);
            int32_t dy = ((int32_t)k1 - (int32_t)k0) * line_h(e);
            lkw_size off = lkw_scrolled_offset(sv);
            lkw_scrolled_scroll_to(sv, off.w, max32(off.h + dy, 0));
            lkw_rect r = caret_rect(e);
            r.y -= dy;
            lkw_widget_scroll_into_view(&e->base, r);
            e->show = false;
        }
        return true;
    }
    case LK_KEY_HOME:
    case LK_KEY_END:
        if (ev->pressed) {
            bool home = ev->key == LK_KEY_HOME;
            size_t k = line_of(e, e->caret);
            size_t pos = ctrl ? (home ? 0 : n) : (home ? e->v[k].start : line_limit(e, k));
            move_to(e, pos, shift);
            e->goal_x = -1;
        }
        return true;
    case LK_KEY_BACKSPACE:
    case LK_KEY_DELETE:
        if (!ev->pressed || !ed)
            return true;
        if (has_sel(e)) {
            delete_sel(e);
        } else {
            bool back = ev->key == LK_KEY_BACKSPACE;
            size_t to = back ? (ctrl ? word_left(e, e->caret) : prev_cluster(e, e->caret))
                             : (ctrl ? word_right(e, e->caret) : next_cluster(e, e->caret));
            if (to == e->caret)
                return true;
            size_t lo = min_sz(to, e->caret), hi = max_sz(to, e->caret);
            if (!replace(e, lo, hi - lo, "", 0, back ? U_BACK : U_DEL))
                return true;
        }
        changed(e);
        return true;
    case LK_KEY_RETURN:
    case KEY_KP_ENTER:
        if (ctrl || !ed)
            return false; /* the window's default button */
        if (ev->pressed && insert_text(e, "\n", 1, U_TYPE))
            changed(e);
        return true;
    case LK_KEY_TAB:
        if (ctrl || shift || !ed)
            return false; /* traversal */
        if (ev->pressed && insert_text(e, TAB_SPACES, 4, U_TYPE))
            changed(e);
        return true;
    default:
        break;
    }
    if (!ctrl)
        return false;
    if (shift) {
        if (ev->key != KEY_Z)
            return false;
        if (ev->pressed && ed && redo(e))
            changed(e);
        return true;
    }
    switch (ev->key) {
    case KEY_A:
        if (ev->pressed)
            select_range(e, 0, n);
        return true;
    case KEY_C:
        if (ev->pressed)
            copy_sel(e);
        return true;
    case KEY_X:
        if (ev->pressed && ed && has_sel(e)) {
            copy_sel(e);
            delete_sel(e);
            changed(e);
        }
        return true;
    case KEY_V:
        if (ev->pressed && ed && paste(e))
            changed(e);
        return true;
    case KEY_Z:
    case KEY_Y:
        if (ev->pressed && ed && (ev->key == KEY_Z ? undo(e) : redo(e)))
            changed(e);
        return true;
    default:
        return false;
    }
}

static void drag_to(editor *e, size_t pos)
{
    size_t lo, hi;
    if (e->mode == 1) {
        move_to(e, pos, true);
        return;
    }
    if (e->mode == 2) {
        word_around(e, pos, &lo, &hi);
    } else {
        lo = line_start_of(e, pos);
        hi = line_end_of(e, pos);
        hi += hi < tlen(e);
    }
    if (pos < e->word_lo)
        select_range(e, e->word_hi, lo);
    else
        select_range(e, e->word_lo, max_sz(hi, e->word_hi));
}

static bool ed_event(lkw_widget *w, const lkw_event *ev)
{
    editor *e = (editor *)w;
    bool used;
    e->show = false;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS: {
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        uint64_t now = w->window ? lkw__now(w->window->app) : 0;
        int32_t dx = ev->x - e->last_x, dy = ev->y - e->last_y;
        bool again = e->clicks > 0 && now - e->last_click < DCLICK_MS &&
                     dx * dx + dy * dy <= 16;
        e->clicks = again ? (e->clicks % 3) + 1 : 1;
        e->last_click = now;
        e->last_x = ev->x;
        e->last_y = ev->y;
        e->mode = e->clicks;
        e->dragging = true;
        e->goal_x = -1;
        size_t pos = pos_at(e, ev->x, ev->y);
        if (e->mode == 1) {
            move_to(e, pos, (ev->mods & LK_MOD_SHIFT) != 0);
        } else {
            if (e->mode == 2) {
                word_around(e, pos, &e->word_lo, &e->word_hi);
            } else { /* the whole line, with its line break */
                e->word_lo = line_start_of(e, pos);
                e->word_hi = line_end_of(e, pos);
                e->word_hi += e->word_hi < tlen(e);
            }
            select_range(e, e->word_lo, e->word_hi);
        }
        used = true;
        break;
    }
    case LKW_EV_POINTER_MOTION:
        if (e->dragging)
            drag_to(e, pos_at(e, ev->x, ev->y));
        used = e->dragging;
        break;
    case LKW_EV_POINTER_RELEASE:
        e->dragging = false;
        return true;
    case LKW_EV_KEY:
        used = ed_key(e, ev);
        break;
    case LKW_EV_TEXT:
        if (e->editable && ev->text && *ev->text) {
            free(e->pre);
            e->pre = NULL;
            if (insert_text(e, ev->text, strlen(ev->text), U_TYPE))
                changed(e);
        }
        used = true;
        break;
    case LKW_EV_PREEDIT:
        free(e->pre);
        e->pre = NULL;
        if (e->editable && ev->text && *ev->text) {
            e->pre = lkw__strdup(ev->text);
            e->pre_cursor = ev->cursor;
            if (e->pre && strlen(e->pre) > 255)
                e->pre[255] = '\0';
            e->show = true;
        }
        caret_visible(e);
        used = true;
        break;
    case LKW_EV_FOCUS_IN:
        blink_start(e);
        return true;
    case LKW_EV_FOCUS_OUT:
        blink_stop(e);
        free(e->pre);
        e->pre = NULL;
        e->dragging = false;
        e->undo_break = true;
        lkw_widget_redraw(w);
        return true;
    default:
        return false;
    }
    if (e->show)
        show_caret(e);
    e->show = false;
    return used;
}

static const lkw_class editor_class = {
    "text-editor", sizeof(editor), ed_destroy, ed_measure, ed_layout, ed_draw,
    ed_event, NULL,
};

/* ---- API ---------------------------------------------------------------------------- */

static editor *as_editor(const lkw_widget *w)
{
    return w && w->cls == &editor_class ? (editor *)w : NULL;
}

lkw_widget *lkw_text_editor_new(lkw_widget *parent, const char *text)
{
    editor *e = (editor *)lkw_widget_new(&editor_class, parent);
    if (!e)
        return NULL;
    e->cap = 4096;
    e->g = malloc(e->cap);
    e->v = malloc(64 * sizeof *e->v);
    if (!e->g || !e->v) {
        lkw_widget_destroy(&e->base);
        return NULL;
    }
    e->gap0 = 0;
    e->gap1 = e->cap;
    e->capv = 64;
    e->nv = 1;
    e->v[0] = (vline){ 0, 0, 0 };
    memset(e->ascii_w, 0xFF, sizeof e->ascii_w);
    memset(e->ascii_k, 0x80, sizeof e->ascii_k); /* INT8_MIN */
    e->px = lkw_widget_font_size(&e->base);
    e->editable = true;
    e->goal_x = -1;
    e->undo_break = true;
    e->base.focusable = true;
    lkw_text_editor_set_text(&e->base, text);
    return &e->base;
}

void lkw_text_editor_set_text(lkw_widget *w, const char *text)
{
    editor *e = as_editor(w);
    if (!e)
        return;
    e->gap0 = 0;
    e->gap1 = e->cap;
    e->nl = 0;
    e->caret = e->anchor = 0;
    e->nv = 1;
    e->v[0] = (vline){ 0, 0, 0 };
    e->max_w = 0;
    free(e->pre);
    e->pre = NULL;
    if (text && *text)
        insert_text(e, text, strlen(text), U_NONE);
    e->caret = e->anchor = 0;
    e->goal_x = -1;
    clear_undo(e);
    lkw_widget_relayout(w);
}

char *lkw_text_editor_get_text(const lkw_widget *w, size_t *len)
{
    editor *e = as_editor(w);
    size_t n = e ? tlen(e) : 0;
    char *s = malloc(n + 1);
    if (s) {
        if (e)
            copy_out(e, 0, n, s);
        s[n] = '\0';
    }
    if (len)
        *len = s ? n : 0;
    return s;
}

size_t lkw_text_editor_length(const lkw_widget *w)
{
    editor *e = as_editor(w);
    return e ? tlen(e) : 0;
}

void lkw_text_editor_set_wrap(lkw_widget *w, bool wrap)
{
    editor *e = as_editor(w);
    if (!e || e->wrap == wrap)
        return;
    e->wrap = wrap;
    reflow_all(e);
    lkw_widget_relayout(w);
}

void lkw_text_editor_set_editable(lkw_widget *w, bool editable)
{
    editor *e = as_editor(w);
    if (!e)
        return;
    e->editable = editable;
    if (!editable) {
        blink_stop(e);
        free(e->pre);
        e->pre = NULL;
        if (w->window)
            lkw__text_input(w->window, w, false, (lkw_rect){ 0, 0, 0, 0 });
    } else if (w->focused) {
        blink_start(e);
    }
    lkw_widget_redraw(w);
}

bool lkw_text_editor_insert(lkw_widget *w, const char *text)
{
    editor *e = as_editor(w);
    if (!e || !text)
        return false;
    e->undo_break = true;
    bool ok = insert_text(e, text, strlen(text), U_OTHER);
    e->undo_break = true;
    if (ok)
        show_caret(e);
    e->show = false;
    return ok;
}

/* A byte offset made valid: within the text, on a character boundary. */
static size_t boundary(const editor *e, size_t pos)
{
    size_t n = tlen(e), p = pos > n ? n : pos;
    while (p > 0 && p < n && lkw__utf8_cont(at(e, p)))
        p--;
    return p;
}

void lkw_text_editor_select(lkw_widget *w, size_t start, size_t end)
{
    editor *e = as_editor(w);
    if (!e)
        return;
    select_range(e, boundary(e, start), boundary(e, end));
    e->goal_x = -1;
    show_caret(e);
    e->show = false;
}

void lkw_text_editor_selection(const lkw_widget *w, size_t *start, size_t *end)
{
    editor *e = as_editor(w);
    *start = e ? sel_lo(e) : 0;
    *end = e ? sel_hi(e) : 0;
}

size_t lkw_text_editor_caret(const lkw_widget *w)
{
    editor *e = as_editor(w);
    return e ? e->caret : 0;
}

bool lkw_text_editor_undo(lkw_widget *w)
{
    editor *e = as_editor(w);
    bool ok = e && undo(e);
    if (ok) {
        show_caret(e);
        e->show = false;
    }
    return ok;
}

bool lkw_text_editor_redo(lkw_widget *w)
{
    editor *e = as_editor(w);
    bool ok = e && redo(e);
    if (ok) {
        show_caret(e);
        e->show = false;
    }
    return ok;
}

bool lkw_text_editor_copy(lkw_widget *w)
{
    editor *e = as_editor(w);
    if (!e || !has_sel(e))
        return false;
    copy_sel(e);
    return true;
}

bool lkw_text_editor_cut(lkw_widget *w)
{
    editor *e = as_editor(w);
    if (!e || !e->editable || !has_sel(e))
        return false;
    copy_sel(e);
    delete_sel(e);
    show_caret(e);
    e->show = false;
    return true;
}

bool lkw_text_editor_paste(lkw_widget *w)
{
    editor *e = as_editor(w);
    if (!e || !e->editable || !paste(e))
        return false;
    show_caret(e);
    e->show = false;
    return true;
}

int32_t lkw_text_editor_line_count(const lkw_widget *w)
{
    editor *e = as_editor(w);
    return e ? (int32_t)e->nl + 1 : 0;
}

void lkw_text_editor_caret_position(const lkw_widget *w, int32_t *line,
                                    int32_t *column)
{
    editor *e = as_editor(w);
    int32_t l = 0, c = 0;
    if (e) {
        size_t s = line_start_of(e, e->caret);
        for (size_t i = 0; i < s; i++)
            l += at(e, i) == '\n';
        for (size_t i = s; i < e->caret; i = next_cp(e, i))
            c++;
    }
    if (line)
        *line = l;
    if (column)
        *column = c;
}

void lkw_text_editor_on_change(lkw_widget *w, lkw_callback fn, void *ud)
{
    editor *e = as_editor(w);
    if (e) {
        e->change_fn = fn;
        e->change_ud = ud;
    }
}
