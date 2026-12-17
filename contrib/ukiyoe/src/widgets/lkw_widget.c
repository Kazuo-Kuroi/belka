/* SPDX-License-Identifier: MIT */
/*
 * lkw_widget.c - the widget tree, painting with clipping, drawing helpers.
 */
#include <stdlib.h>
#include <string.h>

#include "lkw_internal.h"

char *lkw__strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

/* ---- Tree ------------------------------------------------------------------ */

static void attach(lkw_widget *w, lkw_widget *parent)
{
    w->parent = parent;
    w->window = parent->window;
    w->prev = parent->last_child;
    if (parent->last_child)
        parent->last_child->next = w;
    else
        parent->first_child = w;
    parent->last_child = w;
}

static void detach(lkw_widget *w)
{
    lkw_widget *p = w->parent;
    if (!p)
        return;
    if (w->prev)
        w->prev->next = w->next;
    else
        p->first_child = w->next;
    if (w->next)
        w->next->prev = w->prev;
    else
        p->last_child = w->prev;
    w->parent = w->prev = w->next = NULL;
}

lkw_widget *lkw_widget_new(const lkw_class *cls, lkw_widget *parent)
{
    if (!cls || cls->size < sizeof(lkw_widget))
        return NULL;
    lkw_widget *w = calloc(1, cls->size);
    if (!w)
        return NULL;
    w->cls = cls;
    w->visible = true;
    w->enabled = true;
    parent = lkw__content_parent(parent);
    if (parent) {
        attach(w, parent);
        lkw_widget_relayout(parent);
    }
    return w;
}

/* The window's references to anything in the subtree go away now. */
void lkw__forget(lkw_window *win, lkw_widget *gone)
{
    if (!win)
        return;
    for (lkw_widget *x = win->ti_owner; x; x = x->parent)
        if (x == gone) {
            lkw__text_input(win, win->ti_owner, false, (lkw_rect){ 0, 0, 0, 0 });
            break;
        }
    lkw_widget **refs[6] = { &win->focus, &win->hover, &win->grab,
                             &win->def, &win->cancel, &win->popup_owner };
    for (int i = 0; i < 6; i++)
        for (lkw_widget *x = *refs[i]; x; x = x->parent)
            if (x == gone) {
                if (i == 0)
                    (*refs[i])->focused = false;
                if (i == 1)
                    (*refs[i])->hovered = false;
                *refs[i] = NULL;
                break;
            }
}

static void free_tree(lkw_widget *w)
{
    lkw_widget *c = w->first_child;
    while (c) {
        lkw_widget *n = c->next;
        free_tree(c);
        c = n;
    }
    for (struct lkw_notify *n = w->notify; n;) {
        struct lkw_notify *next = n->next;
        n->fn(w, n->ud);
        free(n);
        n = next;
    }
    w->notify = NULL;
    if (w->cls->destroy)
        w->cls->destroy(w);
    free(w->tooltip);
    free(w);
}

void lkw_widget_destroy(lkw_widget *w)
{
    if (!w)
        return;
    lkw_window *win = w->window;
    lkw__forget(win, w);
    lkw_widget *p = w->parent;
    detach(w);
    if (p)
        lkw_widget_relayout(p);
    /* Freed after the current event: a callback may destroy the widget
     * that is calling it. */
    if (win && win->app) {
        w->next = win->app->graveyard;
        win->app->graveyard = w;
    } else {
        free_tree(w);
    }
}

void lkw__free_graveyard(lkw_app *app)
{
    while (app->graveyard) {
        lkw_widget *w = app->graveyard;
        app->graveyard = w->next;
        free_tree(w);
    }
}

void lkw_widget_set_rect(lkw_widget *w, lkw_rect r)
{
    w->rect = r;
    lkw_widget_relayout(w);
}

void lkw_widget_set_visible(lkw_widget *w, bool visible)
{
    if (w->visible == visible)
        return;
    w->visible = visible;
    if (!visible)
        lkw__forget(w->window, w);
    lkw_widget_relayout(w->parent ? w->parent : w);
}

void lkw_widget_set_enabled(lkw_widget *w, bool enabled)
{
    if (w->enabled == enabled)
        return;
    w->enabled = enabled;
    if (!enabled && w->window && w->window->focus == w) {
        w->window->focus = NULL;
        w->focused = false;
    }
    lkw_widget_redraw(w);
}

bool lkw_widget_on_destroy(lkw_widget *w, void (*fn)(lkw_widget *, void *),
                           void *ud)
{
    if (!w || !fn)
        return false;
    struct lkw_notify *n = malloc(sizeof *n), **tail = &w->notify;
    if (!n)
        return false;
    n->next = NULL;
    n->fn = fn;
    n->ud = ud;
    while (*tail)
        tail = &(*tail)->next;
    *tail = n;
    return true;
}

void lkw_widget_set_tooltip(lkw_widget *w, const char *text)
{
    if (!w)
        return;
    char *t = NULL;
    size_t n = text ? strlen(text) : 0;
    if (n) {
        t = malloc(n + 1);
        if (!t)
            return;
        n = lkw__clean_text(text, n, t, false);
        /* At most LK_TOOLTIP_TEXT_MAX bytes, cut between characters. */
        if (n > LK_TOOLTIP_TEXT_MAX) {
            n = LK_TOOLTIP_TEXT_MAX;
            while (n && lkw__utf8_cont((unsigned char)t[n]))
                n--;
        }
        t[n] = '\0';
        if (!n) {
            free(t);
            t = NULL;
        }
    }
    free(w->tooltip);
    w->tooltip = t;
    lkw_widget_redraw(w);
}

const char *lkw_widget_tooltip(const lkw_widget *w)
{
    return w ? w->tooltip : NULL;
}

void lkw_widget_redraw(lkw_widget *w)
{
    if (w && w->window)
        w->window->dirty = true;
}

void lkw_widget_relayout(lkw_widget *w)
{
    if (w && w->window) {
        w->window->need_layout = true;
        w->window->dirty = true;
    }
}

void lkw_widget_measure(lkw_widget *w, lkw_size *min, lkw_size *natural)
{
    lkw_size mn = w->min_size, nat = w->min_size;
    if (w->cls->measure)
        w->cls->measure(w, &mn, &nat);
    if (nat.w < mn.w)
        nat.w = mn.w;
    if (nat.h < mn.h)
        nat.h = mn.h;
    if (min)
        *min = mn;
    if (natural)
        *natural = nat;
}

lk_display *lkw_widget_display(const lkw_widget *w)
{
    return w->window && w->window->app ? w->window->app->d : NULL;
}

/* ---- Font sizes -------------------------------------------------------------- */

uint32_t lkw__font_px(lk_display *d, uint32_t px)
{
    uint32_t sizes[32];
    int n = d ? lk_font_sizes(d, sizes, 32) : 0;
    if (n <= 0)
        return px ? px : LK_FONT_SIZE_FALLBACK;
    if (!px)
        return lk_default_font_size(d);
    uint32_t best = sizes[0];
    for (int i = 1; i < n && i < 32; i++) {
        uint32_t db = best > px ? best - px : px - best;
        uint32_t di = sizes[i] > px ? sizes[i] - px : px - sizes[i];
        if (di < db)
            best = sizes[i];
    }
    return best;
}

void lkw_widget_set_font_size(lkw_widget *w, uint32_t px)
{
    if (!w || w->font_size == px)
        return;
    w->font_size = px;
    lkw_widget_relayout(w);
}

uint32_t lkw_widget_font_size(const lkw_widget *w)
{
    uint32_t px = 0;
    for (const lkw_widget *x = w; x && !px; x = x->parent)
        px = x->font_size;
    lkw_app *app = w && w->window ? w->window->app : NULL;
    if (!px && app)
        px = app->font_px;
    return lkw__font_px(app ? app->d : NULL, px);
}

static int32_t width_sized(lk_display *d, uint32_t face, uint32_t px,
                           const char *text, size_t len)
{
    int32_t w = d ? lk_text_width_sized(d, face, px, text, len) : -1;
    return w >= 0 ? w : (int32_t)len * 8;
}

static int32_t line_sized(lk_display *d, uint32_t px)
{
    int h = d ? lk_line_height_sized(d, px) : -1;
    return h > 0 ? h : 16;
}

int32_t lkw_widget_text_width(const lkw_widget *w, uint32_t face,
                              const char *text, size_t len)
{
    return width_sized(lkw_widget_display(w), face, lkw_widget_font_size(w),
                       text, len);
}

int32_t lkw_widget_line_height(const lkw_widget *w)
{
    return line_sized(lkw_widget_display(w), lkw_widget_font_size(w));
}

lkw_painter lkw__painter(lkw_window *win)
{
    lk_display *d = win->app->d;
    lkw_painter p = { win->ctx, d, { 0, 0, win->w, win->h },
                      lkw_widget_font_size(win->root), lkw__font_px(d, 0),
                      LK_FONT_SIZE_DEFAULT };
    return p;
}

uint32_t lkw_painter_font_size(lkw_painter *p) { return p->px; }

int32_t lkw_painter_text_width(lkw_painter *p, uint32_t face,
                               const char *text, size_t len)
{
    return width_sized(p->d, face, p->px, text, len);
}

int32_t lkw_painter_line_height(lkw_painter *p)
{
    return line_sized(p->d, p->px);
}

/* ---- Painting -------------------------------------------------------------- */

static lkw_rect intersect(lkw_rect a, lkw_rect b)
{
    int32_t x0 = a.x > b.x ? a.x : b.x, y0 = a.y > b.y ? a.y : b.y;
    int32_t x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int32_t y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    lkw_rect r = { x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 };
    return r;
}

/* Each widget draws with the clip set to its rectangle (within its
 * parent's), so it cannot draw outside itself. */
void lkw__paint(lkw_widget *w, lkw_painter *p)
{
    if (!w->visible)
        return;
    lkw_rect saved = p->clip;
    uint32_t saved_px = p->px;
    if (w->font_size)
        p->px = lkw__font_px(p->d, w->font_size);
    p->clip = intersect(saved, w->rect);
    if (p->clip.w > 0 && p->clip.h > 0) {
        if (w->cls->draw) {
            lk_clip(p->ctx, p->clip.x, p->clip.y, p->clip.w, p->clip.h);
            /* The list changes size only where widgets do; the default
             * size is named as such, so a list all at the default size
             * never names one. */
            uint32_t want = p->px == p->def_px ? LK_FONT_SIZE_DEFAULT : p->px;
            if (want != p->list_px) {
                lk_font_size(p->ctx, want);
                p->list_px = want;
            }
            w->cls->draw(w, p);
        }
        for (lkw_widget *c = w->first_child; c; c = c->next)
            lkw__paint(c, p);
    }
    p->clip = saved;
    p->px = saved_px;
}

lkw_widget *lkw__hit(lkw_widget *w, int32_t x, int32_t y)
{
    if (!w->visible || x < w->rect.x || y < w->rect.y ||
        x >= w->rect.x + w->rect.w || y >= w->rect.y + w->rect.h)
        return NULL;
    /* The last child is drawn last, so it is on top. */
    for (lkw_widget *c = w->last_child; c; c = c->prev) {
        lkw_widget *h = lkw__hit(c, x, y);
        if (h)
            return h;
    }
    return w;
}

lk_ctx *lkw_painter_ctx(lkw_painter *p) { return p->ctx; }

lkw_rect lkw_painter_clip(lkw_painter *p, lkw_rect r)
{
    lkw_rect saved = p->clip;
    p->clip = intersect(saved, r);
    lk_clip(p->ctx, p->clip.x, p->clip.y, p->clip.w, p->clip.h);
    return saved;
}

void lkw_painter_restore(lkw_painter *p, lkw_rect saved)
{
    p->clip = saved;
    lk_clip(p->ctx, saved.x, saved.y, saved.w, saved.h);
}
lk_display *lkw_painter_display(lkw_painter *p) { return p->d; }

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

void lkw_draw_bevel(lkw_painter *p, lkw_rect r, bool sunken)
{
    uint32_t light = sunken ? LKW_COLOR_SHADOW : LKW_COLOR_HIGHLIGHT;
    uint32_t dark = sunken ? LKW_COLOR_HIGHLIGHT : LKW_COLOR_SHADOW;
    if (r.w <= 0 || r.h <= 0)
        return;
    lk_fill_rect(p->ctx, r.x, r.y, r.w, 1, light);
    lk_fill_rect(p->ctx, r.x, r.y, 1, r.h, light);
    lk_fill_rect(p->ctx, r.x, r.y + r.h - 1, r.w, 1, dark);
    lk_fill_rect(p->ctx, r.x + r.w - 1, r.y + 1, 1, r.h - 1, dark);
}

void lkw_draw_button_face(lkw_painter *p, lkw_rect r, uint32_t face,
                          bool pressed)
{
    uint32_t hi = shade(face, 26), lo = shade(face, -22);
    lk_fill_rect_gradient(p->ctx, r.x, r.y, r.w, r.h, pressed ? lo : hi,
                          pressed ? hi : lo);
    lkw_draw_bevel(p, r, pressed);
}

void lkw_draw_focus(lkw_painter *p, lkw_rect r)
{
    lk_rect(p->ctx, r.x + 1, r.y + 1, r.w - 2, r.h - 2, LKW_COLOR_OUTLINE);
}

void lkw_draw_text(lkw_painter *p, int32_t x, int32_t y, const char *text,
                   uint32_t color, bool disabled)
{
    lkw_draw_text_face(p, LK_FACE_REGULAR, x, y, text, color, disabled);
}

void lkw_draw_text_face(lkw_painter *p, uint32_t face, int32_t x, int32_t y,
                        const char *text, uint32_t color, bool disabled)
{
    size_t n = strlen(text);
    /* Lists stay regular between widgets: a face is set only around the
     * text that needs it. */
    if (face != LK_FACE_REGULAR)
        lk_font(p->ctx, face);
    if (disabled) {
        lk_text(p->ctx, x + 1, y + 1, LKW_COLOR_HIGHLIGHT, text, n);
        color = LKW_COLOR_TEXT_DIM;
    }
    lk_text(p->ctx, x, y, color, text, n);
    if (face != LK_FACE_REGULAR)
        lk_font(p->ctx, LK_FACE_REGULAR);
}

int32_t lkw_text_width(lk_display *d, const char *text)
{
    return lkw_text_width_face(d, LK_FACE_REGULAR, text);
}

int32_t lkw_text_width_face(lk_display *d, uint32_t face, const char *text)
{
    size_t n = strlen(text);
    int32_t w = d ? lk_text_width_face(d, face, text, n) : -1;
    return w >= 0 ? w : (int32_t)n * 8;
}

int32_t lkw_line_height(lk_display *d)
{
    int h = d ? lk_line_height(d) : 0;
    return h > 0 ? h : 16;
}

void lkw_draw_text_centered(lkw_painter *p, lkw_rect r, const char *text,
                            uint32_t color, bool disabled)
{
    int32_t tw = lkw_painter_text_width(p, LK_FACE_REGULAR, text,
                                        strlen(text));
    int32_t lh = lkw_painter_line_height(p);
    lkw_draw_text(p, r.x + (r.w - tw) / 2, r.y + (r.h - lh) / 2, text, color,
                  disabled);
}
