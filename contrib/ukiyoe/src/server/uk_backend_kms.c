/* SPDX-License-Identifier: MIT */
/*
 * uk_backend_kms.c - the Linux console backend: KMS/DRM output, libinput
 * input, xkbcommon keymaps, logind (or direct) device access.
 *
 * Output: two dumb buffers (CPU memory the display scans out). present()
 * copies the finished desktop into the buffer not on screen and asks for
 * a page flip on the next vertical blank; until the flip completes, more
 * frames are refused, so the server retries on its next interval. The
 * pointer is a hardware cursor plane image.
 *
 * Input: libinput through udev on the session's seat. Keys go through the
 * keymap (HID usage, modifiers, text); held keys repeat on a timer.
 * Ctrl+Alt+F1..F12 switch VTs, Ctrl+Alt+Backspace quits.
 *
 * All descriptors (DRM, libinput, D-Bus, repeat timer) sit in one epoll
 * set, which is the backend's single fd() for the server's poll loop.
 */
#if defined(__linux__)
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <libinput.h>
#include <libudev.h>
#include <linux/input-event-codes.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "uk_backend.h"
#include "uk_cursor.h"
#include "uk_keymap.h"
#include "uk_session.h"

#define REPEAT_DELAY_MS 500
#define REPEAT_RATE_HZ  30

typedef struct {
    uint32_t handle, fb_id, pitch;
    uint64_t size;
    uint8_t *map;
} dumb;

typedef struct {
    uk_backend       base;
    uk_session      *session;
    int              ep;          /* epoll set: the backend's fd() */

    int              drm;
    uint32_t         crtc_id, conn_id;
    drmModeModeInfo  mode;
    drmModeCrtc     *saved_crtc;  /* restored on exit */
    dumb             fb[2];
    int              front;       /* the buffer on screen */
    bool             flip_pending;
    bool             active;      /* our VT is shown */

    dumb             cursor;
    bool             has_cursor;
    uint32_t         cursor_w, cursor_h; /* the plane's size (driver's) */
    uk_cursor        cursor_kind;
    int32_t          hot_x, hot_y;
    double           px, py;      /* pointer position */
    double           sx, sy;      /* touchpad scrolling not yet sent */

    struct udev     *udev;
    struct libinput *li;
    uk_keymap       *keymap;
    bool             ctrl, alt;   /* for Ctrl+Alt bindings */

    int              timer;       /* key repeat */
    uk_keyresult     repeat;
} kms;

static void emit(kms *k, const uk_input_event *ev)
{
    if (k->base.sink)
        k->base.sink(k->base.sink_ud, ev);
}

/* ---- DRM output ------------------------------------------------------------ */

static int dumb_create(int fd, uint32_t w, uint32_t h, uint32_t depth,
                       dumb *d)
{
    memset(d, 0, sizeof *d);
    if (drmModeCreateDumbBuffer(fd, w, h, 32, 0, &d->handle, &d->pitch,
                                &d->size) < 0)
        return -1;
    if (depth && drmModeAddFB(fd, w, h, (uint8_t)depth, 32, d->pitch,
                              d->handle, &d->fb_id) < 0)
        return -1;
    uint64_t off;
    if (drmModeMapDumbBuffer(fd, d->handle, &off) < 0)
        return -1;
    d->map = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                  (off_t)off);
    if (d->map == MAP_FAILED) {
        d->map = NULL;
        return -1;
    }
    memset(d->map, 0, d->size);
    return 0;
}

static void dumb_destroy(int fd, dumb *d)
{
    if (d->map)
        munmap(d->map, d->size);
    if (d->fb_id)
        drmModeRmFB(fd, d->fb_id);
    if (d->handle)
        drmModeDestroyDumbBuffer(fd, d->handle);
    memset(d, 0, sizeof *d);
}

/* Pick the first connected connector with a mode, and a CRTC for it. */
static bool pick_output(kms *k)
{
    drmModeRes *res = drmModeGetResources(k->drm);
    bool found = false;
    if (!res)
        return false;
    for (int i = 0; i < res->count_connectors && !found; i++) {
        drmModeConnector *c = drmModeGetConnector(k->drm, res->connectors[i]);
        if (!c)
            continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            /* The preferred mode, else the first (largest). */
            k->mode = c->modes[0];
            for (int m = 0; m < c->count_modes; m++)
                if (c->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                    k->mode = c->modes[m];
                    break;
                }
            /* Its current encoder's CRTC, else any CRTC it can use. */
            drmModeEncoder *e = c->encoder_id
                                    ? drmModeGetEncoder(k->drm, c->encoder_id)
                                    : NULL;
            if (e && e->crtc_id)
                k->crtc_id = e->crtc_id;
            drmModeFreeEncoder(e);
            for (int j = 0; j < c->count_encoders && !k->crtc_id; j++) {
                e = drmModeGetEncoder(k->drm, c->encoders[j]);
                for (int n = 0; e && n < res->count_crtcs; n++)
                    if (e->possible_crtcs & (1u << n)) {
                        k->crtc_id = res->crtcs[n];
                        break;
                    }
                drmModeFreeEncoder(e);
            }
            if (k->crtc_id) {
                k->conn_id = c->connector_id;
                found = true;
            }
        }
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    return found;
}

/* Open the first GPU with a connected display. */
static bool open_gpu(kms *k)
{
    glob_t g;
    if (glob("/dev/dri/card*", 0, NULL, &g) != 0)
        return false;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        k->drm = uk_session_open(k->session, g.gl_pathv[i], O_RDWR | O_NONBLOCK);
        if (k->drm < 0)
            continue;
        if (pick_output(k)) {
            fprintf(stderr, "ukiyoe: %s: %ux%u@%u\n", g.gl_pathv[i],
                    (unsigned)k->mode.hdisplay, (unsigned)k->mode.vdisplay,
                    (unsigned)k->mode.vrefresh);
            globfree(&g);
            return true;
        }
        uk_session_close(k->session, k->drm);
        k->drm = -1;
    }
    globfree(&g);
    fprintf(stderr, "ukiyoe: no GPU with a connected display\n");
    return false;
}

static int show_front(kms *k)
{
    return drmModeSetCrtc(k->drm, k->crtc_id, k->fb[k->front].fb_id, 0, 0,
                          &k->conn_id, 1, &k->mode);
}

static void set_cursor_image(kms *k, uk_cursor kind)
{
    if (!k->has_cursor)
        return;
    /* The image is UK_CURSOR_SIZE square; the plane may be larger (e.g.
     * 128 or 256 on AMD): the image goes top-left, the rest stays clear. */
    static uint32_t img[UK_CURSOR_SIZE * UK_CURSOR_SIZE];
    uk_cursor_image(kind, img, &k->hot_x, &k->hot_y);
    for (int y = 0; y < UK_CURSOR_SIZE; y++)
        memcpy(k->cursor.map + (size_t)y * k->cursor.pitch,
               img + (size_t)y * UK_CURSOR_SIZE, UK_CURSOR_SIZE * 4u);
    k->cursor_kind = kind;
    if (k->active)
        drmModeSetCursor(k->drm, k->crtc_id, k->cursor.handle, k->cursor_w,
                         k->cursor_h);
}

static void move_cursor(kms *k)
{
    if (k->has_cursor && k->active)
        drmModeMoveCursor(k->drm, k->crtc_id, (int)k->px - k->hot_x,
                          (int)k->py - k->hot_y);
}

static int kms_present(uk_backend *b, const uk_surface *frame)
{
    kms *k = (kms *)b;
    if (!k->active || k->flip_pending)
        return -1; /* the previous frame stays; the server retries */
    int back = 1 - k->front;
    dumb *d = &k->fb[back];
    int32_t h = frame->height < k->mode.vdisplay ? frame->height
                                                 : k->mode.vdisplay;
    int32_t w = frame->width < k->mode.hdisplay ? frame->width
                                                : k->mode.hdisplay;
    for (int32_t y = 0; y < h; y++)
        memcpy(d->map + (size_t)y * d->pitch,
               frame->px + (size_t)y * (size_t)frame->stride,
               (size_t)w * 4u);
    if (drmModePageFlip(k->drm, k->crtc_id, d->fb_id,
                        DRM_MODE_PAGE_FLIP_EVENT, k) < 0)
        return -1;
    k->flip_pending = true;
    return 0;
}

static void on_flip(int fd, unsigned seq, unsigned sec, unsigned usec,
                    void *data)
{
    (void)fd;
    (void)seq;
    (void)sec;
    (void)usec;
    kms *k = data;
    k->front = 1 - k->front;
    k->flip_pending = false;
}

/* ---- Session ------------------------------------------------------------------ */

static void stop_repeat(kms *k)
{
    struct itimerspec off = { { 0, 0 }, { 0, 0 } };
    timerfd_settime(k->timer, 0, &off, NULL);
    k->repeat.key = 0;
}

static void on_active(void *ud, bool active)
{
    kms *k = ud;
    if (active == k->active)
        return;
    k->active = active;
    if (!active) {
        /* Away: drop pending work, release keys we might miss. */
        k->flip_pending = false;
        stop_repeat(k);
        if (k->li)
            libinput_suspend(k->li);
        if (k->keymap)
            uk_keymap_reset(k->keymap);
        k->ctrl = k->alt = false;
        return;
    }
    if (k->li)
        libinput_resume(k->li);
    show_front(k);
    if (k->has_cursor)
        set_cursor_image(k, k->cursor_kind);
    move_cursor(k);
    uk_input_event ev = { .type = UK_INPUT_EXPOSE };
    emit(k, &ev); /* draw everything again */
}

/* ---- Input ------------------------------------------------------------------- */

static int li_open(const char *path, int flags, void *ud)
{
    kms *k = ud;
    int fd = uk_session_open(k->session, path, flags);
    return fd < 0 ? -errno : fd;
}

static void li_close(int fd, void *ud)
{
    kms *k = ud;
    uk_session_close(k->session, fd);
}

static const struct libinput_interface li_iface = { li_open, li_close };

static void emit_key(kms *k, const uk_keyresult *r)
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

static void on_key(kms *k, uint32_t code, bool pressed)
{
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL)
        k->ctrl = pressed;
    if (code == KEY_LEFTALT || code == KEY_RIGHTALT)
        k->alt = pressed;
    if (pressed && k->ctrl && k->alt) {
        unsigned vt = 0;
        if (code >= KEY_F1 && code <= KEY_F10)
            vt = code - KEY_F1 + 1;
        else if (code == KEY_F11 || code == KEY_F12)
            vt = code == KEY_F11 ? 11 : 12;
        if (vt) {
            uk_session_switch_vt(k->session, vt);
            return;
        }
        if (code == KEY_BACKSPACE) {
            uk_input_event ev = { .type = UK_INPUT_QUIT };
            emit(k, &ev);
            return;
        }
    }
    uk_keyresult r;
    uk_keymap_key(k->keymap, code, pressed, &r);
    emit_key(k, &r);

    if (pressed && r.repeats) {
        k->repeat = r;
        struct itimerspec t = {
            { 0, 1000000000L / REPEAT_RATE_HZ },
            { REPEAT_DELAY_MS / 1000, (REPEAT_DELAY_MS % 1000) * 1000000L } };
        timerfd_settime(k->timer, 0, &t, NULL);
    } else if (!pressed && r.key == k->repeat.key) {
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

static void pointer_moved(kms *k)
{
    double maxx = k->base.width - 1, maxy = k->base.height - 1;
    k->px = k->px < 0 ? 0 : k->px > maxx ? maxx : k->px;
    k->py = k->py < 0 ? 0 : k->py > maxy ? maxy : k->py;
    move_cursor(k);
    uk_input_event ev = { .type = UK_INPUT_POINTER_MOTION,
                          .x = (int32_t)k->px, .y = (int32_t)k->py };
    emit(k, &ev);
}

static void li_dispatch(kms *k)
{
    if (libinput_dispatch(k->li) < 0)
        return;
    struct libinput_event *e;
    while ((e = libinput_get_event(k->li))) {
        switch (libinput_event_get_type(e)) {
        case LIBINPUT_EVENT_KEYBOARD_KEY: {
            struct libinput_event_keyboard *ke =
                libinput_event_get_keyboard_event(e);
            on_key(k, libinput_event_keyboard_get_key(ke),
                   libinput_event_keyboard_get_key_state(ke) ==
                       LIBINPUT_KEY_STATE_PRESSED);
            break;
        }
        case LIBINPUT_EVENT_POINTER_MOTION: {
            struct libinput_event_pointer *pe =
                libinput_event_get_pointer_event(e);
            k->px += libinput_event_pointer_get_dx(pe);
            k->py += libinput_event_pointer_get_dy(pe);
            pointer_moved(k);
            break;
        }
        case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE: {
            struct libinput_event_pointer *pe =
                libinput_event_get_pointer_event(e);
            k->px = libinput_event_pointer_get_absolute_x_transformed(
                pe, (uint32_t)k->base.width);
            k->py = libinput_event_pointer_get_absolute_y_transformed(
                pe, (uint32_t)k->base.height);
            pointer_moved(k);
            break;
        }
        /* Scrolling, in 1/120 of a wheel notch. A wheel reports that
         * directly; touchpads and on-button scrolling report about 15
         * units per notch's worth, so they are scaled by 8. */
        case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
        case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
        case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS: {
            struct libinput_event_pointer *pe =
                libinput_event_get_pointer_event(e);
            bool wheel = libinput_event_get_type(e) ==
                         LIBINPUT_EVENT_POINTER_SCROLL_WHEEL;
            double v[2] = { 0, 0 };
            enum libinput_pointer_axis ax[2] = {
                LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL,
                LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL };
            for (int i = 0; i < 2; i++)
                if (libinput_event_pointer_has_axis(pe, ax[i]))
                    v[i] = wheel ? libinput_event_pointer_get_scroll_value_v120(pe, ax[i])
                                 : libinput_event_pointer_get_scroll_value(pe, ax[i]) * 8.0;
            k->sx += v[0];
            k->sy += v[1];
            int32_t dx = (int32_t)k->sx, dy = (int32_t)k->sy;
            k->sx -= dx;
            k->sy -= dy;
            if (dx || dy) {
                uk_input_event ev = {
                    .type = UK_INPUT_POINTER_SCROLL, .x = (int32_t)k->px,
                    .y = (int32_t)k->py, .scroll_dx = dx, .scroll_dy = dy };
                emit(k, &ev);
            }
            break;
        }
        case LIBINPUT_EVENT_POINTER_BUTTON: {
            struct libinput_event_pointer *pe =
                libinput_event_get_pointer_event(e);
            uint32_t b = button_of(libinput_event_pointer_get_button(pe));
            if (b) {
                uk_input_event ev = {
                    .type = UK_INPUT_POINTER_BUTTON, .x = (int32_t)k->px,
                    .y = (int32_t)k->py, .button = b,
                    .pressed = libinput_event_pointer_get_button_state(pe) ==
                               LIBINPUT_BUTTON_STATE_PRESSED };
                emit(k, &ev);
            }
            break;
        }
        default:
            break;
        }
        libinput_event_destroy(e);
    }
}

/* ---- Backend interface --------------------------------------------------------- */

static int kms_fd(uk_backend *b) { return ((kms *)b)->ep; }

static int kms_poll_ms(uk_backend *b)
{
    (void)b;
    return -1;
}

static void kms_dispatch(uk_backend *b)
{
    kms *k = (kms *)b;
    struct epoll_event evs[8];
    int n = epoll_wait(k->ep, evs, 8, 0);
    for (int i = 0; i < n; i++) {
        int fd = evs[i].data.fd;
        if (fd == k->drm) {
            drmEventContext ctx = { .version = 2,
                                    .page_flip_handler = on_flip };
            drmHandleEvent(k->drm, &ctx);
        } else if (k->li && fd == libinput_get_fd(k->li)) {
            li_dispatch(k);
        } else if (fd == k->timer) {
            uint64_t ticks;
            if (read(k->timer, &ticks, sizeof ticks) == (ssize_t)sizeof ticks &&
                k->repeat.key)
                emit_key(k, &k->repeat);
        } else if (fd == uk_session_fd(k->session)) {
            uk_session_dispatch(k->session);
        }
    }
}

static void kms_set_cursor(uk_backend *b, uk_cursor c)
{
    kms *k = (kms *)b;
    if (c != k->cursor_kind) {
        set_cursor_image(k, c);
        move_cursor(k);
    }
}

static void kms_destroy(uk_backend *b)
{
    kms *k = (kms *)b;
    if (!k)
        return;
    if (k->li)
        libinput_unref(k->li);
    if (k->udev)
        udev_unref(k->udev);
    uk_keymap_destroy(k->keymap);
    if (k->drm >= 0) {
        if (k->active) {
            drmModeSetCursor(k->drm, k->crtc_id, 0, 0, 0);
            if (k->saved_crtc)
                drmModeSetCrtc(k->drm, k->saved_crtc->crtc_id,
                               k->saved_crtc->buffer_id, k->saved_crtc->x,
                               k->saved_crtc->y, &k->conn_id, 1,
                               &k->saved_crtc->mode);
        }
        drmModeFreeCrtc(k->saved_crtc);
        dumb_destroy(k->drm, &k->cursor);
        dumb_destroy(k->drm, &k->fb[0]);
        dumb_destroy(k->drm, &k->fb[1]);
        uk_session_close(k->session, k->drm);
    }
    if (k->timer >= 0)
        close(k->timer);
    if (k->ep >= 0)
        close(k->ep);
    uk_session_destroy(k->session);
    free(k);
}

static void watch(kms *k, int fd)
{
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = fd };
    if (fd >= 0)
        epoll_ctl(k->ep, EPOLL_CTL_ADD, fd, &ev);
}

uk_backend *uk_backend_kms_create(const uk_keymap_config *keyboard)
{
    kms *k = calloc(1, sizeof *k);
    if (!k)
        return NULL;
    k->drm = k->ep = k->timer = -1;
    k->active = true;
    k->base.name = "kms";
    k->base.present = kms_present;
    k->base.fd = kms_fd;
    k->base.poll_ms = kms_poll_ms;
    k->base.dispatch = kms_dispatch;
    k->base.destroy = kms_destroy;
    k->base.set_cursor = kms_set_cursor;

    uk_session_events sev = { k, on_active };
    k->session = uk_session_create(&sev);
    k->ep = epoll_create1(EPOLL_CLOEXEC);
    k->timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (!k->session || k->ep < 0 || k->timer < 0)
        goto fail;
    k->active = uk_session_active(k->session);

    /* Output. */
    if (!open_gpu(k))
        goto fail;
    k->base.width = k->mode.hdisplay;
    k->base.height = k->mode.vdisplay;
    k->saved_crtc = drmModeGetCrtc(k->drm, k->crtc_id);
    if (dumb_create(k->drm, k->mode.hdisplay, k->mode.vdisplay, 24,
                    &k->fb[0]) < 0 ||
        dumb_create(k->drm, k->mode.hdisplay, k->mode.vdisplay, 24,
                    &k->fb[1]) < 0) {
        fprintf(stderr, "ukiyoe: cannot create scanout buffers: %s\n",
                strerror(errno));
        goto fail;
    }
    if (k->active && show_front(k) < 0) {
        fprintf(stderr, "ukiyoe: cannot set the display mode: %s\n",
                strerror(errno));
        goto fail;
    }
    /* The cursor buffer must be the size the driver reports (64 on many
     * GPUs, 128 or 256 on AMD); our images fit any size from 64 up. */
    uint64_t cw = UK_CURSOR_SIZE, ch = UK_CURSOR_SIZE;
    drmGetCap(k->drm, DRM_CAP_CURSOR_WIDTH, &cw);
    drmGetCap(k->drm, DRM_CAP_CURSOR_HEIGHT, &ch);
    k->cursor_w = (uint32_t)cw;
    k->cursor_h = (uint32_t)ch;
    if (cw >= UK_CURSOR_SIZE && ch >= UK_CURSOR_SIZE && cw <= 512 &&
        ch <= 512 &&
        dumb_create(k->drm, k->cursor_w, k->cursor_h, 0, &k->cursor) == 0) {
        fprintf(stderr, "ukiyoe: hardware cursor %ux%u\n", k->cursor_w,
                k->cursor_h);
        k->has_cursor = true;
        k->cursor_kind = UK_CURSOR_COUNT_; /* force the first image */
        set_cursor_image(k, UK_CURSOR_ARROW);
    } else {
        fprintf(stderr, "ukiyoe: no usable hardware cursor (driver size "
                        "%ux%u); pointer hidden\n",
                (unsigned)cw, (unsigned)ch);
    }
    k->px = k->base.width / 2.0;
    k->py = k->base.height / 2.0;
    move_cursor(k);

    /* Input. */
    k->keymap = uk_keymap_create(keyboard);
    k->udev = udev_new();
    if (!k->keymap || !k->udev)
        goto fail;
    k->li = libinput_udev_create_context(&li_iface, k, k->udev);
    if (!k->li ||
        libinput_udev_assign_seat(k->li, uk_session_seat(k->session)) < 0) {
        fprintf(stderr, "ukiyoe: cannot open input devices on %s\n",
                uk_session_seat(k->session));
        goto fail;
    }

    watch(k, k->drm);
    watch(k, libinput_get_fd(k->li));
    watch(k, k->timer);
    watch(k, uk_session_fd(k->session));
    fprintf(stderr, "ukiyoe: kms backend on %s (%s session)\n",
            uk_session_seat(k->session), uk_session_kind(k->session));
    return &k->base;

fail:
    kms_destroy(&k->base);
    return NULL;
}

/* ---- Probe ------------------------------------------------------------------- */

static const char *conn_type(uint32_t t)
{
    switch (t) {
    case DRM_MODE_CONNECTOR_VGA:         return "VGA";
    case DRM_MODE_CONNECTOR_DVII:        return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID:        return "DVI-D";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_HDMIA:       return "HDMI-A";
    case DRM_MODE_CONNECTOR_eDP:         return "eDP";
    case DRM_MODE_CONNECTOR_VIRTUAL:     return "Virtual";
    case DRM_MODE_CONNECTOR_DSI:         return "DSI";
    default:                             return "other";
    }
}

int uk_kms_probe(FILE *out)
{
    glob_t g;
    int gpus = 0;
    if (glob("/dev/dri/card*", 0, NULL, &g) != 0) {
        fprintf(out, "no /dev/dri/card* devices\n");
        return 0;
    }
    for (size_t i = 0; i < g.gl_pathc; i++) {
        /* Read-only questions only: no master, no mode setting. */
        int fd = open(g.gl_pathv[i], O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            fprintf(out, "%s: cannot open: %s\n", g.gl_pathv[i],
                    strerror(errno));
            continue;
        }
        drmVersion *v = drmGetVersion(fd);
        drmModeRes *res = drmModeGetResources(fd);
        uint64_t has_dumb = 0;
        drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &has_dumb);
        fprintf(out, "%s: driver %s, dumb buffers %s\n", g.gl_pathv[i],
                v ? v->name : "?", has_dumb ? "yes" : "no");
        drmFreeVersion(v);
        gpus++;
        for (int c = 0; res && c < res->count_connectors; c++) {
            drmModeConnector *cn = drmModeGetConnector(fd, res->connectors[c]);
            if (!cn)
                continue;
            fprintf(out, "  %s-%u: %s", conn_type(cn->connector_type),
                    cn->connector_type_id,
                    cn->connection == DRM_MODE_CONNECTED ? "connected"
                                                         : "disconnected");
            for (int m = 0; m < cn->count_modes && m < 4; m++)
                fprintf(out, "%s %ux%u@%u%s", m ? "," : ",", cn->modes[m].hdisplay,
                        cn->modes[m].vdisplay, cn->modes[m].vrefresh,
                        (cn->modes[m].type & DRM_MODE_TYPE_PREFERRED) ? "*" : "");
            fprintf(out, "%s\n", cn->count_modes > 4 ? ", ..." : "");
            drmModeFreeConnector(cn);
        }
        drmModeFreeResources(res);
        close(fd);
    }
    globfree(&g);
    return gpus;
}
