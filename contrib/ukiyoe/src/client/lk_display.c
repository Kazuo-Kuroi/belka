/* SPDX-License-Identifier: MIT */
/*
 * lk_display.c - client side of the Ukiyo-e protocol.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include "ukiyoe/lk_display.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../common/uk_conn.h"
#include "../common/uk_font.h"
#include "../common/uk_proto.h"
#include "../common/uk_text.h"
#include "../common/uk_transport.h"
#include "../common/uk_utf8.h"

#define CONNECT_TIMEOUT_MS 10000
#define OUT_SOFT_LIMIT     (1u << 20)

struct lk_window {
    lk_display *d;
    lk_window  *next;
    lk_window  *parent;
    bool        dead;         /* parent destroyed; server dropped it too */
    uint32_t    id;
    int32_t     w, h;
    void       *user;
};

typedef struct {
    uint32_t   px;
    int        line_height;   /* as the server says; offline, measured */
    char      *paths[UK_FONTSET_MAX];
    uint32_t   npaths;
    char      *bold_paths[UK_FONTSET_MAX];
    uint32_t   nbold;
    uk_fontset regular;
    uk_fontset bold;          /* bold fonts, then regular */
    int        state;         /* 0 not loaded, 1 loaded, -1 failed */
} lk_size;

struct lk_display {
    uk_conn    conn;
    int        err;           /* sticky LK_EIO / LK_EPROTO */
    uint16_t   minor;         /* the server's protocol minor version */
    uint32_t   serial;
    uint32_t   next_window;
    uint32_t   next_bitmap;
    lk_window *windows;

    bool       welcomed;
    uint32_t   client_id;
    int32_t    screen_w, screen_h;
    uint32_t   max_list_bytes;
    int        line_height;

    /* The font sizes the server draws with, smallest first, for measuring
     * text the same way. A size's fonts are loaded when first used. */
    lk_size    sizes[UK_FONT_SIZES_MAX];
    uint32_t   nsizes;
    uint32_t   def_size;      /* index of the default size */
    /* The monospace chain (since 0.15; offline, always): none stands for
     * the default size's regular chain. Loaded when first used. */
    bool       has_mono;
    int        mono_line_height; /* as the server says; offline, measured */
    char      *mono_paths[UK_FONTSET_MAX];
    uint32_t   nmono;
    uk_fontset mono;
    int        mono_state;    /* 0 not loaded, 1 loaded, -1 failed */
    /* Every font file loaded, once each, whatever sizes use it. */
    char      *loaded_path[(UK_FONT_SIZES_MAX * 2 + 1) * UK_FONTSET_MAX];
    uk_font   *loaded[(UK_FONT_SIZES_MAX * 2 + 1) * UK_FONTSET_MAX];
    uint32_t   nloaded;

    /* Reply tracking for blocking calls. */
    uint32_t   wait_serial;
    int        wait_result;   /* 0 pending, 1 ok, -1 refused */

    lk_event  *queue;
    size_t     qhead, qlen, qcap;

    /* Clipboard reply being waited for. */
    uint32_t   clip_serial;
    int        clip_state;    /* 0 pending, 1 ok, -1 denied */
    char      *clip_text;
    size_t     clip_len;
};

static void free_size(lk_size *z)
{
    for (uint32_t i = 0; i < z->npaths; i++)
        free(z->paths[i]);
    for (uint32_t i = 0; i < z->nbold; i++)
        free(z->bold_paths[i]);
    z->npaths = z->nbold = 0;
}

static int get_chain(uk_rd *r, char **paths, uint32_t *n)
{
    uint32_t count = uk_rd_get_u32(r);
    if (count > UK_FONTSET_MAX)
        r->err = 1;
    for (uint32_t i = 0; i < count && !r->err; i++) {
        const char *s;
        uint32_t len;
        uk_rd_get_string(r, &s, &len, UK_STRING_MAX);
        if (r->err)
            break;
        char *path = malloc(len + 1u);
        if (!path)
            return LK_ENOMEM;
        memcpy(path, s, len);
        path[len] = '\0';
        paths[(*n)++] = path;
    }
    return LK_OK;
}

/* A size's regular chain, then (if has_bold) its bold chain. */
static int get_chains(uk_rd *r, lk_size *z, bool has_bold)
{
    int e = get_chain(r, z->paths, &z->npaths);
    if (!e && has_bold && r->off < r->len)
        e = get_chain(r, z->bold_paths, &z->nbold);
    if (e)
        free_size(z);
    return e;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint32_t next_serial(lk_display *d)
{
    if (++d->serial == 0)
        d->serial = 1;
    return d->serial;
}

static int fail(lk_display *d, int e)
{
    if (!d->err)
        d->err = e;
    return d->err;
}

static lk_window *find_window(lk_display *d, uint32_t id)
{
    for (lk_window *w = d->windows; w; w = w->next)
        if (w->id == id && !w->dead)
            return w;
    return NULL;
}

/* ---- Event queue --------------------------------------------------------------- */

static bool push_event(lk_display *d, const lk_event *ev)
{
    if (d->qhead + d->qlen == d->qcap) {
        if (d->qhead > 0) {
            memmove(d->queue, d->queue + d->qhead, d->qlen * sizeof *ev);
            d->qhead = 0;
        } else {
            size_t cap = d->qcap ? d->qcap * 2 : 32;
            lk_event *q = realloc(d->queue, cap * sizeof *q);
            if (!q)
                return false;
            d->queue = q;
            d->qcap = cap;
        }
    }
    d->queue[d->qhead + d->qlen++] = *ev;
    return true;
}

/* Remove queued events for a window that no longer exists. */
static void purge_window(lk_display *d, const lk_window *w)
{
    size_t k = 0;
    for (size_t i = 0; i < d->qlen; i++) {
        lk_event *e = &d->queue[d->qhead + i];
        if (e->window == w) {
            if (e->type != LK_EVENT_ERROR)
                continue;
            e->window = NULL;
        }
        d->queue[d->qhead + k++] = *e;
    }
    d->qlen = k;
}

/* ---- Incoming ---------------------------------------------------------------- */

static void reply_seen(lk_display *d, uint32_t serial, int result)
{
    if (d->wait_serial && serial == d->wait_serial && !d->wait_result)
        d->wait_result = result;
}

static int handle_event(lk_display *d, const uk_msg *m)
{
    uk_rd r;
    lk_event ev;
    uk_rd_init(&r, m->payload, m->payload_len);
    memset(&ev, 0, sizeof ev);
    ev.serial = m->serial;

    if (m->nfds) {
        for (unsigned i = 0; i < m->nfds; i++)
            close(m->fds[i]);
        return fail(d, LK_EPROTO);
    }

    switch (m->opcode) {
    case UK_EV_WELCOME: {
        uint16_t major = uk_rd_get_u16(&r);
        uint16_t minor = uk_rd_get_u16(&r);
        d->minor = minor;
        d->client_id = uk_rd_get_u32(&r);
        d->screen_w = uk_rd_get_i32(&r);
        d->screen_h = uk_rd_get_i32(&r);
        d->max_list_bytes = uk_rd_get_u32(&r);
        uk_rd_get_u32(&r); /* max_list_cmds */
        d->line_height = (int)uk_rd_get_u32(&r);
        if (d->welcomed)
            return fail(d, LK_EPROTO);
        /* The default size's chains (the bold one since 0.11). */
        lk_size legacy;
        memset(&legacy, 0, sizeof legacy);
        legacy.px = LK_FONT_SIZE_FALLBACK;
        legacy.line_height = d->line_height;
        int e = get_chains(&r, &legacy, minor >= 11);
        if (e)
            return fail(d, e);
        /* Since 0.13: every size. Fields a newer minor version adds after
         * them are ignored. */
        if (minor >= 13 && !r.err) {
            free_size(&legacy);
            uint32_t def_px = uk_rd_get_u32(&r);
            uint32_t n = uk_rd_get_u32(&r);
            if (n == 0 || n > UK_FONT_SIZES_MAX)
                r.err = 1;
            bool have_def = false;
            for (uint32_t i = 0; i < n && !r.err; i++) {
                lk_size *z = &d->sizes[d->nsizes++];
                z->px = uk_rd_get_u32(&r);
                z->line_height = (int)uk_rd_get_u32(&r);
                if ((e = get_chains(&r, z, true)))
                    return fail(d, e);
                if (z->px == 0 || z->px > UK_FONT_PX_MAX ||
                    (i > 0 && z->px <= d->sizes[i - 1].px))
                    r.err = 1;
                if (z->px == def_px) {
                    d->def_size = i;
                    have_def = true;
                }
            }
            if (!have_def)
                r.err = 1;
            /* Since 0.15: the monospace chain. */
            if (minor >= 15 && !r.err) {
                d->mono_line_height = (int)uk_rd_get_u32(&r);
                if ((e = get_chain(&r, d->mono_paths, &d->nmono)))
                    return fail(d, e);
                d->has_mono = !r.err;
            }
        } else {
            d->sizes[0] = legacy;
            d->nsizes = 1;
        }
        if (r.err || major != UK_PROTO_MAJOR)
            return fail(d, LK_EPROTO);
        d->welcomed = true;
        return LK_OK;
    }
    case UK_EV_CONFIGURE: {
        uint32_t id = uk_rd_get_u32(&r);
        ev.width = uk_rd_get_i32(&r);
        ev.height = uk_rd_get_i32(&r);
        if (!uk_rd_done(&r) || ev.width <= 0 || ev.height <= 0)
            return fail(d, LK_EPROTO);
        ev.type = LK_EVENT_CONFIGURE;
        ev.window = find_window(d, id);
        reply_seen(d, m->serial, 1);
        if (!ev.window)
            return LK_OK; /* destroyed meanwhile */
        ev.window->w = ev.width;
        ev.window->h = ev.height;
        break;
    }
    case UK_EV_ERROR: {
        ev.type = LK_EVENT_ERROR;
        ev.error_request = uk_rd_get_u32(&r);
        ev.error_code = uk_rd_get_u32(&r);
        ev.error_detail = uk_rd_get_u32(&r);
        uint32_t id = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        ev.window = find_window(d, id);
        reply_seen(d, m->serial, -1);
        break;
    }
    case UK_EV_CLOSE_REQUEST:
    case UK_EV_FRAME_DONE:
    case UK_EV_FOCUS: {
        uint32_t id = uk_rd_get_u32(&r);
        uint32_t v = 0;
        if (m->opcode != UK_EV_CLOSE_REQUEST)
            v = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        if (m->opcode == UK_EV_CLOSE_REQUEST) {
            ev.type = LK_EVENT_CLOSE_REQUEST;
        } else if (m->opcode == UK_EV_FRAME_DONE) {
            ev.type = LK_EVENT_FRAME_DONE;
            ev.time_ms = v;
        } else {
            ev.type = LK_EVENT_FOCUS;
            ev.focused = v != 0;
        }
        break;
    }
    case UK_EV_POINTER: {
        uint32_t id = uk_rd_get_u32(&r);
        ev.pointer = uk_rd_get_u32(&r);
        ev.x = uk_rd_get_i32(&r);
        ev.y = uk_rd_get_i32(&r);
        ev.button = uk_rd_get_u32(&r);
        ev.mods = uk_rd_get_u32(&r);
        ev.time_ms = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r) || ev.pointer < UK_POINTER_MOTION ||
            ev.pointer > UK_POINTER_LEAVE || ev.button > 3)
            return fail(d, LK_EPROTO);
        ev.type = LK_EVENT_POINTER;
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        break;
    }
    case UK_EV_KEY: {
        uint32_t id = uk_rd_get_u32(&r);
        ev.key = uk_rd_get_u32(&r);
        ev.mods = uk_rd_get_u32(&r);
        ev.pressed = uk_rd_get_u32(&r) != 0;
        ev.time_ms = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        ev.type = LK_EVENT_KEY;
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        break;
    }
    case UK_EV_TEXT: {
        uint32_t id = uk_rd_get_u32(&r);
        const char *t;
        uint32_t n;
        uk_rd_get_string(&r, &t, &n, UK_TEXT_EVENT_MAX);
        if (!uk_rd_done(&r) || n >= sizeof ev.text)
            return fail(d, LK_EPROTO);
        memcpy(ev.text, t, n);
        ev.text[n] = '\0';
        ev.type = LK_EVENT_TEXT;
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        break;
    }
    case UK_EV_STATE: {
        uint32_t id = uk_rd_get_u32(&r);
        ev.state = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        ev.type = LK_EVENT_STATE;
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        break;
    }
    case UK_EV_MENU_SELECT: {
        uint32_t id = uk_rd_get_u32(&r);
        ev.menu_id = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        ev.type = LK_EVENT_MENU;
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        break;
    }
    case UK_EV_CLIPBOARD: {
        uk_rd_get_u32(&r); /* window */
        uint32_t status = uk_rd_get_u32(&r);
        const char *t;
        uint32_t n;
        uk_rd_get_string(&r, &t, &n, UK_CLIPBOARD_MAX);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        if (m->serial != d->clip_serial || d->clip_state)
            return LK_OK; /* nobody is waiting for it */
        if (status != UK_CLIP_OK) {
            d->clip_state = -1;
            return LK_OK;
        }
        free(d->clip_text);
        d->clip_text = malloc(n + 1u);
        if (!d->clip_text)
            return fail(d, LK_ENOMEM);
        memcpy(d->clip_text, t, n);
        d->clip_text[n] = '\0';
        d->clip_len = n;
        d->clip_state = 1;
        return LK_OK;
    }
    case UK_EV_PREEDIT: {
        uint32_t id = uk_rd_get_u32(&r);
        const char *t;
        uint32_t n;
        uk_rd_get_string(&r, &t, &n, UK_PREEDIT_MAX);
        ev.cursor = uk_rd_get_i32(&r);
        if (!uk_rd_done(&r) || n >= sizeof ev.text || ev.cursor < -1 ||
            ev.cursor > (int32_t)n)
            return fail(d, LK_EPROTO);
        memcpy(ev.text, t, n);
        ev.text[n] = '\0';
        ev.type = LK_EVENT_PREEDIT;
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        break;
    }
    case UK_EV_SCROLL: {
        uint32_t id = uk_rd_get_u32(&r);
        ev.x = uk_rd_get_i32(&r);
        ev.y = uk_rd_get_i32(&r);
        ev.scroll_x = uk_rd_get_i32(&r);
        ev.scroll_y = uk_rd_get_i32(&r);
        ev.mods = uk_rd_get_u32(&r);
        ev.time_ms = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        ev.type = LK_EVENT_POINTER;
        ev.pointer = LK_POINTER_SCROLL;
        ev.window = find_window(d, id);
        if (!ev.window)
            return LK_OK;
        break;
    }
    case UK_EV_PING: {
        uint32_t token = uk_rd_get_u32(&r);
        if (!uk_rd_done(&r))
            return fail(d, LK_EPROTO);
        size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_PONG, next_serial(d));
        uk_buf_put_u32(&d->conn.out, token);
        uk_conn_end_msg(&d->conn, s);
        return LK_OK;
    }
    default:
        /* Events from a newer minor version are ignored. */
        return LK_OK;
    }
    if (!push_event(d, &ev))
        return fail(d, LK_ENOMEM);
    return LK_OK;
}

/* Wait up to timeout_ms for input and process every complete message.
 * Returns LK_OK (possibly with nothing new), or an error. */
static int pump(lk_display *d, int timeout_ms)
{
    if (d->err)
        return d->err;
    struct pollfd p = { d->conn.fd, POLLIN, 0 };
    if (d->conn.out.len)
        p.events |= POLLOUT;
    int r = poll(&p, 1, timeout_ms);
    if (r < 0)
        return errno == EINTR ? LK_OK : fail(d, LK_EIO);
    if (p.revents & POLLOUT) {
        if (uk_conn_flush(&d->conn) < 0)
            return fail(d, LK_EIO);
    }
    if (!(p.revents & (POLLIN | POLLHUP | POLLERR)))
        return LK_OK;
    for (;;) {
        long n = uk_conn_read(&d->conn);
        if (n == -2)
            break;
        if (n <= 0)
            return fail(d, LK_EIO);
        uk_msg m;
        int k;
        while ((k = uk_conn_next(&d->conn, &m)) == 1) {
            int e = handle_event(d, &m);
            uk_conn_consume(&d->conn, &m);
            if (e)
                return e;
        }
        if (k < 0)
            return fail(d, LK_EPROTO);
    }
    /* Pongs queued above go out now. */
    if (d->conn.out.len && uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

static int flush_blocking(lk_display *d)
{
    while (!d->err && d->conn.out.len) {
        int f = uk_conn_flush(&d->conn);
        if (f < 0)
            return fail(d, LK_EIO);
        if (f == 0) {
            int e = pump(d, -1);
            if (e)
                return e;
        }
    }
    return d->err;
}

/* Block until the reply to `serial` arrives or the timeout passes. */
static int wait_reply(lk_display *d, uint32_t serial, int timeout_ms)
{
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    d->wait_serial = serial;
    d->wait_result = 0;
    int e = flush_blocking(d);
    while (!e && !d->wait_result) {
        uint64_t now = now_ms();
        if (now >= end) {
            e = LK_EIO;
            break;
        }
        e = pump(d, (int)(end - now));
    }
    d->wait_serial = 0;
    if (e)
        return e;
    return d->wait_result > 0 ? LK_OK : LK_EREFUSED;
}

/* ---- Public API ------------------------------------------------------------------ */

lk_display *lk_connect(const char *name, const char *app_name)
{
    char path[256];
    if (uk_transport_path(name, path, sizeof path) < 0)
        return NULL;
    int fd = uk_transport_connect(path);
    if (fd < 0)
        return NULL;
    lk_display *d = calloc(1, sizeof *d);
    if (!d) {
        close(fd);
        return NULL;
    }
    uk_conn_init(&d->conn, fd, UK_EVENT_MAX);

    const char *an = app_name ? app_name : "";
    size_t alen = strnlen(an, UK_STRING_MAX);
    uint32_t serial = next_serial(d);
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_HELLO, serial);
    uk_buf_put_u16(&d->conn.out, UK_PROTO_MAJOR);
    uk_buf_put_u16(&d->conn.out, UK_PROTO_MINOR);
    uk_buf_put_string(&d->conn.out, an, alen);
    uk_conn_end_msg(&d->conn, s);

    uint64_t end = now_ms() + CONNECT_TIMEOUT_MS;
    int e = flush_blocking(d);
    while (!e && !d->welcomed) {
        uint64_t now = now_ms();
        if (now >= end) {
            e = LK_EIO;
            break;
        }
        e = pump(d, (int)(end - now));
    }
    if (e) {
        lk_disconnect(d);
        return NULL;
    }
    return d;
}

void lk_disconnect(lk_display *d)
{
    if (!d)
        return;
    while (d->windows) {
        lk_window *w = d->windows;
        d->windows = w->next;
        free(w);
    }
    uk_conn_close(&d->conn);
    free(d->queue);
    free(d->clip_text);
    for (uint32_t i = 0; i < d->nsizes; i++)
        free_size(&d->sizes[i]);
    for (uint32_t i = 0; i < d->nmono; i++)
        free(d->mono_paths[i]);
    for (uint32_t i = 0; i < d->nloaded; i++) {
        free(d->loaded_path[i]);
        uk_font_free(d->loaded[i]);
    }
    free(d);
}

static const uk_font *load_font(lk_display *d, const char *path)
{
    for (uint32_t i = 0; i < d->nloaded; i++)
        if (!strcmp(d->loaded_path[i], path))
            return d->loaded[i];
    if (d->nloaded >= sizeof d->loaded / sizeof d->loaded[0])
        return NULL;
    char *copy = strdup(path);
    uk_font *f = copy ? uk_font_load_file(path) : NULL;
    if (!f) {
        free(copy);
        return NULL;
    }
    d->loaded_path[d->nloaded] = copy;
    d->loaded[d->nloaded++] = f;
    return f;
}

/* The size named px with its fonts loaded, or NULL. */
static lk_size *use_size(lk_display *d, uint32_t px)
{
    lk_size *z = NULL;
    for (uint32_t i = 0; i < d->nsizes; i++)
        if (d->sizes[i].px == px)
            z = &d->sizes[i];
    if (!z || z->state < 0)
        return NULL;
    if (z->state == 0) {
        const uk_font *bold[UK_FONTSET_MAX];
        z->state = -1;
        z->regular.count = 0;
        for (uint32_t i = 0; i < z->npaths; i++)
            if (!(z->regular.fonts[z->regular.count++] =
                      load_font(d, z->paths[i])))
                return NULL;
        for (uint32_t i = 0; i < z->nbold; i++)
            if (!(bold[i] = load_font(d, z->bold_paths[i])))
                return NULL;
        uk_fontset_bold(&z->bold, bold, z->nbold, &z->regular);
        z->state = 1;
    }
    return z;
}

/* The monospace chain loaded, or NULL. */
static const uk_fontset *use_mono(lk_display *d)
{
    if (!d->has_mono)
        return NULL;
    if (!d->nmono) {
        lk_size *z = use_size(d, lk_default_font_size(d));
        return z ? &z->regular : NULL;
    }
    if (d->mono_state == 0) {
        d->mono_state = -1;
        d->mono.count = 0;
        for (uint32_t i = 0; i < d->nmono; i++)
            if (!(d->mono.fonts[d->mono.count++] =
                      load_font(d, d->mono_paths[i])))
                return NULL;
        d->mono_state = 1;
    }
    return d->mono_state > 0 ? &d->mono : NULL;
}

int lk_mono_cell(lk_display *d, int32_t *w, int32_t *h)
{
    const uk_fontset *fs = d ? use_mono(d) : NULL;
    if (!fs)
        return -1;
    if (d->mono_line_height <= 0)
        d->mono_line_height = uk_text_line_height(fs);
    int64_t cw = uk_text_layout(fs, (const uint8_t *)"M", 1, 0, 0, NULL,
                                NULL);
    if (cw <= 0)
        return -1;
    if (w)
        *w = (int32_t)cw;
    if (h)
        *h = d->mono_line_height;
    return 0;
}

int lk_display_offline_mono(lk_display *d, const char *const *paths,
                            uint32_t n)
{
    if (!d || d->conn.fd >= 0 || n > UK_FONTSET_MAX || (n && !paths))
        return LK_EINVAL;
    for (uint32_t i = 0; i < d->nmono; i++)
        free(d->mono_paths[i]);
    d->nmono = 0;
    d->mono_state = 0;
    d->mono_line_height = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!paths[i] || !(d->mono_paths[d->nmono++] = strdup(paths[i])))
            return LK_ENOMEM;
    return use_mono(d) ? LK_OK : LK_EIO;
}

int32_t lk_text_width(lk_display *d, const char *utf8, size_t len)
{
    return lk_text_width_face(d, LK_FACE_REGULAR, utf8, len);
}

int32_t lk_text_width_face(lk_display *d, uint32_t face, const char *utf8,
                           size_t len)
{
    return lk_text_width_sized(d, face, lk_default_font_size(d), utf8, len);
}

int32_t lk_text_width_sized(lk_display *d, uint32_t face, uint32_t px,
                            const char *utf8, size_t len)
{
    if (!utf8 || len > LK_TEXT_MAX || face > LK_FACE_MONO_BOLD)
        return -1;
    if (face >= LK_FACE_MONO) {
        const uk_fontset *fs = use_mono(d);
        return fs ? (int32_t)uk_text_layout(fs, (const uint8_t *)utf8,
                                            (uint32_t)len, 0, 0, NULL, NULL)
                  : -1;
    }
    lk_size *z = use_size(d, px);
    if (!z)
        return -1;
    return (int32_t)uk_text_layout(face == LK_FACE_BOLD ? &z->bold
                                                        : &z->regular,
                                   (const uint8_t *)utf8, (uint32_t)len, 0,
                                   0, NULL, NULL);
}

int lk_font_sizes(const lk_display *d, uint32_t *px, int max)
{
    for (int i = 0; i < (int)d->nsizes && i < max; i++)
        px[i] = d->sizes[i].px;
    return (int)d->nsizes;
}

uint32_t lk_default_font_size(const lk_display *d)
{
    return d->nsizes ? d->sizes[d->def_size].px : 0;
}

int lk_line_height_sized(lk_display *d, uint32_t px)
{
    for (uint32_t i = 0; i < d->nsizes; i++) {
        lk_size *z = &d->sizes[i];
        if (z->px != px)
            continue;
        /* Offline, measured from the fonts when first asked. */
        if (z->line_height <= 0 && use_size(d, px))
            z->line_height = uk_text_line_height(&z->regular);
        return z->line_height > 0 ? z->line_height : -1;
    }
    return -1;
}

int lk_display_fd(const lk_display *d) { return d->conn.fd; }

void lk_screen_size(const lk_display *d, int32_t *w, int32_t *h)
{
    if (w)
        *w = d->screen_w;
    if (h)
        *h = d->screen_h;
}

int lk_line_height(const lk_display *d) { return d->line_height; }

int lk_flush(lk_display *d) { return flush_blocking(d); }

lk_window *lk_window_create(lk_display *d, int32_t width, int32_t height,
                            const char *title, lk_window *parent)
{
    if (d->err || width <= 0 || height <= 0 ||
        (parent && (parent->d != d || parent->dead || parent->parent)))
        return NULL;
    const char *t = title ? title : "";
    size_t tlen = strlen(t);
    if (tlen > UK_STRING_MAX)
        return NULL;

    lk_window *w = calloc(1, sizeof *w);
    if (!w)
        return NULL;
    w->d = d;
    w->parent = parent;
    if (++d->next_window == 0)
        ++d->next_window;
    w->id = d->next_window;
    w->w = width;
    w->h = height;
    w->next = d->windows;
    d->windows = w;

    uint32_t serial = next_serial(d);
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_CREATE_WINDOW, serial);
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_u32(&d->conn.out, parent ? parent->id : 0);
    uk_buf_put_i32(&d->conn.out, width);
    uk_buf_put_i32(&d->conn.out, height);
    uk_buf_put_string(&d->conn.out, t, tlen);
    uk_conn_end_msg(&d->conn, s);

    if (wait_reply(d, serial, CONNECT_TIMEOUT_MS) != LK_OK) {
        d->windows = w->next;
        purge_window(d, w);
        free(w);
        return NULL;
    }
    return w;
}

void lk_window_destroy(lk_window *w)
{
    if (!w)
        return;
    lk_display *d = w->d;
    if (!w->dead) {
        size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_DESTROY_WINDOW,
                                     next_serial(d));
        uk_buf_put_u32(&d->conn.out, w->id);
        uk_conn_end_msg(&d->conn, s);
        if (!d->err && uk_conn_flush(&d->conn) < 0)
            fail(d, LK_EIO);
    }

    /* The server destroys child windows with their parent. Their handles
     * stay valid until the application destroys them, but are inert. */
    for (lk_window *c = d->windows; c; c = c->next)
        if (c->parent == w) {
            c->dead = true;
            c->parent = NULL;
            purge_window(d, c);
        }
    for (lk_window **pp = &d->windows; *pp; pp = &(*pp)->next)
        if (*pp == w) {
            *pp = w->next;
            break;
        }
    purge_window(d, w);
    free(w);
}

int lk_window_set_title(lk_window *w, const char *title)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead)
        return LK_EINVAL;
    size_t tlen = title ? strlen(title) : 0;
    if (tlen > UK_STRING_MAX)
        return LK_EINVAL;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_TITLE, next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_string(&d->conn.out, title ? title : "", tlen);
    uk_conn_end_msg(&d->conn, s);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

void lk_window_size(const lk_window *w, int32_t *width, int32_t *height)
{
    if (width)
        *width = w->w;
    if (height)
        *height = w->h;
}

void lk_window_set_user_data(lk_window *w, void *data) { w->user = data; }
void *lk_window_user_data(const lk_window *w) { return w->user; }

int lk_window_submit(lk_window *w, lk_ctx *ctx, uint32_t flags)
{
    lk_display *d = w->d;
    size_t len;
    const void *data = lk_ctx_data(ctx, &len);
    if (!data)
        return lk_ctx_error(ctx);
    if (d->err)
        return d->err;
    if ((flags & ~LK_SUBMIT_FRAME_DONE) || w->dead)
        return LK_EINVAL;
    if (len > d->max_list_bytes)
        return LK_ELIMIT;

    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SUBMIT_LIST, next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_u32(&d->conn.out,
                   (flags & LK_SUBMIT_FRAME_DONE) ? UK_SUBMIT_FRAME_DONE : 0);
    uk_buf_put(&d->conn.out, data, len);
    uk_conn_end_msg(&d->conn, s);
    if (d->conn.out.oom)
        return fail(d, LK_ENOMEM);

    int f = uk_conn_flush(&d->conn);
    if (f < 0)
        return fail(d, LK_EIO);
    /* Don't let unsent output grow without bound. */
    if (d->conn.out.len > OUT_SOFT_LIMIT)
        return flush_blocking(d);
    return LK_OK;
}

int lk_next_event(lk_display *d, lk_event *ev, int timeout_ms)
{
    uint64_t end = timeout_ms < 0 ? 0 : now_ms() + (uint64_t)timeout_ms;
    for (;;) {
        if (d->qlen) {
            *ev = d->queue[d->qhead++];
            if (--d->qlen == 0)
                d->qhead = 0;
            return 1;
        }
        if (d->err)
            return d->err;
        int wait = -1;
        if (timeout_ms >= 0) {
            uint64_t now = now_ms();
            wait = now >= end ? 0 : (int)(end - now);
        }
        int e = pump(d, wait);
        if (e)
            return e;
        if (!d->qlen && timeout_ms >= 0 && now_ms() >= end)
            return 0;
    }
}

/* ---- Menus ----------------------------------------------------------------- */

typedef struct {
    int      menu;
    uint32_t id, flags, accel_key, accel_mods;
    int32_t  mnemonic, submenu;
    char    *label;
} menu_item;

struct lk_menus {
    int        nmenus;
    menu_item *items;
    uint32_t   nitems, cap;
};

lk_menus *lk_menus_create(void)
{
    lk_menus *m = calloc(1, sizeof *m);
    if (m)
        m->nmenus = 1; /* the menu bar */
    return m;
}

void lk_menus_destroy(lk_menus *m)
{
    if (!m)
        return;
    for (uint32_t i = 0; i < m->nitems; i++)
        free(m->items[i].label);
    free(m->items);
    free(m);
}

lk_menus *lk_menus_copy(const lk_menus *src)
{
    lk_menus *m = lk_menus_create();
    if (!m || !src)
        return m;
    m->nmenus = src->nmenus;
    if (src->nitems) {
        m->items = calloc(src->nitems, sizeof *m->items);
        if (!m->items) {
            free(m);
            return NULL;
        }
        m->cap = src->nitems;
    }
    for (uint32_t i = 0; i < src->nitems; i++) {
        m->items[i] = src->items[i];
        m->items[i].label = strdup(src->items[i].label);
        if (!m->items[i].label) {
            lk_menus_destroy(m);
            return NULL;
        }
        m->nitems = i + 1;
    }
    return m;
}

int lk_menus_add_menu(lk_menus *m)
{
    if (m->nmenus >= UK_MENUS_MAX)
        return LK_ELIMIT;
    return m->nmenus++;
}

/* Strip '&' markers: "&File" -> "File", mnemonic 0; "&&" -> "&". */
static char *parse_label(const char *in, int32_t *mnemonic)
{
    size_t n = strlen(in);
    char *out = malloc(n + 1);
    if (!out)
        return NULL;
    size_t k = 0;
    *mnemonic = -1;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '&' && i + 1 < n) {
            i++;
            if (in[i] != '&' && *mnemonic < 0)
                *mnemonic = (int32_t)k;
        }
        out[k++] = in[i];
    }
    out[k] = '\0';
    return out;
}

static int add(lk_menus *m, int menu, uint32_t id, const char *label,
               uint32_t flags, int submenu, uint32_t key, uint32_t mods)
{
    if (menu < 0 || menu >= m->nmenus || (flags & ~0x1Fu) ||
        (submenu != -1 && (submenu <= menu || submenu >= m->nmenus)) ||
        key > 0xFF || (mods & ~0xFu))
        return LK_EINVAL;
    if (m->nitems >= UK_MENU_ITEMS_MAX)
        return LK_ELIMIT;
    int32_t mn = -1;
    char *l = parse_label(label ? label : "", &mn);
    if (!l)
        return LK_ENOMEM;
    if (strlen(l) > UK_MENU_LABEL_MAX ||
        !uk_utf8_valid((const uint8_t *)l, strlen(l))) {
        free(l);
        return LK_EINVAL;
    }
    if (m->nitems == m->cap) {
        uint32_t nc = m->cap ? m->cap * 2 : 16;
        menu_item *ni = realloc(m->items, nc * sizeof *ni);
        if (!ni) {
            free(l);
            return LK_ENOMEM;
        }
        m->items = ni;
        m->cap = nc;
    }
    m->items[m->nitems++] = (menu_item){ menu, id, flags, key, mods, mn,
                                         submenu, l };
    return LK_OK;
}

int lk_menus_add_item(lk_menus *m, int menu, uint32_t id, const char *label,
                      uint32_t flags, int submenu, uint32_t accel_key,
                      uint32_t accel_mods)
{
    return add(m, menu, id, label, flags & ~LK_MENU_SEPARATOR, submenu,
               accel_key, accel_mods);
}

int lk_menus_add_separator(lk_menus *m, int menu)
{
    return add(m, menu, 0, "", LK_MENU_SEPARATOR, -1, 0, 0);
}

void lk_menus_set_flags(lk_menus *m, uint32_t id, uint32_t flags,
                        uint32_t mask)
{
    mask &= ~LK_MENU_SEPARATOR & 0x1Fu;
    for (uint32_t i = 0; i < m->nitems; i++)
        if (m->items[i].id == id && !(m->items[i].flags & LK_MENU_SEPARATOR))
            m->items[i].flags = (m->items[i].flags & ~mask) | (flags & mask);
}

uint32_t lk_menus_flags(const lk_menus *m, uint32_t id)
{
    for (uint32_t i = 0; m && i < m->nitems; i++)
        if (m->items[i].id == id && !(m->items[i].flags & LK_MENU_SEPARATOR))
            return m->items[i].flags;
    return 0;
}

int lk_window_set_menus(lk_window *w, const lk_menus *m)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead)
        return LK_EINVAL;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_MENUS, next_serial(d));
    uk_buf *o = &d->conn.out;
    uk_buf_put_u32(o, w->id);
    uk_buf_put_u32(o, m ? (uint32_t)m->nmenus : 0u);
    for (int mi = 0; m && mi < m->nmenus; mi++) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < m->nitems; i++)
            count += m->items[i].menu == mi;
        uk_buf_put_u32(o, count);
        for (uint32_t i = 0; i < m->nitems; i++) {
            const menu_item *it = &m->items[i];
            if (it->menu != mi)
                continue;
            uk_buf_put_u32(o, it->id);
            uk_buf_put_u32(o, it->flags);
            uk_buf_put_i32(o, it->mnemonic);
            uk_buf_put_i32(o, it->submenu);
            uk_buf_put_u32(o, it->accel_key);
            uk_buf_put_u32(o, it->accel_mods);
            uk_buf_put_string(o, it->label, strlen(it->label));
        }
    }
    uk_conn_end_msg(&d->conn, s);
    if (o->oom)
        return fail(d, LK_ENOMEM);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

int lk_window_popup_menu(lk_window *w, int menu, int32_t x, int32_t y)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead || menu < 1)
        return LK_EINVAL;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_POPUP_MENU, next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_u32(&d->conn.out, (uint32_t)menu);
    uk_buf_put_i32(&d->conn.out, x);
    uk_buf_put_i32(&d->conn.out, y);
    uk_conn_end_msg(&d->conn, s);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

/* ---- Clipboard -------------------------------------------------------------- */

int lk_clipboard_set(lk_window *w, const char *utf8, size_t len)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead || (!utf8 && len))
        return LK_EINVAL;
    if (len > UK_CLIPBOARD_MAX)
        return LK_ELIMIT;
    if (!uk_utf8_valid((const uint8_t *)utf8, len))
        return LK_EINVAL;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_CLIPBOARD,
                                 next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_string(&d->conn.out, utf8 ? utf8 : "", len);
    uk_conn_end_msg(&d->conn, s);
    if (d->conn.out.oom)
        return fail(d, LK_ENOMEM);
    return flush_blocking(d);
}

int lk_clipboard_get(lk_window *w, char **text, size_t *len)
{
    lk_display *d = w->d;
    *text = NULL;
    if (len)
        *len = 0;
    if (d->err)
        return d->err;
    if (w->dead)
        return LK_EINVAL;
    uint32_t serial = next_serial(d);
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_GET_CLIPBOARD, serial);
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_conn_end_msg(&d->conn, s);

    d->clip_serial = serial;
    d->clip_state = 0;
    uint64_t end = now_ms() + CONNECT_TIMEOUT_MS;
    int e = flush_blocking(d);
    while (!e && !d->clip_state) {
        uint64_t now = now_ms();
        if (now >= end) {
            e = LK_EIO;
            break;
        }
        e = pump(d, (int)(end - now));
    }
    d->clip_serial = 0;
    if (e)
        return e;
    if (d->clip_state < 0)
        return LK_EREFUSED;
    *text = d->clip_text;
    if (len)
        *len = d->clip_len;
    d->clip_text = NULL;
    return LK_OK;
}

/* ---- Bitmaps ------------------------------------------------------------------ */

#define INLINE_MAX (64u * 1024u)

#if defined(MFD_ALLOW_SEALING) && defined(F_ADD_SEALS)
/* Write all of buf to fd. */
static int write_all(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR)
            continue;
        if (k <= 0)
            return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

/* A sealed memfd holding the bitmap data, or -1. */
static int make_memfd(int32_t w, int32_t h, const uint32_t *px,
                      int32_t stride, const uint8_t *mask)
{
    int fd = memfd_create("ukiyoe-bitmap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return -1;
    int ok = 1;
    for (int32_t y = 0; y < h && ok; y++)
        ok = write_all(fd, px + (size_t)y * (size_t)stride,
                       (size_t)w * 4u) == 0;
    if (ok && mask)
        ok = write_all(fd, mask, (size_t)((w + 7) / 8) * (size_t)h) == 0;
    if (ok)
        ok = fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW |
                                        F_SEAL_WRITE | F_SEAL_SEAL) == 0;
    if (!ok) {
        close(fd);
        return -1;
    }
    return fd;
}
#endif

int lk_bitmap_create(lk_display *d, int32_t w, int32_t h,
                     const uint32_t *pixels, int32_t stride,
                     const uint8_t *mask, lk_handle *out)
{
    if (d->err)
        return d->err;
    if (!pixels || !out || w < 1 || h < 1 || w > UK_BITMAP_DIM_MAX ||
        h > UK_BITMAP_DIM_MAX || (stride && stride < w))
        return LK_EINVAL;
    if (!stride)
        stride = w;
    size_t mstride = (size_t)(w + 7) / 8;
    size_t bytes = (size_t)w * (size_t)h * 4u + (mask ? mstride * (size_t)h : 0);
    if (bytes > UK_BITMAP_BYTES_MAX)
        return LK_ELIMIT;

    if (++d->next_bitmap == 0)
        ++d->next_bitmap;
    lk_handle handle = d->next_bitmap;
    uint32_t flags = mask ? UK_BITMAP_MASK : 0u;
    int fd = -1;
#if defined(MFD_ALLOW_SEALING) && defined(F_ADD_SEALS)
    if (bytes > INLINE_MAX) {
        fd = make_memfd(w, h, pixels, stride, mask);
        if (fd < 0)
            return LK_ENOMEM;
        flags |= UK_BITMAP_SHM;
    }
#endif
    /* Inline data must fit one request (the server takes up to 4 MiB). */
    if (fd < 0 && bytes > (4u << 20) - 64u)
        return LK_ELIMIT;

    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_CREATE_BITMAP,
                                 next_serial(d));
    uk_buf *o = &d->conn.out;
    uk_buf_put_u32(o, handle);
    uk_buf_put_i32(o, w);
    uk_buf_put_i32(o, h);
    uk_buf_put_u32(o, flags);
    if (fd >= 0) {
        bool ok = uk_conn_attach_fd(&d->conn, s, fd);
        close(fd);
        if (!ok) {
            uk_conn_end_msg(&d->conn, s);
            return fail(d, LK_ENOMEM);
        }
    } else {
        static const uint8_t zero[4] = { 0 };
        for (int32_t y = 0; y < h; y++)
            uk_buf_put(o, pixels + (size_t)y * (size_t)stride, (size_t)w * 4u);
        if (mask)
            uk_buf_put(o, mask, mstride * (size_t)h);
        uk_buf_put(o, zero, (4u - (bytes & 3u)) & 3u);
    }
    uk_conn_end_msg(&d->conn, s);
    if (o->oom)
        return fail(d, LK_ENOMEM);
    int e = flush_blocking(d);
    if (e)
        return e;
    *out = handle;
    return LK_OK;
}

int lk_bitmap_destroy(lk_display *d, lk_handle bitmap)
{
    if (d->err)
        return d->err;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_DESTROY_BITMAP,
                                 next_serial(d));
    uk_buf_put_u32(&d->conn.out, bitmap);
    uk_conn_end_msg(&d->conn, s);
    return flush_blocking(d);
}

/* ---- Text input ---------------------------------------------------------------- */

int lk_window_set_text_input(lk_window *w, int enabled, int32_t x, int32_t y,
                             int32_t width, int32_t height)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead || width < 0 || height < 0)
        return LK_EINVAL;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_TEXT_INPUT,
                                 next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_u32(&d->conn.out, enabled ? 1u : 0u);
    uk_buf_put_i32(&d->conn.out, x);
    uk_buf_put_i32(&d->conn.out, y);
    uk_buf_put_i32(&d->conn.out, width);
    uk_buf_put_i32(&d->conn.out, height);
    uk_conn_end_msg(&d->conn, s);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

/* ---- Size hints ---------------------------------------------------------------- */

int lk_window_set_size_hints(lk_window *w, int32_t min_w, int32_t min_h,
                             int32_t max_w, int32_t max_h, int32_t inc_w,
                             int32_t inc_h)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    int32_t v[6] = { min_w, min_h, max_w, max_h, inc_w, inc_h };
    for (int i = 0; i < 6; i++)
        if (v[i] < 0 || v[i] > LK_SIZE_MAX)
            return LK_EINVAL;
    if (w->dead)
        return LK_EINVAL;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_SIZE_HINTS,
                                 next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    for (int i = 0; i < 6; i++)
        uk_buf_put_i32(&d->conn.out, v[i]);
    uk_conn_end_msg(&d->conn, s);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

int lk_window_set_modal(lk_window *w, int modal)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead || !w->parent)
        return LK_EINVAL;
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_MODAL, next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_u32(&d->conn.out, modal ? 1u : 0u);
    uk_conn_end_msg(&d->conn, s);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

int lk_window_set_menu_keys_to_client(lk_window *w, int on)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead)
        return LK_EINVAL;
    if (d->minor < 16)
        return LK_OK; /* an older server would drop us for the request */
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_KEYS, next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_u32(&d->conn.out, on ? UK_KEYS_MENU_KEYS_TO_CLIENT : 0u);
    uk_conn_end_msg(&d->conn, s);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

_Static_assert(LK_TOOLTIPS_MAX == UK_TOOLTIPS_MAX &&
                   LK_TOOLTIP_TEXT_MAX == UK_TOOLTIP_TEXT_MAX,
               "tooltip limits");

int lk_window_set_tooltips(lk_window *w, const lk_tooltip *tips, uint32_t n)
{
    lk_display *d = w->d;
    if (d->err)
        return d->err;
    if (w->dead || n > LK_TOOLTIPS_MAX || (n && !tips))
        return LK_EINVAL;
    for (uint32_t i = 0; i < n; i++) {
        const lk_tooltip *t = &tips[i];
        size_t len = t->text ? strlen(t->text) : 0;
        if (!t->text || len > LK_TOOLTIP_TEXT_MAX || t->w < 0 || t->h < 0 ||
            t->w > LK_SIZE_MAX || t->h > LK_SIZE_MAX ||
            t->x < -LK_COORD_MAX || t->x > LK_COORD_MAX ||
            t->y < -LK_COORD_MAX || t->y > LK_COORD_MAX ||
            !uk_utf8_valid((const uint8_t *)t->text, len))
            return LK_EINVAL;
    }
    size_t s = uk_conn_begin_msg(&d->conn, UK_REQ_SET_TOOLTIPS,
                                 next_serial(d));
    uk_buf_put_u32(&d->conn.out, w->id);
    uk_buf_put_u32(&d->conn.out, n);
    for (uint32_t i = 0; i < n; i++) {
        uk_buf_put_i32(&d->conn.out, tips[i].x);
        uk_buf_put_i32(&d->conn.out, tips[i].y);
        uk_buf_put_i32(&d->conn.out, tips[i].w);
        uk_buf_put_i32(&d->conn.out, tips[i].h);
        uk_buf_put_string(&d->conn.out, tips[i].text, strlen(tips[i].text));
    }
    uk_conn_end_msg(&d->conn, s);
    if (uk_conn_flush(&d->conn) < 0)
        return fail(d, LK_EIO);
    return LK_OK;
}

/* ---- Offline ---------------------------------------------------------------- */

lk_display *lk_display_offline(const char *font_path)
{
    return font_path ? lk_display_offline_fonts(&font_path, 1, NULL, 0)
                     : NULL;
}

lk_display *lk_display_offline_fonts(const char *const *paths, uint32_t n,
                                     const char *const *bold_paths,
                                     uint32_t nbold)
{
    lk_offline_size z = { LK_FONT_SIZE_FALLBACK, paths, n, bold_paths, nbold };
    return lk_display_offline_sizes(&z, 1, z.px);
}

lk_display *lk_display_offline_sizes(const lk_offline_size *sizes, uint32_t n,
                                     uint32_t default_px)
{
    if (!sizes || n == 0 || n > UK_FONT_SIZES_MAX)
        return NULL;
    lk_display *d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    uk_conn_init(&d->conn, -1, UK_EVENT_MAX);
    d->err = LK_EIO; /* nothing can be sent or received */
    d->welcomed = true;
    d->has_mono = true;
    bool ok = true, have_def = false;
    for (uint32_t i = 0; i < n && ok; i++) {
        const lk_offline_size *f = &sizes[i];
        lk_size *z = &d->sizes[d->nsizes++];
        z->px = f->px;
        ok = f->px > 0 && f->px <= UK_FONT_PX_MAX && f->paths && f->n > 0 &&
             f->n <= UK_FONTSET_MAX && f->nbold <= UK_FONTSET_MAX &&
             (f->nbold == 0 || f->bold_paths);
        for (uint32_t k = 0; ok && k < f->n; k++)
            ok = f->paths[k] &&
                 (z->paths[z->npaths++] = strdup(f->paths[k])) != NULL;
        for (uint32_t k = 0; ok && k < f->nbold; k++)
            ok = f->bold_paths[k] &&
                 (z->bold_paths[z->nbold++] = strdup(f->bold_paths[k])) !=
                     NULL;
        for (uint32_t k = 0; ok && k < i; k++)
            ok = d->sizes[k].px != f->px;
    }
    /* Smallest first, as from a server. */
    for (uint32_t i = 1; ok && i < d->nsizes; i++)
        for (uint32_t k = i; k > 0 && d->sizes[k].px < d->sizes[k - 1].px;
             k--) {
            lk_size t = d->sizes[k];
            d->sizes[k] = d->sizes[k - 1];
            d->sizes[k - 1] = t;
        }
    for (uint32_t i = 0; ok && i < d->nsizes; i++)
        if (d->sizes[i].px == default_px) {
            d->def_size = i;
            have_def = true;
        }
    /* The default size is loaded now, to fail early; the others when
     * first used (their line heights too). */
    lk_size *def = ok && have_def ? use_size(d, default_px) : NULL;
    if (!def) {
        lk_disconnect(d);
        return NULL;
    }
    def->line_height = uk_text_line_height(&def->regular);
    d->line_height = d->sizes[d->def_size].line_height;
    return d;
}
