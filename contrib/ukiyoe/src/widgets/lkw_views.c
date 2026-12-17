/* SPDX-License-Identifier: MIT */
/*
 * lkw_views.c - images, the icon view and the table (lkw.h): the views
 * a file manager needs.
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

static bool overlap(lkw_rect a, lkw_rect b)
{
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h &&
           b.y < a.y + a.h;
}

static bool inside(lkw_rect r, int32_t x, int32_t y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

#define DOUBLE_CLICK_MS 400
#define RENAME_DELAY_MS 500

/* ---- Images ---------------------------------------------------------------- */

#define IMAGE_DIM_MAX 256

lkw_image *lkw_image_new(lkw_app *app, int32_t w, int32_t h,
                         const uint32_t *pixels, const uint8_t *mask)
{
    if (!app || !pixels || w < 1 || h < 1 || w > IMAGE_DIM_MAX ||
        h > IMAGE_DIM_MAX)
        return NULL;
    lkw_image *img = calloc(1, sizeof *img);
    if (!img)
        return NULL;
    size_t n = (size_t)w * (size_t)h, mb = (size_t)(w + 7) / 8 * (size_t)h;
    img->px = malloc(n * sizeof *img->px);
    img->mask = mask ? malloc(mb) : NULL;
    if (!img->px || (mask && !img->mask)) {
        free(img->px);
        free(img->mask);
        free(img);
        return NULL;
    }
    memcpy(img->px, pixels, n * sizeof *img->px);
    if (mask)
        memcpy(img->mask, mask, mb);
    img->app = app;
    img->w = w;
    img->h = h;
    if (app->offline) {
        if (++app->next_image == 0)
            ++app->next_image;
        img->handle = app->next_image;
    }
    img->next = app->images;
    app->images = img;
    return img;
}

static void image_free(lkw_image *img)
{
    lkw_app *app = img->app;
    if (!app->offline && img->handle && app->d)
        lk_bitmap_destroy(app->d, img->handle);
    free(img->px);
    free(img->mask);
    free(img);
}

void lkw_image_destroy(lkw_image *img)
{
    if (!img)
        return;
    for (lkw_image **p = &img->app->images; *p; p = &(*p)->next)
        if (*p == img) {
            *p = img->next;
            break;
        }
    image_free(img);
}

void lkw__free_images(lkw_app *app)
{
    while (app->images) {
        lkw_image *img = app->images;
        app->images = img->next;
        image_free(img);
    }
}

lkw_size lkw_image_size(const lkw_image *img)
{
    return img ? (lkw_size){ img->w, img->h } : (lkw_size){ 0, 0 };
}

void lkw_draw_image(lkw_painter *p, lkw_image *img, int32_t x, int32_t y)
{
    if (!img || img->failed)
        return;
    if (!img->handle &&
        lk_bitmap_create(p->d, img->w, img->h, img->px, 0, img->mask,
                         &img->handle) != LK_OK) {
        img->failed = true;
        img->handle = 0;
        return;
    }
    lk_bitmap(p->ctx, img->handle, x, y);
}

bool lkw_app_offline_bitmap(lkw_app *app, lk_handle handle, int32_t *w,
                            int32_t *h, const uint32_t **pixels,
                            const uint8_t **mask)
{
    for (lkw_image *img = app ? app->images : NULL; img; img = img->next)
        if (img->handle == handle) {
            *w = img->w;
            *h = img->h;
            *pixels = img->px;
            *mask = img->mask;
            return true;
        }
    return false;
}

/* ---- Shared: selection keys ------------------------------------------------ */

/* What a key does to a cursor in a view of n items. */
typedef enum { MOVE_NONE, MOVE_TO, MOVE_SPACE, MOVE_ALL, MOVE_ACTIVATE } move_kind;

static int text_cmp_nocase(const char *a, const char *b)
{
    /* Case-insensitive (ASCII), runs of digits compared by value. */
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            while (*a == '0')
                a++;
            while (*b == '0')
                b++;
            size_t la = 0, lb = 0;
            while (a[la] >= '0' && a[la] <= '9')
                la++;
            while (b[lb] >= '0' && b[lb] <= '9')
                lb++;
            if (la != lb)
                return la < lb ? -1 : 1;
            int c = memcmp(a, b, la);
            if (c)
                return c;
            a += la;
            b += lb;
            continue;
        }
        unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z')
            ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb)
            return ca < cb ? -1 : 1;
        a++;
        b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

/* ---- Icon view --------------------------------------------------------------- */

#define IV_MARGIN 4
#define IV_SLOT   32   /* the icon's square */

typedef struct {
    char      *label;
    lkw_image *icon;
    uint8_t    sel;
    uint8_t    band;        /* selection when the band started */
    /* The label as wrapped for wrap_px / wrap_w: line 1 is [0, l1), line 2
     * [l2, l2e) followed by an ellipsis if ell. */
    uint16_t   l1, l2, l2e;
    bool       ell;
    int32_t    w1, w2;      /* their widths */
    uint32_t   wrap_px;
    int32_t    wrap_w;
} iv_item;

typedef struct {
    lkw_widget     base;
    iv_item       *it;
    int            n, cap;
    int            cursor, anchor;
    int32_t        laid_w;      /* the width last laid out */
    /* Pointer */
    uint64_t       last_click;
    int            last_item;
    bool           banding, band_toggle;
    int32_t        bx0, by0, bx1, by1;
    lkw_timer      rename_timer;
    int            rename_item;
    /* Renaming */
    lkw_widget    *editor;
    int            editing;
    lkw_callback   fn, act_fn;
    void          *ud, *act_ud;
    lkw_context_fn ctx_fn;
    void          *ctx_ud;
    lkw_rename_fn  rename_fn;
    void          *rename_ud;
} icon_view;

static const lkw_class icon_view_class;

typedef struct {
    int32_t lh, cell_w, cell_h, label_w;
} iv_dims;

static iv_dims iv_dims_of(const lkw_widget *w)
{
    int32_t lh = lkw_widget_line_height(w);
    int32_t l = max32(lh, 18);
    iv_dims d = { lh, 5 * l, IV_MARGIN + IV_SLOT + 4 + 2 * lh + 6, 5 * l - 8 };
    return d;
}

static int iv_cols(const icon_view *v, const iv_dims *d)
{
    int32_t w = v->base.rect.w - 2 * IV_MARGIN;
    return max32(w / d->cell_w, 1);
}

static lkw_rect iv_cell(const icon_view *v, const iv_dims *d, int i)
{
    int cols = iv_cols(v, d);
    return (lkw_rect){ v->base.rect.x + IV_MARGIN + (i % cols) * d->cell_w,
                       v->base.rect.y + IV_MARGIN + (i / cols) * d->cell_h,
                       d->cell_w, d->cell_h };
}

static int32_t iv_text_w(const icon_view *v, const char *s, size_t n)
{
    return lkw_widget_text_width(&v->base, LK_FACE_REGULAR, s, n);
}

#define ELLIPSIS "\xE2\x80\xA6"

/* Wrap an item's label into two lines of at most label_w. */
static void iv_wrap(icon_view *v, iv_item *it, const iv_dims *d)
{
    uint32_t px = lkw_widget_font_size(&v->base);
    if (it->wrap_px == px && it->wrap_w == d->label_w)
        return;
    it->wrap_px = px;
    it->wrap_w = d->label_w;
    const char *s = it->label;
    size_t n = strlen(s);
    /* Line 1: the longest prefix that fits, broken after a space, '-',
     * '_' or '.' if there is one in it. */
    size_t fit = 0, brk = 0;
    for (size_t i = 0; i < n;) {
        size_t j = lkw__utf8_next(s, n, i);
        while (j < n && lkw__is_mark(lkw__utf8_decode(s, n, j)))
            j = lkw__utf8_next(s, n, j);
        if (iv_text_w(v, s, j) > d->label_w)
            break;
        fit = j;
        if (s[i] == ' ' || s[i] == '-' || s[i] == '_' || s[i] == '.')
            brk = j;
        i = j;
    }
    if (fit == 0 && n)
        fit = lkw__utf8_next(s, n, 0);   /* at least one character */
    size_t l1 = fit;
    if (fit < n && brk > 0)
        l1 = brk;
    it->l1 = (uint16_t)l1;
    size_t l2 = l1;
    while (l2 < n && s[l2] == ' ')
        l2++;
    it->l2 = (uint16_t)l2;
    it->ell = false;
    size_t e = n;
    if (iv_text_w(v, s + l2, n - l2) > d->label_w) {
        /* Too long for two lines: cut, and end in an ellipsis. */
        int32_t ew = iv_text_w(v, ELLIPSIS, 3);
        e = l2;
        for (size_t i = l2; i < n;) {
            size_t j = lkw__utf8_next(s, n, i);
            while (j < n && lkw__is_mark(lkw__utf8_decode(s, n, j)))
                j = lkw__utf8_next(s, n, j);
            if (iv_text_w(v, s + l2, j - l2) + ew > d->label_w)
                break;
            e = j;
            i = j;
        }
        it->ell = true;
    }
    it->l2e = (uint16_t)e;
    it->w1 = iv_text_w(v, s, l1);
    it->w2 = iv_text_w(v, s + l2, e - l2) +
             (it->ell ? iv_text_w(v, ELLIPSIS, 3) : 0);
}

/* The label's box (both lines), and the icon's. */
static lkw_rect iv_label_rect(icon_view *v, const iv_dims *d, int i)
{
    iv_item *it = &v->it[i];
    iv_wrap(v, it, d);
    lkw_rect c = iv_cell(v, d, i);
    int32_t lw = max32(it->w1, it->w2) + 4;
    int lines = it->l2e > it->l2 || it->ell ? 2 : 1;
    return (lkw_rect){ c.x + (c.w - lw) / 2, c.y + IV_SLOT + 4,
                       lw, lines * d->lh + 2 };
}

static lkw_rect iv_icon_rect(icon_view *v, const iv_dims *d, int i)
{
    lkw_rect c = iv_cell(v, d, i);
    lkw_size s = lkw_image_size(v->it[i].icon);
    if (!s.w)
        s = (lkw_size){ IV_SLOT, IV_SLOT };
    return (lkw_rect){ c.x + (c.w - s.w) / 2,
                       c.y + IV_MARGIN / 2 + (IV_SLOT - s.h) / 2, s.w, s.h };
}

static int iv_hit(icon_view *v, int32_t x, int32_t y, bool *on_label)
{
    iv_dims d = iv_dims_of(&v->base);
    int cols = iv_cols(v, &d);
    int32_t cx = (x - v->base.rect.x - IV_MARGIN), cy = (y - v->base.rect.y - IV_MARGIN);
    if (cx < 0 || cy < 0 || cx / d.cell_w >= cols)
        return -1;
    int i = (cy / d.cell_h) * cols + cx / d.cell_w;
    if (i < 0 || i >= v->n)
        return -1;
    if (inside(iv_label_rect(v, &d, i), x, y)) {
        if (on_label)
            *on_label = true;
        return i;
    }
    if (on_label)
        *on_label = false;
    return inside(iv_icon_rect(v, &d, i), x, y) ? i : -1;
}

static void iv_destroy(lkw_widget *w)
{
    icon_view *v = (icon_view *)w;
    if (v->rename_timer && w->window)
        lkw_timer_remove(w->window->app, v->rename_timer);
    for (int i = 0; i < v->n; i++)
        free(v->it[i].label);
    free(v->it);
}

static void iv_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    icon_view *v = (icon_view *)w;
    iv_dims d = iv_dims_of(w);
    /* The height follows from the width laid out (one column at first:
     * the next layout pass corrects it). */
    int cols = v->laid_w > 0 ? max32((v->laid_w - 2 * IV_MARGIN) / d.cell_w, 1) : 1;
    int rows = (v->n + cols - 1) / cols;
    *mn = (lkw_size){ d.cell_w + 2 * IV_MARGIN, d.cell_h + 2 * IV_MARGIN };
    *nat = (lkw_size){ d.cell_w + 2 * IV_MARGIN,
                       max32(rows, 1) * d.cell_h + 2 * IV_MARGIN };
}

static void iv_place_editor(icon_view *v)
{
    if (!v->editor || v->editing < 0 || v->editing >= v->n)
        return;
    iv_dims d = iv_dims_of(&v->base);
    lkw_rect c = iv_cell(v, &d, v->editing);
    lkw_size mn, nat;
    lkw_widget_measure(v->editor, &mn, &nat);
    /* A little wider than the cell, kept inside the view. */
    lkw_rect r = v->base.rect;
    int32_t w = min32(max32(c.w + 16, 80), r.w);
    int32_t x = clamp32(c.x + (c.w - w) / 2, r.x, r.x + r.w - w);
    v->editor->rect = (lkw_rect){ x, c.y + IV_SLOT + 3, w, nat.h };
}

static void iv_layout(lkw_widget *w)
{
    icon_view *v = (icon_view *)w;
    if (w->rect.w != v->laid_w) {
        iv_dims d = iv_dims_of(w);
        int old = v->laid_w > 0 ? max32((v->laid_w - 2 * IV_MARGIN) / d.cell_w, 1) : 1;
        v->laid_w = w->rect.w;
        if (iv_cols(v, &d) != old) {
            lkw_widget_relayout(w); /* the height changed: another pass */
            return;
        }
    }
    iv_place_editor(v);
}

static void iv_draw(lkw_widget *w, lkw_painter *p)
{
    icon_view *v = (icon_view *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    lk_fill_rect(ctx, p->clip.x, p->clip.y, p->clip.w, p->clip.h,
                 w->enabled ? LKW_COLOR_FIELD : LKW_COLOR_FACE_LIGHT);
    iv_dims d = iv_dims_of(w);
    int cols = iv_cols(v, &d);
    int first = max32((p->clip.y - w->rect.y - IV_MARGIN) / d.cell_h, 0) * cols;
    int last = min32(((p->clip.y + p->clip.h - w->rect.y - IV_MARGIN) /
                      d.cell_h + 1) * cols, v->n);
    uint32_t sel = w->focused ? LKW_COLOR_SELECT : LKW_COLOR_SELECT_LIGHT;
    for (int i = first; i < last; i++) {
        iv_item *it = &v->it[i];
        lkw_rect ir = iv_icon_rect(v, &d, i), lr = iv_label_rect(v, &d, i);
        if (it->sel) {
            lk_fill_rect(ctx, ir.x - 2, ir.y - 2, ir.w + 4, ir.h + 4, sel);
            lk_fill_rect(ctx, lr.x, lr.y, lr.w, lr.h, sel);
        }
        lkw_draw_image(p, it->icon, ir.x, ir.y);
        if (i == v->editing && v->editor)
            continue;
        lkw_rect c = iv_cell(v, &d, i);
        char buf[1100];
        memcpy(buf, it->label, it->l1);
        buf[it->l1] = '\0';
        lkw_draw_text(p, c.x + (c.w - it->w1) / 2, lr.y + 1, buf,
                      LKW_COLOR_TEXT, !w->enabled);
        if (it->l2e > it->l2 || it->ell) {
            size_t n = (size_t)(it->l2e - it->l2);
            memcpy(buf, it->label + it->l2, n);
            strcpy(buf + n, it->ell ? ELLIPSIS : "");
            lkw_draw_text(p, c.x + (c.w - it->w2) / 2, lr.y + 1 + d.lh, buf,
                          LKW_COLOR_TEXT, !w->enabled);
        }
        if (w->focused && i == v->cursor)
            lk_rect(ctx, lr.x, lr.y, lr.w, lr.h, LKW_COLOR_OUTLINE);
    }
    if (v->banding) {
        int32_t x0 = min32(v->bx0, v->bx1), y0 = min32(v->by0, v->by1);
        int32_t x1 = max32(v->bx0, v->bx1), y1 = max32(v->by0, v->by1);
        lk_rect(ctx, x0, y0, x1 - x0 + 1, y1 - y0 + 1, LKW_COLOR_OUTLINE);
    }
}

static void iv_changed(icon_view *v)
{
    lkw_widget_redraw(&v->base);
    if (v->fn)
        v->fn(&v->base, v->ud);
}

static bool iv_select_only(icon_view *v, int i)
{
    bool ch = false;
    for (int k = 0; k < v->n; k++) {
        uint8_t s = k == i;
        ch |= v->it[k].sel != s;
        v->it[k].sel = s;
    }
    return ch;
}

static bool iv_select_span(icon_view *v, int a, int b)
{
    if (a > b) {
        int t = a;
        a = b;
        b = t;
    }
    bool ch = false;
    for (int k = 0; k < v->n; k++) {
        uint8_t s = k >= a && k <= b;
        ch |= v->it[k].sel != s;
        v->it[k].sel = s;
    }
    return ch;
}

static void iv_show(icon_view *v, int i)
{
    if (i >= 0 && i < v->n) {
        /* With the margin around it, so the first row shows from the
         * top. */
        iv_dims d = iv_dims_of(&v->base);
        lkw_rect c = iv_cell(v, &d, i);
        c.x -= IV_MARGIN;
        c.y -= IV_MARGIN;
        c.w += 2 * IV_MARGIN;
        c.h += 2 * IV_MARGIN;
        lkw_widget_scroll_into_view(&v->base, c);
    }
}

static void iv_move(icon_view *v, int i, uint32_t mods)
{
    if (v->n == 0)
        return;
    i = clamp32(i, 0, v->n - 1);
    v->cursor = i;
    bool ch;
    if ((mods & LK_MOD_SHIFT) && v->anchor >= 0)
        ch = iv_select_span(v, v->anchor, i);
    else if (mods & LK_MOD_CTRL)
        ch = false;
    else {
        v->anchor = i;
        ch = iv_select_only(v, i);
    }
    iv_show(v, i);
    lkw_widget_redraw(&v->base);
    if (ch)
        iv_changed(v);
}

static void iv_band_update(icon_view *v)
{
    iv_dims d = iv_dims_of(&v->base);
    lkw_rect band = { min32(v->bx0, v->bx1), min32(v->by0, v->by1),
                      abs(v->bx1 - v->bx0) + 1, abs(v->by1 - v->by0) + 1 };
    bool ch = false;
    for (int i = 0; i < v->n; i++) {
        bool in = overlap(band, iv_icon_rect(v, &d, i)) ||
                  overlap(band, iv_label_rect(v, &d, i));
        uint8_t s = v->band_toggle ? (uint8_t)(v->it[i].band ^ in)
                                   : (uint8_t)(v->it[i].band | in);
        ch |= s != v->it[i].sel;
        v->it[i].sel = s;
    }
    lkw_widget_redraw(&v->base);
    if (ch)
        iv_changed(v);
}

/* ---- Renaming ---- */

static void iv_end_rename(icon_view *v, bool commit)
{
    lkw_widget *ed = v->editor;
    int i = v->editing;
    if (!ed)
        return;
    v->editor = NULL;
    v->editing = -1;
    if (commit && i >= 0 && i < v->n) {
        const char *name = lkw_text_field_get(ed);
        if (name && *name && strcmp(name, v->it[i].label) &&
            v->rename_fn && v->rename_fn(&v->base, i, name, v->rename_ud))
            lkw_icon_view_set_label(&v->base, i, name);
    }
    lkw__text_field_filter(ed, NULL, NULL);
    bool had_focus = ed->focused;
    lkw_widget_destroy(ed);
    if (had_focus)
        lkw_widget_focus(&v->base);
    lkw_widget_relayout(&v->base);
}

static bool iv_editor_filter(lkw_widget *ed, const lkw_event *ev, void *ud)
{
    (void)ed;
    icon_view *v = ud;
    if (ev->type == LKW_EV_KEY && ev->pressed &&
        (ev->key == LK_KEY_RETURN || ev->key == 0x58)) {
        iv_end_rename(v, true);
        return true;
    }
    if (ev->type == LKW_EV_KEY && ev->key == LK_KEY_ESCAPE) {
        if (ev->pressed)
            iv_end_rename(v, false);
        return true;
    }
    if (ev->type == LKW_EV_FOCUS_OUT) {
        iv_end_rename(v, true);
        return true;
    }
    return false;
}

void lkw_icon_view_rename(lkw_widget *w, int i)
{
    icon_view *v = w && w->cls == &icon_view_class ? (icon_view *)w : NULL;
    if (!v || !v->rename_fn || i < 0 || i >= v->n)
        return;
    if (v->editor)
        iv_end_rename(v, true);
    lkw_widget *ed = lkw_text_field_new(w, v->it[i].label);
    if (!ed)
        return;
    v->editor = ed;
    v->editing = i;
    iv_show(v, i);
    iv_place_editor(v);
    lkw_text_field_select(ed, 0, -1);
    lkw__text_field_filter(ed, iv_editor_filter, v);
    lkw_widget_focus(ed);
    lkw_widget_relayout(w);
}

bool lkw_icon_view_renaming(const lkw_widget *w)
{
    return w && w->cls == &icon_view_class && ((const icon_view *)w)->editor;
}

static void iv_rename_due(void *ud)
{
    icon_view *v = ud;
    v->rename_timer = 0;
    int i = v->rename_item;
    if (i >= 0 && i < v->n && v->it[i].sel && lkw_icon_view_selected(&v->base) == i)
        lkw_icon_view_rename(&v->base, i);
}

/* ---- Events ---- */

static int iv_page(icon_view *v, const iv_dims *d)
{
    lkw_widget *sv = lkw__scrolled_ancestor(&v->base);
    int32_t h = sv ? lkw_scrolled_viewport(sv).h : v->base.rect.h;
    return max32(h / d->cell_h, 1) * iv_cols(v, d);
}

static bool iv_event(lkw_widget *w, const lkw_event *ev)
{
    icon_view *v = (icon_view *)w;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS: {
        if (v->editor)
            iv_end_rename(v, true);
        lkw_widget_focus(w);
        bool on_label = false;
        int i = iv_hit(v, ev->x, ev->y, &on_label);
        if (ev->button == LK_BUTTON_RIGHT) {
            if (i >= 0 && !v->it[i].sel) {
                v->cursor = v->anchor = i;
                if (iv_select_only(v, i))
                    iv_changed(v);
            }
            if (v->ctx_fn)
                v->ctx_fn(w, i, ev->x, ev->y, v->ctx_ud);
            return true;
        }
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        uint64_t now = w->window ? lkw__now(w->window->app) : 0;
        if (v->rename_timer) {
            lkw_timer_remove(w->window->app, v->rename_timer);
            v->rename_timer = 0;
        }
        if (i < 0) {
            /* Empty space: a rubber band. */
            v->banding = true;
            v->band_toggle = (ev->mods & LK_MOD_CTRL) != 0;
            v->bx0 = v->bx1 = ev->x;
            v->by0 = v->by1 = ev->y;
            bool keep = ev->mods & (LK_MOD_CTRL | LK_MOD_SHIFT);
            bool ch = false;
            for (int k = 0; k < v->n; k++) {
                if (!keep && v->it[k].sel) {
                    v->it[k].sel = 0;
                    ch = true;
                }
                v->it[k].band = v->it[k].sel;
            }
            v->last_item = -1;
            lkw_widget_redraw(w);
            if (ch)
                iv_changed(v);
            return true;
        }
        bool dbl = i == v->last_item && now - v->last_click < DOUBLE_CLICK_MS;
        /* A slow second click on the label of the only selected icon
         * renames it (after a pause, so a double-click can still open). */
        bool slow = !dbl && on_label && v->rename_fn && !ev->mods &&
                    v->it[i].sel && lkw_icon_view_selected(w) == i &&
                    i == v->last_item;
        v->last_click = dbl ? 0 : now;
        v->last_item = i;
        if (ev->mods & LK_MOD_CTRL) {
            v->cursor = v->anchor = i;
            v->it[i].sel = !v->it[i].sel;
            iv_changed(v);
        } else {
            iv_move(v, i, ev->mods);
        }
        if (dbl && v->act_fn)
            v->act_fn(w, v->act_ud);
        else if (slow && w->window) {
            v->rename_item = i;
            v->rename_timer = lkw_timer_add(w->window->app, RENAME_DELAY_MS,
                                            false, iv_rename_due, v);
        }
        return true;
    }
    case LKW_EV_POINTER_MOTION:
        if (v->banding) {
            v->bx1 = ev->x;
            v->by1 = ev->y;
            iv_band_update(v);
        }
        return true;
    case LKW_EV_POINTER_RELEASE:
        if (v->banding) {
            v->banding = false;
            lkw_widget_redraw(w);
        }
        return true;
    case LKW_EV_KEY: {
        if (!ev->pressed)
            return v->n > 0;
        iv_dims d = iv_dims_of(w);
        int cols = iv_cols(v, &d), c = v->cursor, to;
        switch (ev->key) {
        case LK_KEY_LEFT:      to = c - 1; break;
        case LK_KEY_RIGHT:     to = c + 1; break;
        case LK_KEY_UP:        to = c < 0 ? 0 : c - cols >= 0 ? c - cols : c; break;
        case LK_KEY_DOWN:      to = c < 0 ? 0 : c + cols < v->n ? c + cols : c; break;
        case LK_KEY_PAGE_UP:   to = max32(c - iv_page(v, &d), c % cols); break;
        case LK_KEY_PAGE_DOWN: to = c + iv_page(v, &d) < v->n ? c + iv_page(v, &d) : v->n - 1; break;
        case LK_KEY_HOME:      to = 0; break;
        case LK_KEY_END:       to = v->n - 1; break;
        case LK_KEY_SPACE:
            if (c >= 0) {
                if (ev->mods & LK_MOD_CTRL) {
                    v->it[c].sel = !v->it[c].sel;
                    v->anchor = c;
                    iv_changed(v);
                } else {
                    iv_move(v, c, 0);
                }
            }
            return true;
        case LK_KEY_RETURN:
            if (!v->act_fn)
                return false;
            if (c >= 0)
                v->act_fn(w, v->act_ud);
            return true;
        case LK_KEY_F1 + 1:   /* F2 */
            if (!v->rename_fn || c < 0)
                return false;
            lkw_icon_view_rename(w, c);
            return true;
        case LK_KEY_A:
            if ((ev->mods & (LK_MOD_CTRL | LK_MOD_ALT)) != LK_MOD_CTRL)
                return false;
            if (iv_select_span(v, 0, v->n - 1))
                iv_changed(v);
            return true;
        default:
            return false;
        }
        if (v->n)
            iv_move(v, to, ev->mods); /* clamped: from none, the first */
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

static const lkw_class icon_view_class = {
    "icon-view", sizeof(icon_view), iv_destroy, iv_measure, iv_layout,
    iv_draw, iv_event, NULL,
};

static icon_view *as_iv(const lkw_widget *w)
{
    return w && w->cls == &icon_view_class ? (icon_view *)w : NULL;
}

lkw_widget *lkw_icon_view_new(lkw_widget *parent, lkw_callback fn, void *ud)
{
    icon_view *v = (icon_view *)lkw_widget_new(&icon_view_class, parent);
    if (!v)
        return NULL;
    v->base.focusable = true;
    v->cursor = v->anchor = v->last_item = v->editing = -1;
    v->fn = fn;
    v->ud = ud;
    return &v->base;
}

int lkw_icon_view_add(lkw_widget *w, const char *label, lkw_image *icon)
{
    icon_view *v = as_iv(w);
    if (!v)
        return -1;
    if (v->n == v->cap) {
        int cap = v->cap ? v->cap * 2 : 32;
        iv_item *it = realloc(v->it, (size_t)cap * sizeof *it);
        if (!it)
            return -1;
        v->it = it;
        v->cap = cap;
    }
    char *t = lkw__strdup(label ? label : "");
    if (!t)
        return -1;
    if (strlen(t) > 1024)
        t[1024] = '\0';
    memset(&v->it[v->n], 0, sizeof v->it[v->n]);
    v->it[v->n].label = t;
    v->it[v->n].icon = icon;
    lkw_widget_relayout(w);
    return v->n++;
}

void lkw_icon_view_clear(lkw_widget *w)
{
    icon_view *v = as_iv(w);
    if (!v)
        return;
    if (v->editor)
        iv_end_rename(v, false);
    for (int i = 0; i < v->n; i++)
        free(v->it[i].label);
    v->n = 0;
    v->cursor = v->anchor = v->last_item = -1;
    v->banding = false;
    lkw_widget_relayout(w);
}

int lkw_icon_view_count(const lkw_widget *w)
{
    icon_view *v = as_iv(w);
    return v ? v->n : 0;
}

const char *lkw_icon_view_label(const lkw_widget *w, int i)
{
    icon_view *v = as_iv(w);
    return v && i >= 0 && i < v->n ? v->it[i].label : NULL;
}

void lkw_icon_view_set_label(lkw_widget *w, int i, const char *label)
{
    icon_view *v = as_iv(w);
    if (!v || i < 0 || i >= v->n)
        return;
    char *t = lkw__strdup(label ? label : "");
    if (!t)
        return;
    if (strlen(t) > 1024)
        t[1024] = '\0';
    free(v->it[i].label);
    v->it[i].label = t;
    v->it[i].wrap_px = 0;
    lkw_widget_redraw(w);
}

void lkw_icon_view_set_icon(lkw_widget *w, int i, lkw_image *icon)
{
    icon_view *v = as_iv(w);
    if (v && i >= 0 && i < v->n) {
        v->it[i].icon = icon;
        lkw_widget_redraw(w);
    }
}

int lkw_icon_view_selected(const lkw_widget *w)
{
    icon_view *v = as_iv(w);
    for (int i = 0; v && i < v->n; i++)
        if (v->it[i].sel)
            return i;
    return -1;
}

bool lkw_icon_view_is_selected(const lkw_widget *w, int i)
{
    icon_view *v = as_iv(w);
    return v && i >= 0 && i < v->n && v->it[i].sel;
}

void lkw_icon_view_select(lkw_widget *w, int i, bool on)
{
    icon_view *v = as_iv(w);
    if (!v || i < -1 || i >= v->n)
        return;
    if (i == -1)
        iv_select_only(v, -1);
    else
        v->it[i].sel = on;
    if (i >= 0 && on) {
        v->cursor = v->anchor = i;
        iv_show(v, i);
    }
    lkw_widget_redraw(w);
}

int lkw_icon_view_cursor(const lkw_widget *w)
{
    icon_view *v = as_iv(w);
    return v ? v->cursor : -1;
}

void lkw_icon_view_on_select(lkw_widget *w, lkw_callback fn, void *ud)
{
    icon_view *v = as_iv(w);
    if (v) {
        v->fn = fn;
        v->ud = ud;
    }
}

void lkw_icon_view_on_activate(lkw_widget *w, lkw_callback fn, void *ud)
{
    icon_view *v = as_iv(w);
    if (v) {
        v->act_fn = fn;
        v->act_ud = ud;
    }
}

void lkw_icon_view_on_context(lkw_widget *w, lkw_context_fn fn, void *ud)
{
    icon_view *v = as_iv(w);
    if (v) {
        v->ctx_fn = fn;
        v->ctx_ud = ud;
    }
}

void lkw_icon_view_on_rename(lkw_widget *w, lkw_rename_fn fn, void *ud)
{
    icon_view *v = as_iv(w);
    if (v) {
        v->rename_fn = fn;
        v->rename_ud = ud;
    }
}

lkw_rect lkw_icon_view_item_rect(const lkw_widget *w, int i)
{
    icon_view *v = as_iv(w);
    if (!v || i < 0 || i >= v->n)
        return (lkw_rect){ 0, 0, 0, 0 };
    iv_dims d = iv_dims_of(w);
    lkw_rect a = iv_icon_rect(v, &d, i), b = iv_label_rect(v, &d, i);
    int32_t x0 = min32(a.x, b.x), y0 = min32(a.y, b.y);
    int32_t x1 = max32(a.x + a.w, b.x + b.w), y1 = max32(a.y + a.h, b.y + b.h);
    return (lkw_rect){ x0, y0, x1 - x0, y1 - y0 };
}

int lkw_icon_view_item_at(const lkw_widget *w, int32_t x, int32_t y)
{
    icon_view *v = as_iv(w);
    return v ? iv_hit(v, x, y, NULL) : -1;
}

/* ---- Table --------------------------------------------------------------------- */

#define TB_PAD   6
#define TB_ICON  16
#define TB_ARROW 12

typedef struct {
    char     **cells;
    int64_t   *keys;
    uint32_t   has_key;   /* bit per column (the first 32) */
    lkw_image *icon;
    intptr_t   tag;
    uint32_t   seq;       /* the order added */
    uint8_t    sel;
} tb_row;

typedef struct {
    char    *title;
    int32_t  width;       /* asked for; 0: fits */
    int32_t  fit;         /* what the title and cells need */
    int      align;
} tb_col;

typedef struct {
    lkw_widget   base;
    tb_col      *cols;
    int          ncols;
    tb_row      *rows;
    int          n, cap;
    uint32_t     next_seq;
    bool         multiple;
    int          cursor, anchor;
    int          sort_col;
    bool         sort_desc;
    uint32_t     fit_px;      /* font size the fits are for */
    uint64_t     last_click;
    int          last_row;
    int          pressed_col; /* header held down, -1 none */
    bool         pressed_over;
    lkw_callback fn, act_fn;
    void        *ud, *act_ud;
    lkw_context_fn ctx_fn;
    void        *ctx_ud;
    void       (*sort_fn)(lkw_widget *, int, bool, void *);
    void        *sort_ud;
} table;

static const lkw_class table_class;

static int32_t tb_row_h(const lkw_widget *w)
{
    return max32(lkw_widget_line_height(w) + 4, TB_ICON + 2);
}

static int32_t tb_head_h(const lkw_widget *w)
{
    return lkw_widget_line_height(w) + 6;
}

static int32_t tb_cell_w(const table *t, int col, const char *s)
{
    int32_t w = lkw_widget_text_width(&t->base, LK_FACE_REGULAR, s, strlen(s)) +
                2 * TB_PAD;
    return col == 0 ? w + TB_ICON + 4 : w;
}

static void tb_fit_row(table *t, const tb_row *r)
{
    for (int c = 0; c < t->ncols; c++)
        t->cols[c].fit = max32(t->cols[c].fit, tb_cell_w(t, c, r->cells[c]));
}

static void tb_refit(table *t)
{
    uint32_t px = lkw_widget_font_size(&t->base);
    if (px == t->fit_px)
        return;
    t->fit_px = px;
    for (int c = 0; c < t->ncols; c++) {
        const char *title = t->cols[c].title;
        t->cols[c].fit = lkw_widget_text_width(&t->base, LK_FACE_REGULAR,
                                               title, strlen(title)) +
                         2 * TB_PAD + TB_ARROW;
    }
    for (int i = 0; i < t->n; i++)
        tb_fit_row(t, &t->rows[i]);
}

/* Column c's x and width in the widget's current rect. */
static void tb_col_x(const table *t, int c, int32_t *x, int32_t *w)
{
    int32_t cx = t->base.rect.x;
    for (int k = 0; k < c; k++)
        cx += t->cols[k].width ? t->cols[k].width : t->cols[k].fit;
    int32_t cw = t->cols[c].width ? t->cols[c].width : t->cols[c].fit;
    if (c == t->ncols - 1)
        cw = max32(cw, t->base.rect.x + t->base.rect.w - cx);
    *x = cx;
    *w = cw;
}

/* The header's top: the top of the viewport while scrolled past. */
static int32_t tb_head_y(const table *t)
{
    lkw_widget *sv = lkw__scrolled_ancestor((lkw_widget *)&t->base);
    int32_t y = t->base.rect.y;
    if (sv)
        y = max32(y, lkw_scrolled_viewport(sv).y);
    return y;
}

static lkw_rect tb_row_rect(const table *t, int i)
{
    int32_t h = tb_row_h(&t->base);
    return (lkw_rect){ t->base.rect.x,
                       t->base.rect.y + tb_head_h(&t->base) + i * h,
                       t->base.rect.w, h };
}

static void tb_destroy(lkw_widget *w)
{
    table *t = (table *)w;
    for (int i = 0; i < t->n; i++) {
        for (int c = 0; c < t->ncols; c++)
            free(t->rows[i].cells[c]);
        free(t->rows[i].cells);
        free(t->rows[i].keys);
    }
    free(t->rows);
    for (int c = 0; c < t->ncols; c++)
        free(t->cols[c].title);
    free(t->cols);
}

static void tb_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    table *t = (table *)w;
    tb_refit(t);
    int32_t tw = 0;
    for (int c = 0; c < t->ncols; c++)
        tw += t->cols[c].width ? t->cols[c].width : t->cols[c].fit;
    int32_t h = tb_head_h(w) + max32(t->n, 1) * tb_row_h(w);
    *mn = (lkw_size){ 60, tb_head_h(w) + tb_row_h(w) };
    *nat = (lkw_size){ max32(tw, 60), h };
}

static void tb_draw_text(lkw_painter *p, lkw_rect cell, int32_t x, int32_t y,
                         const char *s, int align, bool disabled)
{
    if (!*s)
        return;
    lkw_rect saved = lkw_painter_clip(p, (lkw_rect){ cell.x + 2, cell.y,
                                                    cell.w - 4, cell.h });
    if (align == LKW_TABLE_RIGHT) {
        int32_t tw = lkw_painter_text_width(p, LK_FACE_REGULAR, s, strlen(s));
        x = cell.x + cell.w - TB_PAD - tw;
    }
    lkw_draw_text(p, x, y, s, LKW_COLOR_TEXT, disabled);
    lkw_painter_restore(p, saved);
}

static void tb_draw(lkw_widget *w, lkw_painter *p)
{
    table *t = (table *)w;
    tb_refit(t);
    lk_ctx *ctx = lkw_painter_ctx(p);
    lk_fill_rect(ctx, p->clip.x, p->clip.y, p->clip.w, p->clip.h,
                 w->enabled ? LKW_COLOR_FIELD : LKW_COLOR_FACE_LIGHT);
    int32_t rh = tb_row_h(w), hh = tb_head_h(w);
    int32_t lh = lkw_painter_line_height(p);
    int32_t top = w->rect.y + hh;
    int first = max32((p->clip.y - top) / rh, 0);
    int last = min32((p->clip.y + p->clip.h - top + rh - 1) / rh, t->n);
    for (int i = first; i < last; i++) {
        const tb_row *r = &t->rows[i];
        lkw_rect rr = tb_row_rect(t, i);
        if (r->sel)
            lk_fill_rect(ctx, rr.x, rr.y, rr.w, rr.h,
                         w->focused ? LKW_COLOR_SELECT : LKW_COLOR_SELECT_LIGHT);
        for (int c = 0; c < t->ncols; c++) {
            int32_t cx, cw;
            tb_col_x(t, c, &cx, &cw);
            if (cx >= p->clip.x + p->clip.w || cx + cw <= p->clip.x)
                continue;
            int32_t tx = cx + TB_PAD;
            if (c == 0) {
                if (r->icon) {
                    lkw_size s = lkw_image_size(r->icon);
                    lkw_draw_image(p, r->icon, tx, rr.y + (rh - s.h) / 2);
                }
                tx += TB_ICON + 4;
            }
            tb_draw_text(p, (lkw_rect){ cx, rr.y, cw, rh }, tx,
                         rr.y + (rh - lh) / 2, r->cells[c], t->cols[c].align,
                         !w->enabled);
        }
        if (w->focused && i == t->cursor)
            lk_rect(ctx, rr.x + 1, rr.y, rr.w - 2, rr.h, LKW_COLOR_OUTLINE);
    }
    /* The header, over the rows when scrolled. */
    int32_t hy = tb_head_y(t);
    lkw_rect saved = lkw_painter_clip(p, (lkw_rect){ w->rect.x, hy, w->rect.w, hh });
    for (int c = 0; c < t->ncols; c++) {
        int32_t cx, cw;
        tb_col_x(t, c, &cx, &cw);
        lkw_rect hr = { cx, hy, cw, hh };
        bool down = t->pressed_col == c && t->pressed_over;
        lkw_draw_button_face(p, hr, LKW_COLOR_FACE_LIGHT, down);
        int32_t o = down ? 1 : 0;
        lkw_draw_text(p, cx + TB_PAD + o, hy + (hh - lh) / 2 + o,
                      t->cols[c].title, LKW_COLOR_TEXT, !w->enabled);
        if (c == t->sort_col) {
            /* A small triangle: up ascending, down descending. */
            int32_t ax = cx + cw - TB_ARROW + o, ay = hy + hh / 2 + o;
            for (int32_t k = 0; k < 4; k++) {
                int32_t yy = t->sort_desc ? ay - 2 + k : ay + 1 - k;
                lk_fill_rect(ctx, ax + k, yy, 7 - 2 * k, 1, LKW_COLOR_TEXT);
            }
        }
    }
    lkw_painter_restore(p, saved);
}

static void tb_changed(table *t)
{
    lkw_widget_redraw(&t->base);
    if (t->fn)
        t->fn(&t->base, t->ud);
}

static bool tb_select_only(table *t, int i)
{
    bool ch = false;
    for (int k = 0; k < t->n; k++) {
        uint8_t s = k == i;
        ch |= t->rows[k].sel != s;
        t->rows[k].sel = s;
    }
    return ch;
}

static bool tb_select_span(table *t, int a, int b)
{
    if (a > b) {
        int x = a;
        a = b;
        b = x;
    }
    bool ch = false;
    for (int k = 0; k < t->n; k++) {
        uint8_t s = k >= a && k <= b;
        ch |= t->rows[k].sel != s;
        t->rows[k].sel = s;
    }
    return ch;
}

static void tb_show(table *t, int i)
{
    if (i < 0 || i >= t->n)
        return;
    /* Clear of the header that stays at the top. */
    lkw_rect r = tb_row_rect(t, i);
    int32_t hh = tb_head_h(&t->base);
    r.y -= hh;
    r.h += hh;
    lkw_widget_scroll_into_view(&t->base, r);
}

static void tb_move(table *t, int i, uint32_t mods)
{
    if (t->n == 0)
        return;
    i = clamp32(i, 0, t->n - 1);
    t->cursor = i;
    bool ch;
    if (t->multiple && (mods & LK_MOD_SHIFT) && t->anchor >= 0)
        ch = tb_select_span(t, t->anchor, i);
    else if (t->multiple && (mods & LK_MOD_CTRL))
        ch = false;
    else {
        t->anchor = i;
        ch = tb_select_only(t, i);
    }
    tb_show(t, i);
    lkw_widget_redraw(&t->base);
    if (ch)
        tb_changed(t);
}

static int tb_page(table *t)
{
    lkw_widget *sv = lkw__scrolled_ancestor(&t->base);
    int32_t h = sv ? lkw_scrolled_viewport(sv).h : t->base.rect.h;
    return max32((h - tb_head_h(&t->base)) / tb_row_h(&t->base) - 1, 1);
}

static int tb_header_at(const table *t, int32_t x, int32_t y)
{
    int32_t hy = tb_head_y(t);
    if (y < hy || y >= hy + tb_head_h(&t->base))
        return -1;
    for (int c = 0; c < t->ncols; c++) {
        int32_t cx, cw;
        tb_col_x(t, c, &cx, &cw);
        if (x >= cx && x < cx + cw)
            return c;
    }
    return -1;
}

static int tb_row_at(const table *t, int32_t y)
{
    int32_t top = t->base.rect.y + tb_head_h(&t->base);
    if (y < top)
        return -1;
    int i = (y - top) / tb_row_h(&t->base);
    return i < t->n ? i : -1;
}

static bool tb_event(lkw_widget *w, const lkw_event *ev)
{
    table *t = (table *)w;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS: {
        lkw_widget_focus(w);
        int hc = tb_header_at(t, ev->x, ev->y);
        if (hc >= 0) {
            if (ev->button == LK_BUTTON_LEFT) {
                t->pressed_col = hc;
                t->pressed_over = true;
                lkw_widget_redraw(w);
            }
            return true;
        }
        int i = tb_row_at(t, ev->y);
        if (ev->button == LK_BUTTON_RIGHT) {
            if (i >= 0 && !t->rows[i].sel) {
                t->cursor = t->anchor = i;
                if (tb_select_only(t, i))
                    tb_changed(t);
            }
            if (t->ctx_fn)
                t->ctx_fn(w, i, ev->x, ev->y, t->ctx_ud);
            return true;
        }
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        if (i < 0) {
            if (t->multiple && !(ev->mods & (LK_MOD_CTRL | LK_MOD_SHIFT)) &&
                tb_select_only(t, -1))
                tb_changed(t);
            return true;
        }
        uint64_t now = w->window ? lkw__now(w->window->app) : 0;
        bool dbl = i == t->last_row && now - t->last_click < DOUBLE_CLICK_MS;
        t->last_click = dbl ? 0 : now;
        t->last_row = i;
        if (t->multiple && (ev->mods & LK_MOD_CTRL)) {
            t->cursor = t->anchor = i;
            t->rows[i].sel = !t->rows[i].sel;
            tb_changed(t);
        } else {
            tb_move(t, i, ev->mods);
        }
        if (dbl && t->act_fn)
            t->act_fn(w, t->act_ud);
        return true;
    }
    case LKW_EV_POINTER_MOTION:
        if (t->pressed_col >= 0) {
            bool over = tb_header_at(t, ev->x, ev->y) == t->pressed_col;
            if (over != t->pressed_over) {
                t->pressed_over = over;
                lkw_widget_redraw(w);
            }
        }
        return true;
    case LKW_EV_POINTER_RELEASE:
        if (t->pressed_col >= 0) {
            int c = t->pressed_col;
            bool over = tb_header_at(t, ev->x, ev->y) == c;
            t->pressed_col = -1;
            lkw_widget_redraw(w);
            if (over) {
                bool desc = c == t->sort_col ? !t->sort_desc : false;
                lkw_table_sort(w, c, desc);
                if (t->sort_fn)
                    t->sort_fn(w, c, desc, t->sort_ud);
            }
        }
        return true;
    case LKW_EV_KEY: {
        int to, c = t->cursor;
        switch (ev->key) {
        case LK_KEY_UP:        to = c - 1; break;
        case LK_KEY_DOWN:      to = c + 1; break;
        case LK_KEY_PAGE_UP:   to = c - tb_page(t); break;
        case LK_KEY_PAGE_DOWN: to = c + tb_page(t); break;
        case LK_KEY_HOME:      to = 0; break;
        case LK_KEY_END:       to = t->n - 1; break;
        case LK_KEY_SPACE:
            if (ev->pressed && c >= 0) {
                if (t->multiple && (ev->mods & LK_MOD_CTRL)) {
                    t->rows[c].sel = !t->rows[c].sel;
                    t->anchor = c;
                    tb_changed(t);
                } else {
                    tb_move(t, c, 0);
                }
            }
            return true;
        case LK_KEY_RETURN:
            if (!t->act_fn)
                return false;
            if (ev->pressed && c >= 0)
                t->act_fn(w, t->act_ud);
            return true;
        case LK_KEY_A:
            if (!t->multiple ||
                (ev->mods & (LK_MOD_CTRL | LK_MOD_ALT)) != LK_MOD_CTRL)
                return false;
            if (ev->pressed && tb_select_span(t, 0, t->n - 1))
                tb_changed(t);
            return true;
        default:
            return false;
        }
        if (ev->pressed && t->n) {
            if (c < 0 && (ev->key == LK_KEY_UP || ev->key == LK_KEY_DOWN))
                to = 0;
            tb_move(t, to, ev->mods);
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

static const lkw_class table_class = {
    "table", sizeof(table), tb_destroy, tb_measure, NULL, tb_draw, tb_event,
    NULL,
};

static table *as_tb(const lkw_widget *w)
{
    return w && w->cls == &table_class ? (table *)w : NULL;
}

lkw_widget *lkw_table_new(lkw_widget *parent, int columns, bool multiple,
                          lkw_callback fn, void *ud)
{
    if (columns < 1 || columns > 32)
        return NULL;
    table *t = (table *)lkw_widget_new(&table_class, parent);
    if (!t)
        return NULL;
    t->cols = calloc((size_t)columns, sizeof *t->cols);
    if (!t->cols) {
        lkw_widget_destroy(&t->base);
        return NULL;
    }
    t->ncols = columns;
    for (int c = 0; c < columns; c++) {
        t->cols[c].title = lkw__strdup("");
        if (!t->cols[c].title) {
            lkw_widget_destroy(&t->base);
            return NULL;
        }
    }
    t->base.focusable = true;
    t->multiple = multiple;
    t->cursor = t->anchor = t->last_row = t->sort_col = t->pressed_col = -1;
    t->fn = fn;
    t->ud = ud;
    return &t->base;
}

void lkw_table_set_column(lkw_widget *w, int col, const char *title,
                          int32_t width, int align)
{
    table *t = as_tb(w);
    if (!t || col < 0 || col >= t->ncols)
        return;
    char *s = lkw__strdup(title ? title : "");
    if (!s)
        return;
    free(t->cols[col].title);
    t->cols[col].title = s;
    t->cols[col].width = max32(width, 0);
    t->cols[col].align = align;
    t->fit_px = 0;
    lkw_widget_relayout(w);
}

int lkw_table_add(lkw_widget *w, const char *const *cells, lkw_image *icon)
{
    table *t = as_tb(w);
    if (!t)
        return -1;
    if (t->n == t->cap) {
        int cap = t->cap ? t->cap * 2 : 32;
        tb_row *r = realloc(t->rows, (size_t)cap * sizeof *r);
        if (!r)
            return -1;
        t->rows = r;
        t->cap = cap;
    }
    tb_row r;
    memset(&r, 0, sizeof r);
    r.cells = calloc((size_t)t->ncols, sizeof *r.cells);
    r.keys = calloc((size_t)t->ncols, sizeof *r.keys);
    bool ok = r.cells && r.keys;
    for (int c = 0; ok && c < t->ncols; c++)
        ok = (r.cells[c] = lkw__strdup(cells && cells[c] ? cells[c] : "")) != NULL;
    if (!ok) {
        for (int c = 0; r.cells && c < t->ncols; c++)
            free(r.cells[c]);
        free(r.cells);
        free(r.keys);
        return -1;
    }
    r.icon = icon;
    r.seq = t->next_seq++;
    t->rows[t->n] = r;
    if (t->fit_px == lkw_widget_font_size(w))
        tb_fit_row(t, &t->rows[t->n]);
    lkw_widget_relayout(w);
    return t->n++;
}

void lkw_table_set_cell(lkw_widget *w, int row, int col, const char *text)
{
    table *t = as_tb(w);
    if (!t || row < 0 || row >= t->n || col < 0 || col >= t->ncols)
        return;
    char *s = lkw__strdup(text ? text : "");
    if (!s)
        return;
    free(t->rows[row].cells[col]);
    t->rows[row].cells[col] = s;
    if (t->fit_px == lkw_widget_font_size(w))
        t->cols[col].fit = max32(t->cols[col].fit, tb_cell_w(t, col, s));
    lkw_widget_relayout(w);
}

const char *lkw_table_cell(const lkw_widget *w, int row, int col)
{
    table *t = as_tb(w);
    if (!t || row < 0 || row >= t->n || col < 0 || col >= t->ncols)
        return NULL;
    return t->rows[row].cells[col];
}

void lkw_table_set_key(lkw_widget *w, int row, int col, int64_t key)
{
    table *t = as_tb(w);
    if (!t || row < 0 || row >= t->n || col < 0 || col >= t->ncols || col >= 32)
        return;
    t->rows[row].keys[col] = key;
    t->rows[row].has_key |= 1u << col;
}

void lkw_table_set_tag(lkw_widget *w, int row, intptr_t tag)
{
    table *t = as_tb(w);
    if (t && row >= 0 && row < t->n)
        t->rows[row].tag = tag;
}

intptr_t lkw_table_tag(const lkw_widget *w, int row)
{
    table *t = as_tb(w);
    return t && row >= 0 && row < t->n ? t->rows[row].tag : 0;
}

void lkw_table_clear(lkw_widget *w)
{
    table *t = as_tb(w);
    if (!t)
        return;
    for (int i = 0; i < t->n; i++) {
        for (int c = 0; c < t->ncols; c++)
            free(t->rows[i].cells[c]);
        free(t->rows[i].cells);
        free(t->rows[i].keys);
    }
    t->n = 0;
    t->cursor = t->anchor = t->last_row = -1;
    t->fit_px = 0;
    lkw_widget_relayout(w);
}

int lkw_table_columns(const lkw_widget *w)
{
    table *t = as_tb(w);
    return t ? t->ncols : 0;
}

int lkw_table_count(const lkw_widget *w)
{
    table *t = as_tb(w);
    return t ? t->n : 0;
}

/* Sorting: a stable merge sort (qsort is not stable). */
static int tb_sort_col;
static bool tb_sort_desc;

static int tb_cmp(const tb_row *a, const tb_row *b)
{
    int c = tb_sort_col, r = 0;
    if (c < 0)
        return a->seq < b->seq ? -1 : a->seq > b->seq ? 1 : 0;
    bool ka = c < 32 && (a->has_key >> c & 1), kb = c < 32 && (b->has_key >> c & 1);
    if (ka && kb)
        r = a->keys[c] < b->keys[c] ? -1 : a->keys[c] > b->keys[c] ? 1 : 0;
    else if (ka != kb)
        r = ka ? -1 : 1;
    else
        r = text_cmp_nocase(a->cells[c], b->cells[c]);
    return tb_sort_desc ? -r : r;
}

static void tb_merge(tb_row *a, tb_row *tmp, int n)
{
    if (n < 2)
        return;
    int h = n / 2;
    tb_merge(a, tmp, h);
    tb_merge(a + h, tmp, n - h);
    int i = 0, j = h, k = 0;
    while (i < h && j < n)
        tmp[k++] = tb_cmp(&a[j], &a[i]) < 0 ? a[j++] : a[i++];
    while (i < h)
        tmp[k++] = a[i++];
    while (j < n)
        tmp[k++] = a[j++];
    memcpy(a, tmp, (size_t)n * sizeof *a);
}

void lkw_table_sort(lkw_widget *w, int col, bool descending)
{
    table *t = as_tb(w);
    if (!t || col < -1 || col >= t->ncols)
        return;
    t->sort_col = col;
    t->sort_desc = col >= 0 && descending;
    uint32_t cur = t->cursor >= 0 ? t->rows[t->cursor].seq : 0;
    uint32_t anc = t->anchor >= 0 ? t->rows[t->anchor].seq : 0;
    tb_row *tmp = t->n ? malloc((size_t)t->n * sizeof *tmp) : NULL;
    if (t->n && !tmp)
        return;
    tb_sort_col = col;
    tb_sort_desc = t->sort_desc;
    tb_merge(t->rows, tmp, t->n);
    free(tmp);
    int nc = -1, na = -1;
    for (int i = 0; i < t->n; i++) {
        if (t->cursor >= 0 && t->rows[i].seq == cur)
            nc = i;
        if (t->anchor >= 0 && t->rows[i].seq == anc)
            na = i;
    }
    t->cursor = nc;
    t->anchor = na;
    t->last_row = -1;
    tb_show(t, t->cursor);
    lkw_widget_redraw(w);
}

int lkw_table_sort_column(const lkw_widget *w, bool *descending)
{
    table *t = as_tb(w);
    if (descending)
        *descending = t && t->sort_desc;
    return t ? t->sort_col : -1;
}

void lkw_table_on_sort(lkw_widget *w,
                       void (*fn)(lkw_widget *, int, bool, void *), void *ud)
{
    table *t = as_tb(w);
    if (t) {
        t->sort_fn = fn;
        t->sort_ud = ud;
    }
}

int lkw_table_selected(const lkw_widget *w)
{
    table *t = as_tb(w);
    for (int i = 0; t && i < t->n; i++)
        if (t->rows[i].sel)
            return i;
    return -1;
}

bool lkw_table_is_selected(const lkw_widget *w, int i)
{
    table *t = as_tb(w);
    return t && i >= 0 && i < t->n && t->rows[i].sel;
}

void lkw_table_select(lkw_widget *w, int i, bool on)
{
    table *t = as_tb(w);
    if (!t || i < -1 || i >= t->n)
        return;
    if (i == -1)
        tb_select_only(t, -1);
    else if (!t->multiple && on)
        tb_select_only(t, i);
    else
        t->rows[i].sel = on;
    if (i >= 0 && on) {
        t->cursor = t->anchor = i;
        tb_show(t, i);
    }
    lkw_widget_redraw(w);
}

int lkw_table_cursor(const lkw_widget *w)
{
    table *t = as_tb(w);
    return t ? t->cursor : -1;
}

void lkw_table_on_select(lkw_widget *w, lkw_callback fn, void *ud)
{
    table *t = as_tb(w);
    if (t) {
        t->fn = fn;
        t->ud = ud;
    }
}

void lkw_table_on_activate(lkw_widget *w, lkw_callback fn, void *ud)
{
    table *t = as_tb(w);
    if (t) {
        t->act_fn = fn;
        t->act_ud = ud;
    }
}

void lkw_table_on_context(lkw_widget *w, lkw_context_fn fn, void *ud)
{
    table *t = as_tb(w);
    if (t) {
        t->ctx_fn = fn;
        t->ctx_ud = ud;
    }
}

lkw_rect lkw_table_row_rect(const lkw_widget *w, int row)
{
    table *t = as_tb(w);
    if (!t || row < 0 || row >= t->n)
        return (lkw_rect){ 0, 0, 0, 0 };
    return tb_row_rect(t, row);
}

lkw_rect lkw_table_header_rect(const lkw_widget *w, int col)
{
    table *t = as_tb(w);
    if (!t || col < 0 || col >= t->ncols)
        return (lkw_rect){ 0, 0, 0, 0 };
    int32_t cx, cw;
    tb_col_x(t, col, &cx, &cw);
    return (lkw_rect){ cx, tb_head_y(t), cw, tb_head_h(w) };
}
