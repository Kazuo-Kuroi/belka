/* SPDX-License-Identifier: MIT */
/*
 * lkw_scroll.c - scrolling: the Motif-style scrollbar, the scrolled view
 * (a clipped viewport over a larger child) and the list.
 */
#include <stdlib.h>
#include <string.h>

#include "lkw_internal.h"

static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }
static int32_t min32(int32_t a, int32_t b) { return a < b ? a : b; }
static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* ---- Scrollbar ------------------------------------------------------------------ */

#define SB_THICK   17
#define SB_MIN_THUMB 12
#define REPEAT_MS  50
#define REPEAT_DELAY 6   /* ticks before repeating starts (300 ms) */

enum { PART_NONE, PART_DEC, PART_INC, PART_PAGE_DEC, PART_PAGE_INC, PART_THUMB };

typedef struct {
    lkw_widget   base;
    bool         vertical;
    int32_t      value, page, total, step;
    int          held;           /* PART_* being pressed */
    int32_t      grab;           /* pointer offset into the thumb */
    int32_t      along;          /* last pointer position along the bar */
    lkw_app     *timer_app;
    lkw_timer    timer;
    int          ticks;
    int32_t      wheel_acc;
    lkw_callback fn;
    void        *ud;
} scrollbar;

static const lkw_class scrollbar_class;

static int32_t sb_max(const scrollbar *s) { return max32(s->total - s->page, 0); }

typedef struct {
    int32_t start, len;      /* the bar along its axis */
    int32_t arrow;           /* arrow button length */
    int32_t t0, tlen;        /* trough between the arrows */
    int32_t thumb, thumb_len;/* thumb start (absolute) and length */
} sb_geom;

static sb_geom sb_geometry(const scrollbar *s)
{
    sb_geom g;
    lkw_rect r = s->base.rect;
    g.start = s->vertical ? r.y : r.x;
    g.len = s->vertical ? r.h : r.w;
    int32_t thick = s->vertical ? r.w : r.h;
    g.arrow = min32(thick, g.len / 2);
    g.t0 = g.start + g.arrow;
    g.tlen = max32(g.len - 2 * g.arrow, 0);
    if (s->total > s->page && s->total > 0) {
        g.thumb_len = (int32_t)((int64_t)g.tlen * s->page / s->total);
        g.thumb_len = clamp32(g.thumb_len, min32(SB_MIN_THUMB, g.tlen), g.tlen);
        int32_t travel = g.tlen - g.thumb_len, m = sb_max(s);
        g.thumb = g.t0 + (m > 0 ? (int32_t)((int64_t)travel * s->value / m) : 0);
    } else {
        g.thumb_len = g.tlen;
        g.thumb = g.t0;
    }
    return g;
}

static void sb_set_value(scrollbar *s, int32_t v, bool user)
{
    v = clamp32(v, 0, sb_max(s));
    if (v == s->value)
        return;
    s->value = v;
    lkw_widget_redraw(&s->base);
    if (user && s->fn)
        s->fn(&s->base, s->ud);
}

static int sb_part_at(const scrollbar *s, int32_t along)
{
    sb_geom g = sb_geometry(s);
    if (along < g.t0)
        return PART_DEC;
    if (along >= g.t0 + g.tlen)
        return PART_INC;
    if (s->total <= s->page)
        return PART_NONE;
    if (along < g.thumb)
        return PART_PAGE_DEC;
    if (along >= g.thumb + g.thumb_len)
        return PART_PAGE_INC;
    return PART_THUMB;
}

/* One step of what the held part does. Paging stops at the pointer. */
static void sb_act(scrollbar *s)
{
    int32_t page = max32(s->page - s->step, s->step);
    switch (s->held) {
    case PART_DEC:      sb_set_value(s, s->value - s->step, true); break;
    case PART_INC:      sb_set_value(s, s->value + s->step, true); break;
    case PART_PAGE_DEC:
    case PART_PAGE_INC:
        if (sb_part_at(s, s->along) == s->held)
            sb_set_value(s, s->value + (s->held == PART_PAGE_DEC ? -page : page),
                         true);
        break;
    default:
        break;
    }
}

static void sb_tick(void *ud)
{
    scrollbar *s = ud;
    if (++s->ticks > REPEAT_DELAY)
        sb_act(s);
}

static void sb_stop(scrollbar *s)
{
    if (s->timer_app) {
        lkw_timer_remove(s->timer_app, s->timer);
        s->timer_app = NULL;
    }
    if (s->held) {
        s->held = PART_NONE;
        lkw_widget_redraw(&s->base);
    }
}

static void sb_destroy(lkw_widget *w) { sb_stop((scrollbar *)w); }

static void sb_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    bool v = ((scrollbar *)w)->vertical;
    *mn = v ? (lkw_size){ SB_THICK, 2 * SB_THICK } : (lkw_size){ 2 * SB_THICK, SB_THICK };
    *nat = v ? (lkw_size){ SB_THICK, 100 } : (lkw_size){ 100, SB_THICK };
}

/* An arrow button pointing up/down (vertical) or left/right. */
static void sb_arrow(lkw_painter *p, lkw_rect r, bool vertical, bool inc,
                     bool down, bool enabled)
{
    lkw_draw_button_face(p, r, LKW_COLOR_FACE, down);
    int32_t cx = r.x + r.w / 2 + (down ? 1 : 0), cy = r.y + r.h / 2 + (down ? 1 : 0);
    int32_t a = max32(min32(r.w, r.h) / 4, 2);
    lk_point t[3];
    if (vertical) {
        int32_t tip = inc ? cy + a / 2 + 1 : cy - a / 2 - 1;
        int32_t base = inc ? tip - a : tip + a;
        t[0] = (lk_point){ cx, tip };
        t[1] = (lk_point){ cx - a, base };
        t[2] = (lk_point){ cx + a, base };
    } else {
        int32_t tip = inc ? cx + a / 2 + 1 : cx - a / 2 - 1;
        int32_t base = inc ? tip - a : tip + a;
        t[0] = (lk_point){ tip, cy };
        t[1] = (lk_point){ base, cy - a };
        t[2] = (lk_point){ base, cy + a };
    }
    lk_fill_polygon(lkw_painter_ctx(p), t, 3,
                    enabled ? LKW_COLOR_TEXT : LKW_COLOR_TEXT_DIM);
}

static void sb_draw(lkw_widget *w, lkw_painter *p)
{
    scrollbar *s = (scrollbar *)w;
    lkw_rect r = w->rect;
    sb_geom g = sb_geometry(s);
    bool can = w->enabled && s->total > s->page;
    lk_fill_rect(lkw_painter_ctx(p), r.x, r.y, r.w, r.h, 0x8C8C8Cu);
    lkw_draw_bevel(p, r, true);
    lkw_rect a1, a2, th;
    if (s->vertical) {
        a1 = (lkw_rect){ r.x, g.start, r.w, g.arrow };
        a2 = (lkw_rect){ r.x, g.start + g.len - g.arrow, r.w, g.arrow };
        th = (lkw_rect){ r.x + 1, g.thumb, r.w - 2, g.thumb_len };
    } else {
        a1 = (lkw_rect){ g.start, r.y, g.arrow, r.h };
        a2 = (lkw_rect){ g.start + g.len - g.arrow, r.y, g.arrow, r.h };
        th = (lkw_rect){ g.thumb, r.y + 1, g.thumb_len, r.h - 2 };
    }
    sb_arrow(p, a1, s->vertical, false, s->held == PART_DEC, can && s->value > 0);
    sb_arrow(p, a2, s->vertical, true, s->held == PART_INC,
             can && s->value < sb_max(s));
    if (can && g.thumb_len > 0)
        lkw_draw_button_face(p, th, LKW_COLOR_FACE, false);
    if (w->focused)
        lkw_draw_focus(p, r);
}

/* Wheel amount d (1/120 notch) as pixels: three steps per notch, with
 * the remainder kept so small touchpad amounts add up. */
static int32_t wheel_pixels(int32_t d, int32_t step, int32_t *acc)
{
    int64_t t = (int64_t)d * 3 * step + *acc;
    int32_t px = (int32_t)(t / 120);
    *acc = (int32_t)(t - (int64_t)px * 120);
    return px;
}

/* The amount along an axis: Shift turns vertical scrolling horizontal. */
static int32_t wheel_along(const lkw_event *ev, bool vertical)
{
    int32_t dx = ev->scroll_x, dy = ev->scroll_y;
    if ((ev->mods & LK_MOD_SHIFT) && !dx) {
        dx = dy;
        dy = 0;
    }
    return vertical ? dy : dx;
}

static bool sb_event(lkw_widget *w, const lkw_event *ev)
{
    scrollbar *s = (scrollbar *)w;
    int32_t along = s->vertical ? ev->y : ev->x;
    switch (ev->type) {
    case LKW_EV_SCROLL: {
        /* A horizontal bar takes the wheel's vertical turns too. */
        int32_t d = wheel_along(ev, s->vertical);
        if (!s->vertical && !d)
            d = ev->scroll_y;
        sb_set_value(s, s->value + wheel_pixels(d, s->step, &s->wheel_acc), true);
        return true;
    }
    case LKW_EV_POINTER_PRESS: {
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        sb_stop(s);
        s->along = along;
        s->held = sb_part_at(s, along);
        if (s->held == PART_THUMB) {
            s->grab = along - sb_geometry(s).thumb;
        } else if (s->held != PART_NONE) {
            sb_act(s);
            if (w->window) {
                s->ticks = 0;
                s->timer_app = w->window->app;
                s->timer = lkw_timer_add(s->timer_app, REPEAT_MS, true, sb_tick, s);
                if (!s->timer)
                    s->timer_app = NULL;
            }
        }
        lkw_widget_redraw(w);
        return true;
    }
    case LKW_EV_POINTER_MOTION:
        s->along = along;
        if (s->held == PART_THUMB) {
            sb_geom g = sb_geometry(s);
            int32_t travel = g.tlen - g.thumb_len;
            int64_t off = along - s->grab - g.t0;
            if (travel > 0)
                sb_set_value(s, (int32_t)((off * sb_max(s) + travel / 2) / travel),
                             true);
        }
        return s->held != PART_NONE;
    case LKW_EV_POINTER_RELEASE:
        sb_stop(s);
        return true;
    case LKW_EV_KEY: {
        /* A scrollbar on its own takes the focus: arrows step, Page
         * Up/Down page, Home/End go to the ends. */
        if (!ev->pressed || (ev->mods & (LK_MOD_CTRL | LK_MOD_ALT)))
            return false;
        int32_t page = max32(s->page, s->step), v = s->value;
        switch (ev->key) {
        case LK_KEY_LEFT:
        case LK_KEY_UP:
            if ((ev->key == LK_KEY_UP) != s->vertical)
                return false;
            v -= s->step;
            break;
        case LK_KEY_RIGHT:
        case LK_KEY_DOWN:
            if ((ev->key == LK_KEY_DOWN) != s->vertical)
                return false;
            v += s->step;
            break;
        case LK_KEY_PAGE_UP: v -= page; break;
        case LK_KEY_PAGE_DOWN: v += page; break;
        case LK_KEY_HOME: v = 0; break;
        case LK_KEY_END: v = sb_max(s); break;
        default: return false;
        }
        sb_set_value(s, v, true);
        return true;
    }
    default:
        return false;
    }
}

static const lkw_class scrollbar_class = {
    "scrollbar", sizeof(scrollbar), sb_destroy, sb_measure, NULL, sb_draw,
    sb_event, NULL,
};

lkw_widget *lkw_scrollbar_new(lkw_widget *parent, bool vertical,
                              lkw_callback fn, void *ud)
{
    scrollbar *s = (scrollbar *)lkw_widget_new(&scrollbar_class, parent);
    if (!s)
        return NULL;
    s->vertical = vertical;
    s->step = 1;
    s->base.focusable = true; /* not in a scrolled view: see below */
    s->fn = fn;
    s->ud = ud;
    return &s->base;
}

void lkw_scrollbar_set(lkw_widget *w, int32_t value, int32_t page,
                       int32_t total)
{
    if (!w || w->cls != &scrollbar_class)
        return;
    scrollbar *s = (scrollbar *)w;
    s->total = max32(total, 0);
    s->page = max32(page, 0);
    s->value = clamp32(value, 0, sb_max(s));
    lkw_widget_redraw(w);
}

void lkw_scrollbar_set_step(lkw_widget *w, int32_t step)
{
    if (w && w->cls == &scrollbar_class)
        ((scrollbar *)w)->step = max32(step, 1);
}

int32_t lkw_scrollbar_get(const lkw_widget *w)
{
    return w && w->cls == &scrollbar_class ? ((const scrollbar *)w)->value : 0;
}

/* ---- Scrolled view -------------------------------------------------------------- */

#define SV_GAP 2

typedef struct {
    lkw_widget  base;
    lkw_widget *vbar, *hbar, *viewport;
    int32_t     sx, sy;           /* scroll offsets */
    int32_t     nat_w, nat_h;     /* natural viewport size; 0 = default */
    int32_t     acc_x, acc_y;     /* wheel remainders */
    lkw_rect    frame;            /* the sunken frame around the viewport */
} scrolled;

static const lkw_class scrolled_class;

static const lkw_class viewport_class = {
    "viewport", sizeof(lkw_widget), NULL, NULL, NULL, NULL, NULL, NULL,
};

lkw_widget *lkw__content_parent(lkw_widget *parent)
{
    if (parent && parent->cls == &scrolled_class && ((scrolled *)parent)->viewport)
        return ((scrolled *)parent)->viewport;
    return parent;
}

static lkw_widget *sv_content(const scrolled *s)
{
    for (lkw_widget *c = s->viewport ? s->viewport->first_child : NULL; c; c = c->next)
        if (c->visible)
            return c;
    return NULL;
}

static void sv_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    scrolled *s = (scrolled *)w;
    lkw_size cn = { 0, 0 };
    lkw_widget *c = sv_content(s);
    if (c)
        lkw_widget_measure(c, NULL, &cn);
    int32_t frame = 2 * 2;
    *mn = (lkw_size){ 2 * SB_THICK + SV_GAP + frame + 16,
                      2 * SB_THICK + SV_GAP + frame + 16 };
    int32_t vw = s->nat_w > 0 ? s->nat_w : min32(cn.w, 400);
    int32_t vh = s->nat_h > 0 ? s->nat_h : min32(cn.h, 300);
    /* Room for the scrollbars that the natural size will need. */
    bool needv = cn.h > vh, needh = cn.w > vw;
    *nat = (lkw_size){ vw + frame + (needv ? SB_THICK + SV_GAP : 0),
                       vh + frame + (needh ? SB_THICK + SV_GAP : 0) };
}

static void sv_layout(lkw_widget *w)
{
    scrolled *s = (scrolled *)w;
    lkw_rect r = w->rect;
    lkw_widget *c = sv_content(s);
    lkw_size cn = { 0, 0 };
    if (c)
        lkw_widget_measure(c, NULL, &cn);
    /* Which scrollbars: each one shown takes room that may call for the
     * other. */
    int32_t fw = r.w, fh = r.h;
    bool needv = false, needh = false;
    for (int pass = 0; pass < 2; pass++) {
        needv = cn.h > fh - 4;
        if (needv)
            fw = r.w - SB_THICK - SV_GAP;
        needh = cn.w > fw - 4;
        if (needh)
            fh = r.h - SB_THICK - SV_GAP;
    }
    fw = max32(fw, 4);
    fh = max32(fh, 4);
    s->frame = (lkw_rect){ r.x, r.y, fw, fh };
    lkw_rect vp = { r.x + 2, r.y + 2, fw - 4, fh - 4 };
    s->viewport->rect = vp;
    int32_t cw = max32(cn.w, vp.w), ch = max32(cn.h, vp.h);
    s->sx = clamp32(s->sx, 0, cw - vp.w);
    s->sy = clamp32(s->sy, 0, ch - vp.h);
    if (c)
        c->rect = (lkw_rect){ vp.x - s->sx, vp.y - s->sy, cw, ch };

    s->vbar->visible = needv;
    s->hbar->visible = needh;
    s->vbar->rect = (lkw_rect){ r.x + r.w - SB_THICK, r.y, SB_THICK, fh };
    s->hbar->rect = (lkw_rect){ r.x, r.y + r.h - SB_THICK, fw, SB_THICK };
    int32_t line = lkw_widget_line_height(w);
    lkw_scrollbar_set(s->vbar, s->sy, vp.h, ch);
    lkw_scrollbar_set(s->hbar, s->sx, vp.w, cw);
    lkw_scrollbar_set_step(s->vbar, line);
    lkw_scrollbar_set_step(s->hbar, line);
}

static void sv_draw(lkw_widget *w, lkw_painter *p)
{
    scrolled *s = (scrolled *)w;
    lkw_draw_bevel(p, s->frame, true);
    lkw_rect in = { s->frame.x + 1, s->frame.y + 1, s->frame.w - 2, s->frame.h - 2 };
    lk_rect(lkw_painter_ctx(p), in.x, in.y, in.w, in.h, LKW_COLOR_FACE);
}

/* The wheel scrolls three lines a notch along each axis that has a
 * scrollbar; with neither, the event goes on to an outer view. */
static bool sv_event(lkw_widget *w, const lkw_event *ev)
{
    scrolled *s = (scrolled *)w;
    if (ev->type != LKW_EV_SCROLL)
        return false;
    int32_t dx = wheel_along(ev, false), dy = wheel_along(ev, true);
    bool used = false;
    int32_t line = lkw_widget_line_height(w);
    if (dy && s->vbar->visible) {
        s->sy = max32(s->sy + wheel_pixels(dy, line, &s->acc_y), 0);
        used = true;
    }
    if (dx && s->hbar->visible) {
        s->sx = max32(s->sx + wheel_pixels(dx, line, &s->acc_x), 0);
        used = true;
    }
    if (used)
        lkw_widget_relayout(w); /* the layout clamps the offsets */
    return used;
}

static const lkw_class scrolled_class = {
    "scrolled", sizeof(scrolled), NULL, sv_measure, sv_layout, sv_draw,
    sv_event, NULL,
};

static void sv_bar_moved(lkw_widget *bar, void *ud)
{
    scrolled *s = ud;
    if (bar == s->vbar)
        s->sy = lkw_scrollbar_get(bar);
    else
        s->sx = lkw_scrollbar_get(bar);
    lkw_widget_relayout(&s->base);
}

lkw_widget *lkw_scrolled_new(lkw_widget *parent)
{
    scrolled *s = (scrolled *)lkw_widget_new(&scrolled_class, parent);
    if (!s)
        return NULL;
    s->vbar = lkw_scrollbar_new(&s->base, true, sv_bar_moved, s);
    s->hbar = lkw_scrollbar_new(&s->base, false, sv_bar_moved, s);
    /* The view's content has the keys; its bars are for the mouse. */
    if (s->vbar)
        s->vbar->focusable = false;
    if (s->hbar)
        s->hbar->focusable = false;
    lkw_widget *vp = lkw_widget_new(&viewport_class, &s->base);
    if (!s->vbar || !s->hbar || !vp) {
        lkw_widget_destroy(&s->base);
        return NULL;
    }
    s->viewport = vp; /* from now on, new children go into the viewport */
    return &s->base;
}

void lkw_scrolled_set_natural_size(lkw_widget *w, int32_t width, int32_t height)
{
    if (w && w->cls == &scrolled_class) {
        ((scrolled *)w)->nat_w = max32(width, 0);
        ((scrolled *)w)->nat_h = max32(height, 0);
        lkw_widget_relayout(w);
    }
}

void lkw_scrolled_scroll_to(lkw_widget *w, int32_t x, int32_t y)
{
    if (w && w->cls == &scrolled_class) {
        ((scrolled *)w)->sx = max32(x, 0);
        ((scrolled *)w)->sy = max32(y, 0);
        lkw_widget_relayout(w); /* clamped by the layout */
    }
}

lkw_size lkw_scrolled_offset(const lkw_widget *w)
{
    if (!w || w->cls != &scrolled_class)
        return (lkw_size){ 0, 0 };
    return (lkw_size){ ((const scrolled *)w)->sx, ((const scrolled *)w)->sy };
}

lkw_rect lkw_scrolled_viewport(const lkw_widget *w)
{
    if (!w || w->cls != &scrolled_class)
        return (lkw_rect){ 0, 0, 0, 0 };
    return ((const scrolled *)w)->viewport->rect;
}

static scrolled *scrolled_ancestor(lkw_widget *w)
{
    for (lkw_widget *p = w->parent; p; p = p->parent)
        if (p->cls == &scrolled_class)
            return (scrolled *)p;
    return NULL;
}

lkw_widget *lkw__scrolled_ancestor(lkw_widget *w)
{
    scrolled *s = scrolled_ancestor(w);
    return s ? &s->base : NULL;
}

void lkw_widget_scroll_into_view(lkw_widget *w, lkw_rect r)
{
    scrolled *s = scrolled_ancestor(w);
    if (!s)
        return;
    lkw_rect vp = s->viewport->rect;
    /* Scroll just enough; if r does not fit, show its start. */
    int32_t dx = 0, dy = 0;
    if (r.x + r.w > vp.x + vp.w)
        dx = r.x + r.w - (vp.x + vp.w);
    if (r.x - dx < vp.x)
        dx = r.x - vp.x;
    if (r.y + r.h > vp.y + vp.h)
        dy = r.y + r.h - (vp.y + vp.h);
    if (r.y - dy < vp.y)
        dy = r.y - vp.y;
    int32_t sx = s->sx + dx, sy = s->sy + dy;
    if (sx != s->sx || sy != s->sy) {
        s->sx = max32(sx, 0);
        s->sy = max32(sy, 0);
        lkw_widget_relayout(&s->base);
    }
}

/* ---- List -------------------------------------------------------------------------- */

typedef struct {
    lkw_widget   base;
    char       **items;
    uint8_t     *sel;
    int          n, cap;
    bool         multiple;
    int          cursor, anchor;   /* -1: none */
    int32_t      max_w;            /* widest item */
    uint32_t     max_px;           /* font size max_w is for */
    uint64_t     last_click;
    int          last_row;
    lkw_callback fn, act_fn;
    void        *ud, *act_ud;
} list;

static const lkw_class list_class;

static int32_t row_h(const lkw_widget *w)
{
    return lkw_widget_line_height(w) + 4;
}

static lkw_rect row_rect(const list *l, int i)
{
    int32_t h = row_h(&l->base);
    return (lkw_rect){ l->base.rect.x, l->base.rect.y + i * h, l->base.rect.w, h };
}

static void list_destroy(lkw_widget *w)
{
    list *l = (list *)w;
    for (int i = 0; i < l->n; i++)
        free(l->items[i]);
    free(l->items);
    free(l->sel);
}

static void list_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    list *l = (list *)w;
    uint32_t px = lkw_widget_font_size(w);
    if (px != l->max_px) { /* the font size changed: measure again */
        l->max_px = px;
        l->max_w = 0;
        for (int i = 0; i < l->n; i++)
            l->max_w = max32(l->max_w,
                             lkw_widget_text_width(w, LK_FACE_REGULAR,
                                                   l->items[i],
                                                   strlen(l->items[i])));
    }
    int32_t h = row_h(w);
    *mn = (lkw_size){ 40, h };
    *nat = (lkw_size){ max32(l->max_w + 12, 40), max32(l->n, 1) * h };
}

static void list_draw(lkw_widget *w, lkw_painter *p)
{
    list *l = (list *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = w->rect;
    /* Only the rows inside the clip (the viewport, when scrolled). */
    lk_fill_rect(ctx, p->clip.x, p->clip.y, p->clip.w, p->clip.h,
                 w->enabled ? LKW_COLOR_FIELD : LKW_COLOR_FACE_LIGHT);
    int32_t h = row_h(w);
    int first = max32((p->clip.y - r.y) / h, 0);
    int last = min32((p->clip.y + p->clip.h - r.y + h - 1) / h, l->n);
    int32_t lh = lkw_painter_line_height(p);
    for (int i = first; i < last; i++) {
        lkw_rect rr = row_rect(l, i);
        if (l->sel[i])
            lk_fill_rect(ctx, rr.x, rr.y, rr.w, rr.h,
                         w->focused ? LKW_COLOR_SELECT : LKW_COLOR_SELECT_LIGHT);
        lkw_draw_text(p, rr.x + 6, rr.y + (h - lh) / 2, l->items[i],
                      LKW_COLOR_TEXT, !w->enabled);
        if (w->focused && i == l->cursor)
            lk_rect(ctx, rr.x + 1, rr.y, rr.w - 2, rr.h, LKW_COLOR_OUTLINE);
    }
}

static void list_changed(list *l)
{
    lkw_widget_redraw(&l->base);
    if (l->fn)
        l->fn(&l->base, l->ud);
}

static bool select_only(list *l, int i)
{
    bool ch = false;
    for (int k = 0; k < l->n; k++) {
        uint8_t v = k == i;
        ch |= l->sel[k] != v;
        l->sel[k] = v;
    }
    return ch;
}

static bool select_span(list *l, int a, int b)
{
    if (a > b) {
        int t = a;
        a = b;
        b = t;
    }
    bool ch = false;
    for (int k = 0; k < l->n; k++) {
        uint8_t v = k >= a && k <= b;
        ch |= l->sel[k] != v;
        l->sel[k] = v;
    }
    return ch;
}

static void show_row(list *l, int i)
{
    if (i >= 0 && i < l->n)
        lkw_widget_scroll_into_view(&l->base, row_rect(l, i));
}

/* Move the cursor to row i: plain moves select it, Shift extends from the
 * anchor (multiple), Ctrl moves without selecting (multiple). */
static void list_move(list *l, int i, uint32_t mods)
{
    if (l->n == 0)
        return;
    i = clamp32(i, 0, l->n - 1);
    l->cursor = i;
    bool ch;
    if (l->multiple && (mods & LK_MOD_SHIFT) && l->anchor >= 0) {
        ch = select_span(l, l->anchor, i);
    } else if (l->multiple && (mods & LK_MOD_CTRL)) {
        ch = false;
    } else {
        l->anchor = i;
        ch = select_only(l, i);
    }
    show_row(l, i);
    lkw_widget_redraw(&l->base);
    if (ch)
        list_changed(l);
}

static int page_rows(list *l)
{
    scrolled *s = scrolled_ancestor(&l->base);
    int32_t h = s ? s->viewport->rect.h : l->base.rect.h;
    return max32(h / row_h(&l->base) - 1, 1);
}

static bool list_event(lkw_widget *w, const lkw_event *ev)
{
    list *l = (list *)w;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS: {
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        int i = (ev->y - w->rect.y) / row_h(w);
        if (i < 0 || i >= l->n)
            return true;
        uint64_t now = w->window ? lkw__now(w->window->app) : 0;
        bool dbl = i == l->last_row && now - l->last_click < 400;
        l->last_click = dbl ? 0 : now;
        l->last_row = i;
        if (l->multiple && (ev->mods & LK_MOD_CTRL)) {
            l->cursor = l->anchor = i;
            l->sel[i] = !l->sel[i];
            list_changed(l);
        } else {
            list_move(l, i, ev->mods);
        }
        if (dbl && l->act_fn)
            l->act_fn(w, l->act_ud);
        return true;
    }
    case LKW_EV_POINTER_MOTION:
        /* Dragging moves a single selection along. */
        if (w->window && w->window->grab == w && !l->multiple && l->n) {
            int i = (ev->y - w->rect.y) / row_h(w);
            if (ev->y < w->rect.y)
                i = 0;
            if (clamp32(i, 0, l->n - 1) != l->cursor)
                list_move(l, i, 0);
        }
        return true;
    case LKW_EV_POINTER_RELEASE:
        return true;
    case LKW_EV_KEY: {
        int to;
        switch (ev->key) {
        case LK_KEY_UP:        to = l->cursor - 1; break;
        case LK_KEY_DOWN:      to = l->cursor + 1; break;
        case LK_KEY_PAGE_UP:   to = l->cursor - page_rows(l); break;
        case LK_KEY_PAGE_DOWN: to = l->cursor + page_rows(l); break;
        case LK_KEY_HOME:      to = 0; break;
        case LK_KEY_END:       to = l->n - 1; break;
        case LK_KEY_SPACE:
            if (ev->pressed && l->cursor >= 0) {
                if (l->multiple && (ev->mods & LK_MOD_CTRL)) {
                    l->sel[l->cursor] = !l->sel[l->cursor];
                    l->anchor = l->cursor;
                    list_changed(l);
                } else {
                    list_move(l, l->cursor, 0);
                }
            }
            return true;
        case LK_KEY_RETURN:
            if (!l->act_fn)
                return false;
            if (ev->pressed && l->cursor >= 0)
                l->act_fn(w, l->act_ud);
            return true;
        default:
            return false;
        }
        if (ev->pressed && l->n) {
            if (l->cursor < 0 && (ev->key == LK_KEY_UP || ev->key == LK_KEY_DOWN))
                to = 0;
            list_move(l, to, ev->mods);
        }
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

static const lkw_class list_class = {
    "list", sizeof(list), list_destroy, list_measure, NULL, list_draw,
    list_event, NULL,
};

static list *as_list(const lkw_widget *w)
{
    return w && w->cls == &list_class ? (list *)w : NULL;
}

lkw_widget *lkw_list_new(lkw_widget *parent, bool multiple, lkw_callback fn,
                         void *ud)
{
    list *l = (list *)lkw_widget_new(&list_class, parent);
    if (!l)
        return NULL;
    l->base.focusable = true;
    l->multiple = multiple;
    l->cursor = l->anchor = l->last_row = -1;
    l->fn = fn;
    l->ud = ud;
    return &l->base;
}

int lkw_list_add(lkw_widget *w, const char *text)
{
    list *l = as_list(w);
    if (!l)
        return -1;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        char **it = realloc(l->items, (size_t)cap * sizeof *it);
        if (!it)
            return -1;
        l->items = it;
        uint8_t *s = realloc(l->sel, (size_t)cap);
        if (!s)
            return -1;
        l->sel = s;
        l->cap = cap;
    }
    char *t = lkw__strdup(text ? text : "");
    if (!t)
        return -1;
    l->items[l->n] = t;
    l->sel[l->n] = 0;
    if (l->max_px == lkw_widget_font_size(w))
        l->max_w = max32(l->max_w, lkw_widget_text_width(w, LK_FACE_REGULAR,
                                                         t, strlen(t)));
    lkw_widget_relayout(w);
    return l->n++;
}

void lkw_list_clear(lkw_widget *w)
{
    list *l = as_list(w);
    if (!l)
        return;
    for (int i = 0; i < l->n; i++)
        free(l->items[i]);
    l->n = 0;
    l->max_w = 0;
    l->cursor = l->anchor = l->last_row = -1;
    lkw_widget_relayout(w);
}

int lkw_list_count(const lkw_widget *w)
{
    list *l = as_list(w);
    return l ? l->n : 0;
}

const char *lkw_list_item(const lkw_widget *w, int i)
{
    list *l = as_list(w);
    return l && i >= 0 && i < l->n ? l->items[i] : NULL;
}

int lkw_list_selected(const lkw_widget *w)
{
    list *l = as_list(w);
    for (int i = 0; l && i < l->n; i++)
        if (l->sel[i])
            return i;
    return -1;
}

bool lkw_list_is_selected(const lkw_widget *w, int i)
{
    list *l = as_list(w);
    return l && i >= 0 && i < l->n && l->sel[i];
}

void lkw_list_select(lkw_widget *w, int i, bool on)
{
    list *l = as_list(w);
    if (!l || i < -1 || i >= l->n)
        return;
    if (i == -1) {
        select_only(l, -1);
    } else if (!l->multiple && on) {
        select_only(l, i);
    } else {
        l->sel[i] = on;
    }
    if (i >= 0 && on) {
        l->cursor = l->anchor = i;
        show_row(l, i);
    }
    lkw_widget_redraw(w);
}

int lkw_list_cursor(const lkw_widget *w)
{
    list *l = as_list(w);
    return l ? l->cursor : -1;
}

void lkw_list_on_activate(lkw_widget *w, lkw_callback fn, void *ud)
{
    list *l = as_list(w);
    if (l) {
        l->act_fn = fn;
        l->act_ud = ud;
    }
}

void lkw_scrollbar_on_change(lkw_widget *w, lkw_callback fn, void *ud)
{
    if (w && w->cls == &scrollbar_class) {
        ((scrollbar *)w)->fn = fn;
        ((scrollbar *)w)->ud = ud;
    }
}

void lkw_list_on_select(lkw_widget *w, lkw_callback fn, void *ud)
{
    list *l = as_list(w);
    if (l) {
        l->fn = fn;
        l->ud = ud;
    }
}
