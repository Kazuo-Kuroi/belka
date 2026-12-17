/* SPDX-License-Identifier: MIT */
/*
 * lkw_basic.c - the basic widgets: label, push button, check box, radio
 * group, separator, group box, slider, progress bar and option menu.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lkw_internal.h"

static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }
static int32_t min32(int32_t a, int32_t b) { return a < b ? a : b; }

static bool inside(const lkw_widget *w, int32_t x, int32_t y)
{
    return x >= w->rect.x && y >= w->rect.y && x < w->rect.x + w->rect.w &&
           y < w->rect.y + w->rect.h;
}

/* Replace an owned string; false (and *s unchanged) without memory. */
static bool set_str(char **s, const char *v)
{
    char *n = lkw__strdup(v ? v : "");
    if (!n)
        return false;
    free(*s);
    *s = n;
    return true;
}

static int32_t text_w(const lkw_widget *w, const char *s)
{
    return lkw_widget_text_width(w, LK_FACE_REGULAR, s, strlen(s));
}

static int32_t line_h(const lkw_widget *w)
{
    return lkw_widget_line_height(w);
}

static void notify(lkw_widget *w, lkw_callback fn, void *ud)
{
    if (fn)
        fn(w, ud);
}

/* ---- Label -------------------------------------------------------------------- */

typedef struct {
    lkw_widget base;
    char      *text;
    lkw_align  justify;
    uint32_t   face;
} label;

static void label_destroy(lkw_widget *w) { free(((label *)w)->text); }

/* Calls fn for each line of text ('\n' separated). */
static void each_line(const char *text, void (*fn)(const char *s, size_t n,
                                                   int i, void *ud),
                      void *ud)
{
    int i = 0;
    for (const char *s = text;; i++) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        fn(s, n, i, ud);
        if (!e)
            break;
        s = e + 1;
    }
}

typedef struct {
    const lkw_widget *wd;
    int32_t     w, lines;
    lkw_painter *p;
    lkw_rect    r;
    lkw_align   justify;
    int32_t     y0, lh;
    bool        disabled;
    uint32_t    face;
} line_ctx;

static int32_t width_n(const lkw_widget *w, uint32_t face, const char *s,
                       size_t n)
{
    return lkw_widget_text_width(w, face, s, n);
}

static void measure_line(const char *s, size_t n, int i, void *ud)
{
    line_ctx *c = ud;
    (void)i;
    c->w = max32(c->w, width_n(c->wd, c->face, s, n));
    c->lines++;
}

static void label_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    line_ctx c = { w, 0, 0, NULL, { 0 }, 0, 0, 0, false,
                   ((label *)w)->face };
    each_line(((label *)w)->text, measure_line, &c);
    *mn = *nat = (lkw_size){ c.w, c.lines * line_h(w) };
}

static void draw_line(const char *s, size_t n, int i, void *ud)
{
    line_ctx *c = ud;
    char buf[512];
    n = min32((int32_t)n, (int32_t)sizeof buf - 1);
    memcpy(buf, s, n);
    buf[n] = '\0';
    int32_t tw = width_n(c->wd, c->face, buf, n), x = c->r.x;
    if (c->justify == LKW_ALIGN_CENTER)
        x += (c->r.w - tw) / 2;
    else if (c->justify == LKW_ALIGN_END)
        x += c->r.w - tw;
    lkw_draw_text_face(c->p, c->face, x, c->y0 + i * c->lh, buf,
                       LKW_COLOR_TEXT, c->disabled);
}

static void label_draw(lkw_widget *w, lkw_painter *p)
{
    label *l = (label *)w;
    line_ctx c = { w, 0, 0, p, w->rect, l->justify, 0,
                   line_h(w), !w->enabled, l->face };
    each_line(l->text, measure_line, &c);
    c.y0 = w->rect.y + (w->rect.h - c.lines * c.lh) / 2;
    each_line(l->text, draw_line, &c);
}

static const lkw_class label_class = {
    "label", sizeof(label), label_destroy, label_measure, NULL, label_draw,
    NULL, NULL,
};

lkw_widget *lkw_label_new(lkw_widget *parent, const char *text)
{
    label *l = (label *)lkw_widget_new(&label_class, parent);
    if (l && !set_str(&l->text, text)) {
        lkw_widget_destroy(&l->base);
        return NULL;
    }
    if (l)
        l->justify = LKW_ALIGN_START;
    return &l->base;
}

void lkw_label_set_text(lkw_widget *w, const char *text)
{
    if (w && w->cls == &label_class && set_str(&((label *)w)->text, text))
        lkw_widget_relayout(w);
}

void lkw_label_set_justify(lkw_widget *w, lkw_align justify)
{
    if (w && w->cls == &label_class) {
        ((label *)w)->justify = justify;
        lkw_widget_redraw(w);
    }
}

void lkw_label_set_bold(lkw_widget *w, bool bold)
{
    if (w && w->cls == &label_class) {
        ((label *)w)->face = bold ? LK_FACE_BOLD : LK_FACE_REGULAR;
        lkw_widget_relayout(w);
    }
}

/* ---- Pressable: shared by buttons, check boxes, radio buttons -------------------- */

/* Pointer handling for widgets that act on a click: armed while the
 * button is held, drawn pressed while the pointer is also inside, and
 * activated on release inside. Space activates from the keyboard. */
typedef struct {
    lkw_widget  base;
    char       *text;
    bool        armed, in;
    lkw_callback fn;
    void        *ud;
} pressable;

static void pressable_destroy(lkw_widget *w) { free(((pressable *)w)->text); }

static bool pressable_event(lkw_widget *w, const lkw_event *ev)
{
    pressable *b = (pressable *)w;
    bool in = inside(w, ev->x, ev->y);
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS:
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        b->armed = b->in = true;
        lkw_widget_redraw(w);
        return true;
    case LKW_EV_POINTER_MOTION:
        if (b->armed && b->in != in) {
            b->in = in;
            lkw_widget_redraw(w);
        }
        return b->armed;
    case LKW_EV_POINTER_RELEASE:
        if (!b->armed)
            return false;
        b->armed = b->in = false;
        lkw_widget_redraw(w);
        if (in && w->cls->activate)
            w->cls->activate(w);
        return true;
    case LKW_EV_KEY:
        if (ev->key == LK_KEY_SPACE && !(ev->mods & (LK_MOD_CTRL | LK_MOD_ALT))) {
            if (ev->pressed && w->cls->activate)
                w->cls->activate(w);
            return true;
        }
        return false;
    default:
        return false;
    }
}

static bool pressed_look(const pressable *b) { return b->armed && b->in; }

/* ---- Push button --------------------------------------------------------------------- */

static void button_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    int32_t tw = text_w(w, ((pressable *)w)->text), lh = line_h(w);
    *mn = (lkw_size){ tw + 12, lh + 6 };
    *nat = (lkw_size){ max32(tw + 24, 64), lh + 10 };
}

static void button_draw(lkw_widget *w, lkw_painter *p)
{
    pressable *b = (pressable *)w;
    lkw_rect r = w->rect;
    bool is_default = w->window && w->window->def == w;
    if (is_default) {
        lk_rect(lkw_painter_ctx(p), r.x, r.y, r.w, r.h, LKW_COLOR_OUTLINE);
        r = (lkw_rect){ r.x + 1, r.y + 1, r.w - 2, r.h - 2 };
    }
    bool down = pressed_look(b);
    lkw_draw_button_face(p, r, LKW_COLOR_FACE, down);
    lkw_rect tr = r;
    if (down) {
        tr.x++;
        tr.y++;
    }
    lkw_draw_text_centered(p, tr, b->text, LKW_COLOR_TEXT, !w->enabled);
    if (w->focused)
        lkw_draw_focus(p, r);
}

static void button_activate(lkw_widget *w)
{
    pressable *b = (pressable *)w;
    notify(w, b->fn, b->ud);
}

static const lkw_class button_class = {
    "button", sizeof(pressable), pressable_destroy, button_measure, NULL,
    button_draw, pressable_event, button_activate,
};

lkw_widget *lkw_button_new(lkw_widget *parent, const char *text,
                           lkw_callback fn, void *ud)
{
    pressable *b = (pressable *)lkw_widget_new(&button_class, parent);
    if (!b)
        return NULL;
    if (!set_str(&b->text, text)) {
        lkw_widget_destroy(&b->base);
        return NULL;
    }
    b->base.focusable = true;
    b->fn = fn;
    b->ud = ud;
    return &b->base;
}

void lkw_button_set_label(lkw_widget *w, const char *text)
{
    if (w && w->cls == &button_class && set_str(&((pressable *)w)->text, text))
        lkw_widget_relayout(w);
}

/* ---- Check box --------------------------------------------------------------------- */

#define IND 13 /* check box and radio indicator size at the design size */
#define IND_GAP 6

/* The indicator grows with the font past the 13 px design (line height
 * 18); odd, so the radio diamond has a middle pixel. */
static int32_t ind_size(const lkw_widget *w)
{
    return max32(IND, line_h(w) * IND / 18) | 1;
}

typedef struct {
    pressable p;
    bool      checked;
} check;

static void indicator_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    int32_t tw = text_w(w, ((pressable *)w)->text), lh = line_h(w);
    int32_t ind = ind_size(w);
    *mn = *nat = (lkw_size){ 2 + ind + IND_GAP + tw + 2, max32(lh, ind) + 4 };
}

/* The indicator's box and the label's position. */
static lkw_rect indicator_box(const lkw_widget *w)
{
    int32_t ind = ind_size(w);
    return (lkw_rect){ w->rect.x + 2, w->rect.y + (w->rect.h - ind) / 2, ind,
                       ind };
}

static void indicator_label(lkw_widget *w, lkw_painter *p)
{
    pressable *b = (pressable *)w;
    int32_t lh = line_h(w), tw = text_w(w, b->text);
    int32_t x = w->rect.x + 2 + ind_size(w) + IND_GAP;
    int32_t y = w->rect.y + (w->rect.h - lh) / 2;
    lkw_draw_text(p, x, y, b->text, LKW_COLOR_TEXT, !w->enabled);
    if (w->focused)
        lk_rect(lkw_painter_ctx(p), x - 2, y - 1, tw + 4, lh + 2,
                LKW_COLOR_OUTLINE);
}

static void check_draw(lkw_widget *w, lkw_painter *p)
{
    check *c = (check *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = indicator_box(w);
    bool down = pressed_look(&c->p);
    lk_fill_rect(ctx, r.x, r.y, r.w, r.h,
                 down ? LKW_COLOR_FACE : w->enabled ? LKW_COLOR_FIELD
                                                    : LKW_COLOR_FACE_LIGHT);
    lkw_draw_bevel(p, r, true);
    if (c->checked) {
        uint32_t col = w->enabled ? LKW_COLOR_TEXT : LKW_COLOR_TEXT_DIM;
        /* The mark, designed in 13 pixels: (3,5) (5,7) (9,3), 2 thick. */
        int32_t k = r.w, th = max32(2, k / 6);
        for (int32_t t = 0; t < th; t++) {
            lk_line(ctx, r.x + 3 * k / IND, r.y + 5 * k / IND + t,
                    r.x + 5 * k / IND, r.y + 7 * k / IND + t, col);
            lk_line(ctx, r.x + 5 * k / IND, r.y + 7 * k / IND + t,
                    r.x + 9 * k / IND, r.y + 3 * k / IND + t, col);
        }
    }
    indicator_label(w, p);
}

static void check_activate(lkw_widget *w)
{
    check *c = (check *)w;
    c->checked = !c->checked;
    lkw_widget_redraw(w);
    notify(w, c->p.fn, c->p.ud);
}

static const lkw_class check_class = {
    "check", sizeof(check), pressable_destroy, indicator_measure, NULL,
    check_draw, pressable_event, check_activate,
};

lkw_widget *lkw_check_new(lkw_widget *parent, const char *text, bool checked,
                          lkw_callback fn, void *ud)
{
    check *c = (check *)lkw_widget_new(&check_class, parent);
    if (!c)
        return NULL;
    if (!set_str(&c->p.text, text)) {
        lkw_widget_destroy(&c->p.base);
        return NULL;
    }
    c->p.base.focusable = true;
    c->checked = checked;
    c->p.fn = fn;
    c->p.ud = ud;
    return &c->p.base;
}

bool lkw_check_get(const lkw_widget *w)
{
    return w && w->cls == &check_class && ((const check *)w)->checked;
}

void lkw_check_set(lkw_widget *w, bool checked)
{
    if (w && w->cls == &check_class && ((check *)w)->checked != checked) {
        ((check *)w)->checked = checked;
        lkw_widget_redraw(w);
    }
}

/* ---- Radio group ------------------------------------------------------------------- */

typedef struct {
    lkw_box      box;
    int          selected;   /* -1: none */
    lkw_callback fn;
    void        *ud;
} radio_group;

typedef struct {
    pressable p;
    int       index;
} radio;

static const lkw_class radio_class, radio_group_class;

static radio_group *group_of(lkw_widget *item)
{
    lkw_widget *g = item->parent;
    return g && g->cls == &radio_group_class ? (radio_group *)g : NULL;
}

static radio *radio_at(radio_group *g, int index)
{
    for (lkw_widget *c = g->box.base.first_child; c; c = c->next)
        if (c->cls == &radio_class && ((radio *)c)->index == index)
            return (radio *)c;
    return NULL;
}

/* One tab stop for the group: the selected button, or the first. */
static void group_tab_stop(radio_group *g)
{
    radio *stop = radio_at(g, g->selected);
    if (!stop)
        stop = radio_at(g, 0);
    for (lkw_widget *c = g->box.base.first_child; c; c = c->next)
        if (c->cls == &radio_class)
            c->focusable = c == &stop->p.base || c->focused;
}

static void group_select(radio_group *g, int index, bool user)
{
    if (index == g->selected)
        return;
    g->selected = index;
    group_tab_stop(g);
    lkw_widget_redraw(&g->box.base);
    if (user)
        notify(&g->box.base, g->fn, g->ud);
}

static void radio_draw(lkw_widget *w, lkw_painter *p)
{
    radio *rb = (radio *)w;
    radio_group *g = group_of(w);
    bool on = g && g->selected == rb->index;
    bool down = pressed_look(&rb->p);
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = indicator_box(w);
    int32_t cx = r.x + r.w / 2, cy = r.y + r.w / 2, e = r.w - 1;
    lk_point d[4] = { { cx, r.y }, { r.x + e, cy }, { cx, r.y + e }, { r.x, cy } };
    uint32_t fill = on ? LKW_COLOR_SELECT
                       : down ? LKW_COLOR_FACE
                              : w->enabled ? LKW_COLOR_FIELD : LKW_COLOR_FACE_LIGHT;
    lk_fill_polygon(ctx, d, 4, fill);
    /* Sunken: dark top-left edges, light bottom-right edges. */
    lk_line(ctx, d[3].x, d[3].y, d[0].x, d[0].y, LKW_COLOR_SHADOW);
    lk_line(ctx, d[0].x, d[0].y, d[1].x, d[1].y, LKW_COLOR_SHADOW);
    lk_line(ctx, d[1].x, d[1].y, d[2].x, d[2].y, LKW_COLOR_HIGHLIGHT);
    lk_line(ctx, d[2].x, d[2].y, d[3].x, d[3].y, LKW_COLOR_HIGHLIGHT);
    indicator_label(w, p);
}

static void radio_activate(lkw_widget *w)
{
    radio_group *g = group_of(w);
    if (g)
        group_select(g, ((radio *)w)->index, true);
}

/* Arrow keys move the selection (and the focus) within the group. */
static bool radio_event(lkw_widget *w, const lkw_event *ev)
{
    radio_group *g = group_of(w);
    if (g && ev->type == LKW_EV_KEY &&
        (ev->key == LK_KEY_UP || ev->key == LK_KEY_DOWN ||
         ev->key == LK_KEY_LEFT || ev->key == LK_KEY_RIGHT)) {
        if (!ev->pressed)
            return true;
        int dir = ev->key == LK_KEY_UP || ev->key == LK_KEY_LEFT ? -1 : 1;
        int n = 0;
        for (lkw_widget *c = g->box.base.first_child; c; c = c->next)
            n += c->cls == &radio_class;
        for (int i = ((radio *)w)->index + dir, k = 0; k < n;
             i += dir, k++) {
            i = (i + n) % n;
            radio *t = radio_at(g, i);
            if (t && t->p.base.visible && t->p.base.enabled) {
                group_select(g, i, true);
                lkw_widget_focus(&t->p.base);
                break;
            }
        }
        return true;
    }
    return pressable_event(w, ev);
}

static const lkw_class radio_class = {
    "radio", sizeof(radio), pressable_destroy, indicator_measure, NULL,
    radio_draw, radio_event, radio_activate,
};

static const lkw_class radio_group_class = {
    "radio-group", sizeof(radio_group), NULL, lkw__box_measure,
    lkw__box_layout, NULL, NULL, NULL,
};

lkw_widget *lkw_radio_group_new(lkw_widget *parent, bool vertical,
                                lkw_callback fn, void *ud)
{
    radio_group *g = (radio_group *)lkw_widget_new(&radio_group_class, parent);
    if (!g)
        return NULL;
    g->box.vertical = vertical;
    g->box.spacing = vertical ? 2 : 12;
    g->selected = -1;
    g->fn = fn;
    g->ud = ud;
    return &g->box.base;
}

lkw_widget *lkw_radio_add(lkw_widget *group, const char *text)
{
    if (!group || group->cls != &radio_group_class)
        return NULL;
    radio_group *g = (radio_group *)group;
    int n = 0;
    for (lkw_widget *c = group->first_child; c; c = c->next)
        n += c->cls == &radio_class;
    radio *r = (radio *)lkw_widget_new(&radio_class, group);
    if (!r)
        return NULL;
    if (!set_str(&r->p.text, text)) {
        lkw_widget_destroy(&r->p.base);
        return NULL;
    }
    r->index = n;
    group_tab_stop(g);
    return &r->p.base;
}

int lkw_radio_get(const lkw_widget *group)
{
    return group && group->cls == &radio_group_class
               ? ((const radio_group *)group)->selected
               : -1;
}

void lkw_radio_set(lkw_widget *group, int index)
{
    if (group && group->cls == &radio_group_class)
        group_select((radio_group *)group, index < 0 ? -1 : index, false);
}

/* ---- Separator ---------------------------------------------------------------------- */

typedef struct {
    lkw_widget base;
    bool       vertical;
} separator;

static void separator_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    (void)w;
    *mn = *nat = (lkw_size){ 2, 2 };
}

static void separator_draw(lkw_widget *w, lkw_painter *p)
{
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = w->rect;
    if (((separator *)w)->vertical) {
        int32_t x = r.x + (r.w - 2) / 2;
        lk_fill_rect(ctx, x, r.y, 1, r.h, LKW_COLOR_SHADOW);
        lk_fill_rect(ctx, x + 1, r.y, 1, r.h, LKW_COLOR_HIGHLIGHT);
    } else {
        int32_t y = r.y + (r.h - 2) / 2;
        lk_fill_rect(ctx, r.x, y, r.w, 1, LKW_COLOR_SHADOW);
        lk_fill_rect(ctx, r.x, y + 1, r.w, 1, LKW_COLOR_HIGHLIGHT);
    }
}

static const lkw_class separator_class = {
    "separator", sizeof(separator), NULL, separator_measure, NULL,
    separator_draw, NULL, NULL,
};

lkw_widget *lkw_separator_new(lkw_widget *parent, bool vertical)
{
    separator *s = (separator *)lkw_widget_new(&separator_class, parent);
    if (s)
        s->vertical = vertical;
    return &s->base;
}

/* ---- Group box ------------------------------------------------------------------------ */

typedef struct {
    lkw_box box;
    char   *title;
} group_box;

static void group_box_destroy(lkw_widget *w) { free(((group_box *)w)->title); }

static void group_box_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    group_box *g = (group_box *)w;
    int32_t lh = line_h(w);
    g->box.inset[0] = g->box.inset[2] = g->box.inset[3] = 2;
    g->box.inset[1] = *g->title ? lh : 2;
    w->min_size.w = *g->title ? text_w(w, g->title) + 24 : 0;
    lkw__box_measure(w, mn, nat);
}

static void group_box_layout(lkw_widget *w)
{
    lkw_size mn, nat;
    group_box_measure(w, &mn, &nat); /* sets the insets */
    lkw__box_layout(w);
}

static void group_box_draw(lkw_widget *w, lkw_painter *p)
{
    group_box *g = (group_box *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = w->rect;
    int32_t lh = line_h(w), top = *g->title ? lh / 2 : 0;
    /* An etched frame: a dark ring with a light one 1 px down-right. */
    lk_rect(ctx, r.x + 1, r.y + top + 1, r.w - 1, r.h - top - 1,
            LKW_COLOR_HIGHLIGHT);
    lk_rect(ctx, r.x, r.y + top, r.w - 1, r.h - top - 1, LKW_COLOR_SHADOW);
    if (*g->title) {
        int32_t tw = text_w(w, g->title);
        lk_fill_rect(ctx, r.x + 8, r.y, tw + 8, lh, LKW_COLOR_FACE);
        lkw_draw_text(p, r.x + 12, r.y, g->title, LKW_COLOR_TEXT, !w->enabled);
    }
}

const lkw_class lkw__group_box_class = {
    "group-box", sizeof(group_box), group_box_destroy, group_box_measure,
    group_box_layout, group_box_draw, NULL, NULL,
};

lkw_widget *lkw_group_box_new(lkw_widget *parent, const char *title)
{
    group_box *g = (group_box *)lkw_widget_new(&lkw__group_box_class, parent);
    if (!g)
        return NULL;
    if (!set_str(&g->title, title)) {
        lkw_widget_destroy(&g->box.base);
        return NULL;
    }
    g->box.vertical = true;
    g->box.padding = 8;
    g->box.spacing = 4;
    return &g->box.base;
}

/* ---- Slider ---------------------------------------------------------------------------- */

#define THUMB 30

typedef struct {
    lkw_widget   base;
    bool         vertical;
    int32_t      min, max, value, step, page;
    bool         dragging;
    int32_t      grab;       /* pointer offset into the thumb */
    lkw_callback fn;
    void        *ud;
} slider;

/* Along the slider's axis: where the thumb can start, and how far it
 * can travel. Vertical sliders have their maximum at the top. */
static void slider_track(const slider *s, int32_t *start, int32_t *span)
{
    const lkw_rect r = s->base.rect;
    *start = (s->vertical ? r.y : r.x) + 2;
    *span = max32((s->vertical ? r.h : r.w) - 4 - THUMB, 0);
}

static int32_t thumb_pos(const slider *s)
{
    int32_t start, span;
    slider_track(s, &start, &span);
    int64_t range = (int64_t)s->max - s->min;
    int32_t off = range > 0 ? (int32_t)(((int64_t)s->value - s->min) * span / range)
                            : 0;
    return start + (s->vertical ? span - off : off);
}

static lkw_rect thumb_rect(const slider *s)
{
    const lkw_rect r = s->base.rect;
    int32_t p = thumb_pos(s);
    return s->vertical ? (lkw_rect){ r.x + 2, p, r.w - 4, THUMB }
                       : (lkw_rect){ p, r.y + 2, THUMB, r.h - 4 };
}

static void slider_set_value(slider *s, int64_t v, bool user)
{
    if (v < s->min)
        v = s->min;
    if (v > s->max)
        v = s->max;
    if (v == s->value)
        return;
    s->value = (int32_t)v;
    lkw_widget_redraw(&s->base);
    if (user)
        notify(&s->base, s->fn, s->ud);
}

/* The value for a thumb starting at pixel p (rounded to nearest). */
static int64_t value_at(const slider *s, int32_t p)
{
    int32_t start, span;
    slider_track(s, &start, &span);
    if (span <= 0)
        return s->min;
    int64_t off = p - start;
    if (s->vertical)
        off = span - off;
    if (off < 0)
        off = 0;
    if (off > span)
        off = span;
    int64_t range = (int64_t)s->max - s->min;
    return s->min + (off * range + span / 2) / span;
}

static void slider_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    bool v = ((slider *)w)->vertical;
    *mn = v ? (lkw_size){ 20, 60 } : (lkw_size){ 60, 20 };
    *nat = v ? (lkw_size){ 20, 160 } : (lkw_size){ 160, 20 };
}

static void slider_draw(lkw_widget *w, lkw_painter *p)
{
    slider *s = (slider *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = w->rect;
    lk_fill_rect(ctx, r.x, r.y, r.w, r.h, 0x8C8C8Cu);
    lkw_draw_bevel(p, r, true);
    if (w->focused)
        lkw_draw_focus(p, r);
    lkw_rect t = thumb_rect(s);
    lkw_draw_button_face(p, t, w->enabled ? LKW_COLOR_FACE : LKW_COLOR_FACE_LIGHT,
                         false);
    /* The groove across the middle of the thumb. */
    if (s->vertical) {
        int32_t y = t.y + t.h / 2 - 1;
        lk_fill_rect(ctx, t.x + 2, y, t.w - 4, 1, LKW_COLOR_SHADOW);
        lk_fill_rect(ctx, t.x + 2, y + 1, t.w - 4, 1, LKW_COLOR_HIGHLIGHT);
    } else {
        int32_t x = t.x + t.w / 2 - 1;
        lk_fill_rect(ctx, x, t.y + 2, 1, t.h - 4, LKW_COLOR_SHADOW);
        lk_fill_rect(ctx, x + 1, t.y + 2, 1, t.h - 4, LKW_COLOR_HIGHLIGHT);
    }
}

static bool slider_event(lkw_widget *w, const lkw_event *ev)
{
    slider *s = (slider *)w;
    int32_t along = s->vertical ? ev->y : ev->x;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS: {
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        lkw_rect t = thumb_rect(s);
        int32_t t0 = s->vertical ? t.y : t.x;
        if (along >= t0 && along < t0 + THUMB) {
            s->dragging = true;
            s->grab = along - t0;
        } else {
            /* A click in the trough moves a page toward the pointer. */
            bool up = s->vertical ? along < t0 : along >= t0 + THUMB;
            slider_set_value(s, (int64_t)s->value + (up ? s->page : -s->page),
                             true);
        }
        return true;
    }
    case LKW_EV_POINTER_MOTION:
        if (s->dragging)
            slider_set_value(s, value_at(s, along - s->grab), true);
        return s->dragging;
    case LKW_EV_POINTER_RELEASE:
        s->dragging = false;
        return true;
    case LKW_EV_KEY: {
        int64_t v = s->value;
        switch (ev->key) {
        case LK_KEY_LEFT:
        case LK_KEY_DOWN:      v -= s->step; break;
        case LK_KEY_RIGHT:
        case LK_KEY_UP:        v += s->step; break;
        case LK_KEY_PAGE_DOWN: v -= s->page; break;
        case LK_KEY_PAGE_UP:   v += s->page; break;
        case LK_KEY_HOME:      v = s->min; break;
        case LK_KEY_END:       v = s->max; break;
        default:               return false;
        }
        if (ev->pressed)
            slider_set_value(s, v, true);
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

static const lkw_class slider_class = {
    "slider", sizeof(slider), NULL, slider_measure, NULL, slider_draw,
    slider_event, NULL,
};

lkw_widget *lkw_slider_new(lkw_widget *parent, bool vertical, int32_t min,
                           int32_t max, int32_t value, lkw_callback fn,
                           void *ud)
{
    slider *s = (slider *)lkw_widget_new(&slider_class, parent);
    if (!s)
        return NULL;
    s->base.focusable = true;
    s->vertical = vertical;
    s->min = min;
    s->max = max > min ? max : min;
    s->value = s->min;
    s->step = 1;
    s->page = (int32_t)max32((int32_t)(((int64_t)s->max - s->min) / 10), 1);
    s->fn = fn;
    s->ud = ud;
    slider_set_value(s, value, false);
    return &s->base;
}

int32_t lkw_slider_get(const lkw_widget *w)
{
    return w && w->cls == &slider_class ? ((const slider *)w)->value : 0;
}

void lkw_slider_set(lkw_widget *w, int32_t value)
{
    if (w && w->cls == &slider_class)
        slider_set_value((slider *)w, value, false);
}

void lkw_slider_set_steps(lkw_widget *w, int32_t step, int32_t page)
{
    if (w && w->cls == &slider_class) {
        ((slider *)w)->step = max32(step, 1);
        ((slider *)w)->page = max32(page, 1);
    }
}

/* ---- Progress bar ---------------------------------------------------------------------- */

typedef struct {
    lkw_widget base;
    int32_t    value, max;
} progress;

static void progress_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    int32_t h = line_h(w) + 4;
    *mn = (lkw_size){ 40, h };
    *nat = (lkw_size){ 160, h };
}

static void progress_draw(lkw_widget *w, lkw_painter *p)
{
    progress *g = (progress *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lkw_rect r = w->rect;
    lk_fill_rect(ctx, r.x, r.y, r.w, r.h, LKW_COLOR_FIELD);
    int32_t inner = max32(r.w - 2, 0);
    int32_t fw = g->max > 0 ? (int32_t)((int64_t)inner * g->value / g->max) : 0;
    if (fw > 0)
        lk_fill_rect_gradient(ctx, r.x + 1, r.y + 1, fw, r.h - 2,
                              LKW_COLOR_SELECT_LIGHT, LKW_COLOR_SELECT);
    lkw_draw_bevel(p, r, true);
    char buf[8];
    int pct = g->max > 0 ? (int)((int64_t)g->value * 100 / g->max) : 0;
    snprintf(buf, sizeof buf, "%d%%", pct);
    lkw_draw_text_centered(p, r, buf, LKW_COLOR_TEXT, !w->enabled);
}

static const lkw_class progress_class = {
    "progress", sizeof(progress), NULL, progress_measure, NULL, progress_draw,
    NULL, NULL,
};

lkw_widget *lkw_progress_new(lkw_widget *parent)
{
    progress *g = (progress *)lkw_widget_new(&progress_class, parent);
    if (g)
        g->max = 100;
    return &g->base;
}

void lkw_progress_set(lkw_widget *w, int32_t value, int32_t max)
{
    if (!w || w->cls != &progress_class)
        return;
    progress *g = (progress *)w;
    g->max = max32(max, 0);
    g->value = value < 0 ? 0 : value > g->max ? g->max : value;
    lkw_widget_redraw(w);
}

/* ---- Option menu ------------------------------------------------------------------------ */

typedef struct {
    pressable p;
    char    **items;
    int       n, selected;
} option_menu;

#define OPT_IND_W 12
#define OPT_IND_H 6

static void option_destroy(lkw_widget *w)
{
    option_menu *o = (option_menu *)w;
    for (int i = 0; i < o->n; i++)
        free(o->items[i]);
    free(o->items);
}

static void option_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    option_menu *o = (option_menu *)w;
    int32_t tw = 0, lh = line_h(w);
    for (int i = 0; i < o->n; i++)
        tw = max32(tw, text_w(w, o->items[i]));
    *mn = *nat = (lkw_size){ 8 + tw + 12 + OPT_IND_W + 8, lh + 10 };
}

static void option_draw(lkw_widget *w, lkw_painter *p)
{
    option_menu *o = (option_menu *)w;
    lkw_rect r = w->rect;
    lkw_draw_button_face(p, r, LKW_COLOR_FACE, false);
    if (o->selected >= 0 && o->selected < o->n)
        lkw_draw_text(p, r.x + 8, r.y + (r.h - line_h(w)) / 2,
                      o->items[o->selected], LKW_COLOR_TEXT, !w->enabled);
    /* The option indicator: a small raised bar at the right. */
    lkw_rect ind = { r.x + r.w - 8 - OPT_IND_W, r.y + (r.h - OPT_IND_H) / 2,
                     OPT_IND_W, OPT_IND_H };
    lkw_draw_bevel(p, ind, false);
    if (w->focused)
        lkw_draw_focus(p, r);
}

static void option_popup(option_menu *o)
{
    lkw_widget *w = &o->p.base;
    lkw__popup_menu(w, (const char *const *)o->items, o->n, o->selected,
                    w->rect.x, w->rect.y + w->rect.h);
    /* The server's menu takes the pointer: no release will come here. */
    if (w->window && w->window->grab == w) {
        w->window->grab = NULL;
        w->window->buttons = 0;
    }
}

static bool option_event(lkw_widget *w, const lkw_event *ev)
{
    option_menu *o = (option_menu *)w;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS:
        if (ev->button != LK_BUTTON_LEFT || o->n == 0)
            return false;
        option_popup(o);
        return true;
    case LKW_EV_MENU:
        if ((int)ev->menu_id < o->n && (int)ev->menu_id != o->selected) {
            o->selected = (int)ev->menu_id;
            lkw_widget_redraw(w);
            notify(w, o->p.fn, o->p.ud);
        }
        return true;
    case LKW_EV_KEY:
        if (ev->key == LK_KEY_UP || ev->key == LK_KEY_DOWN) {
            int i = o->selected + (ev->key == LK_KEY_UP ? -1 : 1);
            if (ev->pressed && i >= 0 && i < o->n) {
                o->selected = i;
                lkw_widget_redraw(w);
                notify(w, o->p.fn, o->p.ud);
            }
            return true;
        }
        if (ev->key == LK_KEY_SPACE) {
            if (ev->pressed && o->n)
                option_popup(o);
            return true;
        }
        return false;
    case LKW_EV_FOCUS_IN:
    case LKW_EV_FOCUS_OUT:
        lkw_widget_redraw(w);
        return true;
    default:
        return false;
    }
}

static const lkw_class option_class = {
    "option-menu", sizeof(option_menu), option_destroy, option_measure, NULL,
    option_draw, option_event, NULL,
};

lkw_widget *lkw_option_menu_new(lkw_widget *parent, const char *const *items,
                                int n, int selected, lkw_callback fn, void *ud)
{
    option_menu *o = (option_menu *)lkw_widget_new(&option_class, parent);
    if (!o)
        return NULL;
    o->items = calloc((size_t)(n > 0 ? n : 1), sizeof *o->items);
    if (!o->items) {
        lkw_widget_destroy(&o->p.base);
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        if (!set_str(&o->items[i], items[i])) {
            lkw_widget_destroy(&o->p.base);
            return NULL;
        }
        o->n = i + 1;
    }
    o->p.base.focusable = true;
    o->selected = selected >= 0 && selected < n ? selected : (n ? 0 : -1);
    o->p.fn = fn;
    o->p.ud = ud;
    return &o->p.base;
}

int lkw_option_menu_get(const lkw_widget *w)
{
    return w && w->cls == &option_class ? ((const option_menu *)w)->selected
                                        : -1;
}

void lkw_option_menu_set(lkw_widget *w, int index)
{
    if (w && w->cls == &option_class && index >= 0 &&
        index < ((option_menu *)w)->n) {
        ((option_menu *)w)->selected = index;
        lkw_widget_redraw(w);
    }
}

/* ---- Callback setters ------------------------------------------------------------ */

static void set_pressable_cb(lkw_widget *w, const lkw_class *cls,
                             lkw_callback fn, void *ud)
{
    if (w && w->cls == cls) {
        ((pressable *)w)->fn = fn;
        ((pressable *)w)->ud = ud;
    }
}

void lkw_button_on_click(lkw_widget *w, lkw_callback fn, void *ud)
{
    set_pressable_cb(w, &button_class, fn, ud);
}

void lkw_check_on_toggle(lkw_widget *w, lkw_callback fn, void *ud)
{
    set_pressable_cb(w, &check_class, fn, ud);
}

void lkw_option_menu_on_change(lkw_widget *w, lkw_callback fn, void *ud)
{
    set_pressable_cb(w, &option_class, fn, ud);
}

void lkw_radio_group_on_change(lkw_widget *w, lkw_callback fn, void *ud)
{
    if (w && w->cls == &radio_group_class) {
        ((radio_group *)w)->fn = fn;
        ((radio_group *)w)->ud = ud;
    }
}

void lkw_slider_on_change(lkw_widget *w, lkw_callback fn, void *ud)
{
    if (w && w->cls == &slider_class) {
        ((slider *)w)->fn = fn;
        ((slider *)w)->ud = ud;
    }
}

const char *lkw_label_get(const lkw_widget *w)
{
    return w && w->cls == &label_class && ((const label *)w)->text
               ? ((const label *)w)->text
               : "";
}
