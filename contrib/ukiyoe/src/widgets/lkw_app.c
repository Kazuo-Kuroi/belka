/* SPDX-License-Identifier: MIT */
/*
 * lkw_app.c - the application object: windows, event routing to widgets,
 * keyboard focus, timers, layout and redraw.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <errno.h>
#include <poll.h>

#include "lkw_internal.h"

static uint64_t now_ms(lkw_app *app);
uint64_t lkw__now(lkw_app *app) { return now_ms(app); }

static uint64_t now_ms(lkw_app *app)
{
    if (app->offline)
        return app->clock;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- Windows ------------------------------------------------------------------ */

static void set_size(lkw_window *win, int32_t w, int32_t h)
{
    win->w = w;
    win->h = h;
    win->root->rect = (lkw_rect){ 0, 0, w, h };
    win->need_layout = true;
    win->dirty = true;
}

lkw_window *lkw_window_create(lkw_app *app, const char *title, int32_t w,
                              int32_t h, lkw_window *parent)
{
    lkw_window *win = calloc(1, sizeof *win);
    if (!win)
        return NULL;
    win->app = app;
    win->parent = parent;
    win->ctx = lk_ctx_create();
    win->root = lkw__root_new();
    if (!win->ctx || !win->root)
        goto fail;
    win->root->window = win;
    win->natural = w == 0 && h == 0;
    win->title = lkw__strdup(title ? title : "");
    if (!win->title)
        goto fail;
    if (app->offline) {
        win->has_focus = true;
    } else if (win->natural) {
        /* Created on the server once the content exists (realize). */
    } else {
        win->lk = lk_window_create(app->d, w, h, title ? title : "",
                                   parent ? parent->lk : NULL);
        if (!win->lk)
            goto fail;
        lk_window_set_user_data(win->lk, win);
        lk_window_size(win->lk, &w, &h); /* the server may have changed it */
    }
    set_size(win, w, h);
    win->next = app->windows;
    app->windows = win;
    return win;

fail:
    if (win->root) {
        win->root->window = NULL;
        lkw_widget_destroy(win->root);
    }
    lk_ctx_destroy(win->ctx);
    free(win->title);
    free(win);
    return NULL;
}

/* The content's natural size, at least 1 x 1. */
static lkw_size natural_size(lkw_window *win)
{
    lkw_size nat;
    lkw_widget_measure(win->root, NULL, &nat);
    if (nat.w < 1)
        nat.w = 1;
    if (nat.h < 1)
        nat.h = 1;
    return nat;
}

/* Give a natural-size window its size and, online, its server window.
 * False if the server window could not be created. */
static bool realize(lkw_window *win)
{
    if (!win->natural)
        return true;
    lkw_app *app = win->app;
    lkw_size nat = natural_size(win);
    int32_t w = nat.w, h = nat.h;
    if (!app->offline) {
        lk_window *parent = NULL;
        if (win->parent) {
            if (!realize(win->parent))
                return false;
            parent = win->parent->lk;
        }
        win->lk = lk_window_create(app->d, w, h, win->title, parent);
        if (!win->lk)
            return false;
        lk_window_set_user_data(win->lk, win);
        if (win->menus)
            lk_window_set_menus(win->lk, win->menus);
        if (win->modal)
            lk_window_set_modal(win->lk, 1);
        if (win->menu_keys)
            lk_window_set_menu_keys_to_client(win->lk, 1);
        lk_window_size(win->lk, &w, &h);
        win->hints_sent = false;
        win->tips_sent = false;
        win->tips_on_server = false;
    }
    win->natural = false;
    set_size(win, w, h);
    return true;
}

static void window_free(lkw_window *win)
{
    lkw_app *app = win->app;
    for (lkw_window **pp = &app->windows; *pp; pp = &(*pp)->next)
        if (*pp == win) {
            *pp = win->next;
            break;
        }
    /* Children (dialogs) go with their parent, as on the server. */
    for (lkw_window *w = app->windows; w; w = w->next)
        if (w->parent == win)
            w->closing = true;
    lkw_widget *root = win->root;
    root->window = NULL; /* free now, not via the graveyard */
    for (lkw_widget *c = root->first_child; c; c = c->next)
        c->window = NULL;
    lkw_widget_destroy(root);
    if (win->lk)
        lk_window_destroy(win->lk);
    lk_ctx_destroy(win->ctx);
    lk_menus_destroy(win->menus);
    free(win->tips);
    free(win->title);
    free(win);
}

void lkw_window_set_modal(lkw_window *win, bool modal)
{
    if (!win->parent || win->modal == modal)
        return;
    win->modal = modal;
    if (win->lk)
        lk_window_set_modal(win->lk, modal ? 1 : 0);
}

void lkw_window_set_menu_keys_to_client(lkw_window *win, bool on)
{
    if (win->menu_keys == on)
        return;
    win->menu_keys = on;
    if (win->lk)
        lk_window_set_menu_keys_to_client(win->lk, on ? 1 : 0);
}

/* A modal dialog of win is open: win takes no input. */
static bool blocked(const lkw_window *win)
{
    for (const lkw_window *w = win->app->windows; w; w = w->next)
        if (w->parent == win && w->modal && !w->closing)
            return true;
    return false;
}

void lkw_window_destroy(lkw_window *win)
{
    if (win)
        win->closing = true; /* freed once the current event is done */
}

/* Free windows marked closing; quit when none are left. */
static void reap_windows(lkw_app *app)
{
    bool any = app->windows != NULL;
    for (bool again = true; again;) {
        again = false;
        for (lkw_window *w = app->windows; w; w = w->next)
            if (w->closing) {
                window_free(w);
                again = true;
                break;
            }
    }
    if (any && !app->windows && !app->offline)
        app->quit = true;
}

lkw_widget *lkw_window_root(lkw_window *win) { return win->root; }
lkw_app *lkw_window_app(lkw_window *win) { return win->app; }
lk_window *lkw_window_lk(lkw_window *win)
{
    if (win->natural && !win->app->offline && !realize(win))
        win->closing = true;
    return win->lk;
}

void lkw_window_set_resizable(lkw_window *win, bool resizable)
{
    win->fixed = !resizable;
    lkw_widget_relayout(win->root);
}

void lkw_window_set_limits(lkw_window *win, int32_t max_w, int32_t max_h,
                           int32_t step_w, int32_t step_h)
{
    int32_t v[4] = { max_w, max_h, step_w, step_h };
    for (int i = 0; i < 4; i++)
        win->limits[i] = v[i] > 0 ? v[i] : 0;
    lkw_widget_relayout(win->root);
}

int lkw_window_set_menus(lkw_window *win, const lk_menus *m)
{
    lk_menus *copy = NULL;
    if (m && !(copy = lk_menus_copy(m)))
        return LK_ENOMEM;
    lk_menus_destroy(win->menus);
    win->menus = copy;
    win->popup_owner = NULL;
    return win->lk ? lk_window_set_menus(win->lk, m) : LK_OK;
}

int lkw_window_set_title(lkw_window *win, const char *title)
{
    char *t = lkw__strdup(title ? title : "");
    if (!t)
        return LK_ENOMEM;
    free(win->title);
    win->title = t;
    return win->lk ? lk_window_set_title(win->lk, t) : LK_OK;
}

const char *lkw_window_title(const lkw_window *win) { return win->title; }

int lkw_window_popup_menu(lkw_window *win, int menu, int32_t x, int32_t y)
{
    if (!win->menus || menu < 1)
        return LK_EINVAL;
    win->popup_owner = NULL;
    if (!win->lk)
        return LK_OK; /* offline: the test answers with LK_EVENT_MENU */
    return lk_window_popup_menu(win->lk, menu, x, y);
}

/* The window's menus plus one pop-up menu of `n` items (radio marks, one
 * set): sent to the server and opened at (x, y). The owner gets
 * LKW_EV_MENU when an item is chosen. */
int lkw__popup_menu(lkw_widget *owner, const char *const *labels, int n,
                    int selected, int32_t x, int32_t y)
{
    lkw_window *win = owner->window;
    if (!win)
        return LK_EINVAL;
    win->popup_owner = owner;
    if (!win->lk)
        return LK_OK; /* offline: the test answers with LKW_EV_MENU */
    lk_menus *m = lk_menus_copy(win->menus);
    if (!m)
        return LK_ENOMEM;
    int menu = lk_menus_add_menu(m);
    int rc = menu < 0 ? menu : LK_OK;
    char buf[2 * UK_MENU_LABEL_MAX_LKW + 1];
    for (int i = 0; i < n && rc == LK_OK; i++) {
        /* '&' marks mnemonics in menu labels: double it. */
        size_t k = 0;
        for (const char *s = labels[i]; *s && k + 2 < sizeof buf; s++) {
            if (*s == '&')
                buf[k++] = '&';
            buf[k++] = *s;
        }
        buf[k] = '\0';
        rc = lk_menus_add_item(m, menu, LKW_MENU_ID_BASE + (uint32_t)i, buf,
                               LK_MENU_RADIO | (i == selected ? LK_MENU_CHECKED : 0),
                               -1, 0, 0);
    }
    if (rc == LK_OK)
        rc = lk_window_set_menus(win->lk, m);
    if (rc == LK_OK)
        rc = lk_window_popup_menu(win->lk, menu, x, y);
    lk_menus_destroy(m);
    return rc;
}

void lkw_window_hints(const lkw_window *win, int32_t hints[6])
{
    memcpy(hints, win->hints, sizeof win->hints);
}
lkw_widget *lkw_window_focus(const lkw_window *win) { return win->focus; }

lkw_size lkw_window_size(const lkw_window *win)
{
    lkw_size s = { win->w, win->h };
    return s;
}

void lkw_window_set_default(lkw_window *win, lkw_widget *w)
{
    win->def = w;
    win->dirty = true;
}

void lkw_window_set_cancel(lkw_window *win, lkw_widget *w) { win->cancel = w; }

void lkw_window_on_close(lkw_window *win,
                         void (*fn)(lkw_window *, void *), void *ud)
{
    win->close_fn = fn;
    win->close_ud = ud;
}

void lkw_window_on_menu(lkw_window *win,
                        void (*fn)(lkw_window *, uint32_t, void *), void *ud)
{
    win->menu_fn = fn;
    win->menu_ud = ud;
}

/* ---- Focus ---------------------------------------------------------------------- */

static bool can_focus(const lkw_widget *w)
{
    for (const lkw_widget *x = w; x; x = x->parent)
        if (!x->visible || !x->enabled)
            return false;
    return w->focusable;
}

static void send(lkw_widget *w, lkw_event_type type)
{
    lkw_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = type;
    if (w->cls->event)
        w->cls->event(w, &ev);
}

/* ---- Clipboard and text input ---------------------------------------------------- */

int lkw__clipboard_set(lkw_window *win, const char *text, size_t len)
{
    if (win->lk)
        return lk_clipboard_set(win->lk, text, len);
    if (!win->app->offline)
        return LK_EINVAL;
    char *c = malloc(len + 1);
    if (!c)
        return LK_ENOMEM;
    memcpy(c, text, len);
    c[len] = '\0';
    free(win->app->clipboard);
    win->app->clipboard = c;
    return LK_OK;
}

char *lkw__clipboard_get(lkw_window *win)
{
    if (win->lk) {
        char *t = NULL;
        size_t n;
        return lk_clipboard_get(win->lk, &t, &n) == LK_OK ? t : NULL;
    }
    if (!win->app->offline)
        return NULL;
    return lkw__strdup(win->app->clipboard ? win->app->clipboard : "");
}

int lkw_clipboard_set(lkw_window *win, const char *text)
{
    return win && text ? lkw__clipboard_set(win, text, strlen(text))
                       : LK_EINVAL;
}

char *lkw_clipboard_get(lkw_window *win)
{
    return win ? lkw__clipboard_get(win) : NULL;
}

void lkw__text_input(lkw_window *win, lkw_widget *owner, bool on,
                     lkw_rect caret)
{
    if (!on) {
        if (win->ti_owner != owner)
            return;
        win->ti_owner = NULL;
        if (win->lk)
            lk_window_set_text_input(win->lk, 0, 0, 0, 0, 0);
        return;
    }
    if (win->ti_owner == owner && !memcmp(&caret, &win->ti_caret, sizeof caret))
        return;
    win->ti_owner = owner;
    win->ti_caret = caret;
    if (win->lk)
        lk_window_set_text_input(win->lk, 1, caret.x, caret.y, caret.w,
                                 caret.h);
}

static void set_focus(lkw_window *win, lkw_widget *w)
{
    if (win->focus == w)
        return;
    lkw_widget *old = win->focus;
    win->focus = w;
    win->dirty = true;
    if (old) {
        old->focused = false;
        send(old, LKW_EV_FOCUS_OUT);
        /* Text input belongs to the focused widget. */
        if (win->ti_owner == old)
            lkw__text_input(win, old, false, (lkw_rect){ 0, 0, 0, 0 });
    }
    if (w) {
        w->focused = true;
        send(w, LKW_EV_FOCUS_IN);
    }
}

/* Focusable widgets in tree order. */
static void collect(lkw_widget *w, lkw_widget **out, int *n, int max)
{
    if (!w->visible || !w->enabled)
        return;
    if (w->focusable && *n < max)
        out[(*n)++] = w;
    for (lkw_widget *c = w->first_child; c; c = c->next)
        collect(c, out, n, max);
}

void lkw_widget_focus(lkw_widget *w)
{
    if (!w || !w->window)
        return;
    if (can_focus(w)) {
        set_focus(w->window, w);
        return;
    }
    /* A container (a radio group, say): its first focusable widget. */
    lkw_widget *first = NULL;
    int n = 0;
    collect(w, &first, &n, 1);
    if (n && can_focus(first))
        set_focus(w->window, first);
}

static void traverse(lkw_window *win, int dir)
{
    lkw_widget *list[512];
    int n = 0, at = -1;
    collect(win->root, list, &n, 512);
    if (n == 0)
        return;
    for (int i = 0; i < n; i++)
        if (list[i] == win->focus)
            at = i;
    int next = at < 0 ? (dir > 0 ? 0 : n - 1) : (at + dir + n) % n;
    set_focus(win, list[next]);
}

/* ---- Events ------------------------------------------------------------------------ */

static void set_hover(lkw_window *win, lkw_widget *w)
{
    if (win->hover == w)
        return;
    lkw_widget *old = win->hover;
    win->hover = w;
    if (old) {
        old->hovered = false;
        send(old, LKW_EV_LEAVE);
    }
    if (w) {
        w->hovered = true;
        send(w, LKW_EV_ENTER);
    }
}

static bool deliver(lkw_widget *w, const lkw_event *ev)
{
    return w && w->enabled && w->cls->event && w->cls->event(w, ev);
}

static void pointer(lkw_window *win, const lk_event *e)
{
    lkw_event ev;
    memset(&ev, 0, sizeof ev);
    ev.x = e->x;
    ev.y = e->y;
    ev.button = e->button;
    ev.mods = e->mods;
    ev.time_ms = e->time_ms;

    if (e->pointer == LK_POINTER_LEAVE) {
        if (!win->grab)
            set_hover(win, NULL);
        return;
    }
    lkw_widget *hit = lkw__hit(win->root, e->x, e->y);
    if (!win->grab)
        set_hover(win, hit);

    switch (e->pointer) {
    case LK_POINTER_SCROLL:
        ev.type = LKW_EV_SCROLL;
        ev.scroll_x = e->scroll_x;
        ev.scroll_y = e->scroll_y;
        for (lkw_widget *t = win->grab ? win->grab : hit; t; t = t->parent)
            if (t->visible && t->enabled && t->cls->event &&
                t->cls->event(t, &ev))
                break;
        break;
    case LK_POINTER_MOTION:
        ev.type = LKW_EV_POINTER_MOTION;
        deliver(win->grab ? win->grab : hit, &ev);
        break;
    case LK_POINTER_PRESS:
        ev.type = LKW_EV_POINTER_PRESS;
        win->buttons++;
        if (!win->grab) {
            win->grab = hit;
            if (hit && hit->focusable && can_focus(hit))
                set_focus(win, hit);
        }
        deliver(win->grab, &ev);
        break;
    case LK_POINTER_RELEASE: {
        ev.type = LKW_EV_POINTER_RELEASE;
        lkw_widget *target = win->grab ? win->grab : hit;
        if (win->buttons)
            win->buttons--;
        if (!win->buttons)
            win->grab = NULL;
        deliver(target, &ev);
        if (!win->grab)
            set_hover(win, lkw__hit(win->root, e->x, e->y));
        break;
    }
    }
}

static void activate(lkw_widget *w)
{
    if (w && w->visible && w->enabled && w->cls->activate)
        w->cls->activate(w);
}

static void key(lkw_window *win, const lk_event *e)
{
    lkw_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = LKW_EV_KEY;
    ev.key = e->key;
    ev.mods = e->mods;
    ev.pressed = e->pressed;
    ev.time_ms = e->time_ms;
    if (deliver(win->focus, &ev) || !e->pressed)
        return;
    /* What the focused widget did not use: traversal (Tab, or Ctrl+Tab
     * out of widgets that take Tab) and the default and cancel buttons
     * (Return, or Ctrl+Return from widgets that take Return). */
    uint32_t m = e->mods & (LK_MOD_CTRL | LK_MOD_ALT | LK_MOD_SUPER);
    if (e->key == LK_KEY_TAB && !(m & (LK_MOD_ALT | LK_MOD_SUPER)))
        traverse(win, (e->mods & LK_MOD_SHIFT) ? -1 : 1);
    else if ((e->key == LK_KEY_RETURN || e->key == 0x58) && !(m & ~LK_MOD_CTRL))
        activate(win->def);
    else if (e->key == LK_KEY_ESCAPE && !m)
        activate(win->cancel);
}

static void layout_now(lkw_window *win);

void lkw_window_dispatch(lkw_window *win, const lk_event *e)
{
    if (win->closing)
        return;
    /* Under a modal dialog: no input, but a press in progress may end
     * (the server stops input too; offline this is the only guard). */
    if (blocked(win)) {
        switch (e->type) {
        case LK_EVENT_CLOSE_REQUEST:
        case LK_EVENT_KEY:
        case LK_EVENT_TEXT:
        case LK_EVENT_PREEDIT:
        case LK_EVENT_MENU:
            return;
        case LK_EVENT_POINTER:
            if (e->pointer != LK_POINTER_LEAVE &&
                !(e->pointer == LK_POINTER_RELEASE && win->buttons))
                return;
            break;
        default:
            break;
        }
    }
    /* Events find widgets where they are now. */
    if (e->type != LK_EVENT_CONFIGURE)
        layout_now(win);
    switch (e->type) {
    case LK_EVENT_CONFIGURE:
        set_size(win, e->width, e->height);
        break;
    case LK_EVENT_CLOSE_REQUEST:
        if (win->close_fn)
            win->close_fn(win, win->close_ud);
        else
            lkw_window_destroy(win);
        break;
    case LK_EVENT_FOCUS:
        win->has_focus = e->focused;
        win->dirty = true;
        break;
    case LK_EVENT_POINTER:
        pointer(win, e);
        break;
    case LK_EVENT_KEY:
        key(win, e);
        break;
    case LK_EVENT_TEXT:
    case LK_EVENT_PREEDIT: {
        lkw_event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = e->type == LK_EVENT_TEXT ? LKW_EV_TEXT : LKW_EV_PREEDIT;
        ev.text = e->text;
        ev.cursor = e->cursor;
        deliver(win->focus, &ev);
        break;
    }
    case LK_EVENT_MENU:
        if (e->menu_id >= LKW_MENU_ID_BASE) {
            lkw_widget *o = win->popup_owner;
            win->popup_owner = NULL;
            if (o && o->cls->event) {
                lkw_event ev;
                memset(&ev, 0, sizeof ev);
                ev.type = LKW_EV_MENU;
                ev.menu_id = e->menu_id - LKW_MENU_ID_BASE;
                o->cls->event(o, &ev);
            }
        } else if (win->menu_fn) {
            win->menu_fn(win, e->menu_id, win->menu_ud);
        }
        break;
    default:
        break;
    }
}

/* ---- Layout and drawing ------------------------------------------------------------ */

static void layout_tree(lkw_widget *w)
{
    if (!w->visible)
        return;
    if (w->cls->layout)
        w->cls->layout(w);
    for (lkw_widget *c = w->first_child; c; c = c->next)
        layout_tree(c);
}

/* Tell the server the content's minimum (or, for a window that is not
 * resizable, its natural size as both minimum and maximum). */
static void update_hints(lkw_window *win)
{
    lkw_size mn, nat;
    lkw_widget_measure(win->root, &mn, &nat);
    int32_t h[6] = { mn.w, mn.h, win->limits[0], win->limits[1],
                     win->limits[2], win->limits[3] };
    if (win->fixed) {
        h[0] = h[2] = nat.w;
        h[1] = h[3] = nat.h;
        h[4] = h[5] = 0;
    }
    if (win->hints_sent && !memcmp(h, win->hints, sizeof h))
        return;
    memcpy(win->hints, h, sizeof h);
    if (win->lk) {
        lk_window_set_size_hints(win->lk, h[0], h[1], h[2], h[3], h[4], h[5]);
        win->hints_sent = true;
    }
}

static void layout_now(lkw_window *win)
{
    if (win->natural && win->app->offline)
        realize(win);
    /* A widget whose natural size depends on its width (wrapped text)
     * asks for another pass once it knows the width; a few passes
     * settle it. */
    bool ran = false;
    for (int pass = 0; pass < 4 && win->need_layout; pass++) {
        win->need_layout = false;
        layout_tree(win->root);
        ran = true;
    }
    win->need_layout = false;
    if (ran)
        update_hints(win);
}

/* ---- Tooltips: the visible part of every widget with one ---------------------- */

typedef struct {
    lk_tooltip *v;
    uint32_t    n, cap;
    bool        oom;
} tip_list;

static void collect_tips(lkw_widget *w, lkw_rect clip, tip_list *l)
{
    if (!w->visible)
        return;
    int32_t x0 = w->rect.x > clip.x ? w->rect.x : clip.x;
    int32_t y0 = w->rect.y > clip.y ? w->rect.y : clip.y;
    int32_t x1 = w->rect.x + w->rect.w, cx1 = clip.x + clip.w;
    int32_t y1 = w->rect.y + w->rect.h, cy1 = clip.y + clip.h;
    if (x1 > cx1)
        x1 = cx1;
    if (y1 > cy1)
        y1 = cy1;
    if (x1 <= x0 || y1 <= y0)
        return;
    lkw_rect r = { x0, y0, x1 - x0, y1 - y0 };
    /* Parents first: a child listed later wins where they overlap. */
    if (w->tooltip && l->n < LK_TOOLTIPS_MAX) {
        if (l->n == l->cap) {
            uint32_t cap = l->cap ? l->cap * 2 : 16;
            lk_tooltip *v = realloc(l->v, cap * sizeof *v);
            if (!v) {
                l->oom = true;
                return;
            }
            l->v = v;
            l->cap = cap;
        }
        l->v[l->n++] = (lk_tooltip){ r.x, r.y, r.w, r.h, w->tooltip };
    }
    for (lkw_widget *c = w->first_child; c; c = c->next)
        collect_tips(c, r, l);
}

static bool same_tips(const lkw_window *win, const tip_list *l)
{
    if (win->ntips != l->n)
        return false;
    for (uint32_t i = 0; i < l->n; i++) {
        const lk_tooltip *a = &win->tips[i], *b = &l->v[i];
        if (a->x != b->x || a->y != b->y || a->w != b->w || a->h != b->h ||
            strcmp(a->text, b->text) != 0)
            return false;
    }
    return true;
}

/* Recompute the regions; keep a copy and tell the server if they
 * changed (or it has not heard them yet). */
static void update_tips(lkw_window *win)
{
    tip_list l = { NULL, 0, 0, false };
    collect_tips(win->root, (lkw_rect){ 0, 0, win->w, win->h }, &l);
    if (l.oom) {
        free(l.v);
        return;
    }
    if (!same_tips(win, &l)) {
        size_t bytes = 0;
        for (uint32_t i = 0; i < l.n; i++)
            bytes += strlen(l.v[i].text) + 1;
        lk_tooltip *copy = malloc(l.n * sizeof *copy + bytes + 1);
        if (!copy) {
            free(l.v);
            return;
        }
        char *t = (char *)(copy + l.n);
        for (uint32_t i = 0; i < l.n; i++) {
            size_t n = strlen(l.v[i].text) + 1;
            memcpy(t, l.v[i].text, n);
            copy[i] = l.v[i];
            copy[i].text = t;
            t += n;
        }
        free(win->tips);
        win->tips = copy;
        win->ntips = l.n;
        win->tips_sent = false;
    }
    free(l.v);
    /* A new server window has none: no need to send an empty set. */
    if (!win->tips_sent && win->lk && (win->ntips || win->tips_on_server) &&
        lk_window_set_tooltips(win->lk, win->tips, win->ntips) == LK_OK) {
        win->tips_sent = true;
        win->tips_on_server = win->ntips > 0;
    }
}

uint32_t lkw__window_tooltips(const lkw_window *win, const lk_tooltip **tips)
{
    *tips = win->tips;
    return win->ntips;
}

static void render(lkw_window *win)
{
    layout_now(win);
    lkw_painter p = lkw__painter(win);
    lk_ctx_reset(win->ctx);
    lkw__paint(win->root, &p);
    update_tips(win);
    win->dirty = false;
}

const void *lkw_window_render(lkw_window *win, size_t *len)
{
    render(win);
    lkw__free_graveyard(win->app);
    return lk_ctx_data(win->ctx, len);
}

void lkw_window_resize(lkw_window *win, int32_t w, int32_t h)
{
    lk_event e;
    memset(&e, 0, sizeof e);
    e.type = LK_EVENT_CONFIGURE;
    e.width = w;
    e.height = h;
    lkw_window_dispatch(win, &e);
}

/* ---- Timers ---------------------------------------------------------------------------- */

lkw_timer lkw_timer_add(lkw_app *app, uint32_t ms, bool repeat,
                        void (*fn)(void *), void *ud)
{
    if (!fn)
        return 0;
    if (app->ntimers == app->captimers) {
        uint32_t cap = app->captimers ? app->captimers * 2 : 8;
        lkw_timer_rec *t = realloc(app->timers, cap * sizeof *t);
        if (!t)
            return 0;
        app->timers = t;
        app->captimers = cap;
    }
    if (++app->next_timer == 0)
        ++app->next_timer;
    app->timers[app->ntimers++] = (lkw_timer_rec){
        app->next_timer, now_ms(app) + ms, ms ? ms : 1, repeat, fn, ud };
    return app->next_timer;
}

void lkw_timer_remove(lkw_app *app, lkw_timer t)
{
    for (uint32_t i = 0; i < app->ntimers; i++)
        if (app->timers[i].id == t) {
            app->timers[i] = app->timers[--app->ntimers];
            return;
        }
}

/* Run due timers once each; returns ms until the next one (-1: none). */
static int run_timers(lkw_app *app)
{
    uint64_t now = now_ms(app);
    for (uint32_t i = 0; i < app->ntimers;) {
        lkw_timer_rec t = app->timers[i];
        if (t.due > now) {
            i++;
            continue;
        }
        if (t.repeat) {
            app->timers[i].due = now + t.period;
            i++;
        } else {
            app->timers[i] = app->timers[--app->ntimers];
        }
        t.fn(t.ud); /* may add or remove timers */
    }
    int64_t wait = -1;
    for (uint32_t i = 0; i < app->ntimers; i++) {
        int64_t d = (int64_t)(app->timers[i].due - now);
        if (d < 0)
            d = 0;
        if (wait < 0 || d < wait)
            wait = d;
    }
    return (int)wait;
}

void lkw_app_advance(lkw_app *app, uint32_t ms)
{
    /* Step through due times so repeating timers fire each period. */
    uint64_t end = app->clock + ms;
    while (app->clock < end) {
        uint64_t next = end;
        for (uint32_t i = 0; i < app->ntimers; i++)
            if (app->timers[i].due > app->clock && app->timers[i].due < next)
                next = app->timers[i].due;
        app->clock = next;
        run_timers(app);
    }
    reap_windows(app);
}

/* ---- The application ------------------------------------------------------------------ */

lkw_app *lkw_app_create(const char *display, const char *app_name)
{
    lkw_app *app = calloc(1, sizeof *app);
    if (!app)
        return NULL;
    app->d = lk_connect(display, app_name);
    if (!app->d) {
        free(app);
        return NULL;
    }
    return app;
}

lkw_app *lkw_app_create_offline(const char *font_path)
{
    return font_path ? lkw_app_create_offline_fonts(&font_path, 1, NULL, 0)
                     : NULL;
}

static lkw_app *offline_app(lk_display *d)
{
    lkw_app *app = d ? calloc(1, sizeof *app) : NULL;
    if (!app) {
        lk_disconnect(d);
        return NULL;
    }
    app->d = d;
    app->offline = true;
    return app;
}

lkw_app *lkw_app_create_offline_fonts(const char *const *paths, uint32_t n,
                                      const char *const *bold_paths,
                                      uint32_t nbold)
{
    return offline_app(lk_display_offline_fonts(paths, n, bold_paths, nbold));
}

lkw_app *lkw_app_create_offline_sizes(const lk_offline_size *sizes,
                                      uint32_t n, uint32_t default_px)
{
    return offline_app(lk_display_offline_sizes(sizes, n, default_px));
}

void lkw_app_destroy(lkw_app *app)
{
    if (!app)
        return;
    while (app->windows)
        window_free(app->windows);
    lkw__free_graveyard(app);
    free(app->timers);
    free(app->watches);
    lkw__free_images(app);
    lk_disconnect(app->d);
    free(app->clipboard);
    free(app);
}

lk_display *lkw_app_display(lkw_app *app) { return app->d; }

void lkw_app_set_font_size(lkw_app *app, uint32_t px)
{
    if (!app || app->font_px == px)
        return;
    app->font_px = px;
    for (lkw_window *w = app->windows; w; w = w->next)
        lkw_widget_relayout(w->root);
}

uint32_t lkw_app_font_size(const lkw_app *app)
{
    return app ? lkw__font_px(app->d, app->font_px) : LK_FONT_SIZE_FALLBACK;
}

void lkw_app_quit(lkw_app *app) { app->quit = true; }

static lkw_window *window_of(lkw_app *app, lk_window *lk)
{
    for (lkw_window *w = app->windows; w; w = w->next)
        if (w->lk == lk)
            return w;
    return NULL;
}

static void handle(lkw_app *app, const lk_event *e)
{
    lkw_window *win = e->window ? window_of(app, e->window) : NULL;
    if (win)
        lkw_window_dispatch(win, e);
    lkw__free_graveyard(app);
    reap_windows(app);
}

bool lkw_window_has_focus(const lkw_window *win)
{
    return win && win->has_focus;
}

/* ---- Watching descriptors ------------------------------------------------- */

struct lkw_watch_rec {
    lkw_watch id;
    int       fd;
    uint32_t  events;
    void    (*fn)(int fd, uint32_t revents, void *ud);
    void     *ud;
};

lkw_watch lkw_watch_add(lkw_app *app, int fd, uint32_t events,
                        void (*fn)(int fd, uint32_t revents, void *ud),
                        void *ud)
{
    if (!app || fd < 0 || !fn)
        return 0;
    if (app->nwatches == app->capwatches) {
        uint32_t cap = app->capwatches ? app->capwatches * 2 : 4;
        struct lkw_watch_rec *w = realloc(app->watches, cap * sizeof *w);
        if (!w)
            return 0;
        app->watches = w;
        app->capwatches = cap;
    }
    lkw_watch id = ++app->next_watch;
    if (!id)
        id = ++app->next_watch;
    app->watches[app->nwatches++] =
        (struct lkw_watch_rec){ id, fd, events, fn, ud };
    return id;
}

static struct lkw_watch_rec *find_watch(lkw_app *app, lkw_watch id)
{
    for (uint32_t i = 0; app && i < app->nwatches; i++)
        if (app->watches[i].id == id)
            return &app->watches[i];
    return NULL;
}

void lkw_watch_set_events(lkw_app *app, lkw_watch id, uint32_t events)
{
    struct lkw_watch_rec *w = find_watch(app, id);
    if (w)
        w->events = events;
}

void lkw_watch_remove(lkw_app *app, lkw_watch id)
{
    struct lkw_watch_rec *w = find_watch(app, id);
    if (w)
        *w = app->watches[--app->nwatches];
}

/* Wait up to `wait` ms for the server or a watched descriptor; run the
 * watches that are ready. Returns what lk_next_event would: 1 with *e
 * filled, 0 for nothing from the server, or a negative error. */
static int wait_with_watches(lkw_app *app, lk_event *e, int wait)
{
    /* What is already queued (and flushing what is to send) first. */
    int r = lk_next_event(app->d, e, 0);
    if (r != 0)
        return r;
    enum { MAXW = 64 };
    struct pollfd p[MAXW + 1];
    lkw_watch ids[MAXW];
    nfds_t n = 0;
    p[n++] = (struct pollfd){ lk_display_fd(app->d), POLLIN, 0 };
    for (uint32_t i = 0; i < app->nwatches && n <= MAXW; i++) {
        short ev = 0;
        if (app->watches[i].events & LKW_WATCH_READ)
            ev |= POLLIN;
        if (app->watches[i].events & LKW_WATCH_WRITE)
            ev |= POLLOUT;
        if (!ev)
            continue;
        ids[n - 1] = app->watches[i].id;
        p[n++] = (struct pollfd){ app->watches[i].fd, ev, 0 };
    }
    if (poll(p, n, wait) < 0)
        return errno == EINTR ? 0 : LK_EIO;
    for (nfds_t i = 1; i < n; i++) {
        if (!p[i].revents)
            continue;
        /* Look it up again: an earlier callback may have removed it. */
        struct lkw_watch_rec *w = find_watch(app, ids[i - 1]);
        if (!w)
            continue;
        uint32_t rev = 0;
        if (p[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
            rev |= LKW_WATCH_READ;
        if (p[i].revents & POLLOUT)
            rev |= LKW_WATCH_WRITE;
        if (p[i].revents & (POLLHUP | POLLERR | POLLNVAL))
            rev |= LKW_WATCH_HUP;
        w->fn(w->fd, rev, w->ud);
    }
    return p[0].revents ? lk_next_event(app->d, e, 0) : 0;
}

int lkw_app_step(lkw_app *app, int timeout_ms)
{
    if (app->quit)
        return 0;
    if (app->offline)
        return 1;
    int wait = run_timers(app);
    if (timeout_ms >= 0 && (wait < 0 || timeout_ms < wait))
        wait = timeout_ms;

    /* Redraw before waiting, so the screen is current while idle. */
    for (lkw_window *w = app->windows; w; w = w->next) {
        if (w->natural && !w->closing && !realize(w))
            w->closing = true;
        if (w->dirty && w->lk) {
            render(w);
            lk_window_submit(w->lk, w->ctx, 0);
        }
    }

    lk_event e;
    int r = app->nwatches ? wait_with_watches(app, &e, wait)
                          : lk_next_event(app->d, &e, wait);
    if (r < 0)
        return r;
    if (r > 0) {
        handle(app, &e);
        /* Take everything already queued before drawing again. */
        while (!app->quit && lk_next_event(app->d, &e, 0) > 0)
            handle(app, &e);
    }
    run_timers(app);
    lkw__free_graveyard(app);
    reap_windows(app);
    return app->quit ? 0 : 1;
}

int lkw_app_run(lkw_app *app)
{
    int r;
    while ((r = lkw_app_step(app, -1)) > 0)
        ;
    return r < 0 ? r : 0;
}
