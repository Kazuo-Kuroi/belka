/* SPDX-License-Identifier: MIT */
/*
 * lkw_layout.c - containers: boxes, grids, fixed placement, spacers, and
 * the window's root (a vertical box that paints the background).
 */
#include <stdlib.h>
#include <string.h>

#include "lkw_internal.h"

typedef struct {
    lkw_widget base;
    int32_t    padding;
    int32_t    columns;
    int32_t    hspacing, vspacing;
} lkw_grid;

static const lkw_class box_class, grid_class, fixed_class, spacer_class;

static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }

/* ---- Sharing space along an axis --------------------------------------------- */

/* Sizes for n items in `avail` pixels: natural sizes, extra space by
 * stretch, or shrinking toward the minimums by how much each can give. */
static void distribute(int n, const int32_t *mn, const int32_t *nat,
                       const int32_t *st, int32_t avail, int32_t *out)
{
    int64_t sum_nat = 0, sum_min = 0, sum_st = 0;
    for (int i = 0; i < n; i++) {
        sum_nat += nat[i];
        sum_min += mn[i];
        sum_st += st[i] > 0 ? st[i] : 0;
        out[i] = nat[i];
    }
    if (avail >= sum_nat) {
        int64_t extra = avail - sum_nat, given = 0;
        if (sum_st == 0)
            return;
        for (int i = 0; i < n; i++)
            if (st[i] > 0) {
                int32_t e = (int32_t)(extra * st[i] / sum_st);
                out[i] += e;
                given += e;
            }
        for (int i = 0; i < n && given < extra; i++)
            if (st[i] > 0) {
                out[i]++;
                given++;
            }
        return;
    }
    int64_t deficit = sum_nat - avail, room = sum_nat - sum_min, taken = 0;
    if (deficit >= room) {
        memcpy(out, mn, (size_t)n * sizeof *out);
        return;
    }
    for (int i = 0; i < n; i++) {
        int32_t t = (int32_t)(deficit * (nat[i] - mn[i]) / room);
        out[i] -= t;
        taken += t;
    }
    for (int i = 0; i < n && taken < deficit; i++)
        if (out[i] > mn[i]) {
            out[i]--;
            taken++;
        }
}

/* Place a child of natural size nat in [pos, pos + space) by align. */
static void align_in(lkw_align a, int32_t pos, int32_t space, int32_t nat,
                     int32_t *x, int32_t *len)
{
    int32_t l = a == LKW_ALIGN_FILL || nat > space ? space : nat;
    *len = l;
    switch (a) {
    case LKW_ALIGN_CENTER: *x = pos + (space - l) / 2; break;
    case LKW_ALIGN_END:    *x = pos + space - l; break;
    default:               *x = pos; break;
    }
}

static int visible_children(const lkw_widget *w)
{
    int n = 0;
    for (const lkw_widget *c = w->first_child; c; c = c->next)
        n += c->visible;
    return n;
}

/* Scratch arrays: on the stack for small containers. */
typedef struct {
    int32_t  buf[8 * 32];
    int32_t *a;
} scratch;

static int32_t *scratch_get(scratch *s, size_t n)
{
    s->a = n <= sizeof s->buf / sizeof s->buf[0] ? s->buf
                                                 : malloc(n * sizeof *s->a);
    return s->a;
}

static void scratch_free(scratch *s)
{
    if (s->a != s->buf)
        free(s->a);
}

/* ---- Boxes -------------------------------------------------------------------- */

void lkw__box_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    lkw_box *b = (lkw_box *)w;
    int32_t main_min = 0, main_nat = 0, cross_min = 0, cross_nat = 0, n = 0;
    for (lkw_widget *c = w->first_child; c; c = c->next) {
        if (!c->visible)
            continue;
        lkw_size cm, cn;
        lkw_widget_measure(c, &cm, &cn);
        main_min += b->vertical ? cm.h : cm.w;
        main_nat += b->vertical ? cn.h : cn.w;
        cross_min = max32(cross_min, b->vertical ? cm.w : cm.h);
        cross_nat = max32(cross_nat, b->vertical ? cn.w : cn.h);
        n++;
    }
    int32_t gaps = n > 1 ? (n - 1) * b->spacing : 0, pad = 2 * b->padding;
    main_min += gaps + pad;
    main_nat += gaps + pad;
    cross_min += pad;
    cross_nat += pad;
    *mn = b->vertical ? (lkw_size){ cross_min, main_min }
                      : (lkw_size){ main_min, cross_min };
    *nat = b->vertical ? (lkw_size){ cross_nat, main_nat }
                       : (lkw_size){ main_nat, cross_nat };
    int32_t iw = b->inset[0] + b->inset[2], ih = b->inset[1] + b->inset[3];
    mn->w += iw;
    mn->h += ih;
    nat->w += iw;
    nat->h += ih;
    mn->w = max32(mn->w, w->min_size.w);
    mn->h = max32(mn->h, w->min_size.h);
}

void lkw__box_layout(lkw_widget *w)
{
    lkw_box *b = (lkw_box *)w;
    int n = visible_children(w);
    if (n == 0)
        return;
    scratch s;
    int32_t *mn = scratch_get(&s, (size_t)n * 5);
    if (!mn)
        return;
    int32_t *nat = mn + n, *st = nat + n, *out = st + n, *cnat = out + n;
    int i = 0;
    for (lkw_widget *c = w->first_child; c; c = c->next) {
        if (!c->visible)
            continue;
        lkw_size cm, cn;
        lkw_widget_measure(c, &cm, &cn);
        mn[i] = b->vertical ? cm.h : cm.w;
        nat[i] = b->vertical ? cn.h : cn.w;
        st[i] = b->vertical ? c->stretch_y : c->stretch_x;
        cnat[i] = b->vertical ? cn.w : cn.h;
        i++;
    }
    lkw_rect in = { w->rect.x + b->padding + b->inset[0],
                    w->rect.y + b->padding + b->inset[1],
                    max32(w->rect.w - 2 * b->padding - b->inset[0] - b->inset[2], 0),
                    max32(w->rect.h - 2 * b->padding - b->inset[1] - b->inset[3], 0) };
    int32_t main_len = b->vertical ? in.h : in.w;
    distribute(n, mn, nat, st, main_len - (n - 1) * b->spacing, out);
    int32_t pos = b->vertical ? in.y : in.x;
    i = 0;
    for (lkw_widget *c = w->first_child; c; c = c->next) {
        if (!c->visible)
            continue;
        int32_t cp, cl;
        if (b->vertical) {
            align_in((lkw_align)c->align_x, in.x, in.w, cnat[i], &cp, &cl);
            c->rect = (lkw_rect){ cp, pos, cl, out[i] };
        } else {
            align_in((lkw_align)c->align_y, in.y, in.h, cnat[i], &cp, &cl);
            c->rect = (lkw_rect){ pos, cp, out[i], cl };
        }
        pos += out[i] + b->spacing;
        i++;
    }
    scratch_free(&s);
}

static const lkw_class box_class = {
    "box", sizeof(lkw_box), NULL, lkw__box_measure, lkw__box_layout, NULL,
    NULL, NULL,
};

static lkw_widget *box_new(lkw_widget *parent, bool vertical, int32_t spacing)
{
    lkw_box *b = (lkw_box *)lkw_widget_new(&box_class, parent);
    if (b) {
        b->vertical = vertical;
        b->spacing = spacing > 0 ? spacing : 0;
    }
    return &b->base;
}

lkw_widget *lkw_hbox_new(lkw_widget *parent, int32_t spacing)
{
    return box_new(parent, false, spacing);
}

lkw_widget *lkw_vbox_new(lkw_widget *parent, int32_t spacing)
{
    return box_new(parent, true, spacing);
}

/* ---- The root ------------------------------------------------------------------- */

static void root_draw(lkw_widget *w, lkw_painter *p)
{
    lk_fill_rect(p->ctx, w->rect.x, w->rect.y, w->rect.w, w->rect.h,
                 LKW_COLOR_FACE);
}

static const lkw_class root_class = {
    "root", sizeof(lkw_box), NULL, lkw__box_measure, lkw__box_layout,
    root_draw, NULL, NULL,
};

lkw_widget *lkw__root_new(void)
{
    lkw_box *b = (lkw_box *)lkw_widget_new(&root_class, NULL);
    if (b)
        b->vertical = true;
    return &b->base;
}

/* ---- Grids ---------------------------------------------------------------------- */

typedef struct {
    int32_t col, row, cs, rs;
} cell;

typedef struct {
    int      n;              /* visible children */
    int32_t  ncols, nrows;
    cell    *cells;          /* per visible child */
    int32_t *cmin, *cnat, *cst, *rmin, *rnat, *rst;
} grid_plan;

static void plan_free(grid_plan *g)
{
    free(g->cells);
    free(g->cmin);
    free(g->rmin);
    memset(g, 0, sizeof *g);
}

static bool grow_occ(uint8_t **occ, int32_t *rows, int32_t need, int32_t ncols)
{
    if (need <= *rows)
        return true;
    int32_t nr = max32(need, *rows * 2);
    uint8_t *o = realloc(*occ, (size_t)nr * (size_t)ncols);
    if (!o)
        return false;
    memset(o + (size_t)*rows * (size_t)ncols, 0,
           (size_t)(nr - *rows) * (size_t)ncols);
    *occ = o;
    *rows = nr;
    return true;
}

/* Raise the sizes of tracks [first, first + span) so together (with the
 * spacing between them) they reach `need`, sharing the shortfall. */
static void widen(int32_t *v, int32_t first, int32_t span, int32_t spacing,
                  int32_t need)
{
    int32_t have = (span - 1) * spacing;
    for (int32_t k = 0; k < span; k++)
        have += v[first + k];
    if (have >= need)
        return;
    int32_t d = need - have;
    for (int32_t k = 0; k < span; k++)
        v[first + k] += d / span + (k < d % span ? 1 : 0);
}

/* Cells for the children and the column and row sizes. */
static bool grid_plan_make(lkw_grid *g, grid_plan *p)
{
    memset(p, 0, sizeof *p);
    lkw_widget *w = &g->base;
    p->n = visible_children(w);
    int32_t ncols = max32(g->columns, 1);
    for (lkw_widget *c = w->first_child; c; c = c->next)
        if (c->visible && c->place.w > 0)
            ncols = max32(ncols, c->place.x + c->place.w);
    p->ncols = ncols;
    p->cells = calloc((size_t)p->n + 1, sizeof *p->cells);
    if (!p->cells)
        return false;

    /* Attached children first, then the others into free cells. */
    uint8_t *occ = NULL;
    int32_t rows = 0, nrows = 0;
    int i = 0;
    for (lkw_widget *c = w->first_child; c; c = c->next) {
        if (!c->visible)
            continue;
        if (c->place.w > 0) {
            cell ce = { max32(c->place.x, 0), max32(c->place.y, 0), c->place.w,
                        max32(c->place.h, 1) };
            if (!grow_occ(&occ, &rows, ce.row + ce.rs, ncols))
                goto fail;
            for (int32_t r = ce.row; r < ce.row + ce.rs; r++)
                for (int32_t k = ce.col; k < ce.col + ce.cs; k++)
                    occ[(size_t)r * (size_t)ncols + (size_t)k] = 1;
            p->cells[i] = ce;
            nrows = max32(nrows, ce.row + ce.rs);
        }
        i++;
    }
    int32_t at = 0; /* next cell to try, row-major */
    i = 0;
    for (lkw_widget *c = w->first_child; c; c = c->next) {
        if (!c->visible)
            continue;
        if (c->place.w <= 0) {
            for (;; at++) {
                if (!grow_occ(&occ, &rows, at / ncols + 1, ncols))
                    goto fail;
                if (!occ[at])
                    break;
            }
            occ[at] = 1;
            p->cells[i] = (cell){ at % ncols, at / ncols, 1, 1 };
            nrows = max32(nrows, at / ncols + 1);
        }
        i++;
    }
    free(occ);
    occ = NULL;
    p->nrows = nrows;

    p->cmin = calloc((size_t)ncols * 3, sizeof(int32_t));
    p->rmin = calloc((size_t)max32(nrows, 1) * 3, sizeof(int32_t));
    if (!p->cmin || !p->rmin)
        goto fail;
    p->cnat = p->cmin + ncols;
    p->cst = p->cnat + ncols;
    p->rnat = p->rmin + max32(nrows, 1);
    p->rst = p->rnat + max32(nrows, 1);

    /* Single cells set the tracks; spanning children then widen them. */
    for (int pass = 0; pass < 2; pass++) {
        i = 0;
        for (lkw_widget *c = w->first_child; c; c = c->next) {
            if (!c->visible)
                continue;
            cell ce = p->cells[i++];
            lkw_size cm, cn;
            lkw_widget_measure(c, &cm, &cn);
            if (pass == 0) {
                if (ce.cs == 1) {
                    p->cmin[ce.col] = max32(p->cmin[ce.col], cm.w);
                    p->cnat[ce.col] = max32(p->cnat[ce.col], cn.w);
                }
                if (ce.rs == 1) {
                    p->rmin[ce.row] = max32(p->rmin[ce.row], cm.h);
                    p->rnat[ce.row] = max32(p->rnat[ce.row], cn.h);
                }
                for (int32_t k = 0; k < ce.cs; k++)
                    p->cst[ce.col + k] = max32(p->cst[ce.col + k], c->stretch_x);
                for (int32_t k = 0; k < ce.rs; k++)
                    p->rst[ce.row + k] = max32(p->rst[ce.row + k], c->stretch_y);
            } else {
                if (ce.cs > 1) {
                    widen(p->cmin, ce.col, ce.cs, g->hspacing, cm.w);
                    widen(p->cnat, ce.col, ce.cs, g->hspacing, cn.w);
                }
                if (ce.rs > 1) {
                    widen(p->rmin, ce.row, ce.rs, g->vspacing, cm.h);
                    widen(p->rnat, ce.row, ce.rs, g->vspacing, cn.h);
                }
            }
        }
    }
    for (int32_t k = 0; k < ncols; k++)
        p->cnat[k] = max32(p->cnat[k], p->cmin[k]);
    for (int32_t k = 0; k < nrows; k++)
        p->rnat[k] = max32(p->rnat[k], p->rmin[k]);
    return true;

fail:
    free(occ);
    plan_free(p);
    return false;
}

static int32_t track_sum(const int32_t *v, int32_t n, int32_t spacing)
{
    int32_t s = n > 1 ? (n - 1) * spacing : 0;
    for (int32_t k = 0; k < n; k++)
        s += v[k];
    return s;
}

static void grid_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    lkw_grid *g = (lkw_grid *)w;
    grid_plan p;
    int32_t pad = 2 * g->padding;
    *mn = *nat = (lkw_size){ pad, pad };
    if (!grid_plan_make(g, &p))
        return;
    if (p.n > 0) {
        mn->w += track_sum(p.cmin, p.ncols, g->hspacing);
        nat->w += track_sum(p.cnat, p.ncols, g->hspacing);
        mn->h += track_sum(p.rmin, p.nrows, g->vspacing);
        nat->h += track_sum(p.rnat, p.nrows, g->vspacing);
    }
    mn->w = max32(mn->w, w->min_size.w);
    mn->h = max32(mn->h, w->min_size.h);
    plan_free(&p);
}

static void grid_layout(lkw_widget *w)
{
    lkw_grid *g = (lkw_grid *)w;
    grid_plan p;
    if (!grid_plan_make(g, &p))
        return;
    if (p.n == 0) {
        plan_free(&p);
        return;
    }
    int32_t *cs = calloc((size_t)(p.ncols + p.nrows) * 2, sizeof *cs);
    if (!cs) {
        plan_free(&p);
        return;
    }
    int32_t *rs = cs + p.ncols, *cx = rs + p.nrows, *ry = cx + p.ncols;
    lkw_rect in = { w->rect.x + g->padding, w->rect.y + g->padding,
                    max32(w->rect.w - 2 * g->padding, 0),
                    max32(w->rect.h - 2 * g->padding, 0) };
    distribute(p.ncols, p.cmin, p.cnat, p.cst,
               in.w - (p.ncols - 1) * g->hspacing, cs);
    distribute(p.nrows, p.rmin, p.rnat, p.rst,
               in.h - (p.nrows - 1) * g->vspacing, rs);
    for (int32_t k = 0, x = in.x; k < p.ncols; k++) {
        cx[k] = x;
        x += cs[k] + g->hspacing;
    }
    for (int32_t k = 0, y = in.y; k < p.nrows; k++) {
        ry[k] = y;
        y += rs[k] + g->vspacing;
    }
    int i = 0;
    for (lkw_widget *c = w->first_child; c; c = c->next) {
        if (!c->visible)
            continue;
        cell ce = p.cells[i++];
        int32_t cw = cx[ce.col + ce.cs - 1] + cs[ce.col + ce.cs - 1] - cx[ce.col];
        int32_t ch = ry[ce.row + ce.rs - 1] + rs[ce.row + ce.rs - 1] - ry[ce.row];
        lkw_size cn;
        lkw_widget_measure(c, NULL, &cn);
        lkw_rect r;
        align_in((lkw_align)c->align_x, cx[ce.col], cw, cn.w, &r.x, &r.w);
        align_in((lkw_align)c->align_y, ry[ce.row], ch, cn.h, &r.y, &r.h);
        c->rect = r;
    }
    free(cs);
    plan_free(&p);
}

static const lkw_class grid_class = {
    "grid", sizeof(lkw_grid), NULL, grid_measure, grid_layout, NULL, NULL,
    NULL,
};

lkw_widget *lkw_grid_new(lkw_widget *parent, int32_t columns,
                         int32_t hspacing, int32_t vspacing)
{
    lkw_grid *g = (lkw_grid *)lkw_widget_new(&grid_class, parent);
    if (g) {
        g->columns = max32(columns, 1);
        g->hspacing = max32(hspacing, 0);
        g->vspacing = max32(vspacing, 0);
    }
    return &g->base;
}

void lkw_grid_attach(lkw_widget *grid, lkw_widget *child, int32_t col,
                     int32_t row, int32_t col_span, int32_t row_span)
{
    if (!grid || !child || grid->cls != &grid_class || child->parent != grid)
        return;
    child->place = (lkw_rect){ max32(col, 0), max32(row, 0),
                               max32(col_span, 1), max32(row_span, 1) };
    lkw_widget_relayout(grid);
}

/* ---- Fixed placement --------------------------------------------------------------- */

static lkw_rect fixed_child(const lkw_widget *c)
{
    lkw_size cn;
    lkw_widget_measure((lkw_widget *)c, NULL, &cn);
    lkw_rect r = c->place;
    if (r.w <= 0)
        r.w = cn.w;
    if (r.h <= 0)
        r.h = cn.h;
    return r;
}

static void fixed_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    lkw_size s = w->min_size;
    for (lkw_widget *c = w->first_child; c; c = c->next)
        if (c->visible) {
            lkw_rect r = fixed_child(c);
            s.w = max32(s.w, r.x + r.w);
            s.h = max32(s.h, r.y + r.h);
        }
    *mn = *nat = s;
}

static void fixed_layout(lkw_widget *w)
{
    for (lkw_widget *c = w->first_child; c; c = c->next)
        if (c->visible) {
            lkw_rect r = fixed_child(c);
            c->rect = (lkw_rect){ w->rect.x + r.x, w->rect.y + r.y, r.w, r.h };
        }
}

static const lkw_class fixed_class = {
    "fixed", sizeof(lkw_widget), NULL, fixed_measure, fixed_layout, NULL,
    NULL, NULL,
};

lkw_widget *lkw_fixed_new(lkw_widget *parent)
{
    return lkw_widget_new(&fixed_class, parent);
}

void lkw_fixed_put(lkw_widget *fixed, lkw_widget *child, int32_t x, int32_t y,
                   int32_t w, int32_t h)
{
    if (!fixed || !child || fixed->cls != &fixed_class ||
        child->parent != fixed)
        return;
    child->place = (lkw_rect){ x, y, w, h };
    lkw_widget_relayout(fixed);
}

/* ---- Spacers and common setters ---------------------------------------------------- */

static const lkw_class spacer_class = {
    "spacer", sizeof(lkw_widget), NULL, NULL, NULL, NULL, NULL, NULL,
};

lkw_widget *lkw_spacer_new(lkw_widget *parent, int32_t w, int32_t h)
{
    lkw_widget *s = lkw_widget_new(&spacer_class, parent);
    if (s) {
        s->min_size = (lkw_size){ max32(w, 0), max32(h, 0) };
        s->stretch_x = s->stretch_y = 1;
    }
    return s;
}

void lkw_container_set_padding(lkw_widget *w, int32_t padding)
{
    if (!w)
        return;
    padding = max32(padding, 0);
    if (w->cls->layout == lkw__box_layout || w->cls == &lkw__group_box_class)
        ((lkw_box *)w)->padding = padding;
    else if (w->cls == &grid_class)
        ((lkw_grid *)w)->padding = padding;
    else
        return;
    lkw_widget_relayout(w);
}

void lkw_container_set_spacing(lkw_widget *w, int32_t spacing)
{
    if (!w)
        return;
    spacing = max32(spacing, 0);
    if (w->cls->layout == lkw__box_layout || w->cls == &lkw__group_box_class)
        ((lkw_box *)w)->spacing = spacing;
    else if (w->cls == &grid_class)
        ((lkw_grid *)w)->hspacing = ((lkw_grid *)w)->vspacing = spacing;
    else
        return;
    lkw_widget_relayout(w);
}

void lkw_widget_set_stretch(lkw_widget *w, int32_t sx, int32_t sy)
{
    w->stretch_x = max32(sx, 0);
    w->stretch_y = max32(sy, 0);
    lkw_widget_relayout(w);
}

void lkw_widget_set_align(lkw_widget *w, lkw_align ax, lkw_align ay)
{
    w->align_x = (uint8_t)ax;
    w->align_y = (uint8_t)ay;
    lkw_widget_relayout(w);
}
