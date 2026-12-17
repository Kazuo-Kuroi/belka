/* SPDX-License-Identifier: MIT */
/*
 * uk_backend_belka.c - the Belka backend: output through Belka's display
 * driver (libdisplay, served by skld -S), input from its evdev devices.
 *
 * The display: the connection ukdm hands the session (descriptor
 * $DSP_FD), else the driver's socket ($DSP_SOCKET, else libdisplay's
 * default, which only root may use). The first output is set to its
 * preferred mode (else, if it has none or the driver refuses it, the one
 * it has), and the desktop takes its size.
 *
 * Output: two of the driver's scanout buffers. present() compares the
 * finished desktop with the buffer not shown, row by row, copies the rows
 * that differ and presents the buffer with that band as its damage (the
 * driver writes back only the damage's cache lines, so this keeps a small
 * change cheap); until the driver says the last present is shown, more
 * frames are refused and the server retries. The pointer is the driver's
 * hardware cursor.
 *
 * Input: every /dev/input/eventN, grabbed so that its keys do not also
 * reach the console, looked for again every two seconds; or the devices
 * $UKIYOE_EVDEV names (colon-separated, not grabbed: files or FIFOs of
 * evdev records, for tests). Keys go through the keymap (uk_keymap.h);
 * held keys repeat (500 ms, then 30 a second). Relative motion moves the
 * pointer, the wheels scroll, and Ctrl+Alt+Backspace quits.
 *
 * The server polls one descriptor, an epoll set of the driver's and the
 * input devices'; dispatch() reads those with records. poll_ms() asks
 * for it only when the devices are to be looked for again and when a
 * held key repeats, and every 8 ms while a device is read by looking:
 * one epoll refuses (a regular file), or a test's FIFO once its writer
 * has gone (a hang-up that never ends).
 *
 * If the driver goes, the server is asked to quit: the session is over.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <display.h>
#include <sys/input.h>

#include "uk_backend.h"
#include "uk_cursor.h"
#include "uk_keymap.h"

#define REPEAT_DELAY_MS 500
#define REPEAT_RATE_HZ  30
#define INPUT_POLL_MS   8
#define SCAN_MS         2000
#define DEVICES_MAX     16

typedef struct {
    int   fd;
    char *path;
    bool  polled;                  /* not in the epoll set: read by looking */
} device;

typedef struct {
    uk_backend      base;
    struct dsp     *d;
    int             ep;            /* the epoll set: the driver, the devices */
    struct dsp_buf  buf[2];
    int32_t         dmg0[2], dmg1[2]; /* rows changed, not yet presented */
    int             nbuf;
    int             back;          /* the buffer to draw next */
    bool            busy;          /* a present not yet shown */
    bool            gone;          /* the driver went: quit asked */

    bool            has_cursor;
    uk_cursor       cursor_kind;
    int32_t         px, py;        /* the pointer */

    device          dev[DEVICES_MAX];
    int             ndev;
    bool            fixed;         /* $UKIYOE_EVDEV: no scanning */
    uint64_t        scanned;       /* ms */
    uk_keymap      *keymap;
    bool            ctrl, alt;     /* for Ctrl+Alt+Backspace */

    uint32_t        repeat_code;   /* evdev code repeating, or 0 */
    uint64_t        repeat_at;     /* ms */
    uk_keyresult    repeat;
} belka;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void emit(belka *k, const uk_input_event *ev)
{
    if (k->base.sink)
        k->base.sink(k->base.sink_ud, ev);
}

static void lost(belka *k)
{
    if (k->gone)
        return;
    k->gone = true;
    fprintf(stderr, "ukiyoe: the display driver went away\n");
    uk_input_event ev = { .type = UK_INPUT_QUIT };
    emit(k, &ev);
}

/* ---- Output -------------------------------------------------------------- */

static int belka_present(uk_backend *b, const uk_surface *frame)
{
    belka *k = (belka *)b;
    if (k->busy || k->gone)
        return -1; /* the previous frame stays; the server retries */
    struct dsp_buf *d = &k->buf[k->back];
    int32_t h = frame->height < (int32_t)d->height ? frame->height
                                                   : (int32_t)d->height;
    int32_t w = frame->width < (int32_t)d->width ? frame->width
                                                 : (int32_t)d->width;
    size_t bytes = (size_t)w * 4u;
    /* Rows copied by an earlier try that the driver refused are still to
     * be written back: they stay in the damage until a present succeeds. */
    int32_t y0 = k->dmg0[k->back], y1 = k->dmg1[k->back];
    for (int32_t y = 0; y < h; y++) {
        const uint32_t *src = frame->px + (size_t)y * (size_t)frame->stride;
        uint32_t *dst = (uint32_t *)((uint8_t *)d->pixels +
                                     (size_t)y * d->pitch);
        if (memcmp(dst, src, bytes) != 0) {
            memcpy(dst, src, bytes);
            if (y0 < 0 || y < y0)
                y0 = y;
            if (y > y1)
                y1 = y;
        }
    }
    /* Unchanged from this buffer's last frame, but perhaps not from the
     * one shown: presented all the same, with a token damage. */
    struct dsp_rect r = { 0, y0 < 0 ? 0 : y0, (uint32_t)w,
                          y0 < 0 ? 1u : (uint32_t)(y1 - y0 + 1) };
    if (dsp_present(k->d, d, &r, 1) != 0) {
        k->dmg0[k->back] = y0;
        k->dmg1[k->back] = y1;
        if (errno != EINVAL && errno != EBUSY)
            lost(k);
        return -1;
    }
    k->dmg0[k->back] = k->dmg1[k->back] = -1;
    k->back ^= 1;
    k->busy = true;
    return 0;
}

static void move_cursor(belka *k)
{
    if (k->has_cursor && dsp_cursor_move(k->d, k->px, k->py, 1) != 0)
        k->has_cursor = false;
}

static void set_cursor_image(belka *k, uk_cursor kind)
{
    static uint32_t img[UK_CURSOR_SIZE * UK_CURSOR_SIZE];
    int32_t hx, hy;
    uk_cursor_image(kind, img, &hx, &hy);
    k->cursor_kind = kind;
    /* UK_CURSOR_SIZE and DSP_CURSOR_SIZE are both 64: the image goes as
     * it is (ARGB; its pixels are opaque or clear, so premultiplied or
     * not is the same). */
    k->has_cursor = dsp_cursor_image(k->d, img, hx, hy) == 0;
}

/* ---- Input --------------------------------------------------------------- */

static bool known(const belka *k, const char *path)
{
    for (int i = 0; i < k->ndev; i++)
        if (!strcmp(k->dev[i].path, path))
            return true;
    return false;
}

static void add_device(belka *k, const char *path, bool grab)
{
    if (k->ndev == DEVICES_MAX || known(k, path))
        return;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    if (grab && ioctl(fd, EVIOCGRAB, 1) != 0) {
        close(fd); /* another reader holds it */
        return;
    }
    char *p = strdup(path);
    if (!p) {
        close(fd);
        return;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    k->dev[k->ndev].fd = fd;
    k->dev[k->ndev].path = p;
    k->dev[k->ndev].polled = epoll_ctl(k->ep, EPOLL_CTL_ADD, fd, &ev) != 0;
    k->ndev++;
}

static void drop_device(belka *k, int i)
{
    if (!k->fixed)
        (void)ioctl(k->dev[i].fd, EVIOCGRAB, 0);
    close(k->dev[i].fd);
    free(k->dev[i].path);
    k->dev[i] = k->dev[--k->ndev];
}

static void scan(belka *k)
{
    k->scanned = now_ms();
    if (k->fixed)
        return;
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        char path[300];
        if (strncmp(e->d_name, "event", 5))
            continue;
        snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
        add_device(k, path, true);
    }
    closedir(dir);
}

static void stop_repeat(belka *k)
{
    k->repeat_code = 0;
}

static void emit_key(belka *k, const uk_keyresult *r)
{
    uk_input_event ev;
    memset(&ev, 0, sizeof ev);
    if (r->key) {
        ev.type = UK_INPUT_KEY;
        ev.key = r->key;
        ev.mods = r->mods;
        ev.pressed = r->pressed;
        emit(k, &ev);
    }
    if (r->pressed && r->text[0]) {
        memset(&ev, 0, sizeof ev);
        ev.type = UK_INPUT_TEXT;
        snprintf(ev.text, sizeof ev.text, "%s", r->text);
        emit(k, &ev);
    }
}

static void on_key(belka *k, uint32_t code, int value)
{
    if (value == 2)
        return; /* the device's own repeat: the backend repeats */
    bool pressed = value != 0;
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL)
        k->ctrl = pressed;
    if (code == KEY_LEFTALT || code == KEY_RIGHTALT)
        k->alt = pressed;
    if (pressed && k->ctrl && k->alt && code == KEY_BACKSPACE) {
        uk_input_event ev = { .type = UK_INPUT_QUIT };
        emit(k, &ev);
        return;
    }
    uk_keyresult r;
    uk_keymap_key(k->keymap, code, pressed, &r);
    emit_key(k, &r);
    if (pressed && r.repeats) {
        k->repeat = r;
        k->repeat_code = code;
        k->repeat_at = now_ms() + REPEAT_DELAY_MS;
    } else if (!pressed && code == k->repeat_code) {
        stop_repeat(k);
    }
}

static uint32_t button_of(uint32_t code)
{
    switch (code) {
    case BTN_LEFT:   return UK_BUTTON_LEFT;
    case BTN_MIDDLE: return UK_BUTTON_MIDDLE;
    case BTN_RIGHT:  return UK_BUTTON_RIGHT;
    default:         return 0;
    }
}

static void pointer_moved(belka *k, int32_t dx, int32_t dy)
{
    int32_t maxx = k->base.width - 1, maxy = k->base.height - 1;
    k->px += dx;
    k->py += dy;
    k->px = k->px < 0 ? 0 : k->px > maxx ? maxx : k->px;
    k->py = k->py < 0 ? 0 : k->py > maxy ? maxy : k->py;
    move_cursor(k);
    uk_input_event ev = { .type = UK_INPUT_POINTER_MOTION,
                          .x = k->px, .y = k->py };
    emit(k, &ev);
}

/* Device i's records: false if it has gone. */
static bool read_device(belka *k, int i)
{
    struct input_event e[64];
    int32_t dx = 0, dy = 0;
    for (;;) {
        ssize_t n = read(k->dev[i].fd, e, sizeof e);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            break;
        if (n == 0 && k->fixed) {
            /* A test's FIFO with no writer: once one has gone, it hangs
             * up for good, so it is read by looking from now on. */
            if (!k->dev[i].polled) {
                (void)epoll_ctl(k->ep, EPOLL_CTL_DEL, k->dev[i].fd, NULL);
                k->dev[i].polled = true;
            }
            break;
        }
        if (n <= 0)
            return false; /* unplugged */
        for (size_t j = 0; j < (size_t)n / sizeof e[0]; j++) {
            const struct input_event *v = &e[j];
            if (v->type == EV_REL && v->code == REL_X) {
                dx += v->value;
            } else if (v->type == EV_REL && v->code == REL_Y) {
                dy += v->value;
            } else if (v->type == EV_REL &&
                       (v->code == REL_WHEEL || v->code == REL_HWHEEL)) {
                /* A notch is 120; the wheel's up is toward the start. */
                uk_input_event ev = {
                    .type = UK_INPUT_POINTER_SCROLL, .x = k->px, .y = k->py };
                if (v->code == REL_WHEEL)
                    ev.scroll_dy = -v->value * 120;
                else
                    ev.scroll_dx = v->value * 120;
                emit(k, &ev);
            } else if (v->type == EV_KEY && button_of(v->code)) {
                if (dx || dy) {
                    pointer_moved(k, dx, dy);
                    dx = dy = 0;
                }
                if (v->value == 2)
                    continue;
                uk_input_event ev = {
                    .type = UK_INPUT_POINTER_BUTTON, .x = k->px,
                    .y = k->py, .button = button_of(v->code),
                    .pressed = v->value != 0 };
                emit(k, &ev);
            } else if (v->type == EV_KEY) {
                on_key(k, v->code, v->value);
            } else if (v->type == EV_SYN && (dx || dy)) {
                pointer_moved(k, dx, dy);
                dx = dy = 0;
            }
        }
        if ((size_t)n < sizeof e)
            break;
    }
    if (dx || dy)
        pointer_moved(k, dx, dy);
    return true;
}

static int device_of(const belka *k, int fd)
{
    for (int i = 0; i < k->ndev; i++)
        if (k->dev[i].fd == fd)
            return i;
    return -1;
}

static void read_input(belka *k)
{
    /* Those the epoll set says have records (or have gone). */
    struct epoll_event evs[DEVICES_MAX + 1];
    int n = epoll_wait(k->ep, evs, DEVICES_MAX + 1, 0);
    for (int j = 0; j < n; j++) {
        int i = device_of(k, evs[j].data.fd);
        if (i >= 0 && !k->dev[i].polled && !read_device(k, i))
            drop_device(k, i);
    }

    /* Those read by looking. */
    struct pollfd p[DEVICES_MAX];
    int np = 0;
    for (int i = 0; i < k->ndev; i++)
        if (k->dev[i].polled)
            p[np++] = (struct pollfd){ k->dev[i].fd, POLLIN, 0 };
    if (np == 0 || poll(p, (nfds_t)np, 0) <= 0)
        return;
    for (int j = 0; j < np; j++) {
        int i = p[j].revents ? device_of(k, p[j].fd) : -1;
        if (i >= 0 && !read_device(k, i))
            drop_device(k, i);
    }
}

/* ---- Backend interface --------------------------------------------------- */

static int belka_fd(uk_backend *b)
{
    belka *k = (belka *)b;
    return k->gone ? -1 : k->ep;
}

static int belka_poll_ms(uk_backend *b)
{
    belka *k = (belka *)b;
    uint64_t now = now_ms();
    int ms = -1;
    if (!k->fixed) {
        int64_t left = (int64_t)(k->scanned + SCAN_MS - now);
        ms = left < 0 ? 0 : (int)left;
    }
    for (int i = 0; i < k->ndev; i++)
        if (k->dev[i].polled && (ms < 0 || ms > INPUT_POLL_MS))
            ms = INPUT_POLL_MS;
    if (k->repeat_code) {
        int64_t left = (int64_t)(k->repeat_at - now);
        if (ms < 0 || left < ms)
            ms = left < 0 ? 0 : (int)left;
    }
    return ms;
}

static void belka_dispatch(uk_backend *b)
{
    belka *k = (belka *)b;
    struct dsp_event ev;
    int r;
    while (!k->gone && (r = dsp_event(k->d, &ev, 0)) != 0) {
        if (r < 0) {
            lost(k);
            break;
        }
        if (ev.type == DSP_EV_PRESENTED)
            k->busy = false;
    }
    uint64_t now = now_ms();
    if (now - k->scanned >= SCAN_MS)
        scan(k);
    read_input(k);
    now = now_ms();
    if (k->repeat_code && now >= k->repeat_at) {
        emit_key(k, &k->repeat);
        k->repeat_at = now + 1000u / REPEAT_RATE_HZ;
    }
}

static void belka_set_cursor(uk_backend *b, uk_cursor c)
{
    belka *k = (belka *)b;
    if (c != k->cursor_kind && !k->gone) {
        set_cursor_image(k, c);
        move_cursor(k);
    }
}

static void belka_destroy(uk_backend *b)
{
    belka *k = (belka *)b;
    if (!k)
        return;
    while (k->ndev > 0)
        drop_device(k, k->ndev - 1);
    if (k->ep >= 0)
        close(k->ep);
    uk_keymap_destroy(k->keymap);
    if (k->d) {
        if (!k->gone) {
            (void)dsp_cursor_move(k->d, 0, 0, 0);
            while (k->nbuf > 0)
                (void)dsp_destroy(k->d, &k->buf[--k->nbuf]);
        }
        dsp_close(k->d);
    }
    free(k);
}

/* Output 0's preferred and current modes (-1 if it has none). */
static int pick_modes(struct dsp *d, int *pref, int *cur)
{
    static struct dsp_mode modes[DSP_MAXOUTPUTS * DSP_MAXMODES];
    struct dsp_output outs[DSP_MAXOUTPUTS];
    int n = dsp_outputs(d, outs, modes, DSP_MAXOUTPUTS);
    if (n < 1) {
        fprintf(stderr, "ukiyoe: the display driver has no output\n");
        return -1;
    }
    *pref = *cur = -1;
    for (uint32_t i = 0; i < outs[0].nmodes; i++) {
        if ((modes[i].flags & DSP_MODE_PREFERRED) && *pref < 0)
            *pref = (int)i;
        if (modes[i].flags & DSP_MODE_CURRENT)
            *cur = (int)i;
    }
    if (*pref < 0 && *cur < 0) {
        fprintf(stderr, "ukiyoe: %s has no mode to use\n", outs[0].name);
        return -1;
    }
    return 0;
}

uk_backend *uk_backend_belka_create(const uk_keymap_config *keyboard)
{
    belka *k = calloc(1, sizeof *k);
    if (!k)
        return NULL;
    k->ep = -1;
    k->base.name = "belka";
    k->base.present = belka_present;
    k->base.fd = belka_fd;
    k->base.poll_ms = belka_poll_ms;
    k->base.dispatch = belka_dispatch;
    k->base.destroy = belka_destroy;
    k->base.set_cursor = belka_set_cursor;
    k->dmg0[0] = k->dmg0[1] = k->dmg1[0] = k->dmg1[1] = -1;

    const char *fdenv = getenv(DSP_FD_ENV), *sock = getenv("DSP_SOCKET");
    k->d = dsp_open(fdenv && *fdenv ? NULL : sock && *sock ? sock : NULL);
    if (!k->d) {
        fprintf(stderr, "ukiyoe: cannot connect to the display driver: "
                        "%s\n", strerror(errno));
        free(k);
        return NULL;
    }
    unsetenv(DSP_FD_ENV); /* not for the programs the server starts */

    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN;
    ev.data.fd = dsp_fd(k->d);
    if ((k->ep = epoll_create1(EPOLL_CLOEXEC)) < 0 ||
        epoll_ctl(k->ep, EPOLL_CTL_ADD, ev.data.fd, &ev) != 0) {
        fprintf(stderr, "ukiyoe: epoll: %s\n", strerror(errno));
        belka_destroy(&k->base);
        return NULL;
    }

    /* The preferred mode, else (if the driver cannot drive it) the one
     * the output has. */
    int pref, cur;
    struct dsp_size sz;
    if (pick_modes(k->d, &pref, &cur) != 0) {
        belka_destroy(&k->base);
        return NULL;
    }
    if ((pref < 0 || dsp_setmode(k->d, 0, (uint32_t)pref, &sz) != 0) &&
        (cur < 0 || cur == pref ||
         dsp_setmode(k->d, 0, (uint32_t)cur, &sz) != 0)) {
        fprintf(stderr, "ukiyoe: cannot set the display's mode: %s\n",
                strerror(errno));
        belka_destroy(&k->base);
        return NULL;
    }
    k->base.width = (int32_t)sz.width;
    k->base.height = (int32_t)sz.height;
    for (; k->nbuf < 2; k->nbuf++) {
        if (dsp_create(k->d, sz.width, sz.height, &k->buf[k->nbuf]) != 0) {
            fprintf(stderr, "ukiyoe: cannot make a scanout buffer: %s\n",
                    strerror(errno));
            belka_destroy(&k->base);
            return NULL;
        }
        /* Unlike any desktop, so that the first frame is copied whole. */
        memset(k->buf[k->nbuf].pixels, 0xff, k->buf[k->nbuf].size);
    }

    k->keymap = uk_keymap_create(keyboard);
    if (!k->keymap) {
        belka_destroy(&k->base);
        return NULL;
    }
    const char *only = getenv("UKIYOE_EVDEV");
    if (only && *only) {
        char list[1024];
        snprintf(list, sizeof list, "%s", only);
        k->fixed = true;
        for (char *save = NULL, *p = strtok_r(list, ":", &save); p;
             p = strtok_r(NULL, ":", &save))
            add_device(k, p, false);
    }
    scan(k);

    k->px = k->base.width / 2;
    k->py = k->base.height / 2;
    k->cursor_kind = UK_CURSOR_COUNT_;
    set_cursor_image(k, UK_CURSOR_ARROW);
    move_cursor(k);
    return &k->base;
}
