/* SPDX-License-Identifier: MIT */
/*
 * uk_server.c - event loop, clients, windows, frame production.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include "uk_server.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#if defined(__belka__)
#include <sys/pidfd.h>
#define UK_HAVE_PIDFD 1
#endif
#include <time.h>
#include <unistd.h>

#include "../common/uk_conn.h"
#include "../common/uk_dl_format.h"
#include "../common/uk_proto.h"
#include "../common/uk_transport.h"
#include "../common/uk_utf8.h"
#include "uk_decor.h"
#include "uk_dialog.h"
#include "uk_dl_validate.h"
#include "uk_menu.h"
#include "uk_tooltip.h"
#include "uk_raster.h"
#include "uk_shell.h"
#include "uk_spawn.h"
#include "uk_textdraw.h"
#include "ukiyoe/lk.h"

#define TITLE_MAX        255
#define COLOR_ROOT       0x1C2C5Cu
#define COLOR_WINDOW_BG  0xB8B8B8u
/* Area a resized window gains before its client draws for the new size. */
#define COLOR_UNDRAWN    0x000000u
#define DOUBLE_CLICK_MS  400
#define KEYMOVE_STEP     10   /* keyboard Move/Size step; Shift: 1 */

/* USB HID usages the window manager itself reacts to. */
#define HID_RETURN    0x28
#define HID_ESCAPE    0x29
#define HID_SPACE     0x2C
#define HID_F1        0x3A
#define HID_F4        0x3D
#define HID_RIGHT     0x4F
#define HID_LEFT      0x50
#define HID_DOWN      0x51
#define HID_UP        0x52
#define HID_KP_ENTER  0x58
#define HID_F10       0x43

/* Unsent events per client before it is dropped: room for a full
 * clipboard reply and then some. */
#define OUT_QUEUE_MAX    (3u * UK_CLIPBOARD_MAX)

typedef struct uk_client uk_client;
typedef struct uk_window uk_window;

/* A client's bitmap: server-owned copies of its pixels and mask. */
typedef struct uk_bitmap_res {
    uint32_t  handle;
    bool      doomed;  /* destroyed by the client, still drawn by a list */
    uint32_t  refs;    /* BITMAP commands in current lists using it */
    size_t    bytes;
    uk_bitmap bm;
    uint8_t  *data;    /* pixels, then mask */
} uk_bitmap_res;

/* A tooltip region (client-area coordinates); the text follows the
 * array in the same allocation. */
typedef struct uk_tip {
    uk_box      r;
    const char *text;
    uint32_t    len;
} uk_tip;

/* An application's menus, as set with SET_MENUS (one allocation each). */
typedef struct uk_app_menus {
    uint32_t      nmenus;
    uint32_t      nitems;
    uk_menu      *menus;     /* menus[0] is the menu bar */
    uk_menu_item *items;
    uint32_t     *accel_key; /* per item, parallel to items */
    uint32_t     *accel_mods;
    char         *strings;
} uk_app_menus;

struct uk_window {
    uk_client *owner;
    uk_window *parent;
    uk_window *next_in_client;
    uint32_t   id;
    int32_t    x, y, w, h; /* client area on the desktop */
    char       title[TITLE_MAX + 1];
    uint8_t   *list;
    size_t     list_len;
    int32_t    list_w, list_h; /* client size when the list was submitted */
    bool       maximized;
    bool       minimized;      /* top-level only; hides its children too */
    uk_app_menus *menus;       /* NULL: no menus */
    bool       text_input;     /* SET_TEXT_INPUT on */
    uk_box     caret;          /* client-area coordinates */
    uk_box     restore;        /* client box before maximizing */
    /* SET_SIZE_HINTS, client-area pixels; 0 = no hint. */
    int32_t    hint_min_w, hint_min_h, hint_max_w, hint_max_h;
    int32_t    hint_inc_w, hint_inc_h;
    bool       modal;      /* a child that blocks its parent's input */
    bool       menu_keys_to_client; /* F10, Alt+mnemonic are the client's */
    uk_tip    *tips;       /* SET_TOOLTIPS (one allocation), or NULL */
    uint32_t   ntips;
    bool       frame_pending;
    uint32_t   frame_serial;
};

struct uk_client {
    uk_client *next;
    uk_conn    conn;
    uint32_t   id;
    bool       hello;
    bool       dead;
    char       name[64];
    uk_window *windows;
    uint32_t   nwindows;
    uk_bitmap_res **bitmaps;
    uint32_t   nbitmaps, capbitmaps;
    size_t     bitmap_bytes;
    uint32_t   ping_token;     /* outstanding ping, 0 = none */
    uint64_t   ping_sent_ms;
    bool       unresponsive;
};

struct uk_server {
    uk_server_config cfg;
    uk_backend      *backend;
    int              listen_fd;
    int              lock_fd;
    int              wake[2];
    char             socket_path[256];

    /* Programs the shell started and has not reaped, with the start of
     * their command for the log. */
    pid_t            children[UK_CHILDREN_MAX];
    char             child_cmd[UK_CHILDREN_MAX][64];
    /* Each one's process descriptor, readable once it exits, or -1 if
     * there is none: then it is looked for at least once a second. */
    int              child_fd[UK_CHILDREN_MAX];
    uint32_t         nchildren;
    uk_chest        *chest;          /* the toolchest's menus */

    /* Every font file loaded, once each, whatever sizes use it. */
    uk_font         *loaded[(UK_FONT_SIZES_MAX * 2 + 1) * UK_FONTSET_MAX];
    const char      *loaded_path[(UK_FONT_SIZES_MAX * 2 + 1) *
                                 UK_FONTSET_MAX];
    uint32_t         nloaded;
    /* The sizes, smallest first (cfg.sizes sorted alike). */
    struct {
        uk_fontset   regular, bold;
    }                sizes[UK_FONT_SIZES_MAX];
    uint32_t         def_size;     /* index of the default size */
    uint32_t         size_px[UK_FONT_SIZES_MAX]; /* for the validator */
    /* The server's own UI draws at the chrome size; display lists draw
     * at the default size. */
    uk_fontset       fontset;
    uk_fontset       boldset;      /* bold fonts, then fontset */
    uk_chrome        chrome;       /* chrome sizes for fontset */
    uk_fontset       dl_fontset;
    uk_fontset       dl_boldset;
    uk_fontset       mono, mono_bold; /* LK_FACE_MONO, _MONO_BOLD */

    uk_client       *clients;
    uint32_t         nclients;
    uint32_t         next_client_id;
    uint32_t         next_ping_token;

    uk_im           *im;
    uk_window       *im_win;    /* window whose text input is active */
    /* Keys whose press was used by the server or the input method: their
     * release is not delivered either. Indexed by HID usage. */
    uint8_t          eaten[256 / 8];

    char            *clipboard; /* UTF-8, NUL terminated; NULL if empty */
    uint32_t         clipboard_len;

    uk_window      **tasks; /* top-level windows in creation order */
    uint32_t         ntasks;
    uint32_t         captasks;
    long             clock_minute; /* minute shown by the clock, -1 none */
    char             clock_text[16];

    uk_window      **stack; /* z-order, index 0 = bottom */
    uint32_t         nstack;
    uint32_t         capstack;
    uint32_t         cascade;

    uk_surface       render;
    uk_dl_limits     limits;
    bool             dirty;
    uint64_t         start_ms;
    uint64_t         next_frame_us; /* when the next frame may be drawn */
    uint64_t         next_ping_ms;
    volatile bool    stop;

    /* Window management state. */
    int32_t          pointer_x, pointer_y;
    uint32_t         buttons;     /* held pointer buttons, bit per button */
    uint32_t         mods;        /* current modifiers (UK_MOD_*) */
    uk_window       *focus;       /* receives keys and text */
    uk_window       *hover;       /* client area under the pointer */
    uk_window       *grab;        /* receives the pointer while pressed */
    enum { DRAG_NONE, DRAG_MOVE, DRAG_RESIZE, DRAG_BUTTON, DRAG_TASK,
           DRAG_CHEST } drag;
    int              chest_pressed; /* DRAG_CHEST: the toolchest button */
    uk_window       *drag_win;
    uk_hit           drag_hit;    /* button or resize edge */
    bool             drag_over;   /* DRAG_BUTTON: pointer still on it */
    int32_t          drag_x, drag_y;  /* pointer at the start */
    uk_box           drag_frame;  /* frame at the start */
    uk_box           outline;     /* DRAG_RESIZE: proposed frame */
    uk_window       *menu_click_win;
    uint64_t         menu_click_ms;
    uk_cursor        cursor;

    /* Tooltips: the region the pointer rests in, and the tip if shown. */
    uk_window       *tip_win;     /* NULL: not over a client area */
    int32_t          tip_index;   /* in tip_win->tips, -1 none */
    uint64_t         tip_due_ms;  /* show then; 0 = nothing pending */
    bool             tip_shown;
    bool             tip_quiet;   /* a click or key hid it: not again
                                     until the pointer leaves the region */
    int32_t          tip_x, tip_y; /* pointer when shown */
    uk_box           tip_box;

    /* Open menus; index 0 is the top level, the rest are submenus. */
    struct {
        const uk_menu *menu;
        uk_box         box;
        int            hover;
    }                menus[UK_MENU_DEPTH];
    uint32_t         nmenus;
    uk_window       *menu_win;    /* the window the menu acts on */
    enum { MENU_WINDOW, MENU_BAR, MENU_POPUP, MENU_TASKS, MENU_CHEST }
                     menu_source;
    int              bar_title;   /* MENU_BAR, MENU_CHEST: the open title */
    uint64_t         menu_open_ms;
    bool             menu_held;   /* opened by a press not yet released */
    uk_menu_item     wmenu_items[UK_WMENU_ITEMS];
    uk_menu          wmenu;
    uk_menu_item    *task_items;  /* the window list (taskbar overflow) */
    uint32_t         cap_task_items;
    uk_menu          task_menu;

    /* The modal dialog: a client not responding, or Log Out. */
    bool             dialog;
    enum { DIALOG_UNRESPONSIVE, DIALOG_QUIT } dialog_kind;
    uk_client       *dialog_client;
    char             dialog_title[TITLE_MAX + 1];
    uk_box           dialog_box;
    int              dialog_pressed; /* button held down, or -1 */
    bool             dialog_over;

    /* Keyboard Move/Size, started from the window menu. */
    enum { KBD_NONE, KBD_MOVE, KBD_SIZE } kbd;
    uk_window       *kbd_win;
    uk_box           kbd_orig;    /* client box before, for Escape */
};

/* ---- Utilities --------------------------------------------------------------- */

static void logf_(const uk_server *s, const char *fmt, ...)
{
    if (s->cfg.quiet)
        return;
    va_list ap;
    fputs("ukiyoe: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t now_ms(void) { return now_us() / 1000u; }

/* ---- Events to clients --------------------------------------------------- */

static void send_error(uk_client *c, uint32_t serial, uint16_t opcode,
                       uint32_t code, uint32_t detail, uint32_t window)
{
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_ERROR, serial);
    uk_buf_put_u32(&c->conn.out, opcode);
    uk_buf_put_u32(&c->conn.out, code);
    uk_buf_put_u32(&c->conn.out, detail);
    uk_buf_put_u32(&c->conn.out, window);
    uk_conn_end_msg(&c->conn, m);
}

static void send_configure(uk_client *c, const uk_window *w, uint32_t serial)
{
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_CONFIGURE, serial);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_i32(&c->conn.out, w->w);
    uk_buf_put_i32(&c->conn.out, w->h);
    uk_conn_end_msg(&c->conn, m);
}

/* ---- Windows ------------------------------------------------------------------ */

/* ---- Bitmaps ------------------------------------------------------------- */

static uk_bitmap_res *find_bitmap(const uk_client *c, uint32_t handle)
{
    for (uint32_t i = 0; i < c->nbitmaps; i++)
        if (c->bitmaps[i]->handle == handle)
            return c->bitmaps[i];
    return NULL;
}

static void bitmap_free(uk_client *c, uk_bitmap_res *b)
{
    for (uint32_t i = 0; i < c->nbitmaps; i++)
        if (c->bitmaps[i] == b) {
            c->bitmaps[i] = c->bitmaps[--c->nbitmaps];
            break;
        }
    c->bitmap_bytes -= b->bytes;
    free(b->data);
    free(b);
}

static void bitmap_ref(void *ud, uint32_t handle)
{
    uk_bitmap_res *b = find_bitmap(ud, handle);
    if (b)
        b->refs++;
}

static void bitmap_unref(void *ud, uint32_t handle)
{
    uk_client *c = ud;
    uk_bitmap_res *b = find_bitmap(c, handle);
    if (b && b->refs && --b->refs == 0 && b->doomed)
        bitmap_free(c, b);
}

/* Validator callback: a live (not destroyed) bitmap of this client. */
static bool bitmap_usable(void *ud, uint32_t handle, int32_t *w, int32_t *h)
{
    uk_bitmap_res *b = find_bitmap(ud, handle);
    if (!b || b->doomed)
        return false;
    *w = b->bm.width;
    *h = b->bm.height;
    return true;
}

static uk_window *find_window(uk_client *c, uint32_t id)
{
    for (uk_window *w = c->windows; w; w = w->next_in_client)
        if (w->id == id)
            return w;
    return NULL;
}

static bool stack_push(uk_server *s, uk_window *w)
{
    if (s->nstack == s->capstack) {
        uint32_t cap = s->capstack ? s->capstack * 2 : 64;
        uk_window **n = realloc(s->stack, cap * sizeof *n);
        if (!n)
            return false;
        s->stack = n;
        s->capstack = cap;
    }
    s->stack[s->nstack++] = w;
    return true;
}

static void stack_remove(uk_server *s, uk_window *w)
{
    for (uint32_t i = 0; i < s->nstack; i++)
        if (s->stack[i] == w) {
            memmove(s->stack + i, s->stack + i + 1,
                    (s->nstack - i - 1) * sizeof *s->stack);
            s->nstack--;
            return;
        }
}

static void app_menus_free(uk_app_menus *m)
{
    if (!m)
        return;
    free(m->menus);
    free(m->items);
    free(m->accel_key);
    free(m->accel_mods);
    free(m->strings);
    free(m);
}

/* Menu bar height for a window: the bar is part of its frame. */
static int32_t mbar(const uk_server *s, const uk_window *w)
{
    /* A set with an empty bar holds pop-up menus only. */
    return (w->menus && w->menus->nmenus && w->menus->menus[0].count)
               ? s->chrome.menubar : 0;
}

static uk_box client_box(const uk_window *w)
{
    uk_box b = { w->x, w->y, w->x + w->w, w->y + w->h };
    return b;
}

/* A window is hidden when it, or its parent, is minimized. */
static bool hidden(const uk_window *w)
{
    return w->parent ? w->parent->minimized : w->minimized;
}

/* The modal child keeping w from input: the topmost shown one, or
 * NULL. Only top-level windows are blocked. */
static uk_window *blocker(const uk_server *s, const uk_window *w)
{
    if (!w || w->parent)
        return NULL;
    for (uint32_t i = s->nstack; i-- > 0;) {
        uk_window *e = s->stack[i];
        if (e->parent == w && e->modal && !hidden(e))
            return e;
    }
    return NULL;
}

static uk_box work_area(const uk_server *s)
{
    return uk_shell_work_area(&s->fontset, s->render.width, s->render.height);
}

static uint32_t server_time(const uk_server *s)
{
    return (uint32_t)(now_ms() - s->start_ms);
}

/* ---- Input events to clients ------------------------------------------- */

static void send_focus(uk_window *w, bool in)
{
    uk_client *c = w->owner;
    if (c->dead || !c->hello)
        return;
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_FOCUS, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_u32(&c->conn.out, in ? 1u : 0u);
    uk_conn_end_msg(&c->conn, m);
}

static void send_close_request(uk_window *w)
{
    uk_client *c = w->owner;
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_CLOSE_REQUEST, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_conn_end_msg(&c->conn, m);
}

static void send_state(uk_window *w)
{
    uk_client *c = w->owner;
    if (c->dead)
        return;
    uint32_t st = (hidden(w) ? UK_STATE_MINIMIZED : 0u) |
                  (w->maximized ? UK_STATE_MAXIMIZED : 0u);
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_STATE, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_u32(&c->conn.out, st);
    uk_conn_end_msg(&c->conn, m);
}

static void send_pointer(uk_server *s, uk_window *w, uint32_t kind,
                         uint32_t button)
{
    uk_client *c = w->owner;
    if (c->dead)
        return;
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_POINTER, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_u32(&c->conn.out, kind);
    uk_buf_put_i32(&c->conn.out, s->pointer_x - w->x);
    uk_buf_put_i32(&c->conn.out, s->pointer_y - w->y);
    uk_buf_put_u32(&c->conn.out, button);
    uk_buf_put_u32(&c->conn.out, s->mods); /* UK_MOD_* == UK_KEYMOD_* */
    uk_buf_put_u32(&c->conn.out, server_time(s));
    uk_conn_end_msg(&c->conn, m);
}

static void send_scroll(uk_server *s, uk_window *w, int32_t dx, int32_t dy)
{
    uk_client *c = w->owner;
    if (c->dead)
        return;
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_SCROLL, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_i32(&c->conn.out, s->pointer_x - w->x);
    uk_buf_put_i32(&c->conn.out, s->pointer_y - w->y);
    uk_buf_put_i32(&c->conn.out, dx);
    uk_buf_put_i32(&c->conn.out, dy);
    uk_buf_put_u32(&c->conn.out, s->mods);
    uk_buf_put_u32(&c->conn.out, server_time(s));
    uk_conn_end_msg(&c->conn, m);
}

static void send_key(uk_server *s, uk_window *w, const uk_input_event *ev)
{
    uk_client *c = w->owner;
    if (c->dead)
        return;
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_KEY, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_u32(&c->conn.out, ev->key);
    uk_buf_put_u32(&c->conn.out, ev->mods);
    uk_buf_put_u32(&c->conn.out, ev->pressed ? 1u : 0u);
    uk_buf_put_u32(&c->conn.out, server_time(s));
    uk_conn_end_msg(&c->conn, m);
}

/* Committed text; long text goes as several events, split between whole
 * UTF-8 characters. */
static void send_text(uk_window *w, const char *text)
{
    uk_client *c = w->owner;
    size_t len = strlen(text);
    while (!c->dead && len) {
        size_t n = len < UK_TEXT_EVENT_MAX ? len : UK_TEXT_EVENT_MAX;
        while (n < len && n && ((uint8_t)text[n] & 0xC0) == 0x80)
            n--;
        if (n == 0)
            return; /* not UTF-8: give up rather than split a sequence */
        size_t m = uk_conn_begin_msg(&c->conn, UK_EV_TEXT, 0);
        uk_buf_put_u32(&c->conn.out, w->id);
        uk_buf_put_string(&c->conn.out, text, n);
        uk_conn_end_msg(&c->conn, m);
        text += n;
        len -= n;
    }
}

static void send_preedit(uk_window *w, const char *text, int32_t cursor)
{
    uk_client *c = w->owner;
    if (c->dead)
        return;
    size_t n = strnlen(text, UK_PREEDIT_MAX + 1u);
    if (n > UK_PREEDIT_MAX) {
        n = UK_PREEDIT_MAX;
        while (n && ((uint8_t)text[n] & 0xC0) == 0x80)
            n--;
    }
    if (cursor > (int32_t)n)
        cursor = (int32_t)n;
    if (cursor < -1)
        cursor = -1;
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_PREEDIT, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_string(&c->conn.out, text, n);
    uk_buf_put_i32(&c->conn.out, cursor);
    uk_conn_end_msg(&c->conn, m);
}

/* ---- Focus and stacking ----------------------------------------------------- */

static void update_im(uk_server *s);

static void focus_window(uk_server *s, uk_window *w)
{
    uk_window *b = blocker(s, w);
    if (b)
        w = b; /* a window with a modal dialog: the dialog */
    if (s->focus == w)
        return;
    uk_window *old = s->focus;
    s->focus = w;
    if (old)
        send_focus(old, false);
    if (w)
        send_focus(w, true);
    s->dirty = true;
    update_im(s);
}

/* ---- Input method routing ---------------------------------------------- */

static uk_box caret_on_desktop(const uk_window *w)
{
    uk_box c = { w->x + w->caret.x0, w->y + w->caret.y0, w->x + w->caret.x1,
                 w->y + w->caret.y1 };
    return c;
}

/* Text input is active for the focused window if it turned it on. */
static void update_im(uk_server *s)
{
    uk_window *want = (s->focus && s->focus->text_input) ? s->focus : NULL;
    if (want == s->im_win)
        return;
    if (s->im_win) {
        send_preedit(s->im_win, "", -1); /* composition gone */
        s->im->activate(s->im, false);
    }
    s->im_win = want;
    if (want) {
        s->im->activate(s->im, true);
        s->im->caret(s->im, caret_on_desktop(want));
    }
}

static void im_commit(void *ud, const char *utf8)
{
    uk_server *s = ud;
    if (s->im_win)
        send_text(s->im_win, utf8);
}

static void im_preedit(void *ud, const char *utf8, int32_t cursor)
{
    uk_server *s = ud;
    if (s->im_win)
        send_preedit(s->im_win, utf8, cursor);
}

/* Raise a window with its family: the parent, then its children above it
 * in their existing order, and the window itself on top. */
static void raise_window(uk_server *s, uk_window *w)
{
    uk_window *b = blocker(s, w);
    if (b)
        w = b; /* the dialog stays on top of its family */
    uk_window *root = w->parent ? w->parent : w;
    uint32_t k = 0, nfam = 0;

    /* Others keep their order at the bottom; the family keeps its order
     * and goes on top. */
    uk_window *buf[256];
    uk_window **family = buf;
    uk_window **heap = NULL;
    if (s->nstack > 256) {
        heap = malloc(s->nstack * sizeof *heap);
        if (!heap)
            return;
        family = heap;
    }
    for (uint32_t i = 0; i < s->nstack; i++) {
        uk_window *e = s->stack[i];
        if (e == root || e->parent == root) {
            if (e != root)
                family[nfam++] = e;
        } else {
            s->stack[k++] = e;
        }
    }
    s->stack[k++] = root;
    for (uint32_t i = 0; i < nfam; i++)
        if (family[i] != w)
            s->stack[k++] = family[i];
    if (w != root)
        s->stack[k++] = w;
    free(heap);
    s->dirty = true;
}

static void window_free(uk_server *s, uk_window *w)
{
    uk_client *c = w->owner;
    stack_remove(s, w);
    for (uk_window **pp = &c->windows; *pp; pp = &(*pp)->next_in_client)
        if (*pp == w) {
            *pp = w->next_in_client;
            break;
        }
    c->nwindows--;
    for (uint32_t i = 0; i < s->ntasks; i++)
        if (s->tasks[i] == w) {
            memmove(s->tasks + i, s->tasks + i + 1,
                    (s->ntasks - i - 1) * sizeof *s->tasks);
            s->ntasks--;
            break;
        }
    /* Forget every reference the window manager holds. The loop gives
     * focus to the topmost remaining window afterwards. */
    if (s->im_win == w) {
        s->im->activate(s->im, false);
        s->im_win = NULL;
    }
    if (s->focus == w)
        s->focus = NULL;
    if (s->hover == w)
        s->hover = NULL;
    if (s->grab == w)
        s->grab = NULL;
    if (s->drag_win == w) {
        s->drag = DRAG_NONE;
        s->drag_win = NULL;
    }
    if (s->menu_click_win == w)
        s->menu_click_win = NULL;
    if (s->menu_win == w || (s->nmenus && s->menu_source == MENU_TASKS)) {
        /* (the window list shows every window's title) */
        s->nmenus = 0;
        s->menu_win = NULL;
    }
    if (s->kbd_win == w) {
        s->kbd = KBD_NONE;
        s->kbd_win = NULL;
    }
    if (s->tip_win == w) {
        s->tip_win = NULL;
        s->tip_shown = false;
        s->tip_due_ms = 0;
    }
    free(w->tips);
    app_menus_free(w->menus);
    if (w->list)
        uk_dl_for_each_bitmap(w->list, w->list_len, bitmap_unref, c);
    free(w->list);
    free(w);
    s->dirty = true;
}

static void window_destroy(uk_server *s, uk_window *w)
{
    /* Children go with their parent (single level). */
    uk_window *it = w->owner->windows;
    while (it) {
        uk_window *next = it->next_in_client;
        if (it->parent == w)
            window_free(s, it);
        it = next;
    }
    window_free(s, w);
}

static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
    if (hi < lo)
        hi = lo;
    return v < lo ? lo : v > hi ? hi : v;
}

static int32_t max_client_w(const uk_server *s)
{
    uk_box a = work_area(s);
    return a.x1 - a.x0 - 2 * UK_DECOR_BORDER;
}

static int32_t max_client_h(const uk_server *s)
{
    uk_box a = work_area(s);
    return a.y1 - a.y0 - 2 * UK_DECOR_BORDER - s->chrome.title;
}

/* The sizes a window's client area may take. The server decides: the
 * client's hints count, but the minimum is at least the decoration
 * minimum, and nothing is larger than what fits in the work area. */
typedef struct {
    int32_t minw, minh, maxw, maxh, incw, inch;
} size_limits;

static size_limits limits_of(const uk_server *s, const uk_window *w)
{
    int32_t fitw = max_client_w(s), fith = max_client_h(s) - mbar(s, w);
    size_limits l;
    l.minw = w->hint_min_w > s->chrome.min_w ? w->hint_min_w : s->chrome.min_w;
    l.minh = w->hint_min_h > UK_DECOR_MIN_H ? w->hint_min_h : UK_DECOR_MIN_H;
    if (l.minw > fitw)
        l.minw = fitw > 1 ? fitw : 1;
    if (l.minh > fith)
        l.minh = fith > 1 ? fith : 1;
    l.maxw = w->hint_max_w && w->hint_max_w < fitw ? w->hint_max_w : fitw;
    l.maxh = w->hint_max_h && w->hint_max_h < fith ? w->hint_max_h : fith;
    if (l.maxw < l.minw)
        l.maxw = l.minw;
    if (l.maxh < l.minh)
        l.maxh = l.minh;
    l.incw = w->hint_inc_w;
    l.inch = w->hint_inc_h;
    return l;
}

/* v within [mn, mx], on the step grid that starts at mn (nearest step,
 * but never past mx). */
static int32_t fit_axis(int32_t v, int32_t mn, int32_t mx, int32_t inc)
{
    if (mx < mn)
        mx = mn;
    v = clamp32(v, mn, mx);
    if (inc > 1) {
        v = mn + (v - mn + inc / 2) / inc * inc;
        while (v > mx)
            v -= inc;
    }
    return v;
}

static void fit_size(const uk_server *s, const uk_window *w, int32_t *cw,
                     int32_t *ch)
{
    size_limits l = limits_of(s, w);
    *cw = fit_axis(*cw, l.minw, l.maxw, l.incw);
    *ch = fit_axis(*ch, l.minh, l.maxh, l.inch);
}

/* Which axes the user may resize: those whose limits leave room. */
static void resizable_axes(const uk_server *s, const uk_window *w, bool *rx,
                           bool *ry)
{
    size_limits l = limits_of(s, w);
    *rx = l.maxw > l.minw;
    *ry = l.maxh > l.minh;
}

/* A fixed-size window: its hints pin both axes. It cannot be resized or
 * maximized. */
static bool fixed_size(const uk_server *s, const uk_window *w)
{
    bool rx, ry;
    resizable_axes(s, w, &rx, &ry);
    return w->hint_max_w && w->hint_max_h && !rx && !ry;
}

/* Put the window's frame at (fx, fy), kept entirely in the work area. */
static void move_frame_to(uk_server *s, uk_window *w, int32_t fx, int32_t fy)
{
    uk_box f = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
    uk_box a = work_area(s);
    int32_t fw = f.x1 - f.x0, fh = f.y1 - f.y0;
    fx = clamp32(fx, a.x0, a.x1 - fw);
    fy = clamp32(fy, a.y0, a.y1 - fh);
    w->x = fx + (w->x - f.x0);
    w->y = fy + (w->y - f.y0);
    s->dirty = true;
    if (s->im_win == w)
        s->im->caret(s->im, caret_on_desktop(w));
}

/* Move a window as the user does: a parent takes its children along
 * (each kept on the desktop); a child moves alone. */
static void move_family(uk_server *s, uk_window *w, int32_t fx, int32_t fy)
{
    uk_box before = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
    move_frame_to(s, w, fx, fy);
    uk_box after = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
    int32_t dx = after.x0 - before.x0, dy = after.y0 - before.y0;
    if (w->parent || (!dx && !dy))
        return;
    for (uk_window *it = w->owner->windows; it; it = it->next_in_client)
        if (it->parent == w) {
            uk_box f = uk_decor_frame(&s->chrome, client_box(it), mbar(s, it));
            move_frame_to(s, it, f.x0 + dx, f.y0 + dy);
        }
}

/* Cascade new top-level windows from the top-left; children open offset
 * from their parent. */
static uk_box chest_box(const uk_server *s);

static void place(uk_server *s, uk_window *w)
{
    int32_t fx, fy;
    if (w->parent) {
        uk_box pf = uk_decor_frame(&s->chrome, client_box(w->parent), mbar(s, w->parent));
        fx = pf.x0 + 32;
        fy = pf.y0 + 32;
    } else {
        /* Clear of the toolchest, which is at the top-left. */
        int32_t x0 = 24;
        if (s->cfg.show_toolchest && chest_box(s).x1 + 16 > x0)
            x0 = chest_box(s).x1 + 16;
        int32_t step = s->chrome.title + UK_DECOR_BORDER;
        uint32_t k = s->cascade++ % 12u;
        fx = x0 + (int32_t)k * step;
        fy = 24 + (int32_t)k * step;
    }
    w->x = w->y = 0;
    move_frame_to(s, w, fx, fy);
}

/* Give a window a new client box (already clamped) and tell its client. */
static void configure_window(uk_server *s, uk_window *w, uk_box c)
{
    bool resized = (c.x1 - c.x0) != w->w || (c.y1 - c.y0) != w->h;
    w->x = c.x0;
    w->y = c.y0;
    w->w = c.x1 - c.x0;
    w->h = c.y1 - c.y0;
    s->dirty = true;
    if (resized && !w->owner->dead)
        send_configure(w->owner, w, 0);
}

/* A maximized window fills the work area, within its size limits, from
 * the work area's top-left corner. */
static uk_box maximized_box(const uk_server *s, const uk_window *w)
{
    uk_box c = uk_decor_client(&s->chrome, work_area(s), mbar(s, w));
    int32_t cw = c.x1 - c.x0, ch = c.y1 - c.y0;
    fit_size(s, w, &cw, &ch);
    c.x1 = c.x0 + cw;
    c.y1 = c.y0 + ch;
    return c;
}

static void toggle_maximize(uk_server *s, uk_window *w)
{
    if (w->maximized) {
        w->maximized = false;
        uk_box r = w->restore;
        int32_t cw = r.x1 - r.x0, ch = r.y1 - r.y0;
        fit_size(s, w, &cw, &ch);
        r.x1 = r.x0 + cw;
        r.y1 = r.y0 + ch;
        configure_window(s, w, r);
        move_frame_to(s, w, uk_decor_frame(&s->chrome, client_box(w), mbar(s, w)).x0,
                      uk_decor_frame(&s->chrome, client_box(w), mbar(s, w)).y0);
    } else {
        if (fixed_size(s, w))
            return;
        w->restore = client_box(w);
        w->maximized = true;
        configure_window(s, w, maximized_box(s, w));
    }
    send_state(w);
}

/* Bring a window back within its limits after they changed: the frame
 * keeps its top-left corner and stays on the desktop. */
static void refit_window(uk_server *s, uk_window *w)
{
    if (w->maximized) {
        if (fixed_size(s, w))
            toggle_maximize(s, w);
        else
            configure_window(s, w, maximized_box(s, w));
        return;
    }
    uk_box c = client_box(w);
    int32_t cw = w->w, ch = w->h;
    fit_size(s, w, &cw, &ch);
    c.x1 = c.x0 + cw;
    c.y1 = c.y0 + ch;
    configure_window(s, w, c);
    uk_box f = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
    move_frame_to(s, w, f.x0, f.y0);
}

/* Minimize a window's whole family (minimizing a child minimizes its
 * parent too); restore it from the taskbar. */
static void tip_hide(uk_server *s);

static void minimize_window(uk_server *s, uk_window *w)
{
    uk_window *root = w->parent ? w->parent : w;
    if (root->minimized)
        return;
    root->minimized = true;
    for (uk_window *it = root->owner->windows; it; it = it->next_in_client)
        if (it == root || it->parent == root)
            send_state(it);
    if (s->focus && hidden(s->focus))
        focus_window(s, NULL); /* the loop refocuses the topmost window */
    if (s->hover && hidden(s->hover))
        s->hover = NULL;
    if (s->tip_win && hidden(s->tip_win)) {
        tip_hide(s);
        s->tip_win = NULL;
    }
    s->dirty = true;
}

static void restore_window(uk_server *s, uk_window *w)
{
    w->minimized = false;
    for (uk_window *it = w->owner->windows; it; it = it->next_in_client)
        if (it == w || it->parent == w)
            send_state(it);
    raise_window(s, w);
    focus_window(s, w);
}

/* A taskbar button was clicked. */
static void activate_task(uk_server *s, uk_window *w)
{
    if (w->minimized)
        restore_window(s, w);
    else if (s->focus && (s->focus == w || s->focus->parent == w))
        minimize_window(s, w);
    else {
        raise_window(s, w);
        focus_window(s, w);
    }
}

static void menus_close(uk_server *s);

/* Ask the user what to do about a client that stopped answering. */
static void open_dialog(uk_server *s, uk_window *w)
{
    menus_close(s);
    s->dialog = true;
    s->dialog_kind = DIALOG_UNRESPONSIVE;
    s->dialog_client = w->owner;
    snprintf(s->dialog_title, sizeof s->dialog_title, "%s", w->title);
    uk_box desk = { 0, 0, s->render.width, s->render.height };
    s->dialog_box = uk_dialog_box(&s->fontset,
                                  uk_decor_frame(&s->chrome, client_box(w), mbar(s, w)),
                                  desk);
    s->dialog_pressed = -1;
    s->dirty = true;
}

/* f.quit: ask before ending the session. */
static void open_quit_dialog(uk_server *s)
{
    menus_close(s);
    s->dialog = true;
    s->dialog_kind = DIALOG_QUIT;
    s->dialog_client = NULL;
    uk_box desk = { 0, 0, s->render.width, s->render.height };
    s->dialog_box = uk_dialog_box(&s->fontset, desk, desk);
    s->dialog_pressed = -1;
    s->dirty = true;
}

static void close_dialog(uk_server *s)
{
    if (s->dialog)
        s->dirty = true;
    s->dialog = false;
    s->dialog_client = NULL;
}

static void close_window(uk_server *s, uk_window *w)
{
    uk_client *c = w->owner;
    if (c->unresponsive) {
        /* It has not answered a ping for a whole interval: asking it to
         * close is pointless. Ask the user instead. */
        open_dialog(s, w);
        return;
    }
    send_close_request(w);
}

/* ---- Request handlers --------------------------------------------------------- */

static bool title_ok(const char *t, uint32_t n) { (void)t; return n <= TITLE_MAX; }

static void put_font_chains(uk_buf *o, const uk_font_size_config *z)
{
    uk_buf_put_u32(o, z->font_count);
    for (uint32_t i = 0; i < z->font_count; i++)
        uk_buf_put_string(o, z->font_paths[i], strlen(z->font_paths[i]));
    uk_buf_put_u32(o, z->bold_font_count);
    for (uint32_t i = 0; i < z->bold_font_count; i++)
        uk_buf_put_string(o, z->bold_font_paths[i],
                          strlen(z->bold_font_paths[i]));
}

static void handle_hello(uk_server *s, uk_client *c, const uk_msg *m,
                         uk_rd *r)
{
    uint16_t major = uk_rd_get_u16(r);
    uk_rd_get_u16(r); /* minor: any is accepted within a major */
    const char *name;
    uint32_t nlen;
    uk_rd_get_string(r, &name, &nlen, UK_STRING_MAX);
    if (!uk_rd_done(r) || c->hello || major != UK_PROTO_MAJOR) {
        c->dead = true;
        return;
    }
    /* Keep at most 63 bytes, not splitting a UTF-8 sequence. */
    if (nlen > sizeof c->name - 1) {
        nlen = sizeof c->name - 1;
        while (nlen && ((uint8_t)name[nlen] & 0xC0) == 0x80)
            nlen--;
    }
    memcpy(c->name, name, nlen);
    c->name[nlen] = '\0';
    c->hello = true;

    size_t msg = uk_conn_begin_msg(&c->conn, UK_EV_WELCOME, m->serial);
    uk_buf *o = &c->conn.out;
    uk_buf_put_u16(o, UK_PROTO_MAJOR);
    uk_buf_put_u16(o, UK_PROTO_MINOR);
    uk_buf_put_u32(o, c->id);
    uk_buf_put_i32(o, s->render.width);
    uk_buf_put_i32(o, s->render.height);
    uk_buf_put_u32(o, s->limits.max_bytes);
    uk_buf_put_u32(o, s->limits.max_cmds);
    /* The default size as before 0.13, then (0.13) every size. */
    uk_buf_put_u32(o, (uint32_t)uk_text_line_height(&s->dl_fontset));
    put_font_chains(o, &s->cfg.sizes[s->def_size]);
    uk_buf_put_u32(o, s->cfg.sizes[s->def_size].px);
    uk_buf_put_u32(o, s->cfg.size_count);
    for (uint32_t i = 0; i < s->cfg.size_count; i++) {
        uk_buf_put_u32(o, s->cfg.sizes[i].px);
        uk_buf_put_u32(o,
                       (uint32_t)uk_text_line_height(&s->sizes[i].regular));
        put_font_chains(o, &s->cfg.sizes[i]);
    }
    /* 0.15: the monospace chain and its line height. */
    const uk_server_config *cf = &s->cfg;
    const char *const *mono = cf->mono_font_paths;
    uint32_t nmono = cf->mono_font_count;
    if (!nmono) {
        mono = cf->sizes[s->def_size].font_paths;
        nmono = cf->sizes[s->def_size].font_count;
    }
    uk_buf_put_u32(o, (uint32_t)uk_text_line_height(&s->mono));
    uk_buf_put_u32(o, nmono);
    for (uint32_t i = 0; i < nmono; i++)
        uk_buf_put_string(o, mono[i], strlen(mono[i]));
    uk_conn_end_msg(&c->conn, msg);
    logf_(s, "client %u connected (%s)", c->id, c->name);
}

static void handle_create(uk_server *s, uk_client *c, const uk_msg *m,
                          uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    uint32_t parent_id = uk_rd_get_u32(r);
    int32_t w = uk_rd_get_i32(r), h = uk_rd_get_i32(r);
    const char *title;
    uint32_t tlen;
    uk_rd_get_string(r, &title, &tlen, UK_STRING_MAX);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    if (id == 0 || find_window(c, id)) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_WINDOW, 0, id);
        return;
    }
    uk_window *parent = NULL;
    if (parent_id) {
        parent = find_window(c, parent_id);
        if (!parent || parent->parent) {
            send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
            return;
        }
    }
    if (!title_ok(title, tlen) || w <= 0 || h <= 0) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    if (c->nwindows >= s->cfg.max_windows_per_client) {
        send_error(c, m->serial, m->opcode, UK_ERR_LIMIT, 0, id);
        return;
    }

    uk_window *win = calloc(1, sizeof *win);
    if (!win || !stack_push(s, win)) {
        free(win);
        c->dead = true; /* out of memory: drop the client, not the server */
        return;
    }
    win->owner = c;
    win->parent = parent;
    win->id = id;
    win->w = w;
    win->h = h;
    fit_size(s, win, &win->w, &win->h);
    memcpy(win->title, title, tlen);
    win->title[tlen] = '\0';
    place(s, win);
    win->next_in_client = c->windows;
    c->windows = win;
    c->nwindows++;
    if (!parent) {
        if (s->ntasks == s->captasks) {
            uint32_t cap = s->captasks ? s->captasks * 2 : 32;
            uk_window **t = realloc(s->tasks, cap * sizeof *t);
            if (!t) {
                window_free(s, win);
                c->dead = true;
                return;
            }
            s->tasks = t;
            s->captasks = cap;
        }
        s->tasks[s->ntasks++] = win;
    }
    s->dirty = true;
    send_configure(c, win, m->serial);
    /* New windows open on top with the keyboard focus. */
    raise_window(s, win);
    focus_window(s, win);
}

static uk_window *window_arg(uk_client *c, const uk_msg *m, uint32_t id)
{
    uk_window *w = find_window(c, id);
    if (!w)
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_WINDOW, 0, id);
    return w;
}

static void handle_destroy(uk_server *s, uk_client *c, const uk_msg *m,
                           uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (w)
        window_destroy(s, w);
}

static void handle_set_title(uk_server *s, uk_client *c, const uk_msg *m,
                             uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    const char *title;
    uint32_t tlen;
    uk_rd_get_string(r, &title, &tlen, UK_STRING_MAX);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    if (!title_ok(title, tlen)) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    memcpy(w->title, title, tlen);
    w->title[tlen] = '\0';
    s->dirty = true;
}

static void handle_submit(uk_server *s, uk_client *c, const uk_msg *m,
                          uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    uint32_t flags = uk_rd_get_u32(r);
    size_t len;
    const uint8_t *list = uk_rd_rest(r, &len);
    if (r->err || (flags & ~UK_SUBMIT_FRAME_DONE)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    uk_dl_status st = uk_dl_validate(list, len, &s->limits, bitmap_usable, c,
                                     NULL);
    if (st != UK_DL_OK) {
        /* Latest valid list wins: the old one stays. */
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_LIST, st, id);
        return;
    }
    uint8_t *copy = malloc(len);
    if (!copy) {
        c->dead = true;
        return;
    }
    memcpy(copy, list, len);
    /* Reference the new list's bitmaps before releasing the old one's,
     * so a bitmap used by both survives. */
    uk_dl_for_each_bitmap(copy, len, bitmap_ref, c);
    if (w->list)
        uk_dl_for_each_bitmap(w->list, w->list_len, bitmap_unref, c);
    free(w->list);
    w->list = copy;
    w->list_len = len;
    w->list_w = w->w;
    w->list_h = w->h;
    if (flags & UK_SUBMIT_FRAME_DONE) {
        w->frame_pending = true;
        w->frame_serial = m->serial;
    }
    s->dirty = true;
}

/* ---- Application menus ------------------------------------------------------ */

static void menus_close(uk_server *s);
static void open_popup(uk_server *s, uk_window *w, const uk_menu *m,
                       int32_t x, int32_t y);

static void send_menu_select(uk_window *w, uint32_t id)
{
    uk_client *c = w->owner;
    if (c->dead)
        return;
    size_t m = uk_conn_begin_msg(&c->conn, UK_EV_MENU_SELECT, 0);
    uk_buf_put_u32(&c->conn.out, w->id);
    uk_buf_put_u32(&c->conn.out, id);
    uk_conn_end_msg(&c->conn, m);
}

typedef struct {
    uint32_t    id, flags, accel_key, accel_mods;
    int32_t     mnemonic, submenu;
    const char *label;
    uint32_t    len;
} raw_item;

/* Check a parsed SET_MENUS table. counts[i] = items in menu i. */
static bool menus_valid(const raw_item *it, const uint32_t *counts,
                        uint32_t nmenus)
{
    uint32_t depth[UK_MENUS_MAX];
    uint32_t base[UK_MENUS_MAX];
    uint32_t k = 0;
    for (uint32_t m = 0; m < nmenus; m++) {
        base[m] = k;
        k += counts[m];
    }
    /* Submenus point forward, so depths resolve from the end. */
    for (uint32_t m = nmenus; m-- > 0;) {
        uint32_t d = 1;
        for (uint32_t i = 0; i < counts[m]; i++) {
            const raw_item *r = &it[base[m] + i];
            if (r->flags & ~0x1Fu || r->accel_mods & ~0xFu || r->accel_key > 0xFF)
                return false;
            if (r->mnemonic != -1 &&
                (r->mnemonic < 0 || (uint32_t)r->mnemonic >= r->len ||
                 ((uint8_t)r->label[r->mnemonic] & 0xC0) == 0x80))
                return false;
            if (r->submenu != -1) {
                if (r->submenu <= (int32_t)m || r->submenu >= (int32_t)nmenus ||
                    (r->flags & UK_MENUF_SEPARATOR))
                    return false;
                if (depth[r->submenu] + 1 > d)
                    d = depth[r->submenu] + 1;
            } else if (m == 0 && !(r->flags & UK_MENUF_SEPARATOR)) {
                return false; /* every menu bar title opens a menu */
            }
        }
        depth[m] = d;
        /* The bar itself is not a level: its menus may be NEST deep. */
        if (d > (m == 0 ? UK_MENU_NEST + 1u : (uint32_t)UK_MENU_NEST))
            return false;
    }
    return true;
}

static uk_app_menus *menus_build(const raw_item *it, const uint32_t *counts,
                                 uint32_t nmenus, uint32_t nitems)
{
    size_t strbytes = 0;
    for (uint32_t i = 0; i < nitems; i++)
        strbytes += it[i].len + 1 + (it[i].accel_key ? 32 : 0);
    uk_app_menus *a = calloc(1, sizeof *a);
    if (!a)
        return NULL;
    a->nmenus = nmenus;
    a->nitems = nitems;
    a->menus = calloc(nmenus ? nmenus : 1, sizeof *a->menus);
    a->items = calloc(nitems ? nitems : 1, sizeof *a->items);
    a->accel_key = calloc(nitems ? nitems : 1, sizeof *a->accel_key);
    a->accel_mods = calloc(nitems ? nitems : 1, sizeof *a->accel_mods);
    a->strings = malloc(strbytes ? strbytes : 1);
    if (!a->menus || !a->items || !a->accel_key || !a->accel_mods ||
        !a->strings) {
        app_menus_free(a);
        return NULL;
    }
    char *str = a->strings;
    uint32_t k = 0;
    for (uint32_t m = 0; m < nmenus; m++) {
        a->menus[m].items = a->items + k;
        a->menus[m].count = counts[m];
        k += counts[m];
    }
    for (uint32_t i = 0; i < nitems; i++) {
        uk_menu_item *d = &a->items[i];
        d->id = it[i].id;
        d->flags = it[i].flags; /* UK_MENUF_* == UK_MENU_* */
        d->mnemonic = it[i].mnemonic;
        d->submenu = it[i].submenu >= 0 ? &a->menus[it[i].submenu] : NULL;
        memcpy(str, it[i].label, it[i].len);
        str[it[i].len] = '\0';
        d->label = str;
        str += it[i].len + 1;
        a->accel_key[i] = it[i].accel_key;
        a->accel_mods[i] = it[i].accel_mods;
        if (it[i].accel_key && !d->submenu &&
            uk_accel_text(it[i].accel_key, it[i].accel_mods, str, 32)) {
            d->accel = str;
            str += 32;
        }
    }
    return a;
}

/* The frame keeps its top when the menu bar appears or goes; the client
 * area keeps its size unless the frame would no longer fit. */
static void menubar_changed(uk_server *s, uk_window *w, int32_t old_mb)
{
    int32_t mb = mbar(s, w);
    if (mb == old_mb)
        return;
    if (!w->maximized)
        w->y += mb - old_mb;
    refit_window(s, w);
}

static void handle_set_menus(uk_server *s, uk_client *c, const uk_msg *m,
                             uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    uint32_t nmenus = uk_rd_get_u32(r);
    raw_item *items = NULL;
    uint32_t counts[UK_MENUS_MAX];
    uint32_t nitems = 0, cap = 0;
    bool too_big = nmenus > UK_MENUS_MAX;

    for (uint32_t mi = 0; mi < nmenus && !r->err && !too_big; mi++) {
        counts[mi] = uk_rd_get_u32(r);
        if (counts[mi] > UK_MENU_ITEMS_MAX - nitems) {
            too_big = true;
            break;
        }
        for (uint32_t i = 0; i < counts[mi] && !r->err; i++) {
            if (nitems == cap) {
                uint32_t nc = cap ? cap * 2 : 32;
                raw_item *ni = realloc(items, nc * sizeof *ni);
                if (!ni) {
                    free(items);
                    c->dead = true;
                    return;
                }
                items = ni;
                cap = nc;
            }
            raw_item *ri = &items[nitems++];
            ri->id = uk_rd_get_u32(r);
            ri->flags = uk_rd_get_u32(r);
            ri->mnemonic = uk_rd_get_i32(r);
            ri->submenu = uk_rd_get_i32(r);
            ri->accel_key = uk_rd_get_u32(r);
            ri->accel_mods = uk_rd_get_u32(r);
            uk_rd_get_string(r, &ri->label, &ri->len, UK_MENU_LABEL_MAX);
        }
    }
    if (too_big) {
        /* Too large to keep: report it; the rest of the message is not
         * worth parsing. */
        free(items);
        send_error(c, m->serial, m->opcode, UK_ERR_LIMIT, 0, id);
        return;
    }
    if (!uk_rd_done(r)) {
        free(items);
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w) {
        free(items);
        return;
    }
    if (!menus_valid(items, counts, nmenus)) {
        free(items);
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    uk_app_menus *a = nmenus ? menus_build(items, counts, nmenus, nitems) : NULL;
    free(items);
    if (nmenus && !a) {
        c->dead = true;
        return;
    }
    /* Menus being shown for this window refer to the old data. */
    if (s->menu_win == w && s->nmenus && s->menu_source != MENU_WINDOW)
        menus_close(s);
    int32_t old_mb = mbar(s, w);
    app_menus_free(w->menus);
    w->menus = a;
    menubar_changed(s, w, old_mb);
    s->dirty = true;
}

static void handle_popup_menu(uk_server *s, uk_client *c, const uk_msg *m,
                              uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    uint32_t menu = uk_rd_get_u32(r);
    int32_t x = uk_rd_get_i32(r), y = uk_rd_get_i32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    if (!w->menus || menu < 1 || menu >= w->menus->nmenus ||
        x < -LK_COORD_MAX || x > LK_COORD_MAX || y < -LK_COORD_MAX ||
        y > LK_COORD_MAX) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    /* Only the focused window, and not over another menu or a drag. */
    if (s->focus != w || hidden(w) || s->nmenus || s->drag != DRAG_NONE ||
        s->kbd != KBD_NONE)
        return;
    open_popup(s, w, &w->menus->menus[menu], w->x + x, w->y + y);
}

/* ---- Bitmap requests ------------------------------------------------------- */

#if !defined(F_GET_SEALS)
/* Without file seals a client could truncate the object while it is
 * being copied, which raises SIGBUS; catch that and fail the copy. */
static sigjmp_buf bus_jmp;
static volatile sig_atomic_t bus_armed;

static void on_sigbus(int sig)
{
    (void)sig;
    if (bus_armed)
        siglongjmp(bus_jmp, 1);
}
#endif

/* Copy n bytes from offset 0 of a client's descriptor. Returns 0, or -1
 * if the descriptor is unsuitable (not sealed, too small, unreadable). */
static int copy_from_fd(int fd, uint8_t *dst, size_t n)
{
#if defined(F_GET_SEALS)
    int seals = fcntl(fd, F_GET_SEALS);
    int need = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    if (seals < 0 || (seals & need) != need)
        return -1;
#endif
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 0 || (uint64_t)st.st_size < n)
        return -1;
    void *p = mmap(NULL, n, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        return -1;
    int rc = 0;
#if defined(F_GET_SEALS)
    memcpy(dst, p, n);
#else
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigbus;
    sigaction(SIGBUS, &sa, &old);
    if (sigsetjmp(bus_jmp, 1) == 0) {
        bus_armed = 1;
        memcpy(dst, p, n);
    } else {
        rc = -1;
    }
    bus_armed = 0;
    sigaction(SIGBUS, &old, NULL);
#endif
    munmap(p, n);
    return rc;
}

static void handle_create_bitmap(uk_server *s, uk_client *c, const uk_msg *m,
                                 uk_rd *r)
{
    (void)s;
    uint32_t handle = uk_rd_get_u32(r);
    int32_t w = uk_rd_get_i32(r), h = uk_rd_get_i32(r);
    uint32_t flags = uk_rd_get_u32(r);
    size_t rest;
    const uint8_t *data = uk_rd_rest(r, &rest);
    int fd = m->nfds ? m->fds[0] : -1;
    bool shm = flags & UK_BITMAP_SHM;

    /* Structure: a descriptor exactly when SHM says so. */
    if (r->err || m->nfds != (shm ? 1u : 0u) || (shm && rest)) {
        for (unsigned i = 0; i < m->nfds; i++)
            close(m->fds[i]);
        c->dead = true;
        return;
    }

    uint32_t code = 0;
    size_t bytes = 0, px_bytes = 0;
    int32_t mask_stride = 0;
    if (handle == 0 || find_bitmap(c, handle) || (flags & ~3u) || w < 1 ||
        h < 1 || w > UK_BITMAP_DIM_MAX || h > UK_BITMAP_DIM_MAX) {
        code = UK_ERR_BAD_VALUE;
    } else {
        px_bytes = (size_t)w * (size_t)h * 4u;
        mask_stride = (flags & UK_BITMAP_MASK) ? (w + 7) / 8 : 0;
        bytes = px_bytes + (size_t)mask_stride * (size_t)h;
        if (c->nbitmaps >= UK_BITMAPS_MAX ||
            c->bitmap_bytes + bytes > UK_BITMAP_BYTES_MAX)
            code = UK_ERR_LIMIT;
        else if (!shm && rest != ((bytes + 3u) & ~(size_t)3u))
            code = UK_ERR_BAD_VALUE;
    }
    uk_bitmap_res *b = NULL;
    if (!code) {
        b = calloc(1, sizeof *b);
        if (b)
            b->data = malloc(bytes);
        if (!b || !b->data) {
            if (b)
                free(b);
            if (fd >= 0)
                close(fd);
            c->dead = true;
            return;
        }
        if (shm) {
            if (copy_from_fd(fd, b->data, bytes) < 0)
                code = UK_ERR_BAD_VALUE;
        } else {
            memcpy(b->data, data, bytes);
        }
    }
    if (fd >= 0)
        close(fd);
    if (!code && c->nbitmaps == c->capbitmaps) {
        uint32_t cap = c->capbitmaps ? c->capbitmaps * 2 : 16;
        uk_bitmap_res **nb = realloc(c->bitmaps, cap * sizeof *nb);
        if (!nb) {
            free(b->data);
            free(b);
            c->dead = true;
            return;
        }
        c->bitmaps = nb;
        c->capbitmaps = cap;
    }
    if (code) {
        if (b) {
            free(b->data);
            free(b);
        }
        send_error(c, m->serial, m->opcode, code, 0, 0);
        return;
    }
    b->handle = handle;
    b->bytes = bytes;
    b->bm.width = w;
    b->bm.height = h;
    b->bm.stride = w;
    b->bm.px = (const uint32_t *)(void *)b->data;
    b->bm.mask = mask_stride ? b->data + px_bytes : NULL;
    b->bm.mask_stride = mask_stride;
    c->bitmaps[c->nbitmaps++] = b;
    c->bitmap_bytes += bytes;
}

static void handle_destroy_bitmap(uk_client *c, const uk_msg *m, uk_rd *r)
{
    uint32_t handle = uk_rd_get_u32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_bitmap_res *b = find_bitmap(c, handle);
    if (!b || b->doomed) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, 0);
        return;
    }
    b->doomed = true;
    if (b->refs == 0)
        bitmap_free(c, b);
}

/* ---- Text input ------------------------------------------------------------ */

static void handle_set_text_input(uk_server *s, uk_client *c, const uk_msg *m,
                                  uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    uint32_t enabled = uk_rd_get_u32(r);
    int32_t x = uk_rd_get_i32(r), y = uk_rd_get_i32(r);
    int32_t cw = uk_rd_get_i32(r), ch = uk_rd_get_i32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    if (enabled > 1 || cw < 0 || ch < 0 || cw > LK_SIZE_MAX ||
        ch > LK_SIZE_MAX || x < -LK_COORD_MAX || x > LK_COORD_MAX ||
        y < -LK_COORD_MAX || y > LK_COORD_MAX) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    w->text_input = enabled;
    w->caret = (uk_box){ x, y, x + cw, y + ch };
    update_im(s);
    if (s->im_win == w)
        s->im->caret(s->im, caret_on_desktop(w));
}

/* ---- Size hints ------------------------------------------------------------ */

static void handle_set_size_hints(uk_server *s, uk_client *c, const uk_msg *m,
                                  uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    int32_t v[6];
    for (int i = 0; i < 6; i++)
        v[i] = uk_rd_get_i32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    for (int i = 0; i < 6; i++)
        if (v[i] < 0 || v[i] > LK_SIZE_MAX) {
            send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
            return;
        }
    w->hint_min_w = v[0];
    w->hint_min_h = v[1];
    w->hint_max_w = v[2];
    w->hint_max_h = v[3];
    w->hint_inc_w = v[4];
    w->hint_inc_h = v[5];
    refit_window(s, w);
    if (s->kbd_win == w || s->drag_win == w) {
        /* Limits changed under a resize: start it over from here. */
        if (s->kbd_win == w)
            s->outline = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
        if (s->drag_win == w && s->drag == DRAG_RESIZE) {
            s->drag_frame = s->outline = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
            s->drag_x = s->pointer_x;
            s->drag_y = s->pointer_y;
        }
    }
    s->dirty = true;
}

static void update_hover(uk_server *s, bool moved);

static void tip_track(uk_server *s, bool moved, bool replaced);

static void handle_set_keys(uk_server *s, uk_client *c, const uk_msg *m,
                            uk_rd *r)
{
    (void)s;
    uint32_t id = uk_rd_get_u32(r);
    uint32_t flags = uk_rd_get_u32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    if (flags & ~UK_KEYS_MENU_KEYS_TO_CLIENT) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    w->menu_keys_to_client = flags & UK_KEYS_MENU_KEYS_TO_CLIENT;
}

static void handle_set_modal(uk_server *s, uk_client *c, const uk_msg *m,
                             uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    uint32_t flags = uk_rd_get_u32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    if (!w->parent || (flags & ~1u)) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    w->modal = flags & 1u;
    if (w->modal && !hidden(w)) {
        uk_window *p = w->parent;
        if (s->focus == p) {
            raise_window(s, w);
            focus_window(s, w);
        }
        if (s->hover == p)
            update_hover(s, false);
    }
    /* A tip pending or shown for the parent may now be blocked. */
    if (s->tip_win)
        tip_track(s, false, false);
    s->dirty = true;
}

static void handle_set_tooltips(uk_server *s, uk_client *c, const uk_msg *m,
                                uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    uint32_t n = uk_rd_get_u32(r);
    if (r->err) {
        c->dead = true;
        return;
    }
    if (n > UK_TOOLTIPS_MAX) {
        send_error(c, m->serial, m->opcode, UK_ERR_LIMIT, 0, id);
        return;
    }
    /* Parse twice: sizes first, then into one allocation. */
    uk_rd first = *r;
    size_t bytes = 0;
    bool bad = false;
    for (uint32_t i = 0; i < n && !r->err; i++) {
        int32_t x = uk_rd_get_i32(r), y = uk_rd_get_i32(r);
        int32_t w = uk_rd_get_i32(r), h = uk_rd_get_i32(r);
        const char *t;
        uint32_t len;
        uk_rd_get_string(r, &t, &len, UK_TOOLTIP_TEXT_MAX);
        if (r->err)
            break;
        if (x < -LK_COORD_MAX || x > LK_COORD_MAX || y < -LK_COORD_MAX ||
            y > LK_COORD_MAX || w < 0 || h < 0 || w > LK_SIZE_MAX ||
            h > LK_SIZE_MAX || !uk_utf8_valid((const uint8_t *)t, len))
            bad = true;
        bytes += len;
    }
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *win = window_arg(c, m, id);
    if (!win)
        return;
    if (bad) {
        send_error(c, m->serial, m->opcode, UK_ERR_BAD_VALUE, 0, id);
        return;
    }
    uk_tip *tips = NULL;
    if (n) {
        tips = malloc(n * sizeof *tips + bytes + 1);
        if (!tips) {
            c->dead = true;
            return;
        }
        char *text = (char *)(tips + n);
        *r = first;
        for (uint32_t i = 0; i < n; i++) {
            int32_t x = uk_rd_get_i32(r), y = uk_rd_get_i32(r);
            int32_t w = uk_rd_get_i32(r), h = uk_rd_get_i32(r);
            const char *t;
            uint32_t len;
            uk_rd_get_string(r, &t, &len, UK_TOOLTIP_TEXT_MAX);
            tips[i].r = (uk_box){ x, y, x + w, y + h };
            memcpy(text, t, len);
            tips[i].text = text;
            tips[i].len = len;
            text += len;
        }
    }
    free(win->tips);
    win->tips = tips;
    win->ntips = n;
    if (s->tip_win == win)
        tip_track(s, false, true);
}

/* ---- Clipboard ------------------------------------------------------------- */

static void handle_set_clipboard(uk_server *s, uk_client *c, const uk_msg *m,
                                 uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    const char *text;
    uint32_t len;
    uk_rd_get_string(r, &text, &len, UK_CLIPBOARD_MAX);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    /* Only what the user is working in may change the clipboard. */
    if (s->focus != w) {
        send_error(c, m->serial, m->opcode, UK_ERR_DENIED, 0, id);
        return;
    }
    char *copy = malloc(len + 1u);
    if (!copy) {
        c->dead = true;
        return;
    }
    memcpy(copy, text, len);
    copy[len] = '\0';
    free(s->clipboard);
    s->clipboard = copy;
    s->clipboard_len = len;
}

static void handle_get_clipboard(uk_server *s, uk_client *c, const uk_msg *m,
                                 uk_rd *r)
{
    uint32_t id = uk_rd_get_u32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    uk_window *w = window_arg(c, m, id);
    if (!w)
        return;
    bool ok = s->focus == w;
    size_t msg = uk_conn_begin_msg(&c->conn, UK_EV_CLIPBOARD, m->serial);
    uk_buf_put_u32(&c->conn.out, id);
    uk_buf_put_u32(&c->conn.out, ok ? UK_CLIP_OK : UK_CLIP_DENIED);
    if (ok && s->clipboard)
        uk_buf_put_string(&c->conn.out, s->clipboard, s->clipboard_len);
    else
        uk_buf_put_string(&c->conn.out, "", 0);
    uk_conn_end_msg(&c->conn, msg);
}

static void handle_pong(uk_server *s, uk_client *c, uk_rd *r)
{
    uint32_t token = uk_rd_get_u32(r);
    if (!uk_rd_done(r)) {
        c->dead = true;
        return;
    }
    if (token && token == c->ping_token) {
        c->ping_token = 0;
        c->unresponsive = false;
        /* It answered after all: no need to ask the user any more. */
        if (s->dialog && s->dialog_client == c)
            close_dialog(s);
    }
}

static void handle_message(uk_server *s, uk_client *c, const uk_msg *m)
{
    uk_rd r;
    uk_rd_init(&r, m->payload, m->payload_len);

    /* No request in protocol v0 carries descriptors. */
    /* Only CREATE_BITMAP carries a descriptor; it closes it itself. */
    if (m->nfds && m->opcode != UK_REQ_CREATE_BITMAP) {
        for (unsigned i = 0; i < m->nfds; i++)
            close(m->fds[i]);
        c->dead = true;
        return;
    }
    if (!c->hello && m->opcode != UK_REQ_HELLO) {
        for (unsigned i = 0; i < m->nfds; i++)
            close(m->fds[i]);
        c->dead = true;
        return;
    }
    switch (m->opcode) {
    case UK_REQ_HELLO:          handle_hello(s, c, m, &r); break;
    case UK_REQ_CREATE_WINDOW:  handle_create(s, c, m, &r); break;
    case UK_REQ_DESTROY_WINDOW: handle_destroy(s, c, m, &r); break;
    case UK_REQ_SET_TITLE:      handle_set_title(s, c, m, &r); break;
    case UK_REQ_SUBMIT_LIST:    handle_submit(s, c, m, &r); break;
    case UK_REQ_PONG:           handle_pong(s, c, &r); break;
    case UK_REQ_SET_MENUS:      handle_set_menus(s, c, m, &r); break;
    case UK_REQ_POPUP_MENU:     handle_popup_menu(s, c, m, &r); break;
    case UK_REQ_SET_CLIPBOARD:  handle_set_clipboard(s, c, m, &r); break;
    case UK_REQ_GET_CLIPBOARD:  handle_get_clipboard(s, c, m, &r); break;
    case UK_REQ_CREATE_BITMAP:  handle_create_bitmap(s, c, m, &r); break;
    case UK_REQ_DESTROY_BITMAP: handle_destroy_bitmap(c, m, &r); break;
    case UK_REQ_SET_TEXT_INPUT: handle_set_text_input(s, c, m, &r); break;
    case UK_REQ_SET_SIZE_HINTS: handle_set_size_hints(s, c, m, &r); break;
    case UK_REQ_SET_MODAL:      handle_set_modal(s, c, m, &r); break;
    case UK_REQ_SET_TOOLTIPS:   handle_set_tooltips(s, c, m, &r); break;
    case UK_REQ_SET_KEYS:       handle_set_keys(s, c, m, &r); break;
    default:                    c->dead = true; break;
    }
}

/* ---- Clients ------------------------------------------------------------------ */

static void accept_clients(uk_server *s)
{
    for (;;) {
        int fd = uk_transport_accept(s->listen_fd);
        if (fd < 0)
            return;
        uid_t uid;
        if (uk_transport_peer_uid(fd, &uid) == 0 && uid != getuid()) {
            logf_(s, "refused connection from uid %u", (unsigned)uid);
            close(fd);
            continue;
        }
        if (s->nclients >= s->cfg.max_clients) {
            logf_(s, "refused connection: client limit reached");
            close(fd);
            continue;
        }
        uk_client *c = calloc(1, sizeof *c);
        if (!c) {
            close(fd);
            continue;
        }
        /* Largest request: a maximal display list plus SUBMIT's fields. */
        uk_conn_init(&c->conn, fd, UK_MSG_HEADER + 8u + s->limits.max_bytes);
        c->id = ++s->next_client_id;
        c->next = s->clients;
        s->clients = c;
        s->nclients++;
    }
}

static void client_free(uk_server *s, uk_client *c)
{
    while (c->windows)
        window_free(s, c->windows);
    while (c->nbitmaps)
        bitmap_free(c, c->bitmaps[0]);
    free(c->bitmaps);
    uk_conn_close(&c->conn);
    free(c);
}

/* ---- Programs the shell starts --------------------------------------------- */

int uk_server_spawn(uk_server *s, const char *command)
{
    if (s->nchildren >= UK_CHILDREN_MAX) {
        logf_(s, "cannot start '%s': %u programs still running", command,
              s->nchildren);
        return -1;
    }
    pid_t pid = uk_spawn(command, s->socket_path);
    if (pid < 0) {
        logf_(s, "cannot start '%s': %s", command, strerror(errno));
        return -1;
    }
    uint32_t i = s->nchildren++;
    s->children[i] = pid;
    snprintf(s->child_cmd[i], sizeof s->child_cmd[i], "%s", command);
#ifdef UK_HAVE_PIDFD
    s->child_fd[i] = pidfd_open(pid, 0); /* close-on-exec */
#else
    s->child_fd[i] = -1;
#endif
    return 0;
}

/* Whether a child has no process descriptor, so is looked for. */
static bool children_looked_for(const uk_server *s)
{
    for (uint32_t i = 0; i < s->nchildren; i++)
        if (s->child_fd[i] < 0)
            return true;
    return false;
}

/* Collect children that ended, without waiting. Only the server's own:
 * anything else in the process (a backend's helpers) is left alone. */
static void reap_children(uk_server *s)
{
    for (uint32_t i = 0; i < s->nchildren;) {
        int st = 0;
        pid_t r = waitpid(s->children[i], &st, WNOHANG);
        if (r == 0 || (r < 0 && errno == EINTR)) {
            i++;
            continue;
        }
        if (r > 0) {
            const char *c = s->child_cmd[i];
            if (WIFEXITED(st) && WEXITSTATUS(st) == 127)
                logf_(s, "'%s': command not found (status 127)", c);
            else if (WIFEXITED(st) && WEXITSTATUS(st))
                logf_(s, "'%s' exited with status %d", c, WEXITSTATUS(st));
            else if (WIFSIGNALED(st))
                logf_(s, "'%s' was killed by signal %d", c, WTERMSIG(st));
        }
        /* Reaped, or gone some other way (ECHILD: SIGCHLD ignored). */
        if (s->child_fd[i] >= 0)
            close(s->child_fd[i]);
        s->child_fd[i] = s->child_fd[--s->nchildren];
        s->children[i] = s->children[s->nchildren];
        memcpy(s->child_cmd[i], s->child_cmd[s->nchildren],
               sizeof s->child_cmd[i]);
    }
}

static void reap_clients(uk_server *s)
{
    uk_client **pp = &s->clients;
    while (*pp) {
        uk_client *c = *pp;
        if (c->dead) {
            logf_(s, "client %u disconnected", c->id);
            if (s->dialog_client == c)
                close_dialog(s);
            *pp = c->next;
            s->nclients--;
            client_free(s, c);
        } else {
            pp = &c->next;
        }
    }
}

static void read_client(uk_server *s, uk_client *c)
{
    for (;;) {
        long n = uk_conn_read(&c->conn);
        if (n == -2)
            break;
        if (n <= 0) {
            c->dead = true;
            break;
        }
        uk_msg m;
        int k;
        while (!c->dead && (k = uk_conn_next(&c->conn, &m)) == 1) {
            handle_message(s, c, &m);
            uk_conn_consume(&c->conn, &m);
        }
        if (k < 0)
            c->dead = true;
        if (c->dead)
            break;
    }
}

static void flush_client(uk_client *c)
{
    if (c->dead || c->conn.out.len == 0)
        return;
    if (c->conn.out.len > OUT_QUEUE_MAX || uk_conn_flush(&c->conn) < 0)
        c->dead = true;
}

static void ping_clients(uk_server *s, uint64_t now)
{
    for (uk_client *c = s->clients; c; c = c->next) {
        if (!c->hello || c->dead)
            continue;
        if (c->ping_token) {
            if (!c->unresponsive) {
                c->unresponsive = true;
                logf_(s, "client %u (%s) is not responding", c->id, c->name);
            }
            continue;
        }
        c->ping_token = ++s->next_ping_token ? s->next_ping_token
                                             : ++s->next_ping_token;
        c->ping_sent_ms = now;
        size_t m = uk_conn_begin_msg(&c->conn, UK_EV_PING, 0);
        uk_buf_put_u32(&c->conn.out, c->ping_token);
        uk_conn_end_msg(&c->conn, m);
    }
}

/* ---- Frames ------------------------------------------------------------------- */

static void fill(uk_server *s, int32_t x, int32_t y, int32_t w, int32_t h,
                 uint32_t color)
{
    uk_box b = { x, y, x + w, y + h };
    uk_raster_fill(&s->render, b, color);
}

typedef struct {
    const uk_fontset *fonts;
    const uk_client  *client;
} replay_ctx;

static const uk_bitmap *replay_bitmap(void *ud, uint32_t handle)
{
    const replay_ctx *r = ud;
    uk_bitmap_res *b = find_bitmap(r->client, handle);
    return b ? &b->bm : NULL;
}

static void replay_text(void *ud, const uk_surface *sf, uk_box clip,
                        int64_t x, int64_t y, uint32_t color,
                        const uint8_t *utf8, uint32_t len)
{
    const replay_ctx *r = ud;
    uk_textdraw((void *)r->fonts, sf, clip, x, y, color, utf8, len);
}

/* Every face at every size, for one window's replay. The first member
 * is the default regular face, so the bitmap hook can use it as a
 * replay_ctx. */
typedef struct {
    replay_ctx        def;
    const uk_server  *s;
    replay_ctx        sized[UK_FONT_SIZES_MAX][2];
    replay_ctx        mono[2];
} replay_fonts;

static void *replay_font(void *ud, uint32_t face, uint32_t px)
{
    replay_fonts *r = ud;
    if (face == UK_DL_FACE_MONO || face == UK_DL_FACE_MONO_BOLD)
        return &r->mono[face == UK_DL_FACE_MONO_BOLD];
    uint32_t i = r->s->def_size;
    if (px != UK_DL_SIZE_DEFAULT)
        for (i = 0; i < r->s->cfg.size_count; i++)
            if (r->s->cfg.sizes[i].px == px)
                break;
    if (i >= r->s->cfg.size_count)
        return NULL; /* validated lists name only offered sizes */
    return &r->sized[i][face == UK_DL_FACE_BOLD];
}

static void draw_window(uk_server *s, const uk_window *w)
{
    replay_fonts rf;
    rf.def = (replay_ctx){ &s->dl_fontset, w->owner };
    rf.s = s;
    for (uint32_t i = 0; i < s->cfg.size_count; i++) {
        rf.sized[i][0] = (replay_ctx){ &s->sizes[i].regular, w->owner };
        rf.sized[i][1] = (replay_ctx){ &s->sizes[i].bold, w->owner };
    }
    rf.mono[0] = (replay_ctx){ &s->mono, w->owner };
    rf.mono[1] = (replay_ctx){ &s->mono_bold, w->owner };
    uk_raster_hooks hooks = { &rf, replay_bitmap, replay_text, NULL,
                              replay_font };
    uk_decor d;
    d.client = client_box(w);
    d.title = w->title;
    d.focused = s->focus == w;
    d.maximized = w->maximized;
    d.pressed = (s->drag == DRAG_BUTTON && s->drag_win == w && s->drag_over)
                    ? s->drag_hit : UK_HIT_NONE;
    d.menubar = mbar(s, w);
    d.chrome = &s->chrome;
    uk_decor_draw(&s->render, &s->boldset, &d); /* titles are bold */
    if (d.menubar) {
        int open = (s->nmenus && s->menu_win == w &&
                    s->menu_source == MENU_BAR) ? s->bar_title : -1;
        uk_menubar_draw(&s->render, &s->fontset, &w->menus->menus[0],
                        uk_decor_menubar(&d), open);
    }

    if (!w->list) {
        uk_raster_fill(&s->render, d.client, COLOR_WINDOW_BG);
        return;
    }
    /* The last valid list, clipped to the size it was drawn for; area the
     * window gained since (a resize the client has not answered yet) is
     * filled with black. */
    uk_box c = d.client;
    int32_t lw = w->list_w < w->w ? w->list_w : w->w;
    int32_t lh = w->list_h < w->h ? w->list_h : w->h;
    if (lw < w->w || lh < w->h)
        uk_raster_fill(&s->render, c, COLOR_UNDRAWN);
    uk_box drawn = { c.x0, c.y0, c.x0 + lw, c.y0 + lh };
    uk_raster_replay(&s->render, drawn, COLOR_WINDOW_BG, w->list, w->list_len,
                     &hooks);
}

static void draw_shell(uk_server *s)
{
    uk_task buf[64];
    uk_task *tasks = buf;
    if (s->ntasks > 64) {
        tasks = malloc(s->ntasks * sizeof *tasks);
        if (!tasks)
            return;
    }
    for (uint32_t i = 0; i < s->ntasks; i++) {
        uk_window *w = s->tasks[i];
        tasks[i].title = w->title;
        tasks[i].minimized = w->minimized;
        tasks[i].focused = s->focus && (s->focus == w || s->focus->parent == w);
        tasks[i].pressed = s->drag == DRAG_TASK && s->drag_win == w &&
                           s->drag_over;
    }
    uk_shell_state st = { s->nmenus && s->menu_source == MENU_TASKS };
    uk_shell_draw(&s->render, &s->fontset, tasks, s->ntasks,
                  s->cfg.show_clock ? s->clock_text : NULL, &st);
    if (tasks != buf)
        free(tasks);
}

static void render_frame(uk_server *s)
{
    fill(s, 0, 0, s->render.width, s->render.height, COLOR_ROOT);
    /* The toolchest is on the root window: windows cover it. */
    if (s->cfg.show_toolchest && s->chest)
        uk_toolchest_draw(&s->render, &s->fontset, uk_chest_top(s->chest),
                          chest_box(s),
                          s->nmenus && s->menu_source == MENU_CHEST
                              ? s->bar_title : -1,
                          s->drag == DRAG_CHEST && s->drag_over
                              ? s->chest_pressed : -1);
    for (uint32_t i = 0; i < s->nstack; i++)
        if (!hidden(s->stack[i]))
            draw_window(s, s->stack[i]);
    /* The taskbar belongs to the root window, but windows never overlap
     * it; drawing it after them keeps their shadows off it. */
    draw_shell(s);
    if (s->drag == DRAG_RESIZE || s->kbd == KBD_SIZE)
        uk_decor_draw_outline(&s->render, s->outline);
    if (s->tip_shown && s->tip_win && !hidden(s->tip_win) &&
        (uint32_t)s->tip_index < s->tip_win->ntips) {
        const uk_tip *t = &s->tip_win->tips[s->tip_index];
        uk_tooltip_draw(&s->render, &s->fontset, s->tip_box, t->text, t->len);
    }
    /* Menus are above everything. */
    for (uint32_t i = 0; i < s->nmenus; i++)
        uk_menu_draw(&s->render, &s->fontset, s->menus[i].menu,
                     s->menus[i].box, s->menus[i].hover);
    if (s->dialog)
    {
        char line[TITLE_MAX + 32];
        uk_dialog_text t = uk_dialog_unresponsive(s->dialog_title, line,
                                                  sizeof line);
        if (s->dialog_kind == DIALOG_QUIT)
            t = (uk_dialog_text){ "Log Out",
                                  { "Log out of Ukiyo-e?",
                                    "Every program will be ended." },
                                  { "Log Out", "Cancel" } };
        uk_dialog_draw(&s->render, &s->fontset, s->dialog_box, &t,
                       s->dialog_over ? s->dialog_pressed : -1);
    }
}

static void produce_frame(uk_server *s, uint64_t now)
{
    uint64_t us = now_us(), iv = s->cfg.frame_interval_us;
    /* Stay phase-locked to the frame interval while frames keep coming,
     * so wake-up jitter does not add up; resynchronize after idling. */
    uint64_t base = s->next_frame_us + iv > us ? s->next_frame_us : us;
    s->next_frame_us = base + iv;

    render_frame(s);
    if (s->backend->present(s->backend, &s->render) != 0)
        return; /* missed: the previous desktop stays; retry next interval */
    s->dirty = false;

    uint32_t t = (uint32_t)(now - s->start_ms);
    for (uint32_t i = 0; i < s->nstack; i++) {
        uk_window *w = s->stack[i];
        /* Not on screen: the client's FRAME_DONE waits until it is. */
        if (!w->frame_pending || hidden(w))
            continue;
        w->frame_pending = false;
        uk_client *c = w->owner;
        size_t m = uk_conn_begin_msg(&c->conn, UK_EV_FRAME_DONE,
                                     w->frame_serial);
        uk_buf_put_u32(&c->conn.out, w->id);
        uk_buf_put_u32(&c->conn.out, t);
        uk_conn_end_msg(&c->conn, m);
    }
}

/* ---- Input and window management --------------------------------------- */

/* Topmost window with any part under (x, y). */
static uk_window *window_at(uk_server *s, int32_t x, int32_t y, uk_hit *hit)
{
    for (uint32_t i = s->nstack; i-- > 0;) {
        uk_window *w = s->stack[i];
        if (hidden(w))
            continue;
        uk_decor d = { client_box(w), NULL, false, w->maximized,
                       UK_HIT_NONE, mbar(s, w), &s->chrome };
        uk_hit h = uk_decor_hit(&d, x, y);
        if (h != UK_HIT_NONE) {
            *hit = h;
            return w;
        }
    }
    *hit = UK_HIT_NONE;
    return NULL;
}

static void set_cursor(uk_server *s, uk_cursor c)
{
    if (c == s->cursor)
        return;
    s->cursor = c;
    if (s->backend->set_cursor)
        s->backend->set_cursor(s->backend, c);
}

/* The edges a border hit may drag: none on a maximized window, and none
 * along an axis the window's limits pin. False if nothing moves. */
static bool drag_edges(const uk_server *s, const uk_window *w, uk_hit h,
                       int *ex, int *ey)
{
    bool rx, ry;
    if (!uk_decor_resize_edges(h, ex, ey) || w->maximized)
        return false;
    resizable_axes(s, w, &rx, &ry);
    if (!rx)
        *ex = 0;
    if (!ry)
        *ey = 0;
    return *ex || *ey;
}

static uk_cursor cursor_for(const uk_server *s, const uk_window *w, uk_hit h)
{
    int ex, ey;
    if (!drag_edges(s, w, h, &ex, &ey))
        return UK_CURSOR_ARROW;
    if (ex && ey)
        return ex == ey ? UK_CURSOR_RESIZE_NWSE : UK_CURSOR_RESIZE_NESW;
    return ex ? UK_CURSOR_RESIZE_EW : UK_CURSOR_RESIZE_NS;
}

/* Track which client area is under the pointer, sending LEAVE to the old
 * one and MOTION to the new one. */
static void update_hover(uk_server *s, bool moved)
{
    uk_hit h;
    uk_window *w = window_at(s, s->pointer_x, s->pointer_y, &h);
    uk_window *target = h == UK_HIT_CLIENT && !blocker(s, w) ? w : NULL;
    if (s->hover && s->hover != target)
        send_pointer(s, s->hover, UK_POINTER_LEAVE, 0);
    if (target && (moved || s->hover != target))
        send_pointer(s, target, UK_POINTER_MOTION, 0);
    s->hover = target;
    set_cursor(s, w ? cursor_for(s, w, h) : UK_CURSOR_ARROW);
}

/* Move the edges ex, ey (-1 left/top, 1 right/bottom) of frame f by dx,
 * dy: the client area stays within the window's limits and on its step
 * grid, and the frame on the desktop. The opposite edges stay put. */
static uk_box resize_frame(const uk_server *s, const uk_window *w, uk_box f,
                           int ex, int ey, int32_t dx, int32_t dy)
{
    size_limits l = limits_of(s, w);
    int32_t xw = 2 * UK_DECOR_BORDER;
    int32_t xh = 2 * UK_DECOR_BORDER + s->chrome.title + mbar(s, w);
    int32_t bottom = work_area(s).y1;
    if (ex) {
        int32_t room = ex < 0 ? f.x1 - xw : s->render.width - f.x0 - xw;
        int32_t cw = f.x1 - f.x0 - xw + (ex < 0 ? -dx : dx);
        cw = fit_axis(cw, l.minw, l.maxw < room ? l.maxw : room, l.incw);
        if (ex < 0)
            f.x0 = f.x1 - cw - xw;
        else
            f.x1 = f.x0 + cw + xw;
    }
    if (ey) {
        int32_t room = ey < 0 ? f.y1 - xh : bottom - f.y0 - xh;
        int32_t ch = f.y1 - f.y0 - xh + (ey < 0 ? -dy : dy);
        ch = fit_axis(ch, l.minh, l.maxh < room ? l.maxh : room, l.inch);
        if (ey < 0)
            f.y0 = f.y1 - ch - xh;
        else
            f.y1 = f.y0 + ch + xh;
    }
    return f;
}

/* Resize by dragging: the outline follows the pointer within limits. */
static void update_outline(uk_server *s)
{
    int ex, ey;
    if (!drag_edges(s, s->drag_win, s->drag_hit, &ex, &ey))
        return;
    uk_box f = resize_frame(s, s->drag_win, s->drag_frame, ex, ey,
                            s->pointer_x - s->drag_x, s->pointer_y - s->drag_y);
    if (f.x0 != s->outline.x0 || f.y0 != s->outline.y0 ||
        f.x1 != s->outline.x1 || f.y1 != s->outline.y1) {
        s->outline = f;
        s->dirty = true;
    }
}

static void activate_button(uk_server *s, uk_window *w, uk_hit h)
{
    switch (h) {
    case UK_HIT_MINIMIZE:
        minimize_window(s, w);
        break;
    case UK_HIT_MAXIMIZE:
        toggle_maximize(s, w); /* does nothing for a fixed-size window */
        break;
    case UK_HIT_CLOSE:
        close_window(s, w);
        break;
    default:
        break;
    }
}

/* ---- Window menu, menus and keyboard Move/Size ------------------------- */

/* Lower a window with its family to the bottom of the stack. */
static void lower_window(uk_server *s, uk_window *w)
{
    uk_window *root = w->parent ? w->parent : w;
    uk_window *buf[256];
    uk_window **fam = buf, **heap = NULL;
    uint32_t nfam = 0, k = 0;
    if (s->nstack > 256) {
        heap = malloc(s->nstack * sizeof *heap);
        if (!heap)
            return;
        fam = heap;
    }
    for (uint32_t i = 0; i < s->nstack; i++) {
        uk_window *e = s->stack[i];
        if (e == root || e->parent == root)
            fam[nfam++] = e;
    }
    /* Family first (keeping its order), then everyone else. */
    uint32_t others = 0;
    for (uint32_t i = 0; i < s->nstack; i++) {
        uk_window *e = s->stack[i];
        if (!(e == root || e->parent == root))
            s->stack[nfam + others++] = e;
    }
    for (k = 0; k < nfam; k++)
        s->stack[k] = fam[k];
    free(heap);
    if (s->focus && (s->focus == root || s->focus->parent == root))
        focus_window(s, NULL); /* the loop focuses the new topmost */
    s->dirty = true;
}

static void menus_close(uk_server *s)
{
    if (s->nmenus)
        s->dirty = true;
    s->nmenus = 0;
    s->menu_win = NULL;
    s->menu_held = false;
}

static uk_box desktop_box(const uk_server *s)
{
    uk_box b = { 0, 0, s->render.width, s->render.height };
    return b;
}

static void open_window_menu(uk_server *s, uk_window *w, bool keyboard)
{
    bool rx, ry;
    resizable_axes(s, w, &rx, &ry);
    uk_window_menu_build(s->wmenu_items, w->maximized, rx || ry,
                         !fixed_size(s, w));
    s->wmenu.items = s->wmenu_items;
    s->wmenu.count = UK_WMENU_ITEMS;
    /* Just below the menu button, which sits at the title bar's left. */
    s->menus[0].menu = &s->wmenu;
    s->menus[0].box = uk_menu_place(&s->wmenu, &s->fontset, w->x, w->y - 1,
                                    w->x, desktop_box(s));
    s->menus[0].hover = keyboard ? uk_menu_next(&s->wmenu, -1, 1) : -1;
    s->nmenus = 1;
    s->menu_win = w;
    s->menu_source = MENU_WINDOW;
    s->menu_open_ms = now_ms();
    set_cursor(s, UK_CURSOR_ARROW);
    s->dirty = true;
}

static uk_box menubar_band(const uk_server *s, const uk_window *w)
{
    uk_box c = client_box(w);
    uk_box b = { c.x0, c.y0 - mbar(s, w), c.x1, c.y0 };
    return b;
}

/* Open title `title` of a window's menu bar. */
static void open_bar_menu(uk_server *s, uk_window *w, int title, bool keyboard)
{
    const uk_menu *bar = &w->menus->menus[0];
    uk_box tb = uk_menubar_title_box(bar, &s->fontset, menubar_band(s, w),
                                     (uint32_t)title);
    const uk_menu *m = bar->items[title].submenu;
    s->menus[0].menu = m;
    s->menus[0].box = uk_menu_place(m, &s->fontset, tb.x0, tb.y1, tb.x1,
                                    desktop_box(s));
    s->menus[0].hover = keyboard ? uk_menu_next(m, -1, 1) : -1;
    s->nmenus = 1;
    s->menu_win = w;
    s->menu_source = MENU_BAR;
    s->bar_title = title;
    s->menu_open_ms = now_ms();
    set_cursor(s, UK_CURSOR_ARROW);
    s->dirty = true;
}

/* The taskbar's window list: every top-level window, opened above the
 * window list button. */
static void open_tasklist(uk_server *s)
{
    if (s->ntasks > s->cap_task_items) {
        uk_menu_item *n = realloc(s->task_items, s->ntasks * sizeof *n);
        if (!n)
            return;
        s->task_items = n;
        s->cap_task_items = s->ntasks;
    }
    for (uint32_t i = 0; i < s->ntasks; i++) {
        uk_window *w = s->tasks[i];
        bool focused = s->focus && (s->focus == w || s->focus->parent == w);
        s->task_items[i] = (uk_menu_item){
            i + 1, w->title, -1, w->minimized ? "(minimized)" : NULL,
            UK_MENU_RADIO | (focused ? UK_MENU_CHECKED : 0u), NULL };
    }
    s->task_menu.items = s->task_items;
    s->task_menu.count = s->ntasks;
    uk_box o = uk_shell_overflow_box(&s->fontset, s->render.width, s->render.height,
                                     s->ntasks, s->cfg.show_clock);
    int32_t mw, mh;
    uk_menu_size(&s->task_menu, &s->fontset, &mw, &mh);
    s->menus[0].menu = &s->task_menu;
    s->menus[0].box = uk_menu_place(&s->task_menu, &s->fontset, o.x0,
                                    work_area(s).y1 - mh, o.x1, desktop_box(s));
    s->menus[0].hover = -1;
    s->nmenus = 1;
    s->menu_win = NULL;
    s->menu_source = MENU_TASKS;
    s->menu_open_ms = now_ms();
    s->dirty = true;
}

/* ---- The toolchest -------------------------------------------------------- */

#define CHEST_X 8
#define CHEST_Y 8

static uk_box chest_box(const uk_server *s)
{
    return uk_toolchest_box(uk_chest_top(s->chest), &s->fontset, CHEST_X,
                            CHEST_Y);
}

/* The toolchest button under the pointer, or -1 (none, or a window is
 * over it). */
static int chest_title_at(uk_server *s)
{
    if (!s->cfg.show_toolchest || !s->chest)
        return -1;
    uk_hit h;
    if (window_at(s, s->pointer_x, s->pointer_y, &h))
        return -1;
    return uk_toolchest_title_at(uk_chest_top(s->chest), &s->fontset,
                                 chest_box(s), s->pointer_x, s->pointer_y);
}

/* Open the menu of toolchest button `title`, to its right. */
static void open_chest_menu(uk_server *s, int title, bool keyboard)
{
    const uk_menu *top = uk_chest_top(s->chest);
    const uk_menu *m = top->items[title].submenu;
    if (!m)
        return;
    /* Programs may have been installed or removed since. */
    uk_chest_check_exec(s->chest, getenv("PATH"));
    uk_box tb = uk_toolchest_title_box(top, &s->fontset, chest_box(s),
                                       (uint32_t)title);
    s->menus[0].menu = m;
    /* Against the panel's right edge, level with the button. */
    s->menus[0].box = uk_menu_place(m, &s->fontset,
                                    chest_box(s).x1 - UK_MENU_BORDER,
                                    tb.y0 - UK_MENU_BORDER, tb.x0,
                                    desktop_box(s));
    s->menus[0].hover = keyboard ? uk_menu_next(m, -1, 1) : -1;
    s->nmenus = 1;
    s->menu_win = NULL;
    s->menu_source = MENU_CHEST;
    s->bar_title = title;
    s->menu_open_ms = now_ms();
    set_cursor(s, UK_CURSOR_ARROW);
    s->dirty = true;
}

/* The next toolchest button with a menu after `from` (dir +1/-1). */
static int chest_next(const uk_server *s, int from, int dir)
{
    const uk_menu *top = uk_chest_top(s->chest);
    int t = from;
    for (uint32_t k = 0; k < top->count; k++) {
        t = uk_menu_next(top, t, dir);
        if (t < 0)
            return -1;
        if (top->items[t].submenu)
            return t;
    }
    return -1;
}

/* Do what a toolchest item says. */
static void chest_act(uk_server *s, uint32_t id)
{
    const uk_chest_action *a = uk_chest_get_action(s->chest, id);
    if (!a)
        return;
    switch (a->fn) {
    case UK_CHEST_EXEC:
    case UK_CHEST_CHECKEXEC:
        uk_server_spawn(s, a->command);
        break;
    case UK_CHEST_QUIT:
        open_quit_dialog(s);
        break;
    case UK_CHEST_RESTART:
        uk_server_reload_chest(s);
        break;
    default:
        break;
    }
}

static void open_popup(uk_server *s, uk_window *w, const uk_menu *m,
                       int32_t x, int32_t y)
{
    /* The client loses the pointer it was holding. */
    if (s->grab) {
        send_pointer(s, s->grab, UK_POINTER_LEAVE, 0);
        s->grab = NULL;
    }
    s->menus[0].menu = m;
    s->menus[0].box = uk_menu_place(m, &s->fontset, x, y, x, desktop_box(s));
    s->menus[0].hover = -1;
    s->nmenus = 1;
    s->menu_win = w;
    s->menu_source = MENU_POPUP;
    s->menu_held = s->buttons != 0;
    s->menu_open_ms = now_ms();
    set_cursor(s, UK_CURSOR_ARROW);
    s->dirty = true;
}

static void open_submenu(uk_server *s, uint32_t level, int item, bool keyboard)
{
    const uk_menu *m = s->menus[level].menu;
    const uk_menu *sub = m->items[item].submenu;
    if (!sub || level + 1 >= UK_MENU_DEPTH)
        return;
    uk_box ib = uk_menu_item_box(m, &s->fontset, s->menus[level].box, (uint32_t)item);
    uk_box pb = s->menus[level].box;
    s->menus[level + 1].menu = sub;
    s->menus[level + 1].box =
        uk_menu_place(sub, &s->fontset, pb.x1 - UK_MENU_BORDER,
                      ib.y0 - UK_MENU_BORDER, pb.x0 + UK_MENU_BORDER,
                      desktop_box(s));
    s->menus[level + 1].hover = keyboard ? uk_menu_next(sub, -1, 1) : -1;
    s->nmenus = level + 2;
    s->dirty = true;
}

/* Deepest open menu containing (x, y), or -1. */
static int menu_level_at(const uk_server *s, int32_t x, int32_t y)
{
    for (uint32_t i = s->nmenus; i-- > 0;) {
        uk_box b = s->menus[i].box;
        if (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1)
            return (int)i;
    }
    return -1;
}

static void start_kbd(uk_server *s, uk_window *w, int mode)
{
    s->kbd = mode;
    s->kbd_win = w;
    s->kbd_orig = client_box(w);
    s->outline = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
    set_cursor(s, UK_CURSOR_MOVE);
    s->dirty = true;
}

static void window_menu_action(uk_server *s, uk_window *w, uint32_t id)
{
    switch (id) {
    case UK_WMENU_RESTORE:
        if (w->maximized)
            toggle_maximize(s, w);
        break;
    case UK_WMENU_MOVE:
        if (!w->maximized)
            start_kbd(s, w, KBD_MOVE);
        break;
    case UK_WMENU_SIZE: {
        bool rx, ry;
        resizable_axes(s, w, &rx, &ry);
        if (!w->maximized && (rx || ry))
            start_kbd(s, w, KBD_SIZE);
        break;
    }
    case UK_WMENU_MINIMIZE:
        minimize_window(s, w);
        break;
    case UK_WMENU_MAXIMIZE:
        if (!w->maximized)
            toggle_maximize(s, w);
        break;
    case UK_WMENU_RAISE:
        raise_window(s, w);
        focus_window(s, w);
        break;
    case UK_WMENU_LOWER:
        lower_window(s, w);
        break;
    case UK_WMENU_CLOSE:
        close_window(s, w);
        break;
    }
}

/* Choose item `item` of open menu `level`: open its submenu, or act. */
static void menu_choose(uk_server *s, uint32_t level, int item, bool keyboard)
{
    const uk_menu_item *it = &s->menus[level].menu->items[item];
    if (it->submenu) {
        s->menus[level].hover = item;
        open_submenu(s, level, item, keyboard);
        return;
    }
    uk_window *w = s->menu_win;
    uint32_t id = it->id;
    bool app = s->menu_source != MENU_WINDOW;
    if (s->menu_source == MENU_CHEST) {
        menus_close(s);
        chest_act(s, id);
        return;
    }
    if (s->menu_source == MENU_TASKS) {
        menus_close(s);
        if (id >= 1 && id <= s->ntasks) {
            uk_window *t = s->tasks[id - 1];
            if (t->minimized)
                restore_window(s, t);
            raise_window(s, t);
            focus_window(s, t);
        }
        return;
    }
    menus_close(s);
    if (!w)
        return;
    if (app)
        send_menu_select(w, id);
    else
        window_menu_action(s, w, id);
}

/* The menu bar title of the menu's window under the pointer, or -1. */
static int bar_title_at(uk_server *s)
{
    uk_window *w = s->menu_win;
    if (!w || !mbar(s, w))
        return -1;
    return uk_menubar_title_at(&w->menus->menus[0], &s->fontset,
                               menubar_band(s, w), s->pointer_x, s->pointer_y);
}

static void menu_motion(uk_server *s)
{
    if (s->menu_source == MENU_CHEST) {
        /* Sliding along the toolchest switches menus. */
        int t = chest_title_at(s);
        if (t >= 0 && t != s->bar_title &&
            uk_chest_top(s->chest)->items[t].submenu) {
            bool held = s->menu_held;
            open_chest_menu(s, t, false);
            s->menu_held = held;
            return;
        }
    }
    if (s->menu_source == MENU_BAR) {
        /* Sliding along the menu bar switches menus. */
        int t = bar_title_at(s);
        if (t >= 0 && t != s->bar_title) {
            bool held = s->menu_held;
            open_bar_menu(s, s->menu_win, t, false);
            s->menu_held = held;
            return;
        }
    }
    int lvl = menu_level_at(s, s->pointer_x, s->pointer_y);
    if (lvl < 0)
        return;
    const uk_menu *m = s->menus[lvl].menu;
    int item = uk_menu_item_at(m, &s->fontset, s->menus[lvl].box, s->pointer_x,
                               s->pointer_y);
    if (item < 0)
        return;
    if (item != s->menus[lvl].hover) {
        s->menus[lvl].hover = item;
        s->dirty = true;
    }
    if (m->items[item].submenu) {
        if (!((int)s->nmenus > lvl + 1 &&
              s->menus[lvl + 1].menu == m->items[item].submenu))
            open_submenu(s, (uint32_t)lvl, item, false);
    } else if ((int)s->nmenus > lvl + 1) {
        s->nmenus = (uint32_t)lvl + 1;
        s->dirty = true;
    }
}

/* A press while menus are open: inside, wait for the release; outside,
 * dismiss them (the press is used up, as in Motif). */
static void menu_press(uk_server *s)
{
    if (menu_level_at(s, s->pointer_x, s->pointer_y) >= 0) {
        s->menu_held = true;
        return;
    }
    uk_window *w = s->menu_win;
    if (s->menu_source == MENU_CHEST) {
        int t = chest_title_at(s);
        if (t >= 0 && t != s->bar_title &&
            uk_chest_top(s->chest)->items[t].submenu) {
            open_chest_menu(s, t, false);
            s->menu_held = true;
            return;
        }
        menus_close(s);   /* also a second click on the open button */
        return;
    }
    if (s->menu_source == MENU_BAR) {
        int t = bar_title_at(s);
        if (t >= 0) {
            if (t == s->bar_title) {
                menus_close(s); /* a second click on the title closes */
            } else {
                open_bar_menu(s, w, t, false);
                s->menu_held = true;
            }
            return;
        }
    }
    menus_close(s);
    /* A second click on the menu button closes the window (Motif). */
    uk_hit h;
    if (w && window_at(s, s->pointer_x, s->pointer_y, &h) == w &&
        h == UK_HIT_MENU && s->menu_click_win == w &&
        now_ms() - s->menu_click_ms < DOUBLE_CLICK_MS) {
        s->menu_click_win = NULL;
        close_window(s, w);
    }
}

static void menu_release(uk_server *s)
{
    bool held = s->menu_held;
    s->menu_held = false;
    int lvl = menu_level_at(s, s->pointer_x, s->pointer_y);
    if (lvl >= 0) {
        int item = uk_menu_item_at(s->menus[lvl].menu, &s->fontset, s->menus[lvl].box,
                                   s->pointer_x, s->pointer_y);
        if (item >= 0 && !s->menus[lvl].menu->items[item].submenu)
            menu_choose(s, (uint32_t)lvl, item, false);
        return;
    }
    /* Released on what opened it (the menu button, the bar title), or
     * quickly after a pop-up opened: stay open, so a click posts the
     * menu. Released anywhere else after dragging: dismiss. */
    if (!held)
        return;
    uk_hit h;
    bool on_opener = false;
    if (s->menu_source == MENU_WINDOW)
        on_opener = s->menu_win &&
                    window_at(s, s->pointer_x, s->pointer_y, &h) == s->menu_win &&
                    h == UK_HIT_MENU;
    else if (s->menu_source == MENU_BAR)
        on_opener = bar_title_at(s) == s->bar_title;
    else if (s->menu_source == MENU_CHEST)
        on_opener = chest_title_at(s) == s->bar_title;
    else if (s->menu_source == MENU_TASKS)
        on_opener = uk_shell_task_at(&s->fontset, s->render.width, s->render.height,
                                     s->ntasks, s->cfg.show_clock,
                                     s->pointer_x, s->pointer_y) ==
                    UK_SHELL_OVERFLOW;
    else
        on_opener = now_ms() - s->menu_open_ms < 300;
    if (!on_opener)
        menus_close(s);
}

static char hid_char(uint32_t key)
{
    if (key >= 0x04 && key <= 0x1D)
        return (char)('a' + (key - 0x04));
    if (key >= 0x1E && key <= 0x26)
        return (char)('1' + (key - 0x1E));
    if (key == 0x27)
        return '0';
    return 0;
}

/* Move to the next/previous title of the open menu bar. */
static void bar_step(uk_server *s, int dir)
{
    if (s->menu_source == MENU_CHEST) {
        int t = chest_next(s, s->bar_title, dir);
        if (t >= 0)
            open_chest_menu(s, t, true);
        return;
    }
    if (s->menu_source != MENU_BAR || !s->menu_win)
        return;
    const uk_menu *bar = &s->menu_win->menus->menus[0];
    int t = uk_menu_next(bar, s->bar_title, dir);
    if (t >= 0)
        open_bar_menu(s, s->menu_win, t, true);
}

static void menu_key(uk_server *s, const uk_input_event *ev)
{
    uint32_t top = s->nmenus - 1;
    const uk_menu *m = s->menus[top].menu;
    int hover = s->menus[top].hover;
    s->dirty = true;
    switch (ev->key) {
    case HID_UP:
    case HID_DOWN: {
        int n = uk_menu_next(m, hover, ev->key == HID_DOWN ? 1 : -1);
        if (n >= 0)
            s->menus[top].hover = n;
        return;
    }
    case HID_RIGHT:
        /* Into a submenu; at a leaf, along the menu bar. */
        if (hover >= 0 && m->items[hover].submenu)
            open_submenu(s, top, hover, true);
        else
            bar_step(s, 1);
        return;
    case HID_LEFT:
        /* Out of a submenu; at the top, along the menu bar. */
        if (top > 0)
            s->nmenus--;
        else
            bar_step(s, -1);
        return;
    case HID_ESCAPE:
        if (top > 0)
            s->nmenus--;
        else
            menus_close(s);
        return;
    case HID_RETURN:
    case HID_KP_ENTER:
    case HID_SPACE:
        if (uk_menu_selectable(m, hover))
            menu_choose(s, top, hover, true);
        return;
    default: {
        char c = hid_char(ev->key);
        int i = c ? uk_menu_mnemonic(m, c) : -1;
        if (i >= 0)
            menu_choose(s, top, i, true);
        return;
    }
    }
}

static void kbd_finish(uk_server *s, bool apply)
{
    uk_window *w = s->kbd_win;
    int mode = s->kbd;
    s->kbd = KBD_NONE;
    s->kbd_win = NULL;
    s->dirty = true;
    set_cursor(s, UK_CURSOR_ARROW);
    if (!w)
        return;
    if (mode == KBD_MOVE && !apply) {
        uk_box f = uk_decor_frame(&s->chrome, s->kbd_orig, mbar(s, w));
        move_family(s, w, f.x0, f.y0);
    } else if (mode == KBD_SIZE && apply) {
        configure_window(s, w, uk_decor_client(&s->chrome, s->outline, mbar(s, w)));
    }
}

static void kbd_key(uk_server *s, const uk_input_event *ev)
{
    int32_t step = (ev->mods & UK_MOD_SHIFT) ? 1 : KEYMOVE_STEP;
    int32_t dx = 0, dy = 0;
    switch (ev->key) {
    case HID_LEFT:  dx = -step; break;
    case HID_RIGHT: dx = step; break;
    case HID_UP:    dy = -step; break;
    case HID_DOWN:  dy = step; break;
    case HID_RETURN:
    case HID_KP_ENTER:
        kbd_finish(s, true);
        return;
    case HID_ESCAPE:
        kbd_finish(s, false);
        return;
    default:
        return;
    }
    uk_window *w = s->kbd_win;
    if (s->kbd == KBD_MOVE) {
        uk_box f = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
        move_family(s, w, f.x0 + dx, f.y0 + dy);
    } else {
        /* Size moves the right and bottom edges, at least one resize
         * step at a time. */
        size_limits l = limits_of(s, w);
        if (l.incw > 1 && dx)
            dx = dx < 0 ? -(l.incw > -dx ? l.incw : -dx)
                        : (l.incw > dx ? l.incw : dx);
        if (l.inch > 1 && dy)
            dy = dy < 0 ? -(l.inch > -dy ? l.inch : -dy)
                        : (l.inch > dy ? l.inch : dy);
        s->outline = resize_frame(s, w, s->outline, 1, 1, dx, dy);
        s->dirty = true;
    }
}

/* Keys the window manager keeps for itself. True if consumed. */
static bool global_key(uk_server *s, const uk_input_event *ev)
{
    uk_window *f = s->focus;
    /* Alt+F1 opens the toolchest, whatever has the focus. */
    if (ev->pressed && ev->key == HID_F1 && (ev->mods & 0xFu) == UK_MOD_ALT &&
        s->cfg.show_toolchest && s->chest) {
        int t = chest_next(s, -1, 1);
        if (t >= 0)
            open_chest_menu(s, t, true);
        return true;
    }
    if (!ev->pressed || !f)
        return false;

    /* The focused window's menus: F10, Alt+mnemonic, accelerators. */
    if (f->menus) {
        const uk_menu *bar = &f->menus->menus[0];
        uint32_t mods = ev->mods & 0xFu;
        if (ev->key == HID_F10 && mods == 0 && !f->menu_keys_to_client) {
            int t = uk_menu_next(bar, -1, 1);
            if (t >= 0) {
                open_bar_menu(s, f, t, true);
                return true;
            }
        }
        if (mods == UK_MOD_ALT && !f->menu_keys_to_client) {
            char ch = hid_char(ev->key);
            int t = ch ? uk_menu_mnemonic(bar, ch) : -1;
            if (t >= 0) {
                open_bar_menu(s, f, t, true);
                return true;
            }
        }
        for (uint32_t i = 0; i < f->menus->nitems; i++) {
            const uk_menu_item *it = &f->menus->items[i];
            if (f->menus->accel_key[i] == ev->key &&
                f->menus->accel_mods[i] == mods && !it->submenu &&
                !(it->flags & (UK_MENU_DISABLED | UK_MENU_SEPARATOR))) {
                send_menu_select(f, it->id);
                return true;
            }
        }
    }

    if (!(ev->mods & UK_MOD_ALT))
        return false;
    if (ev->key == HID_SPACE) {
        open_window_menu(s, s->focus, true);
        return true;
    }
    if (ev->key == HID_F4) {
        close_window(s, s->focus);
        return true;
    }
    return false;
}

/* ---- The modal dialog's input --------------------------------------------- */

static void dialog_act(uk_server *s, int which)
{
    uk_client *c = s->dialog_client;
    bool quit = s->dialog_kind == DIALOG_QUIT;
    close_dialog(s);
    if (quit) {
        if (which == UK_DIALOG_DEFAULT) {
            logf_(s, "logging out");
            s->stop = true;
        }
        return;
    }
    if (which == UK_DIALOG_TERMINATE && c) {
        logf_(s, "terminating unresponsive client %u (%s)", c->id, c->name);
        c->dead = true;
    }
}

static void dialog_pointer(uk_server *s, bool press, bool release)
{
    int hit = uk_dialog_hit(&s->fontset, s->dialog_box, s->pointer_x, s->pointer_y);
    if (press) {
        s->dialog_pressed = hit; /* presses elsewhere are swallowed */
        s->dialog_over = hit >= 0;
    } else if (release) {
        int p = s->dialog_pressed;
        s->dialog_pressed = -1;
        if (p >= 0 && hit == p)
            dialog_act(s, p);
    } else if (s->dialog_pressed >= 0) {
        s->dialog_over = hit == s->dialog_pressed;
    }
    s->dirty = true;
}

static void dialog_key(uk_server *s, const uk_input_event *ev)
{
    if (!ev->pressed)
        return;
    if (s->dialog_kind == DIALOG_QUIT) {
        if (ev->key == HID_RETURN || ev->key == HID_KP_ENTER ||
            ev->key == 0x0F /* l */)
            dialog_act(s, UK_DIALOG_DEFAULT);
        else if (ev->key == HID_ESCAPE || ev->key == 0x06 /* c */)
            dialog_act(s, UK_DIALOG_OTHER);
        return;
    }
    if (ev->key == HID_RETURN || ev->key == HID_KP_ENTER ||
        ev->key == HID_ESCAPE || ev->key == 0x1A /* w */)
        dialog_act(s, UK_DIALOG_WAIT);
    else if (ev->key == 0x17 /* t */)
        dialog_act(s, UK_DIALOG_TERMINATE);
}

/* ---- Tooltips ------------------------------------------------------------- */

#define TIP_SLACK 2 /* pointer jitter that does not hide a shown tip */

static void tip_hide(uk_server *s)
{
    if (s->tip_shown)
        s->dirty = true;
    s->tip_shown = false;
    s->tip_due_ms = 0;
}

/* The pointer was used (click, key, wheel): hide the tip, and keep it
 * hidden until the pointer moves to another region. */
static void tip_quiet(uk_server *s)
{
    tip_hide(s);
    s->tip_quiet = true;
}

/* While the server has the pointer or keyboard, there are no tips. */
static bool tip_blocked(const uk_server *s)
{
    return s->dialog || s->nmenus || s->kbd != KBD_NONE ||
           s->drag != DRAG_NONE || s->grab || s->buttons;
}

/* Follow the pointer: find its region; a new region (or replaced
 * regions) starts the rest delay again, and movement restarts it or hides
 * a shown tip. */
static void tip_track(uk_server *s, bool moved, bool replaced)
{
    uk_window *w = NULL;
    int32_t idx = -1;
    uk_hit h;
    uk_window *at = window_at(s, s->pointer_x, s->pointer_y, &h);
    if (!tip_blocked(s) && at && h == UK_HIT_CLIENT && !blocker(s, at)) {
        w = at;
        int32_t x = s->pointer_x - w->x, y = s->pointer_y - w->y;
        for (uint32_t i = w->ntips; i-- > 0;) {
            uk_box b = w->tips[i].r;
            if (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1) {
                idx = (int32_t)i;
                break;
            }
        }
    }
    bool changed = w != s->tip_win || idx != s->tip_index || replaced;
    if (changed) {
        if (!(replaced && w == s->tip_win && idx == s->tip_index))
            s->tip_quiet = false;
        tip_hide(s);
        s->tip_win = w;
        s->tip_index = idx;
    } else if (s->tip_shown && moved &&
               (abs(s->pointer_x - s->tip_x) > TIP_SLACK ||
                abs(s->pointer_y - s->tip_y) > TIP_SLACK)) {
        tip_hide(s);
    }
    if (idx < 0 || s->tip_quiet || s->tip_shown || !w->tips[idx].len)
        s->tip_due_ms = 0;
    else if (changed || moved)
        s->tip_due_ms = now_ms() + s->cfg.tooltip_delay_ms;
}

static void tip_show(uk_server *s)
{
    s->tip_due_ms = 0;
    uk_window *w = s->tip_win;
    if (!w || hidden(w) || tip_blocked(s) || s->tip_index < 0 ||
        (uint32_t)s->tip_index >= w->ntips)
        return;
    const uk_tip *t = &w->tips[s->tip_index];
    s->tip_shown = true;
    s->tip_x = s->pointer_x;
    s->tip_y = s->pointer_y;
    s->tip_box = uk_tooltip_place(&s->fontset, t->text, t->len, s->pointer_x,
                                  s->pointer_y, desktop_box(s));
    s->dirty = true;
}

/* The wheel goes to the client area under the pointer (or the window
 * holding the pointer), not while the server itself has the pointer. */
static void pointer_scroll(uk_server *s, int32_t dx, int32_t dy)
{
    if (dx || dy)
        tip_quiet(s);
    if ((!dx && !dy) || s->dialog || s->nmenus || s->kbd != KBD_NONE ||
        s->drag != DRAG_NONE)
        return;
    uk_window *w = s->grab;
    if (!w) {
        uk_hit h;
        w = window_at(s, s->pointer_x, s->pointer_y, &h);
        if (h != UK_HIT_CLIENT || blocker(s, w))
            w = NULL;
    }
    if (w && !hidden(w))
        send_scroll(s, w, dx, dy);
}

static void pointer_motion(uk_server *s)
{
    if (tip_blocked(s))
        tip_hide(s);
    if (s->dialog) {
        dialog_pointer(s, false, false);
        return;
    }
    if (s->nmenus) {
        menu_motion(s);
        return;
    }
    if (s->kbd != KBD_NONE)
        return;
    switch (s->drag) {
    case DRAG_MOVE:
        move_family(s, s->drag_win,
                    s->drag_frame.x0 + s->pointer_x - s->drag_x,
                    s->drag_frame.y0 + s->pointer_y - s->drag_y);
        return;
    case DRAG_RESIZE:
        update_outline(s);
        return;
    case DRAG_BUTTON: {
        uk_decor d = { client_box(s->drag_win), NULL, false, false,
                       UK_HIT_NONE, mbar(s, s->drag_win), &s->chrome };
        bool over = uk_decor_hit(&d, s->pointer_x, s->pointer_y) == s->drag_hit;
        if (over != s->drag_over) {
            s->drag_over = over;
            s->dirty = true;
        }
        return;
    }
    case DRAG_TASK: {
        int i = uk_shell_task_at(&s->fontset, s->render.width, s->render.height, s->ntasks,
                                 s->cfg.show_clock, s->pointer_x, s->pointer_y);
        bool over = i >= 0 && s->tasks[i] == s->drag_win;
        if (over != s->drag_over) {
            s->drag_over = over;
            s->dirty = true;
        }
        return;
    }
    case DRAG_CHEST: {
        bool over = chest_title_at(s) == s->chest_pressed;
        if (over != s->drag_over) {
            s->drag_over = over;
            s->dirty = true;
        }
        return;
    }
    case DRAG_NONE:
        break;
    }
    if (s->grab) {
        send_pointer(s, s->grab, UK_POINTER_MOTION, 0);
        return;
    }
    update_hover(s, true);
    tip_track(s, true, false);
    if (s->cfg.focus_follows_pointer && !s->buttons) {
        /* Pointing at a window gives it the focus (not raised); the
         * desktop and taskbar leave the focus where it is. */
        uk_hit h;
        uk_window *w = window_at(s, s->pointer_x, s->pointer_y, &h);
        if (w && w != s->focus)
            focus_window(s, w);
    }
}

static void pointer_press(uk_server *s, uint32_t button)
{
    tip_quiet(s);
    bool first = s->buttons == 0;
    s->buttons |= 1u << button;
    if (s->dialog) {
        if (button == UK_BUTTON_LEFT)
            dialog_pointer(s, true, false);
        return;
    }
    if (s->kbd != KBD_NONE) {
        kbd_finish(s, true); /* a click confirms keyboard Move/Size */
        return;
    }
    if (s->nmenus) {
        menu_press(s);
        return;
    }
    if (s->grab) {
        send_pointer(s, s->grab, UK_POINTER_PRESS, button);
        return;
    }
    if (!first || s->drag != DRAG_NONE)
        return;

    /* The taskbar, on the root window below every window. */
    int task = uk_shell_task_at(&s->fontset, s->render.width, s->render.height, s->ntasks,
                                s->cfg.show_clock, s->pointer_x, s->pointer_y);
    if (task == UK_SHELL_OVERFLOW) {
        if (button == UK_BUTTON_LEFT) {
            open_tasklist(s);
            s->menu_held = true;
        }
        return;
    }
    if (task >= 0) {
        if (button == UK_BUTTON_LEFT) {
            s->drag = DRAG_TASK;
            s->drag_win = s->tasks[task];
            s->drag_over = true;
            s->dirty = true;
        }
        return;
    }

    uk_hit h;
    uk_window *w = window_at(s, s->pointer_x, s->pointer_y, &h);
    if (!w) {
        /* The root window: the toolchest. A button with a menu opens it
         * on the press; one that runs something acts on the release. */
        int t = chest_title_at(s);
        if (t >= 0 && button == UK_BUTTON_LEFT) {
            if (uk_chest_top(s->chest)->items[t].submenu) {
                open_chest_menu(s, t, false);
                s->menu_held = true;
            } else {
                s->drag = DRAG_CHEST;
                s->chest_pressed = t;
                s->drag_over = true;
                s->dirty = true;
            }
        }
        return;
    }

    /* Click to focus and raise (a window with a modal dialog: the
     * dialog, and its content and menu bar take no clicks). */
    raise_window(s, w);
    focus_window(s, w);
    if (blocker(s, w) && (h == UK_HIT_CLIENT || h == UK_HIT_MENUBAR))
        return;

    if (h == UK_HIT_CLIENT) {
        s->grab = w;
        if (s->hover != w) {
            if (s->hover)
                send_pointer(s, s->hover, UK_POINTER_LEAVE, 0);
            s->hover = w;
        }
        send_pointer(s, w, UK_POINTER_PRESS, button);
        return;
    }
    if (button != UK_BUTTON_LEFT)
        return;

    if (h == UK_HIT_MENUBAR) {
        int t = uk_menubar_title_at(&w->menus->menus[0], &s->fontset,
                                    menubar_band(s, w), s->pointer_x,
                                    s->pointer_y);
        if (t >= 0) {
            open_bar_menu(s, w, t, false);
            s->menu_held = true;
        }
        return;
    }
    if (h == UK_HIT_MENU) {
        /* The window menu opens on the press: drag to an item and
         * release, or click to leave it open. */
        open_window_menu(s, w, false);
        s->menu_held = true;
        s->menu_click_win = w;
        s->menu_click_ms = now_ms();
        return;
    }

    s->drag_win = w;
    s->drag_hit = h;
    s->drag_x = s->pointer_x;
    s->drag_y = s->pointer_y;
    s->drag_frame = uk_decor_frame(&s->chrome, client_box(w), mbar(s, w));
    int ex, ey;
    if (h == UK_HIT_TITLE) {
        if (!w->maximized) {
            s->drag = DRAG_MOVE;
            set_cursor(s, UK_CURSOR_MOVE);
        }
    } else if (uk_decor_resize_edges(h, &ex, &ey)) {
        if (drag_edges(s, w, h, &ex, &ey)) {
            s->drag = DRAG_RESIZE;
            s->outline = s->drag_frame;
            s->dirty = true;
        }
    } else {
        s->drag = DRAG_BUTTON;
        s->drag_over = true;
        s->dirty = true;
    }
}

static void pointer_release(uk_server *s, uint32_t button)
{
    s->buttons &= ~(1u << button);
    if (s->dialog) {
        if (button == UK_BUTTON_LEFT)
            dialog_pointer(s, false, true);
        return;
    }
    if (s->nmenus) {
        /* Pop-ups are usually dragged with the right button. */
        if (button == UK_BUTTON_LEFT || s->menu_source == MENU_POPUP)
            menu_release(s);
        return;
    }
    if (s->grab) {
        send_pointer(s, s->grab, UK_POINTER_RELEASE, button);
        if (s->buttons == 0) {
            s->grab = NULL;
            update_hover(s, false);
        }
        return;
    }
    if (button != UK_BUTTON_LEFT || s->drag == DRAG_NONE)
        return;

    uk_window *w = s->drag_win;
    int drag = s->drag;
    s->drag = DRAG_NONE;
    s->drag_win = NULL;
    s->dirty = true;
    if (drag == DRAG_CHEST) {
        if (s->drag_over)
            chest_act(s, uk_chest_top(s->chest)->items[s->chest_pressed].id);
        return;
    }
    if (drag == DRAG_RESIZE)
        configure_window(s, w, uk_decor_client(&s->chrome, s->outline, mbar(s, w)));
    else if (drag == DRAG_BUTTON && s->drag_over)
        activate_button(s, w, s->drag_hit);
    else if (drag == DRAG_TASK && s->drag_over)
        activate_task(s, w);
    update_hover(s, false);
}

static void on_input(void *ud, const uk_input_event *ev)
{
    uk_server *s = ud;
    switch (ev->type) {
    case UK_INPUT_QUIT:
        s->stop = true;
        break;
    case UK_INPUT_EXPOSE:
        /* The output lost its contents; draw the desktop again. */
        s->dirty = true;
        break;
    case UK_INPUT_POINTER_MOTION:
        s->pointer_x = ev->x;
        s->pointer_y = ev->y;
        pointer_motion(s);
        break;
    case UK_INPUT_POINTER_SCROLL:
        if (ev->x != s->pointer_x || ev->y != s->pointer_y) {
            s->pointer_x = ev->x;
            s->pointer_y = ev->y;
            pointer_motion(s);
        }
        pointer_scroll(s, ev->scroll_dx, ev->scroll_dy);
        break;
    case UK_INPUT_POINTER_BUTTON:
        if (ev->button < 1 || ev->button > 3)
            break;
        if (ev->x != s->pointer_x || ev->y != s->pointer_y) {
            s->pointer_x = ev->x;
            s->pointer_y = ev->y;
            pointer_motion(s);
        }
        if (ev->pressed)
            pointer_press(s, ev->button);
        else
            pointer_release(s, ev->button);
        break;
    case UK_INPUT_KEY: {
        s->mods = ev->mods;
        uint32_t k = ev->key & 0xFFu;
        uint8_t bit = (uint8_t)(1u << (k & 7));
        if (!ev->pressed && (s->eaten[k >> 3] & bit)) {
            s->eaten[k >> 3] &= (uint8_t)~bit; /* its press was used */
            break;
        }
        if (ev->pressed)
            tip_quiet(s);
        bool used = true;
        /* The dialog, keyboard Move/Size and open menus take the
         * keyboard. */
        if (s->dialog) {
            dialog_key(s, ev);
        } else if (s->kbd != KBD_NONE) {
            if (ev->pressed)
                kbd_key(s, ev);
        } else if (s->nmenus) {
            if (ev->pressed)
                menu_key(s, ev);
        } else if (global_key(s, ev)) {
            /* used */
        } else if (s->im_win && s->im->key(s->im, ev)) {
            /* with text input on, the input method sees keys first */
        } else {
            used = false;
            if (s->focus)
                send_key(s, s->focus, ev);
        }
        if (used && ev->pressed)
            s->eaten[k >> 3] |= bit;
        break;
    }
    case UK_INPUT_TEXT:
        if (!s->focus || s->nmenus || s->kbd != KBD_NONE || s->dialog)
            break;
        if (s->im_win && s->im->text(s->im, ev->text))
            break;
        send_text(s->focus, ev->text);
        break;
    }
}

/* ---- Loop -------------------------------------------------------------------- */

/* Keep the taskbar clock current; returns ms until the next minute. */
static int update_clock(uk_server *s)
{
    if (!s->cfg.show_clock)
        return -1;
    time_t t = time(NULL);
    long minute = (long)(t / 60);
    if (minute != s->clock_minute) {
        struct tm tm;
        s->clock_minute = minute;
        if (localtime_r(&t, &tm))
            strftime(s->clock_text, sizeof s->clock_text, "%H:%M", &tm);
        s->dirty = true;
    }
    return (int)(60 - t % 60) * 1000;
}

int uk_server_dispatch(uk_server *s, int timeout_ms)
{
    enum { FIXED = 3 };
    struct pollfd pfd[FIXED + 256 + UK_CHILDREN_MAX];
    uk_client *who[256];
    nfds_t n = 0;
    uint64_t now = now_ms();

    /* Deadlines shorten the wait. */
    if (s->dirty) {
        int64_t d = ((int64_t)s->next_frame_us - (int64_t)now_us() + 999) / 1000;
        if (d < 0)
            d = 0;
        if (timeout_ms < 0 || d < timeout_ms)
            timeout_ms = (int)d;
    }
    {
        int64_t d = (int64_t)(s->next_ping_ms - now);
        if (d < 0)
            d = 0;
        if (timeout_ms < 0 || d < timeout_ms)
            timeout_ms = (int)d;
    }
    if (s->tip_due_ms) {
        int64_t d = (int64_t)(s->tip_due_ms - now);
        if (d < 0)
            d = 0;
        if (timeout_ms < 0 || d < timeout_ms)
            timeout_ms = (int)d;
    }
    int clock_ms = update_clock(s);
    if (clock_ms >= 0 && (timeout_ms < 0 || clock_ms < timeout_ms))
        timeout_ms = clock_ms;
    int bpoll = s->backend->poll_ms(s->backend);
    if (bpoll >= 0 && (timeout_ms < 0 || bpoll < timeout_ms))
        timeout_ms = bpoll;
    /* Children are reaped when their process descriptors say they have
     * exited; one without is looked for at least once a second (no
     * SIGCHLD handler, so nothing of the server's is async). */
    if (children_looked_for(s) && (timeout_ms < 0 || timeout_ms > 1000))
        timeout_ms = 1000;

    pfd[n++] = (struct pollfd){ s->wake[0], POLLIN, 0 };
    pfd[n++] = (struct pollfd){ s->listen_fd, POLLIN, 0 };
    int bfd = s->backend->fd(s->backend);
    pfd[n++] = (struct pollfd){ bfd, POLLIN, 0 }; /* fd -1 is ignored */
    uint32_t nc = 0;
    for (uk_client *c = s->clients; c && nc < 256; c = c->next) {
        short ev = POLLIN;
        if (c->conn.out.len)
            ev |= POLLOUT;
        who[nc++] = c;
        pfd[n++] = (struct pollfd){ c->conn.fd, ev, 0 };
    }
    /* After the clients: only to wake; reap_children() looks. */
    for (uint32_t i = 0; i < s->nchildren; i++)
        if (s->child_fd[i] >= 0)
            pfd[n++] = (struct pollfd){ s->child_fd[i], POLLIN, 0 };

    int r = poll(pfd, n, timeout_ms);
    if (r < 0 && errno != EINTR) {
        logf_(s, "poll: %s", strerror(errno));
        return -1;
    }

    if (r > 0) {
        if (pfd[0].revents & POLLIN) {
            char buf[64];
            while (read(s->wake[0], buf, sizeof buf) > 0)
                ;
        }
        if (pfd[1].revents & POLLIN)
            accept_clients(s);
        if (bfd >= 0 && (pfd[2].revents & POLLIN) && bpoll < 0)
            s->backend->dispatch(s->backend);
        for (uint32_t i = 0; i < nc; i++) {
            short re = pfd[FIXED + i].revents;
            if (re & (POLLIN | POLLHUP | POLLERR))
                read_client(s, who[i]);
            if (re & POLLNVAL)
                who[i]->dead = true;
        }
    }

    /* Polled backends are serviced on every iteration. */
    if (bpoll >= 0)
        s->backend->dispatch(s->backend);

    now = now_ms();
    if (now >= s->next_ping_ms) {
        ping_clients(s, now);
        s->next_ping_ms = now + s->cfg.ping_interval_ms;
    }
    reap_clients(s);
    if (s->tip_due_ms && now >= s->tip_due_ms)
        tip_show(s);
    if (s->dirty && now_us() >= s->next_frame_us)
        produce_frame(s, now);
    /* Focus falls to the topmost visible window when the focused one
     * goes away or is minimized. */
    if (!s->focus) {
        for (uint32_t i = s->nstack; i-- > 0;)
            if (!hidden(s->stack[i])) {
                focus_window(s, s->stack[i]);
                break;
            }
    }
    for (uk_client *c = s->clients; c; c = c->next)
        flush_client(c);
    reap_clients(s);
    if (s->nchildren)
        reap_children(s);
    return 0;
}

int uk_server_run(uk_server *s)
{
    while (!s->stop)
        if (uk_server_dispatch(s, -1) < 0)
            return -1;
    return 0;
}

void uk_server_stop(uk_server *s)
{
    s->stop = true;
    char c = 1;
    ssize_t w = write(s->wake[1], &c, 1);
    (void)w;
}

uk_backend *uk_server_backend(uk_server *s) { return s->backend; }

const uk_surface *uk_server_last_frame(uk_server *s) { return &s->render; }

/* ---- Setup ---------------------------------------------------------------------- */

static int make_pipe(int p[2])
{
    if (pipe(p) < 0)
        return -1;
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(p[i], F_GETFL);
        if (fl < 0 || fcntl(p[i], F_SETFL, fl | O_NONBLOCK) < 0 ||
            fcntl(p[i], F_SETFD, FD_CLOEXEC) < 0)
            return -1;
    }
    return 0;
}

/* ---- Fonts ----------------------------------------------------------------- */

static const uk_font *load_font(uk_server *s, const char *path)
{
    for (uint32_t i = 0; i < s->nloaded; i++)
        if (!strcmp(s->loaded_path[i], path))
            return s->loaded[i];
    uk_font *f = uk_font_load_file(path);
    if (!f) {
        logf_(s, "cannot load font %s", path);
        return NULL;
    }
    s->loaded[s->nloaded] = f;
    s->loaded_path[s->nloaded++] = path;
    return f;
}

static int cmp_size(const void *a, const void *b)
{
    uint32_t x = ((const uk_font_size_config *)a)->px;
    uint32_t y = ((const uk_font_size_config *)b)->px;
    return x < y ? -1 : x > y;
}

/* Check the size table (making one of the shorthand if need be), sort it,
 * load every font once, and pick the default size (the chrome's too). */
static int load_sizes(uk_server *s)
{
    uk_server_config *c = &s->cfg;
    if (c->size_count == 0) {
        uk_font_size_config *z = &c->sizes[0];
        memset(z, 0, sizeof *z);
        z->px = c->default_px ? c->default_px : UK_CHROME_PX;
        z->font_count = c->font_count;
        memcpy(z->font_paths, c->font_paths, sizeof z->font_paths);
        z->bold_font_count = c->bold_font_count;
        memcpy(z->bold_font_paths, c->bold_font_paths,
               sizeof z->bold_font_paths);
        c->size_count = 1;
    }
    if (c->size_count > UK_FONT_SIZES_MAX) {
        logf_(s, "too many font sizes");
        return -1;
    }
    qsort(c->sizes, c->size_count, sizeof c->sizes[0], cmp_size);
    for (uint32_t i = 0; i < c->size_count; i++) {
        uk_font_size_config *z = &c->sizes[i];
        if (z->px == 0 || z->px > UK_FONT_PX_MAX ||
            (i > 0 && z->px == c->sizes[i - 1].px)) {
            logf_(s, "bad or repeated font size %u", z->px);
            return -1;
        }
        /* No fonts at all is allowed: text is then drawn as boxes. */
        if (z->font_count > UK_FONTSET_MAX ||
            z->bold_font_count > UK_FONTSET_MAX) {
            logf_(s, "font size %u: at most %d fonts per face", z->px,
                  UK_FONTSET_MAX);
            return -1;
        }
        uk_fontset *reg = &s->sizes[i].regular;
        const uk_font *bold[UK_FONTSET_MAX];
        for (uint32_t k = 0; k < z->font_count; k++)
            if (!(reg->fonts[reg->count++] = load_font(s, z->font_paths[k])))
                return -1;
        for (uint32_t k = 0; k < z->bold_font_count; k++)
            if (!(bold[k] = load_font(s, z->bold_font_paths[k])))
                return -1;
        uk_fontset_bold(&s->sizes[i].bold, bold, z->bold_font_count, reg);
    }

    uint32_t def = 0;
    bool found = c->default_px == 0;
    for (uint32_t i = 0; i < c->size_count; i++) {
        if (c->sizes[i].px == UK_CHROME_PX && c->default_px == 0)
            def = i;
        if (c->sizes[i].px == c->default_px) {
            def = i;
            found = true;
        }
    }
    if (!found) {
        logf_(s, "no fonts for the default size %u", c->default_px);
        return -1;
    }
    s->def_size = def;
    c->default_px = c->sizes[def].px;
    s->dl_fontset = s->sizes[def].regular;
    s->dl_boldset = s->sizes[def].bold;
    /* The server's own UI follows the default size too. */
    s->fontset = s->sizes[def].regular;
    s->boldset = s->sizes[def].bold;
    s->chrome = uk_chrome_for(&s->fontset);

    if (c->mono_font_count > UK_FONTSET_MAX) {
        logf_(s, "at most %d monospace fonts", UK_FONTSET_MAX);
        return -1;
    }
    s->mono = (uk_fontset){ { NULL }, 0, false };
    for (uint32_t k = 0; k < c->mono_font_count; k++)
        if (!(s->mono.fonts[s->mono.count++] =
                  load_font(s, c->mono_font_paths[k])))
            return -1;
    if (!c->mono_font_count)
        s->mono = s->sizes[def].regular;
    s->mono_bold = s->mono;
    s->mono_bold.embolden = true;
    return 0;
}

uk_server *uk_server_create(const uk_server_config *cfg, uk_backend *backend)
{
    uk_server *s = calloc(1, sizeof *s);
    if (!s) {
        if (backend)
            backend->destroy(backend);
        return NULL;
    }
    s->cfg = *cfg;
    s->backend = backend;
    s->listen_fd = s->lock_fd = s->wake[0] = s->wake[1] = -1;
    if (!s->cfg.frame_interval_us)
        s->cfg.frame_interval_us = 16667;
    if (!s->cfg.ping_interval_ms)
        s->cfg.ping_interval_ms = 5000;
    if (!s->cfg.max_clients)
        s->cfg.max_clients = 64;
    if (s->cfg.max_clients > 256)
        s->cfg.max_clients = 256;
    if (!s->cfg.max_windows_per_client)
        s->cfg.max_windows_per_client = 64;
    if (!s->cfg.cost_factor)
        s->cfg.cost_factor = 16;
    if (!s->cfg.tooltip_delay_ms)
        s->cfg.tooltip_delay_ms = 600;
    s->tip_index = -1;
    if (!backend) {
        logf_(s, "no backend");
        goto fail;
    }

    if (load_sizes(s) < 0)
        goto fail;

    s->render.width = backend->width;
    s->render.height = backend->height;
    s->render.stride = backend->width;
    s->render.px = calloc((size_t)backend->width * (size_t)backend->height,
                          sizeof(uint32_t));
    if (!s->render.px)
        goto fail;

    backend->sink = on_input;
    backend->sink_ud = s;

    uk_im_sink sink = { s, im_commit, im_preedit };
    s->im = (s->cfg.im_create ? s->cfg.im_create : uk_im_passthrough_create)(&sink);
    if (!s->im)
        goto fail;

    s->clock_minute = -1;
    s->limits = uk_dl_default_limits();
    s->limits.area_w = backend->width;
    s->limits.area_h = backend->height;
    for (uint32_t i = 0; i < s->cfg.size_count; i++)
        s->size_px[i] = s->cfg.sizes[i].px;
    s->limits.font_sizes = s->size_px;
    s->limits.font_size_count = s->cfg.size_count;
    s->limits.default_px = s->cfg.default_px;
    s->limits.max_cost = (uint64_t)s->cfg.cost_factor *
                         (uint64_t)backend->width * (uint64_t)backend->height;

    if (!cfg->socket_path ||
        snprintf(s->socket_path, sizeof s->socket_path, "%s",
                 cfg->socket_path) >= (int)sizeof s->socket_path) {
        logf_(s, "bad socket path");
        goto fail;
    }
    s->cfg.socket_path = s->socket_path;
    if (make_pipe(s->wake) < 0)
        goto fail;
    s->listen_fd = uk_transport_listen(s->socket_path, &s->lock_fd);
    if (s->listen_fd < 0) {
        logf_(s, "cannot listen on %s: %s", s->socket_path, strerror(errno));
        goto fail;
    }

    s->start_ms = now_ms();
    s->next_frame_us = now_us();
    s->next_ping_ms = s->start_ms + s->cfg.ping_interval_ms;
    s->dirty = true;
    logf_(s, "listening on %s (%dx%d, %s backend)", s->socket_path,
          backend->width, backend->height, backend->name);
    uk_server_reload_chest(s);
    if (!s->chest) {
        logf_(s, "out of memory");
        goto fail;
    }
    for (uint32_t i = 0; i < s->cfg.exec_count; i++)
        uk_server_spawn(s, s->cfg.exec_commands[i]);
    return s;

fail:
    uk_server_destroy(s);
    return NULL;
}

static void chest_log(void *ud, const char *source, uint32_t line,
                      bool error, const char *msg)
{
    const uk_server *s = ud;
    if (line)
        logf_(s, "%s:%u: %s: %s", source, line, error ? "error" : "warning",
              msg);
    else
        logf_(s, "%s: %s: %s", source, error ? "error" : "warning", msg);
}

void uk_server_reload_chest(uk_server *s)
{
    /* Open toolchest menus point into the menus being replaced. */
    if (s->nmenus && s->menu_source == MENU_CHEST)
        menus_close(s);
    if (s->drag == DRAG_CHEST)
        s->drag = DRAG_NONE;
    s->dirty = true;
    s->chest = uk_chest_load(s->cfg.chestrc_path, s->cfg.chestrc_system,
                             s->chest, chest_log, s);
    if (s->chest)
        logf_(s, "toolchest from %s", uk_chest_source(s->chest));
}

const uk_chest *uk_server_chest(uk_server *s) { return s->chest; }

void uk_server_destroy(uk_server *s)
{
    if (!s)
        return;
    while (s->clients) {
        uk_client *c = s->clients;
        s->clients = c->next;
        client_free(s, c);
    }
    for (uint32_t i = 0; i < s->nchildren; i++)
        if (s->child_fd[i] >= 0)
            close(s->child_fd[i]);
    if (s->listen_fd >= 0) {
        close(s->listen_fd);
        unlink(s->socket_path);
    }
    if (s->lock_fd >= 0)
        close(s->lock_fd);
    for (int i = 0; i < 2; i++)
        if (s->wake[i] >= 0)
            close(s->wake[i]);
    for (uint32_t i = 0; i < s->nloaded; i++)
        uk_font_free(s->loaded[i]);
    free(s->stack);
    free(s->tasks);
    free(s->task_items);
    free(s->clipboard);
    uk_chest_free(s->chest);
    if (s->im)
        s->im->destroy(s->im);
    free(s->render.px);
    if (s->backend)
        s->backend->destroy(s->backend);
    free(s);
}
