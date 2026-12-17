/* SPDX-License-Identifier: MIT */
/*
 * lkw_dialog.c - standard dialogs: the message box and the Motif-style
 * file selection box.
 *
 * Both are modal child windows of the window that asks: the answer comes
 * to a callback, and the dialog closes itself after it. Their content is
 * a box widget of a class of their own, which holds the dialog's state
 * (found again from the window's root).
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "lkw_internal.h"

#define DLG_PAD        12
#define DLG_TEXT_MAX_W 360   /* message text wraps at this width */
#define BUTTON_MIN_W   72

static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }

/* A row of buttons of equal width, spread evenly (as Motif's dialogs
 * place them). */
static void button_row(lkw_widget *parent, lkw_widget **buttons, const char *const *labels,
                       const lkw_callback *fns, int n, void *ud)
{
    lkw_widget *row = lkw_hbox_new(parent, 0);
    int32_t bw = BUTTON_MIN_W;
    lkw_widget *holders[8];
    for (int i = 0; i < n && i < 8; i++) {
        lkw_spacer_new(row, 0, 0);
        holders[i] = lkw_fixed_new(row);
        buttons[i] = lkw_button_new(holders[i], labels[i], fns[i], ud);
        if (buttons[i]) {
            lkw_size mn, nat;
            lkw_widget_measure(buttons[i], &mn, &nat);
            bw = max32(bw, nat.w);
        }
    }
    lkw_spacer_new(row, 0, 0);
    for (int i = 0; i < n && i < 8; i++)
        if (buttons[i])
            lkw_fixed_put(holders[i], buttons[i], 0, 0, bw, 0);
}

/* ---- Message box --------------------------------------------------------------------- */

typedef struct {
    lkw_box      base;
    lkw_window  *win;
    lkw_widget  *buttons[4];
    uint32_t     values[4];
    int          n;
    uint32_t     cancel;       /* the answer to Escape and the close button */
    bool         answered;
    void       (*fn)(lkw_window *, uint32_t, void *);
    void        *ud;
} msgbox;

static const lkw_class msgbox_class = {
    "message-box", sizeof(msgbox), NULL, lkw__box_measure, lkw__box_layout,
    NULL, NULL, NULL,
};

static void msg_answer(msgbox *m, uint32_t value)
{
    if (m->answered)
        return;
    m->answered = true;
    lkw_window *win = m->win;
    if (m->fn)
        m->fn(win, value, m->ud);
    lkw_window_destroy(win);
}

static void msg_clicked(lkw_widget *b, void *ud)
{
    msgbox *m = ud;
    for (int i = 0; i < m->n; i++)
        if (m->buttons[i] == b)
            msg_answer(m, m->values[i]);
}

static void msg_close(lkw_window *win, void *ud)
{
    (void)win;
    msgbox *m = ud;
    msg_answer(m, m->cancel);
}

/* The icon: a 32 x 32 sign drawn from rectangles. */
typedef struct {
    lkw_widget   base;
    lkw_msg_kind kind;
} icon;

/* Rows of a glyph: '#' cells, each scale x scale pixels. */
static void draw_mask(lk_ctx *ctx, int32_t x0, int32_t y0, const char *const *rows,
                      int nrows, int32_t scale, uint32_t color)
{
    for (int y = 0; y < nrows; y++)
        for (int x = 0; rows[y][x];) {
            if (rows[y][x] != '#') {
                x++;
                continue;
            }
            int s = x;
            while (rows[y][x] == '#')
                x++;
            lk_fill_rect(ctx, x0 + s * scale, y0 + y * scale, (x - s) * scale, scale,
                         color);
        }
}

/* A disc of radius r (in half pixels, around the centre of a 32 x 32
 * square), one span per row. */
static void draw_disc(lk_ctx *ctx, int32_t x0, int32_t y0, int32_t r2, uint32_t color)
{
    for (int32_t y = 0; y < 32; y++) {
        int32_t dy = 2 * y + 1 - 32, x = 0;
        while (x < 16) {
            int32_t dx = 2 * x + 1 - 32;
            if (dx * dx + dy * dy <= r2)
                break;
            x++;
        }
        if (x < 16)
            lk_fill_rect(ctx, x0 + x, y0 + y, 32 - 2 * x, 1, color);
    }
}

/* A triangle pointing up, inset by `in` pixels. */
static void draw_triangle(lk_ctx *ctx, int32_t x0, int32_t y0, int32_t in, uint32_t color)
{
    for (int32_t y = 1 + 2 * in; y < 31 - in; y++) {
        int32_t hw = (y - 1 - 2 * in) * 15 / 29 + 1;
        lk_fill_rect(ctx, x0 + 16 - hw, y0 + y, 2 * hw, 1, color);
    }
}

static const char *const glyph_i[] = {
    ".##.", ".##.", "....", "###.", ".##.", ".##.", ".##.", ".##.", ".##.", "####",
};
static const char *const glyph_excl[] = {
    "##", "##", "##", "##", "##", "##", "..", "##", "##",
};
static const char *const glyph_q[] = {
    ".###.", "##.##", "...##", "..##.", ".##..", ".##..", ".....", ".##..", ".##..",
};
static const char *const glyph_x[] = {
    "##....##", ".##..##.", "..####..", "...##...", "..####..", ".##..##.", "##....##",
};

static void icon_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    (void)w;
    *mn = *nat = (lkw_size){ 32, 32 };
}

static void icon_draw(lkw_widget *w, lkw_painter *p)
{
    icon *ic = (icon *)w;
    lk_ctx *ctx = lkw_painter_ctx(p);
    int32_t x = w->rect.x, y = w->rect.y;
    switch (ic->kind) {
    case LKW_MSG_WARNING:
        draw_triangle(ctx, x, y, 0, LKW_COLOR_OUTLINE);
        draw_triangle(ctx, x, y, 2, 0xE8C43Au);
        draw_mask(ctx, x + 14, y + 11, glyph_excl, 9, 2, LKW_COLOR_OUTLINE);
        break;
    case LKW_MSG_ERROR:
        draw_disc(ctx, x, y, 32 * 32, LKW_COLOR_OUTLINE);
        draw_disc(ctx, x, y, 28 * 28, 0xC0392Bu);
        draw_mask(ctx, x + 8, y + 9, glyph_x, 7, 2, 0xFFFFFFu);
        break;
    case LKW_MSG_QUESTION:
        draw_disc(ctx, x, y, 32 * 32, LKW_COLOR_OUTLINE);
        draw_disc(ctx, x, y, 28 * 28, 0x3C8A5Eu);
        draw_mask(ctx, x + 11, y + 7, glyph_q, 9, 2, 0xFFFFFFu);
        break;
    case LKW_MSG_INFO:
    default:
        draw_disc(ctx, x, y, 32 * 32, LKW_COLOR_OUTLINE);
        draw_disc(ctx, x, y, 28 * 28, 0x3466AAu);
        draw_mask(ctx, x + 12, y + 6, glyph_i, 10, 2, 0xFFFFFFu);
        break;
    }
}

static const lkw_class icon_class = {
    "message-icon", sizeof(icon), NULL, icon_measure, NULL, icon_draw, NULL, NULL,
};

/* text with line breaks added so no line is wider than max_w (a word
 * wider than that stays whole). malloc'd. */
static char *wrap_text(lk_display *d, uint32_t px, const char *text,
                       int32_t max_w)
{
    size_t n = strlen(text);
    char *out = malloc(n + 1);
    if (!out)
        return NULL;
    memcpy(out, text, n + 1);
    size_t line = 0, brk = 0; /* start of the line; last space in it + 1 */
    for (size_t i = 0; i <= n; i++) {
        if (out[i] != ' ' && out[i] != '\0' && out[i] != '\n')
            continue;
        /* out[line, i) is a candidate line. */
        char keep = out[i];
        out[i] = '\0';
        int32_t w = d ? lk_text_width_sized(d, LK_FACE_REGULAR, px,
                                            out + line, i - line)
                      : -1;
        if (w < 0)
            w = (int32_t)(i - line) * 8;
        out[i] = keep;
        if (w > max_w && brk > line) {
            out[brk - 1] = '\n';
            line = brk;
        }
        if (keep == '\n') {
            line = brk = i + 1;
        } else if (keep == ' ') {
            brk = i + 1;
        }
    }
    return out;
}

lkw_window *lkw_message_box(lkw_window *parent, lkw_msg_kind kind, const char *title,
                            const char *text, uint32_t buttons,
                            void (*fn)(lkw_window *box, uint32_t button, void *ud),
                            void *ud)
{
    lkw_app *app = parent ? parent->app : NULL;
    if (!app)
        return NULL;
    lkw_window *win = lkw_window_create(app, title ? title : "", 0, 0, parent);
    if (!win)
        return NULL;
    lkw_window_set_resizable(win, false);
    lkw_window_set_modal(win, true);
    lkw_widget *root = lkw_window_root(win);
    msgbox *m = (msgbox *)lkw_widget_new(&msgbox_class, root);
    if (!m) {
        lkw_window_destroy(win);
        return NULL;
    }
    m->win = win;
    m->fn = fn;
    m->ud = ud;
    m->base.vertical = true;
    m->base.padding = DLG_PAD;
    m->base.spacing = DLG_PAD;
    lkw_widget_set_stretch(&m->base.base, 1, 1);

    lkw_widget *top = lkw_hbox_new(&m->base.base, DLG_PAD);
    icon *ic = (icon *)lkw_widget_new(&icon_class, top);
    if (ic) {
        ic->kind = kind;
        lkw_widget_set_align(&ic->base, LKW_ALIGN_START, LKW_ALIGN_START);
    }
    /* Lines as long as at the design size (13 px) in the app's. */
    uint32_t px = lkw_app_font_size(app);
    char *wrapped = wrap_text(app->d, px, text ? text : "",
                              DLG_TEXT_MAX_W * (int32_t)px / 13);
    lkw_widget *label = lkw_label_new(top, wrapped ? wrapped : (text ? text : ""));
    free(wrapped);
    if (label) {
        lkw_widget_set_stretch(label, 1, 0);
        lkw_widget_set_align(label, LKW_ALIGN_FILL, LKW_ALIGN_CENTER);
    }
    lkw_widget_set_stretch(top, 1, 1);
    lkw_separator_new(&m->base.base, false);

    /* Buttons in Motif's order. */
    static const struct { uint32_t v; const char *label; } order[] = {
        { LKW_MSG_OK, "OK" }, { LKW_MSG_YES, "Yes" }, { LKW_MSG_NO, "No" },
        { LKW_MSG_CANCEL, "Cancel" },
    };
    if (!(buttons & (LKW_MSG_OK | LKW_MSG_YES | LKW_MSG_NO | LKW_MSG_CANCEL)))
        buttons = LKW_MSG_OK;
    const char *labels[4];
    for (int i = 0; i < 4; i++)
        if (buttons & order[i].v) {
            m->values[m->n] = order[i].v;
            labels[m->n++] = order[i].label;
        }
    static const lkw_callback fns[4] = { msg_clicked, msg_clicked, msg_clicked,
                                         msg_clicked };
    button_row(&m->base.base, m->buttons, labels, fns, m->n, m);
    m->cancel = (buttons & LKW_MSG_CANCEL) ? LKW_MSG_CANCEL
              : (buttons & LKW_MSG_NO)     ? LKW_MSG_NO
                                           : m->values[0];
    for (int i = 0; i < m->n; i++)
        if (m->values[i] == m->cancel)
            lkw_window_set_cancel(win, m->buttons[i]);
    lkw_window_set_default(win, m->buttons[0]);
    lkw_widget_focus(m->buttons[0]);
    lkw_window_on_close(win, msg_close, m);
    return win;
}

static msgbox *as_msgbox(lkw_window *win)
{
    lkw_widget *c = win ? lkw_window_root(win)->first_child : NULL;
    return c && c->cls == &msgbox_class ? (msgbox *)c : NULL;
}

lkw_widget *lkw_message_box_button(lkw_window *box, uint32_t button)
{
    msgbox *m = as_msgbox(box);
    for (int i = 0; m && i < m->n; i++)
        if (m->values[i] == button)
            return m->buttons[i];
    return NULL;
}

/* ---- Paths ----------------------------------------------------------------------- */

/* Remove "." and "name/.." components and repeated slashes. A relative
 * path that comes to nothing is "."; ".." past a relative start stays. */
static char *normalize(const char *path)
{
    size_t n = strlen(path);
    char *out = malloc(n + 3);
    if (!out)
        return NULL;
    bool abs = path[0] == '/';
    size_t k = 0;
    if (abs)
        out[k++] = '/';
    size_t base = k; /* components start here */
    for (const char *p = path; *p;) {
        while (*p == '/')
            p++;
        const char *s = p;
        while (*p && *p != '/')
            p++;
        size_t len = (size_t)(p - s);
        if (len == 0 || (len == 1 && s[0] == '.'))
            continue;
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            /* The last component, unless there is none or it is "..". */
            size_t last = k;
            while (last > base && out[last - 1] != '/')
                last--;
            bool dotdot = k - last == 2 && out[last] == '.' && out[last + 1] == '.';
            if (k > base && !dotdot) {
                k = last > base ? last - 1 : base;
                continue;
            }
            if (abs)
                continue; /* "/.." is "/" */
        }
        if (k > base)
            out[k++] = '/';
        memcpy(out + k, s, len);
        k += len;
    }
    if (k == 0)
        out[k++] = '.';
    out[k] = '\0';
    return out;
}

static char *join(const char *dir, const char *name)
{
    size_t a = strlen(dir), b = strlen(name);
    char *out = malloc(a + b + 2);
    if (!out)
        return NULL;
    memcpy(out, dir, a);
    size_t k = a;
    if (a && dir[a - 1] != '/')
        out[k++] = '/';
    memcpy(out + k, name, b + 1);
    return out;
}

/* Shell-style matching: '*', '?', and '[...]' with ranges and '!'. */
static bool match(const char *pat, const char *s)
{
    for (; *pat; pat++, s++) {
        switch (*pat) {
        case '*':
            while (pat[1] == '*')
                pat++;
            if (!pat[1])
                return true;
            for (; *s; s++)
                if (match(pat + 1, s))
                    return true;
            return false;
        case '?':
            if (!*s)
                return false;
            break;
        case '[': {
            if (!*s)
                return false;
            const char *p = pat + 1;
            bool neg = *p == '!' || *p == '^', hit = false;
            if (neg)
                p++;
            for (bool first = true; *p && (first || *p != ']'); first = false) {
                unsigned char lo = (unsigned char)*p, hi = lo;
                if (p[1] == '-' && p[2] && p[2] != ']') {
                    hi = (unsigned char)p[2];
                    p += 3;
                } else {
                    p++;
                }
                if ((unsigned char)*s >= lo && (unsigned char)*s <= hi)
                    hit = true;
            }
            if (*p != ']') { /* no closing bracket: a literal '[' */
                if (*s != '[')
                    return false;
                break;
            }
            if (hit == neg)
                return false;
            pat = p;
            break;
        }
        default:
            if (*pat != *s)
                return false;
            break;
        }
    }
    return !*s;
}

/* ---- File selection box ------------------------------------------------------- */

typedef struct {
    lkw_box      base;
    lkw_window  *win;
    lkw_widget  *filter, *dirs, *files, *sel, *status;
    lkw_widget  *ok, *filter_btn, *cancel;
    char        *dir, *pattern;
    char       **dnames, **fnames;   /* what the lists show */
    int          nd, nf;
    bool         answered;
    void       (*fn)(lkw_window *, const char *, void *);
    void        *ud;
} filebox;

static void free_names(char **v, int n)
{
    for (int i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

static void fb_destroy(lkw_widget *w)
{
    filebox *f = (filebox *)w;
    free(f->dir);
    free(f->pattern);
    free_names(f->dnames, f->nd);
    free_names(f->fnames, f->nf);
}

static const lkw_class filebox_class = {
    "file-box", sizeof(filebox), fb_destroy, lkw__box_measure, lkw__box_layout,
    NULL, NULL, NULL,
};

static int cmp_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static bool push_name(char ***v, int *n, int *cap, const char *s)
{
    if (*n == *cap) {
        int c = *cap ? *cap * 2 : 32;
        char **nv = realloc(*v, (size_t)c * sizeof *nv);
        if (!nv)
            return false;
        *v = nv;
        *cap = c;
    }
    char *d = lkw__strdup(s);
    if (!d)
        return false;
    (*v)[(*n)++] = d;
    return true;
}

static bool is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Split the filter text into a directory and a pattern. */
static void parse_filter(filebox *f, const char *text)
{
    const char *slash = strrchr(text, '/');
    char *dir, *pat;
    if (!slash) {
        dir = lkw__strdup(".");
        pat = lkw__strdup(text);
    } else {
        size_t n = (size_t)(slash - text);
        char *d = malloc(n + 2);
        if (d) {
            memcpy(d, text, n);
            d[n] = '\0';
            if (n == 0)
                strcpy(d, "/");
        }
        dir = d ? normalize(d) : NULL;
        free(d);
        pat = lkw__strdup(slash + 1);
    }
    if (pat && !*pat) {
        free(pat);
        pat = lkw__strdup("*");
    }
    if (dir && pat) {
        free(f->dir);
        free(f->pattern);
        f->dir = dir;
        f->pattern = pat;
    } else {
        free(dir);
        free(pat);
    }
}

static void show_filter(filebox *f, const char *dir)
{
    char *t = join(dir, f->pattern);
    if (t) {
        lkw_text_field_set(f->filter, t);
        free(t);
    }
}

/* Read the filter's directory into the lists. */
static void rescan(filebox *f)
{
    parse_filter(f, lkw_text_field_get(f->filter));
    free_names(f->dnames, f->nd);
    free_names(f->fnames, f->nf);
    f->dnames = f->fnames = NULL;
    f->nd = f->nf = 0;
    int capd = 0, capf = 0;
    bool hidden = f->pattern[0] == '.';
    if (strcmp(f->dir, "/") != 0)
        push_name(&f->dnames, &f->nd, &capd, "..");
    int first_d = f->nd;

    DIR *dp = opendir(f->dir);
    int err = dp ? 0 : errno;
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp))) {
            const char *name = de->d_name;
            if (!strcmp(name, ".") || !strcmp(name, ".."))
                continue;
            if (name[0] == '.' && !hidden)
                continue;
            char *path = join(f->dir, name);
            if (!path)
                break;
            if (is_dir(path))
                push_name(&f->dnames, &f->nd, &capd, name);
            else if (match(f->pattern, name))
                push_name(&f->fnames, &f->nf, &capf, name);
            free(path);
        }
        closedir(dp);
    }
    if (f->nd > first_d)
        qsort(f->dnames + first_d, (size_t)(f->nd - first_d), sizeof *f->dnames,
              cmp_names);
    if (f->nf)
        qsort(f->fnames, (size_t)f->nf, sizeof *f->fnames, cmp_names);

    lkw_list_clear(f->dirs);
    lkw_list_clear(f->files);
    for (int i = 0; i < f->nd; i++)
        lkw_list_add(f->dirs, f->dnames[i]);
    for (int i = 0; i < f->nf; i++)
        lkw_list_add(f->files, f->fnames[i]);
    show_filter(f, f->dir);
    char *s = join(f->dir, "");
    if (s) {
        lkw_text_field_set(f->sel, s);
        free(s);
    }
    if (err) {
        char msg[300];
        snprintf(msg, sizeof msg, "Cannot read the directory: %s", strerror(err));
        lkw_label_set_text(f->status, msg);
    }
    lkw_widget_set_visible(f->status, err != 0);
    lkw_widget_relayout(&f->base.base);
}

static void fb_answer(filebox *f, const char *path)
{
    if (f->answered)
        return;
    f->answered = true;
    if (f->fn)
        f->fn(f->win, path, f->ud);
    lkw_window_destroy(f->win);
}

static void fb_ok(lkw_widget *w, void *ud)
{
    (void)w;
    filebox *f = ud;
    const char *t = lkw_text_field_get(f->sel);
    if (!*t)
        return;
    if (is_dir(t)) { /* a directory: go there */
        show_filter(f, t);
        rescan(f);
        return;
    }
    char *path = lkw__strdup(t);
    if (path) {
        fb_answer(f, path);
        free(path);
    }
}

static void fb_filter(lkw_widget *w, void *ud)
{
    (void)w;
    rescan(ud);
}

static void fb_cancel(lkw_widget *w, void *ud)
{
    (void)w;
    fb_answer(ud, NULL);
}

static void fb_close(lkw_window *win, void *ud)
{
    (void)win;
    fb_answer(ud, NULL);
}

static char *picked_dir(filebox *f)
{
    int i = lkw_list_selected(f->dirs);
    if (i < 0 || i >= f->nd)
        return NULL;
    char *p = join(f->dir, f->dnames[i]);
    char *n = p ? normalize(p) : NULL;
    free(p);
    return n;
}

/* A directory chosen: the filter shows it; double-click goes there. */
static void fb_dir_selected(lkw_widget *w, void *ud)
{
    (void)w;
    filebox *f = ud;
    char *d = picked_dir(f);
    if (d) {
        show_filter(f, d);
        free(d);
    }
}

static void fb_dir_activated(lkw_widget *w, void *ud)
{
    (void)w;
    filebox *f = ud;
    char *d = picked_dir(f);
    if (d) {
        show_filter(f, d);
        free(d);
        rescan(f);
    }
}

static void fb_file_selected(lkw_widget *w, void *ud)
{
    (void)w;
    filebox *f = ud;
    int i = lkw_list_selected(f->files);
    if (i < 0 || i >= f->nf)
        return;
    char *p = join(f->dir, f->fnames[i]);
    if (p) {
        lkw_text_field_set(f->sel, p);
        free(p);
    }
}

static void fb_file_activated(lkw_widget *w, void *ud)
{
    fb_file_selected(w, ud);
    fb_ok(w, ud);
}

/* Fixed space in a vertical box. */
static void gap(lkw_widget *box, int32_t h)
{
    lkw_widget *s = lkw_spacer_new(box, 0, h);
    if (s)
        lkw_widget_set_stretch(s, 0, 0);
}

static lkw_widget *titled_list(lkw_widget *parent, const char *title, lkw_widget **list,
                               lkw_callback sel, lkw_callback act, void *ud)
{
    lkw_widget *col = lkw_vbox_new(parent, 4);
    lkw_label_new(col, title);
    lkw_widget *sv = lkw_scrolled_new(col);
    lkw_scrolled_set_natural_size(sv, 180, 200);
    lkw_widget_set_stretch(sv, 1, 1);
    *list = lkw_list_new(sv, false, sel, ud);
    lkw_list_on_activate(*list, act, ud);
    lkw_widget_set_stretch(col, 1, 1);
    return col;
}

lkw_window *lkw_file_box(lkw_window *parent, const char *title, const char *filter,
                         void (*fn)(lkw_window *box, const char *path, void *ud),
                         void *ud)
{
    lkw_app *app = parent ? parent->app : NULL;
    if (!app)
        return NULL;
    lkw_window *win = lkw_window_create(app, title ? title : "Select a File", 0, 0, parent);
    if (!win)
        return NULL;
    lkw_window_set_modal(win, true);
    filebox *f = (filebox *)lkw_widget_new(&filebox_class, lkw_window_root(win));
    if (!f) {
        lkw_window_destroy(win);
        return NULL;
    }
    f->win = win;
    f->fn = fn;
    f->ud = ud;
    f->base.vertical = true;
    f->base.padding = DLG_PAD;
    f->base.spacing = 4;
    lkw_widget *b = &f->base.base;
    lkw_widget_set_stretch(b, 1, 1);

    lkw_label_new(b, "Filter");
    f->filter = lkw_text_field_new(b, "");
    lkw_text_field_on_activate(f->filter, fb_filter, f);
    gap(b, 4);
    lkw_widget *lists = lkw_hbox_new(b, DLG_PAD);
    lkw_widget_set_stretch(lists, 1, 1);
    titled_list(lists, "Directories", &f->dirs, fb_dir_selected, fb_dir_activated, f);
    titled_list(lists, "Files", &f->files, fb_file_selected, fb_file_activated, f);
    f->status = lkw_label_new(b, "");
    lkw_widget_set_visible(f->status, false);
    gap(b, 4);
    lkw_label_new(b, "Selection");
    f->sel = lkw_text_field_new(b, "");
    lkw_text_field_on_activate(f->sel, fb_ok, f);
    gap(b, 8);
    lkw_separator_new(b, false);
    gap(b, 4);
    lkw_widget *btns[3];
    static const char *const labels[] = { "OK", "Filter", "Cancel" };
    static const lkw_callback fns[] = { fb_ok, fb_filter, fb_cancel };
    button_row(b, btns, labels, fns, 3, f);
    f->ok = btns[0];
    f->filter_btn = btns[1];
    f->cancel = btns[2];
    if (!f->filter || !f->dirs || !f->files || !f->sel || !f->ok || !f->filter_btn ||
        !f->cancel) {
        lkw_window_destroy(win);
        return NULL;
    }

    /* The starting filter: as given (a directory means all its files),
     * or the current directory. */
    char cwd[1024];
    if (!filter || !*filter)
        filter = getcwd(cwd, sizeof cwd) ? cwd : ".";
    char *t = is_dir(filter) ? join(filter, "*") : lkw__strdup(filter);
    lkw_text_field_set(f->filter, t ? t : "*");
    free(t);
    lkw_window_set_default(win, f->ok);
    lkw_window_set_cancel(win, f->cancel);
    lkw_window_on_close(win, fb_close, f);
    rescan(f);
    lkw_widget_focus(f->files);
    return win;
}

lkw_widget *lkw_file_box_get(lkw_window *box, lkw_file_box_part part)
{
    lkw_widget *c = box ? lkw_window_root(box)->first_child : NULL;
    if (!c || c->cls != &filebox_class)
        return NULL;
    filebox *f = (filebox *)c;
    switch (part) {
    case LKW_FILE_BOX_FILTER:        return f->filter;
    case LKW_FILE_BOX_DIRS:          return f->dirs;
    case LKW_FILE_BOX_FILES:         return f->files;
    case LKW_FILE_BOX_SELECTION:     return f->sel;
    case LKW_FILE_BOX_OK:            return f->ok;
    case LKW_FILE_BOX_FILTER_BUTTON: return f->filter_btn;
    case LKW_FILE_BOX_CANCEL:        return f->cancel;
    }
    return NULL;
}
