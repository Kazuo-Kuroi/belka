/* SPDX-License-Identifier: MIT */
/*
 * demo - the Ukiyo-e demo, built on the widget library.
 *
 *   ukiyoe-demo [--display NAME] [--selftest]
 *
 * Opens two windows:
 *   Sketch  draw on the canvas with the left button; pick a pen from the
 *           swatches (Space picks the focused one), Thick lines, Clear.
 *           Menus: File, Pen (radio colours, a check item), Help; the
 *           right button opens the Pen menu as a pop-up over the canvas.
 *           The canvas and the swatches are application-defined widget
 *           classes.
 *   Notes   a text editor with files: New, Open and Save through file
 *           selection boxes, a question before replacing a file or
 *           dropping unsaved changes, Undo/Redo, Cut/Copy/Paste through
 *           the server's clipboard, Select All. The title shows the file
 *           and a '*' while there are unsaved changes. View chooses the
 *           text's size among the server's font sizes (the editor's
 *           alone: the menus and the rest keep the default).
 * Help > About opens a modal About box with the program's bitmap icon.
 * The program ends when both windows are closed, or on File > Quit
 * (asking about unsaved notes first).
 *
 * --selftest opens both windows, saves a note to a temporary file and
 * reads it back, and exits (used by the test suite).
 *
 * Defining DEMO_NO_MAIN leaves out main() so a test can include this file
 * and drive the demo offline.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE /* mkstemp */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ukiyoe/lkw.h"

#define C_PAPER    LK_RGB(240, 236, 224)
#define MAX_POINTS 16384
#define FILE_MAX   (4u << 20) /* largest file Notes opens */

enum {
    /* Sketch */
    CMD_CLEAR = 1,
    CMD_QUIT,
    CMD_ABOUT,
    CMD_THICK,
    /* Notes */
    CMD_NEW,
    CMD_OPEN,
    CMD_SAVE,
    CMD_SAVE_AS,
    CMD_CLOSE,
    CMD_UNDO,
    CMD_REDO,
    CMD_CUT,
    CMD_COPY,
    CMD_PASTE,
    CMD_SELECT_ALL,
    CMD_PEN = 100, /* + palette index */
    CMD_SIZE = 200 /* + index in sizes */
};

/* What to do once unsaved changes are saved or dropped. */
typedef enum { ACT_NONE, ACT_NEW, ACT_OPEN, ACT_CLOSE, ACT_QUIT } action;

typedef struct {
    int32_t  x, y;     /* relative to the canvas */
    uint32_t pen;
    bool     start;    /* first point of a stroke */
} point;

typedef struct demo {
    lkw_app    *app;

    /* Sketch */
    lkw_window *sketch;
    lkw_widget *canvas, *swatch[6], *thick;
    lk_menus   *sketch_menus;
    int         pen_menu;
    point      *pts;
    uint32_t    npts;
    uint32_t    pen;
    bool        thick_lines, drawing;

    /* Notes */
    lkw_window *notes;
    lkw_widget *editor;
    lk_menus   *notes_menus;
    uint32_t    sizes[16]; /* the server's font sizes */
    int         nsizes;
    char       *path;      /* NULL: untitled */
    bool        modified;
    action      after_save; /* run once a Save As finishes */

    lkw_window *about;
    lkw_window *dialog;    /* the last message or file box opened */
    lk_handle   icon;      /* 0 if it could not be made */
    char        error[256];/* the last file error, for tests */
} demo;

static const lk_color palette[] = {
    LK_RGB(0, 0, 0),     LK_RGB(192, 48, 48),  LK_RGB(224, 160, 32),
    LK_RGB(64, 144, 64), LK_RGB(48, 112, 176), LK_RGB(112, 64, 160),
};
static const char *const pen_names[] = { "Black", "Red",  "Orange",
                                         "Green", "Blue", "Purple" };
#define NPALETTE 6u

static void open_about(demo *d, lkw_window *parent);

/* ---- Sketch: the canvas ------------------------------------------------------ */

typedef struct {
    lkw_widget base;
    demo      *d;
} canvas;

static void add_point(demo *d, int32_t x, int32_t y, bool start)
{
    if (d->npts == MAX_POINTS)
        return;
    d->pts[d->npts++] = (point){ x, y, d->pen, start };
    lkw_widget_redraw(d->canvas);
}

/* A little wave and a sun to start with, so the canvas is not empty. */
static void sample_sketch(demo *d)
{
    static const int8_t wave[] = { 0, 6, 10, 11, 9, 4, -2, -7, -10, -10, -7, -2 };
    static const int8_t cs[25][2] = {
        {22,0},{21,6},{19,11},{16,16},{11,19},{6,21},{0,22},{-6,21},
        {-11,19},{-16,16},{-19,11},{-21,6},{-22,0},{-21,-6},{-19,-11},
        {-16,-16},{-11,-19},{-6,-21},{0,-22},{6,-21},{11,-19},{16,-16},
        {19,-11},{21,-6},{22,0} };
    uint32_t pen = d->pen;
    d->pen = 4;
    for (int row = 0; row < 3; row++)
        for (int i = 0; i <= 48; i++)
            add_point(d, 20 + i * 6, 110 + row * 26 + wave[i % 12], i == 0);
    d->pen = 1;
    for (int i = 0; i <= 24; i++)
        add_point(d, 250 + cs[i][0], 50 + cs[i][1], i == 0);
    d->pen = pen;
}

static void canvas_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    (void)w;
    *mn = (lkw_size){ 120, 80 };
    *nat = (lkw_size){ 360, 220 };
}

static void canvas_draw(lkw_widget *w, lkw_painter *p)
{
    demo *d = ((canvas *)w)->d;
    lk_ctx *c = lkw_painter_ctx(p);
    lkw_rect r = w->rect;
    lk_fill_rect(c, r.x, r.y, r.w, r.h, C_PAPER);
    for (uint32_t i = 1; i < d->npts; i++) {
        if (d->pts[i].start)
            continue;
        const point *a = &d->pts[i - 1], *b = &d->pts[i];
        lk_color col = palette[b->pen];
        int32_t x0 = r.x + a->x, y0 = r.y + a->y;
        int32_t x1 = r.x + b->x, y1 = r.y + b->y;
        lk_line(c, x0, y0, x1, y1, col);
        if (d->thick_lines) {
            lk_line(c, x0 + 1, y0, x1 + 1, y1, col);
            lk_line(c, x0, y0 + 1, x1, y1 + 1, col);
        }
    }
    lkw_draw_bevel(p, r, true);
}

static bool canvas_event(lkw_widget *w, const lkw_event *ev)
{
    demo *d = ((canvas *)w)->d;
    int32_t x = ev->x - w->rect.x, y = ev->y - w->rect.y;
    switch (ev->type) {
    case LKW_EV_POINTER_PRESS:
        if (ev->button == LK_BUTTON_LEFT) {
            d->drawing = true;
            add_point(d, x, y, true);
            return true;
        }
        if (ev->button == LK_BUTTON_RIGHT) {
            lkw_window_popup_menu(w->window, d->pen_menu, ev->x, ev->y);
            return true;
        }
        return false;
    case LKW_EV_POINTER_MOTION:
        if (!d->drawing)
            return false;
        add_point(d, x, y, false);
        return true;
    case LKW_EV_POINTER_RELEASE:
        if (ev->button != LK_BUTTON_LEFT)
            return false;
        d->drawing = false;
        return true;
    default:
        return false;
    }
}

static const lkw_class canvas_class = {
    "demo-canvas", sizeof(canvas), NULL, canvas_measure, NULL, canvas_draw,
    canvas_event, NULL,
};

/* ---- Sketch: pen swatches ------------------------------------------------------- */

typedef struct {
    lkw_widget base;
    demo      *d;
    uint32_t   index;
} swatch;

static void set_pen(demo *d, uint32_t i);

static void swatch_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    (void)w;
    *mn = *nat = (lkw_size){ 26, 26 };
}

static void swatch_draw(lkw_widget *w, lkw_painter *p)
{
    swatch *s = (swatch *)w;
    lkw_rect r = w->rect;
    bool sel = s->d->pen == s->index;
    lk_ctx *c = lkw_painter_ctx(p);
    lk_fill_rect(c, r.x, r.y, r.w, r.h,
                 sel ? LKW_COLOR_FACE_LIGHT : LKW_COLOR_FACE);
    lkw_draw_bevel(p, r, sel);
    lk_fill_rect(c, r.x + 4, r.y + 4, r.w - 8, r.h - 8, palette[s->index]);
    if (w->focused)
        lkw_draw_focus(p, r);
}

static bool swatch_event(lkw_widget *w, const lkw_event *ev)
{
    swatch *s = (swatch *)w;
    if ((ev->type == LKW_EV_POINTER_PRESS && ev->button == LK_BUTTON_LEFT) ||
        (ev->type == LKW_EV_KEY && ev->pressed && !ev->mods &&
         ev->key == LK_KEY_SPACE)) {
        set_pen(s->d, s->index);
        return true;
    }
    if (ev->type == LKW_EV_KEY && ev->pressed && !ev->mods &&
        (ev->key == LK_KEY_LEFT || ev->key == LK_KEY_RIGHT)) {
        /* The arrows move along the swatches, as in a radio group. */
        uint32_t n = (s->index + (ev->key == LK_KEY_LEFT ? NPALETTE - 1 : 1)) %
                     NPALETTE;
        lkw_widget_focus(s->d->swatch[n]);
        return true;
    }
    return false;
}

static void swatch_activate(lkw_widget *w)
{
    swatch *s = (swatch *)w;
    set_pen(s->d, s->index);
}

static const lkw_class swatch_class = {
    "demo-swatch", sizeof(swatch), NULL, swatch_measure, NULL, swatch_draw,
    swatch_event, swatch_activate,
};

/* ---- Sketch: commands ------------------------------------------------------------ */

static void set_pen(demo *d, uint32_t i)
{
    d->pen = i;
    for (uint32_t k = 0; k < NPALETTE; k++) {
        lk_menus_set_flags(d->sketch_menus, CMD_PEN + k,
                           k == i ? LK_MENU_CHECKED : 0, LK_MENU_CHECKED);
        lkw_widget_redraw(d->swatch[k]);
    }
    lkw_window_set_menus(d->sketch, d->sketch_menus);
}

static void set_thick(demo *d, bool on)
{
    d->thick_lines = on;
    lk_menus_set_flags(d->sketch_menus, CMD_THICK, on ? LK_MENU_CHECKED : 0,
                       LK_MENU_CHECKED);
    lkw_window_set_menus(d->sketch, d->sketch_menus);
    if (lkw_check_get(d->thick) != on)
        lkw_check_set(d->thick, on);
    lkw_widget_redraw(d->canvas);
}

static void clear_sketch(demo *d)
{
    d->npts = 0;
    lkw_widget_redraw(d->canvas);
}

static void on_clear(lkw_widget *w, void *ud)
{
    (void)w;
    clear_sketch(ud);
}

static void on_thick(lkw_widget *w, void *ud)
{
    set_thick(ud, lkw_check_get(w));
}

static void quit_all(demo *d);

static void sketch_menu(lkw_window *win, uint32_t id, void *ud)
{
    demo *d = ud;
    if (id >= CMD_PEN && id < CMD_PEN + NPALETTE) {
        set_pen(d, id - CMD_PEN);
        return;
    }
    switch (id) {
    case CMD_CLEAR: clear_sketch(d); break;
    case CMD_THICK: set_thick(d, !d->thick_lines); break;
    case CMD_ABOUT: open_about(d, win); break;
    case CMD_QUIT: quit_all(d); break;
    }
}

static void sketch_gone(lkw_widget *w, void *ud)
{
    (void)w;
    demo *d = ud;
    d->sketch = NULL;
    d->canvas = NULL;
}

static bool build_sketch(demo *d)
{
    d->sketch = lkw_window_create(d->app, "Sketch", 0, 0, NULL);
    if (!d->sketch)
        return false;
    lkw_widget *root = lkw_window_root(d->sketch);
    if (!lkw_widget_on_destroy(root, sketch_gone, d))
        return false;
    lkw_widget *bar = lkw_hbox_new(root, 4);
    lkw_container_set_padding(bar, 4);
    for (uint32_t i = 0; i < NPALETTE; i++) {
        swatch *s = (swatch *)lkw_widget_new(&swatch_class, bar);
        if (!s)
            return false;
        s->d = d;
        s->index = i;
        s->base.focusable = true;
        d->swatch[i] = &s->base;
        char tip[48];
        snprintf(tip, sizeof tip, "%s pen (Ctrl+%u)", pen_names[i], i + 1);
        lkw_widget_set_tooltip(&s->base, tip);
    }
    lkw_separator_new(bar, true);
    d->thick = lkw_check_new(bar, "Thick", false, on_thick, d);
    lkw_widget *gap = lkw_spacer_new(bar, 0, 0);
    lkw_widget_set_stretch(gap, 1, 0);
    lkw_widget *clear = lkw_button_new(bar, "Clear", on_clear, d);
    lkw_widget_set_tooltip(clear, "Clear the canvas (Ctrl+L)");

    canvas *c = (canvas *)lkw_widget_new(&canvas_class, root);
    if (!c || !d->thick || !clear)
        return false;
    c->d = d;
    d->canvas = &c->base;
    lkw_widget_set_stretch(d->canvas, 1, 1);
    lkw_widget_set_tooltip(d->canvas, "Draw with the left button; the right "
                                      "button picks a pen");

    lk_menus *m = d->sketch_menus = lk_menus_create();
    if (!m)
        return false;
    int file = lk_menus_add_menu(m), pen = lk_menus_add_menu(m);
    int help = lk_menus_add_menu(m);
    lk_menus_add_item(m, 0, 0, "&File", 0, file, 0, 0);
    lk_menus_add_item(m, 0, 0, "&Pen", 0, pen, 0, 0);
    lk_menus_add_item(m, 0, 0, "&Help", 0, help, 0, 0);
    lk_menus_add_item(m, file, CMD_CLEAR, "&Clear", 0, -1,
                      LK_KEY_A + ('l' - 'a'), LK_MOD_CTRL);
    lk_menus_add_separator(m, file);
    lk_menus_add_item(m, file, CMD_QUIT, "&Quit", 0, -1,
                      LK_KEY_A + ('q' - 'a'), LK_MOD_CTRL);
    static const char *const labels[] = { "&Black", "&Red", "&Orange",
                                          "&Green", "Bl&ue", "&Purple" };
    for (uint32_t i = 0; i < NPALETTE; i++)
        lk_menus_add_item(m, pen, CMD_PEN + i, labels[i],
                          LK_MENU_RADIO | (i == 0 ? LK_MENU_CHECKED : 0), -1,
                          LK_KEY_1 + i, LK_MOD_CTRL);
    lk_menus_add_separator(m, pen);
    lk_menus_add_item(m, pen, CMD_THICK, "&Thick lines", LK_MENU_CHECK, -1,
                      LK_KEY_A + ('t' - 'a'), LK_MOD_CTRL);
    lk_menus_add_item(m, help, CMD_ABOUT, "&About...", 0, -1, LK_KEY_F1, 0);
    d->pen_menu = pen;
    if (lkw_window_set_menus(d->sketch, m) != LK_OK)
        return false;
    lkw_window_on_menu(d->sketch, sketch_menu, d);
    sample_sketch(d);
    return true;
}

/* ---- Notes: files ------------------------------------------------------------- */

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static void update_title(demo *d)
{
    if (!d->notes)
        return;
    char t[300];
    snprintf(t, sizeof t, "Notes \xE2\x80\x94 %s%s",
             d->path ? base_name(d->path) : "Untitled", d->modified ? " *" : "");
    lkw_window_set_title(d->notes, t);
}

static void set_path(demo *d, const char *path)
{
    char *p = path ? strdup(path) : NULL;
    free(d->path);
    d->path = p;
}

static void show_error(demo *d, const char *what, const char *path, int err)
{
    snprintf(d->error, sizeof d->error, "%s \xE2\x80\x9C%s\xE2\x80\x9D: %s",
             what, base_name(path), err ? strerror(err) : "not a text file");
    if (d->notes)
        d->dialog = lkw_message_box(d->notes, LKW_MSG_ERROR, "Notes",
                                    d->error, LKW_MSG_OK, NULL, NULL);
}

/* Strict UTF-8 without NUL bytes: what Notes calls a text file. */
static bool is_text(const unsigned char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned char c = s[i];
        size_t k = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2
                 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!c || !k || i + k > n || (k == 2 && c < 0xC2) || c > 0xF4)
            return false;
        for (size_t j = 1; j < k; j++)
            if ((s[i + j] & 0xC0) != 0x80)
                return false;
        if (k == 3 && ((c == 0xE0 && s[i + 1] < 0xA0) ||
                       (c == 0xED && s[i + 1] >= 0xA0)))
            return false;
        if (k == 4 && ((c == 0xF0 && s[i + 1] < 0x90) ||
                       (c == 0xF4 && s[i + 1] >= 0x90)))
            return false;
        i += k;
    }
    return true;
}

/* Read path into the editor. */
static bool load_file(demo *d, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        show_error(d, "Cannot open", path, errno);
        return false;
    }
    char *buf = malloc(FILE_MAX + 1);
    size_t n = buf ? fread(buf, 1, FILE_MAX + 1, f) : 0;
    int err = buf ? (ferror(f) ? EIO : 0) : ENOMEM;
    fclose(f);
    if (!err && n > FILE_MAX)
        err = EFBIG;
    if (err || !is_text((const unsigned char *)buf, n)) {
        free(buf);
        show_error(d, "Cannot open", path, err);
        return false;
    }
    buf[n] = '\0';
    lkw_text_editor_set_text(d->editor, buf);
    free(buf);
    set_path(d, path);
    d->modified = false;
    update_title(d);
    return true;
}

/* Write the editor's text to path (through a temporary file, so a failed
 * save leaves the old file as it was). */
static bool save_file(demo *d, const char *path)
{
    size_t n;
    char *text = lkw_text_editor_get_text(d->editor, &n);
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 16);
    int err = 0;
    if (!text || !tmp) {
        err = ENOMEM;
    } else {
        snprintf(tmp, plen + 16, "%s.saveXXXXXX", path);
        int fd = mkstemp(tmp);
        if (fd < 0) {
            err = errno;
        } else {
            FILE *f = fdopen(fd, "wb");
            if (!f) {
                err = errno;
                close(fd);
            } else {
                if (fwrite(text, 1, n, f) != n)
                    err = errno ? errno : EIO;
                if (fclose(f) != 0 && !err)
                    err = errno;
            }
            if (!err && rename(tmp, path) != 0)
                err = errno;
            if (err)
                remove(tmp);
        }
    }
    free(text);
    free(tmp);
    if (err) {
        show_error(d, "Cannot save", path, err);
        return false;
    }
    set_path(d, path);
    d->modified = false;
    update_title(d);
    return true;
}

static void run_action(demo *d, action a);
static void save_as(demo *d, action after);

/* Save; false if that needs a file box (which carries on with `after`)
 * or failed. */
static bool save(demo *d, action after)
{
    if (!d->path) {
        save_as(d, after);
        return false;
    }
    return save_file(d, d->path);
}

static void replace_answer(lkw_window *box, uint32_t b, void *ud);

typedef struct {
    demo  *d;
    char  *path;
    action after;
} save_req;

static void free_req(lkw_widget *w, void *ud)
{
    (void)w;
    save_req *r = ud;
    free(r->path);
    free(r);
}

static void save_as_chosen(lkw_window *box, const char *path, void *ud)
{
    (void)box;
    demo *d = ud;
    action after = d->after_save;
    d->after_save = ACT_NONE;
    if (!path)
        return;
    if (access(path, F_OK) == 0 && (!d->path || strcmp(path, d->path) != 0)) {
        /* Ask before replacing another file. */
        save_req *r = calloc(1, sizeof *r);
        char *p = strdup(path);
        if (!r || !p) {
            free(r);
            free(p);
            return;
        }
        r->d = d;
        r->path = p;
        r->after = after;
        char q[400];
        snprintf(q, sizeof q,
                 "\xE2\x80\x9C%s\xE2\x80\x9D already exists. Replace it?",
                 base_name(path));
        lkw_window *m = lkw_message_box(d->notes, LKW_MSG_QUESTION, "Save As",
                                        q, LKW_MSG_YES | LKW_MSG_NO,
                                        replace_answer, r);
        if (!m || !lkw_widget_on_destroy(lkw_window_root(m), free_req, r)) {
            if (m)
                lkw_window_destroy(m);
            free(r->path);
            free(r);
            return;
        }
        d->dialog = m;
        return;
    }
    if (save_file(d, path))
        run_action(d, after);
}

static void replace_answer(lkw_window *box, uint32_t b, void *ud)
{
    (void)box;
    save_req *r = ud;
    if (b == LKW_MSG_YES && save_file(r->d, r->path))
        run_action(r->d, r->after);
}

static void save_as(demo *d, action after)
{
    char filter[1100];
    const char *dir = NULL;
    if (d->path) {
        const char *slash = strrchr(d->path, '/');
        if (slash && (size_t)(slash - d->path) < 1000) {
            snprintf(filter, sizeof filter, "%.*s/*", (int)(slash - d->path),
                     d->path);
            dir = filter;
        }
    }
    lkw_window *box = lkw_file_box(d->notes, "Save As", dir, save_as_chosen, d);
    if (!box)
        return;
    d->after_save = after;
    d->dialog = box;
    lkw_button_set_label(lkw_file_box_get(box, LKW_FILE_BOX_OK), "Save");
    /* Suggest a name in the box's directory. */
    lkw_widget *sel = lkw_file_box_get(box, LKW_FILE_BOX_SELECTION);
    const char *cur = lkw_text_field_get(sel);
    char name[1200];
    size_t n = strlen(cur);
    snprintf(name, sizeof name, "%s%s%s", cur,
             n && cur[n - 1] != '/' ? "/" : "",
             d->path ? base_name(d->path) : "untitled.txt");
    lkw_text_field_set(sel, name);
}

static void open_chosen(lkw_window *box, const char *path, void *ud)
{
    (void)box;
    if (path)
        load_file(ud, path);
}

static void run_action(demo *d, action a)
{
    switch (a) {
    case ACT_NEW:
        lkw_text_editor_set_text(d->editor, "");
        set_path(d, NULL);
        d->modified = false;
        update_title(d);
        break;
    case ACT_OPEN:
        d->dialog = lkw_file_box(d->notes, "Open", NULL, open_chosen, d);
        break;
    case ACT_CLOSE:
        d->modified = false;
        lkw_window_destroy(d->notes);
        break;
    case ACT_QUIT:
        d->modified = false;
        lkw_app_quit(d->app);
        break;
    case ACT_NONE:
        break;
    }
}

typedef struct {
    demo  *d;
    action a;
} pending;

static void free_pending(lkw_widget *w, void *ud)
{
    (void)w;
    free(ud);
}

static void discard_answer(lkw_window *box, uint32_t b, void *ud)
{
    (void)box;
    pending *p = ud;
    if (b == LKW_MSG_YES) {
        if (save(p->d, p->a))
            run_action(p->d, p->a);
    } else if (b == LKW_MSG_NO) {
        run_action(p->d, p->a);
    }
}

/* Run a, first asking what to do with unsaved changes. */
static void unless_unsaved(demo *d, action a)
{
    if (!d->notes || !d->modified) {
        run_action(d, a);
        return;
    }
    pending *p = malloc(sizeof *p);
    if (!p)
        return;
    p->d = d;
    p->a = a;
    char q[300];
    snprintf(q, sizeof q, "Save the changes to \xE2\x80\x9C%s\xE2\x80\x9D?",
             d->path ? base_name(d->path) : "Untitled");
    lkw_window *m = lkw_message_box(d->notes, LKW_MSG_QUESTION, "Notes", q,
                                    LKW_MSG_YES | LKW_MSG_NO | LKW_MSG_CANCEL,
                                    discard_answer, p);
    if (!m || !lkw_widget_on_destroy(lkw_window_root(m), free_pending, p)) {
        if (m)
            lkw_window_destroy(m);
        free(p);
        return;
    }
    d->dialog = m;
}

static void quit_all(demo *d)
{
    unless_unsaved(d, ACT_QUIT);
}

/* ---- Notes: window --------------------------------------------------------------- */

static void notes_changed(lkw_widget *w, void *ud)
{
    (void)w;
    demo *d = ud;
    if (!d->modified) {
        d->modified = true;
        update_title(d);
    }
}

/* The editor's text size; the View menu shows it. */
static void set_text_size(demo *d, uint32_t px)
{
    lkw_widget_set_font_size(d->editor, px);
    px = lkw_widget_font_size(d->editor);
    for (int i = 0; i < d->nsizes; i++)
        lk_menus_set_flags(d->notes_menus, CMD_SIZE + (uint32_t)i,
                           d->sizes[i] == px ? LK_MENU_CHECKED : 0,
                           LK_MENU_CHECKED);
    lkw_window_set_menus(d->notes, d->notes_menus);
}

static void notes_menu(lkw_window *win, uint32_t id, void *ud)
{
    demo *d = ud;
    lkw_widget *ed = d->editor;
    bool changed = false;
    switch (id) {
    case CMD_NEW: unless_unsaved(d, ACT_NEW); break;
    case CMD_OPEN: unless_unsaved(d, ACT_OPEN); break;
    case CMD_SAVE: save(d, ACT_NONE); break;
    case CMD_SAVE_AS: save_as(d, ACT_NONE); break;
    case CMD_CLOSE: unless_unsaved(d, ACT_CLOSE); break;
    case CMD_QUIT: quit_all(d); break;
    case CMD_UNDO: changed = lkw_text_editor_undo(ed); break;
    case CMD_REDO: changed = lkw_text_editor_redo(ed); break;
    case CMD_CUT: changed = lkw_text_editor_cut(ed); break;
    case CMD_COPY: lkw_text_editor_copy(ed); break;
    case CMD_PASTE: changed = lkw_text_editor_paste(ed); break;
    case CMD_SELECT_ALL:
        lkw_text_editor_select(ed, 0, lkw_text_editor_length(ed));
        break;
    case CMD_ABOUT: open_about(d, win); break;
    default:
        if (id >= CMD_SIZE && id < CMD_SIZE + (uint32_t)d->nsizes)
            set_text_size(d, d->sizes[id - CMD_SIZE]);
        break;
    }
    if (changed)
        notes_changed(ed, d);
}

static void notes_close(lkw_window *win, void *ud)
{
    (void)win;
    unless_unsaved(ud, ACT_CLOSE);
}

static void notes_gone(lkw_widget *w, void *ud)
{
    (void)w;
    demo *d = ud;
    d->notes = NULL;
    d->editor = NULL;
}

static bool build_notes(demo *d)
{
    d->notes = lkw_window_create(d->app, "Notes", 0, 0, NULL);
    if (!d->notes)
        return false;
    lkw_widget *root = lkw_window_root(d->notes);
    if (!lkw_widget_on_destroy(root, notes_gone, d))
        return false;
    lkw_widget *view = lkw_scrolled_new(root);
    if (!view)
        return false;
    lkw_widget_set_stretch(view, 1, 1);
    lkw_scrolled_set_natural_size(view, 380, 240);
    d->editor = lkw_text_editor_new(view,
        "Notes is a text editor on the Ukiyo-e widget library.\n\n"
        "File > Open and Save use the file selection box; Edit has undo, "
        "redo and the clipboard. Long lines wrap at the window's width.\n");
    if (!d->editor)
        return false;
    lkw_text_editor_set_wrap(d->editor, true);
    lkw_text_editor_on_change(d->editor, notes_changed, d);
    lkw_widget_focus(d->editor);

    lk_menus *m = lk_menus_create();
    if (!m)
        return false;
    d->notes_menus = m;
    int file = lk_menus_add_menu(m), edit = lk_menus_add_menu(m);
    int vmenu = lk_menus_add_menu(m), help = lk_menus_add_menu(m);
    lk_menus_add_item(m, 0, 0, "&File", 0, file, 0, 0);
    lk_menus_add_item(m, 0, 0, "&Edit", 0, edit, 0, 0);
    lk_menus_add_item(m, 0, 0, "&View", 0, vmenu, 0, 0);
    lk_menus_add_item(m, 0, 0, "&Help", 0, help, 0, 0);
#define KEY(c) (LK_KEY_A + ((c) - 'a'))
    lk_menus_add_item(m, file, CMD_NEW, "&New", 0, -1, KEY('n'), LK_MOD_CTRL);
    lk_menus_add_item(m, file, CMD_OPEN, "&Open...", 0, -1, KEY('o'),
                      LK_MOD_CTRL);
    lk_menus_add_item(m, file, CMD_SAVE, "&Save", 0, -1, KEY('s'), LK_MOD_CTRL);
    lk_menus_add_item(m, file, CMD_SAVE_AS, "Save &As...", 0, -1, KEY('s'),
                      LK_MOD_CTRL | LK_MOD_SHIFT);
    lk_menus_add_separator(m, file);
    lk_menus_add_item(m, file, CMD_CLOSE, "&Close", 0, -1, KEY('w'),
                      LK_MOD_CTRL);
    lk_menus_add_item(m, file, CMD_QUIT, "&Quit", 0, -1, KEY('q'), LK_MOD_CTRL);
    lk_menus_add_item(m, edit, CMD_UNDO, "&Undo", 0, -1, KEY('z'), LK_MOD_CTRL);
    lk_menus_add_item(m, edit, CMD_REDO, "&Redo", 0, -1, KEY('y'), LK_MOD_CTRL);
    lk_menus_add_separator(m, edit);
    lk_menus_add_item(m, edit, CMD_CUT, "Cu&t", 0, -1, KEY('x'), LK_MOD_CTRL);
    lk_menus_add_item(m, edit, CMD_COPY, "&Copy", 0, -1, KEY('c'), LK_MOD_CTRL);
    lk_menus_add_item(m, edit, CMD_PASTE, "&Paste", 0, -1, KEY('v'),
                      LK_MOD_CTRL);
    lk_menus_add_separator(m, edit);
    lk_menus_add_item(m, edit, CMD_SELECT_ALL, "Select &All", 0, -1, KEY('a'),
                      LK_MOD_CTRL);
    /* View: one radio item per size, Ctrl+1, Ctrl+2... */
    d->nsizes = lk_font_sizes(lkw_app_display(d->app), d->sizes, 16);
    if (d->nsizes > 16)
        d->nsizes = 16;
    uint32_t cur = lkw_widget_font_size(d->editor);
    for (int i = 0; i < d->nsizes; i++) {
        char label[32];
        snprintf(label, sizeof label, "&%d  %u px text", i + 1, d->sizes[i]);
        lk_menus_add_item(m, vmenu, CMD_SIZE + (uint32_t)i, label,
                          LK_MENU_RADIO |
                              (d->sizes[i] == cur ? LK_MENU_CHECKED : 0),
                          -1, i < 9 ? LK_KEY_1 + (uint32_t)i : 0,
                          i < 9 ? LK_MOD_CTRL : 0);
    }
    lk_menus_add_item(m, help, CMD_ABOUT, "&About...", 0, -1, LK_KEY_F1, 0);
#undef KEY
    if (lkw_window_set_menus(d->notes, m) != LK_OK)
        return false;
    lkw_window_on_menu(d->notes, notes_menu, d);
    lkw_window_on_close(d->notes, notes_close, d);
    update_title(d);
    return true;
}

/* ---- About box -------------------------------------------------------------------- */

/* A 48x48 ukiyo-e icon: sky, a red sun, waves; round mask. */
#define ICON 48
static void make_icon(demo *d)
{
    static uint32_t px[ICON * ICON];
    static uint8_t mask[ICON * ((ICON + 7) / 8)];
    memset(mask, 0, sizeof mask);
    for (int y = 0; y < ICON; y++)
        for (int x = 0; x < ICON; x++) {
            int dx = 2 * x + 1 - ICON, dy = 2 * y + 1 - ICON;
            uint32_t c = LK_RGB(200 + y, 220 + y / 2, 230 - y);  /* sky */
            int sx = 2 * x + 1 - 60, sy = 2 * y + 1 - 34;        /* sun */
            if (sx * sx + sy * sy <= 22 * 22)
                c = LK_RGB(208, 64, 48);
            /* Waves: crests every 12 px, rows from y = 30 down. */
            int wave = 30 + ((x % 12) < 6 ? (x % 12) / 2 : (12 - x % 12) / 2);
            if (y >= wave)
                c = (y - wave) % 6 < 2 ? LK_RGB(240, 240, 232)
                                        : LK_RGB(32, 64, 128);
            px[y * ICON + x] = c;
            if (dx * dx + dy * dy <= ICON * ICON)
                mask[y * ((ICON + 7) / 8) + x / 8] |= (uint8_t)(0x80 >> (x % 8));
        }
    lk_display *disp = lkw_app_display(d->app);
    if (!disp || lk_bitmap_create(disp, ICON, ICON, px, 0, mask, &d->icon) != LK_OK)
        d->icon = 0;
}

typedef struct {
    lkw_widget base;
    demo      *d;
} picture;

static void picture_measure(lkw_widget *w, lkw_size *mn, lkw_size *nat)
{
    (void)w;
    *mn = *nat = (lkw_size){ ICON, ICON };
}

static void picture_draw(lkw_widget *w, lkw_painter *p)
{
    demo *d = ((picture *)w)->d;
    lk_ctx *c = lkw_painter_ctx(p);
    if (d->icon)
        lk_bitmap(c, d->icon, w->rect.x, w->rect.y);
    else
        lk_fill_ellipse(c, w->rect.x + 6, w->rect.y + 6, ICON - 12, ICON - 12,
                        LK_RGB(208, 64, 48));
}

static const lkw_class picture_class = {
    "demo-picture", sizeof(picture), NULL, picture_measure, NULL,
    picture_draw, NULL, NULL,
};

static void about_gone(lkw_widget *w, void *ud)
{
    (void)w;
    ((demo *)ud)->about = NULL;
}

static void about_ok(lkw_widget *w, void *ud)
{
    (void)ud;
    lkw_window_destroy(w->window);
}

static void open_about(demo *d, lkw_window *parent)
{
    if (d->about || !parent)
        return;
    lkw_window *win = lkw_window_create(d->app, "About Ukiyo-e", 0, 0, parent);
    if (!win)
        return;
    lkw_widget *root = lkw_window_root(win);
    if (!lkw_widget_on_destroy(root, about_gone, d)) {
        lkw_window_destroy(win);
        return;
    }
    d->about = win;
    lkw_container_set_padding(root, 12);
    lkw_container_set_spacing(root, 12);
    lkw_widget *row = lkw_hbox_new(root, 12);
    picture *pic = (picture *)lkw_widget_new(&picture_class, row);
    if (pic) {
        pic->d = d;
        lkw_widget_set_align(&pic->base, LKW_ALIGN_START, LKW_ALIGN_START);
    }
    lkw_widget *col = lkw_vbox_new(row, 2);
    lkw_label_set_bold(lkw_label_new(col, "Ukiyo-e \xE6\xB5\xAE\xE4\xB8\x96"
                                          "\xE7\xB5\xB5"),
                       true);
    lkw_label_new(col, "A stacking window system");
    lkw_label_new(col, "Milestone 3 demo: the widget library");
    lkw_widget *buttons = lkw_hbox_new(root, 6);
    lkw_widget *gap = lkw_spacer_new(buttons, 0, 0);
    lkw_widget_set_stretch(gap, 1, 0);
    lkw_widget *ok = lkw_button_new(buttons, "OK", about_ok, d);
    if (ok)
        lkw_widget_set_stretch(ok, 0, 0);
    lkw_window_set_default(win, ok);
    lkw_window_set_cancel(win, ok);
    lkw_widget_focus(ok);
    lkw_window_set_resizable(win, false);
    lkw_window_set_modal(win, true);
}

/* ---- Set-up ------------------------------------------------------------------------ */

static bool demo_init(demo *d, lkw_app *app)
{
    memset(d, 0, sizeof *d);
    d->app = app;
    d->pts = calloc(MAX_POINTS, sizeof *d->pts);
    if (!d->pts)
        return false;
    make_icon(d);
    return build_sketch(d) && build_notes(d);
}

static void demo_free(demo *d)
{
    lk_menus_destroy(d->sketch_menus);
    lk_menus_destroy(d->notes_menus);
    free(d->pts);
    free(d->path);
}

#ifndef DEMO_NO_MAIN

/* Open both windows, save a note and read it back. */
static bool selftest(demo *d)
{
    for (int i = 0; i < 10 && lkw_app_step(d->app, 20) > 0; i++) {
    }
    if (!d->sketch || !d->notes || !lkw_window_lk(d->sketch) ||
        !lkw_window_lk(d->notes) || lkw_text_width(lkw_app_display(d->app),
                                                   "Notes") <= 0)
        return false;
    const char *tmpdir = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof path, "%s/ukiyoe-demo-XXXXXX",
             tmpdir && *tmpdir ? tmpdir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0)
        return false;
    close(fd);
    static const char note[] = "selftest \xE6\xB5\xAE\xE4\xB8\x96\xE7\xB5\xB5\n";
    lkw_text_editor_set_text(d->editor, note);
    bool ok = save_file(d, path);
    lkw_text_editor_set_text(d->editor, "");
    ok = ok && load_file(d, path);
    size_t n;
    char *back = lkw_text_editor_get_text(d->editor, &n);
    ok = ok && back && n == strlen(note) && !memcmp(back, note, n) &&
         !d->modified && strstr(lkw_window_title(d->notes), base_name(path));
    free(back);
    remove(path);
    for (int i = 0; i < 5 && lkw_app_step(d->app, 20) > 0; i++) {
    }
    return ok;
}

int main(int argc, char **argv)
{
    const char *display = NULL, *file = NULL;
    bool test = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--display") && i + 1 < argc)
            display = argv[++i];
        else if (!strcmp(argv[i], "--selftest"))
            test = true;
        else if (argv[i][0] != '-' && !file)
            file = argv[i]; /* a text file for Notes */
        else {
            fprintf(stderr, "usage: ukiyoe-demo [--display NAME] "
                            "[--selftest] [FILE]\n");
            return 2;
        }
    }
    lkw_app *app = lkw_app_create(display, "ukiyoe-demo");
    if (!app) {
        fprintf(stderr, "ukiyoe-demo: cannot connect to the server\n");
        return 1;
    }
    static demo d;
    int rc = 0;
    if (!demo_init(&d, app)) {
        fprintf(stderr, "ukiyoe-demo: cannot create the windows\n");
        rc = 1;
    } else if (test) {
        bool ok = selftest(&d);
        printf("ukiyoe-demo: selftest %s\n", ok ? "ok" : "FAILED");
        rc = ok ? 0 : 1;
    } else {
        if (file)
            load_file(&d, file); /* a failure is shown in a message box */
        if (lkw_app_run(app) < 0) {
            fprintf(stderr, "ukiyoe-demo: connection lost\n");
            rc = 1;
        }
    }
    lkw_app_destroy(app);
    demo_free(&d);
    return rc;
}

#endif /* DEMO_NO_MAIN */
