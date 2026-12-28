/* SPDX-License-Identifier: MIT */
/*
 * ukdm_kms.c - linux/display.h over KMS, for ukdm's greeter on Linux.
 *
 * dsp_fd is an epoll descriptor holding the card and an eventfd: the card
 * says when a flip is shown, and the eventfd stands in for that event
 * where a flip cannot be done (the driver refuses it, so the mode is set
 * again instead), so the greeter always hears that its present is shown.
 */

#define _GNU_SOURCE

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "display.h"

struct dsp {
    int                 fd;             /* the card */
    int                 ep, ev;         /* epoll, eventfd */
    char                path[64];
    uint32_t            conn, crtc;
    char                name[32];
    drmModeModeInfo     modes[DSP_MAXMODES];
    uint32_t            flags[DSP_MAXMODES];
    int                 nmodes;
    int                 mode;           /* the one set, -1 before */
    int                 shown;          /* the mode set on the CRTC */
    int                 presenting;     /* a flip not yet shown */
    int                 flipped;        /* set by the event handler */
    /* The cursor. */
    uint32_t            cur_handle;
    uint32_t            *cur_map;
    size_t              cur_size;
    int                 cur_hx, cur_hy, cur_x, cur_y, cur_on, cur_set;
};

static const char *conn_type(uint32_t t)
{
    switch (t) {
    case DRM_MODE_CONNECTOR_VGA:            return "VGA";
    case DRM_MODE_CONNECTOR_DVII:           return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID:           return "DVI-D";
    case DRM_MODE_CONNECTOR_DVIA:           return "DVI-A";
    case DRM_MODE_CONNECTOR_DisplayPort:    return "DP";
    case DRM_MODE_CONNECTOR_HDMIA:          return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB:          return "HDMI-B";
    case DRM_MODE_CONNECTOR_LVDS:           return "LVDS";
    case DRM_MODE_CONNECTOR_eDP:            return "eDP";
    case DRM_MODE_CONNECTOR_VIRTUAL:        return "Virtual";
    case DRM_MODE_CONNECTOR_DSI:            return "DSI";
#ifdef DRM_MODE_CONNECTOR_USB
    case DRM_MODE_CONNECTOR_USB:            return "USB";
#endif
    default:                                return "Unknown";
    }
}

/* A CRTC that can drive c: its encoder's now, else any it allows that no
 * other connector uses. 0 if none. */
static uint32_t pick_crtc(int fd, drmModeRes *res, drmModeConnector *c)
{
    uint32_t crtc = 0;

    if (c->encoder_id != 0) {
        drmModeEncoder *e = drmModeGetEncoder(fd, c->encoder_id);

        if (e != NULL) {
            crtc = e->crtc_id;
            drmModeFreeEncoder(e);
        }
        if (crtc != 0)
            return crtc;
    }
    for (int i = 0; i < c->count_encoders && crtc == 0; i++) {
        drmModeEncoder *e = drmModeGetEncoder(fd, c->encoders[i]);

        if (e == NULL)
            continue;
        for (int j = 0; j < res->count_crtcs && crtc == 0; j++)
            if ((e->possible_crtcs & (1u << j)) != 0)
                crtc = res->crtcs[j];
        drmModeFreeEncoder(e);
    }
    return crtc;
}

/*
 * The card's first connected output with modes, into d (the modes, the
 * CRTC and its current mode). 0, or -1 with errno (ENXIO: none).
 */
static int find_output(struct dsp *d)
{
    drmModeRes *res = drmModeGetResources(d->fd);
    int found = 0;

    if (res == NULL)
        return -1;
    for (int i = 0; i < res->count_connectors && !found; i++) {
        drmModeConnector *c = drmModeGetConnector(d->fd, res->connectors[i]);
        drmModeCrtc *cr;
        uint32_t crtc;

        if (c == NULL)
            continue;
        if (c->connection != DRM_MODE_CONNECTED || c->count_modes == 0 ||
            (crtc = pick_crtc(d->fd, res, c)) == 0) {
            drmModeFreeConnector(c);
            continue;
        }
        d->conn = c->connector_id;
        d->crtc = crtc;
        snprintf(d->name, sizeof(d->name), "%s-%u",
                 conn_type(c->connector_type), c->connector_type_id);
        d->nmodes = c->count_modes < DSP_MAXMODES ? c->count_modes :
            DSP_MAXMODES;
        cr = drmModeGetCrtc(d->fd, crtc);
        for (int m = 0; m < d->nmodes; m++) {
            d->modes[m] = c->modes[m];
            d->flags[m] = 0;
            if ((c->modes[m].type & DRM_MODE_TYPE_PREFERRED) != 0)
                d->flags[m] |= DSP_MODE_PREFERRED;
            if (cr != NULL && cr->mode_valid &&
                memcmp(&cr->mode, &c->modes[m], sizeof(cr->mode)) == 0)
                d->flags[m] |= DSP_MODE_CURRENT;
        }
        if (cr != NULL)
            drmModeFreeCrtc(cr);
        /* Nothing shown yet: the preferred mode (else the first) is the
         * one to keep. */
        {
            int cur = -1, pref = 0;

            for (int m = 0; m < d->nmodes; m++) {
                if ((d->flags[m] & DSP_MODE_CURRENT) != 0)
                    cur = m;
                if ((d->flags[m] & DSP_MODE_PREFERRED) != 0 && pref == 0)
                    pref = m;
            }
            if (cur < 0)
                d->flags[pref] |= DSP_MODE_CURRENT;
        }
        drmModeFreeConnector(c);
        found = 1;
    }
    drmModeFreeResources(res);
    if (!found) {
        errno = ENXIO;
        return -1;
    }
    return 0;
}

/* The card at path opened, or the first with a connected output. */
static int open_card(struct dsp *d, const char *card)
{
    glob_t g;
    int err = ENOENT;

    if (card != NULL && card[0] != '\0') {
        snprintf(d->path, sizeof(d->path), "%s", card);
        if ((d->fd = open(card, O_RDWR | O_CLOEXEC | O_NONBLOCK)) < 0)
            return -1;
        if (find_output(d) != 0) {
            err = errno;
            close(d->fd);
            d->fd = -1;
            errno = err;
            return -1;
        }
        return 0;
    }
    if (glob("/dev/dri/card[0-9]*", 0, NULL, &g) != 0) {
        errno = ENOENT;
        return -1;
    }
    for (size_t i = 0; i < g.gl_pathc; i++) {
        if ((d->fd = open(g.gl_pathv[i], O_RDWR | O_CLOEXEC |
                          O_NONBLOCK)) < 0) {
            err = errno;
            continue;
        }
        if (find_output(d) == 0) {
            snprintf(d->path, sizeof(d->path), "%s", g.gl_pathv[i]);
            globfree(&g);
            return 0;
        }
        err = errno;
        close(d->fd);
        d->fd = -1;
    }
    globfree(&g);
    errno = err;
    return -1;
}

struct dsp *dsp_open(const char *card)
{
    struct dsp *d = calloc(1, sizeof(*d));
    struct epoll_event ee;
    uint64_t cap = 0;
    int err;

    if (d == NULL)
        return NULL;
    d->fd = d->ep = d->ev = -1;
    d->mode = -1;
    if (open_card(d, card) != 0)
        goto fail;
    if (drmGetCap(d->fd, DRM_CAP_DUMB_BUFFER, &cap) != 0 || cap == 0) {
        errno = ENOTSUP;
        goto fail;
    }
    /* Opened first, we are master already; root may take it if no one
     * holds it. Anyone else holding it: EBUSY. */
    if (drmSetMaster(d->fd) != 0) {
        errno = EBUSY;
        goto fail;
    }
    if ((d->ep = epoll_create1(EPOLL_CLOEXEC)) < 0 ||
        (d->ev = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0)
        goto fail;
    memset(&ee, 0, sizeof(ee));
    ee.events = EPOLLIN;
    ee.data.fd = d->fd;
    if (epoll_ctl(d->ep, EPOLL_CTL_ADD, d->fd, &ee) != 0)
        goto fail;
    ee.data.fd = d->ev;
    if (epoll_ctl(d->ep, EPOLL_CTL_ADD, d->ev, &ee) != 0)
        goto fail;
    return d;
fail:
    err = errno;
    dsp_close(d);
    errno = err;
    return NULL;
}

static void cursor_free(struct dsp *d)
{
    if (d->cur_map != NULL)
        munmap(d->cur_map, d->cur_size);
    if (d->cur_handle != 0)
        (void)drmModeDestroyDumbBuffer(d->fd, d->cur_handle);
    d->cur_map = NULL;
    d->cur_handle = 0;
}

void dsp_close(struct dsp *d)
{
    if (d == NULL)
        return;
    if (d->fd >= 0) {
        if (d->cur_set)
            (void)drmModeSetCursor(d->fd, d->crtc, 0, 0, 0);
        cursor_free(d);
        (void)drmDropMaster(d->fd);
        close(d->fd);
        d->fd = -1;
    }
    dsp_detach(d);
}

void dsp_detach(struct dsp *d)
{
    if (d == NULL)
        return;
    if (d->fd >= 0)
        close(d->fd);
    if (d->ep >= 0)
        close(d->ep);
    if (d->ev >= 0)
        close(d->ev);
    if (d->cur_map != NULL)
        munmap(d->cur_map, d->cur_size);
    free(d);
}

int dsp_fd(const struct dsp *d)
{
    return d->ep;
}

int dsp_outputs(struct dsp *d, struct dsp_output *outs,
                struct dsp_mode *modes, int max)
{
    if (max < 1)
        return 0;
    snprintf(outs[0].name, sizeof(outs[0].name), "%s", d->name);
    outs[0].nmodes = (uint32_t)d->nmodes;
    for (int m = 0; m < d->nmodes; m++) {
        modes[m].width = d->modes[m].hdisplay;
        modes[m].height = d->modes[m].vdisplay;
        modes[m].refresh = d->modes[m].vrefresh;
        modes[m].flags = d->flags[m];
    }
    return 1;
}

int dsp_setmode(struct dsp *d, uint32_t out, uint32_t mode,
                struct dsp_size *sz)
{
    if (out != 0 || mode >= (uint32_t)d->nmodes) {
        errno = EINVAL;
        return -1;
    }
    d->mode = (int)mode;
    d->shown = 0;
    sz->width = d->modes[mode].hdisplay;
    sz->height = d->modes[mode].vdisplay;
    return 0;
}

/* A dumb buffer w by h, mapped: its handle, pitch and size. */
static uint32_t *dumb(struct dsp *d, uint32_t w, uint32_t h,
                      uint32_t *handle, uint32_t *pitch, size_t *size)
{
    uint64_t sz = 0, off = 0;
    uint32_t pt = 0;
    void *p;

    if (drmModeCreateDumbBuffer(d->fd, w, h, 32, 0, handle, &pt, &sz) != 0)
        return NULL;
    if (drmModeMapDumbBuffer(d->fd, *handle, &off) != 0 ||
        (p = mmap(NULL, (size_t)sz, PROT_READ | PROT_WRITE, MAP_SHARED,
                  d->fd, (off_t)off)) == MAP_FAILED) {
        int err = errno;

        (void)drmModeDestroyDumbBuffer(d->fd, *handle);
        errno = err;
        return NULL;
    }
    *pitch = pt;
    *size = (size_t)sz;
    return p;
}

int dsp_create(struct dsp *d, uint32_t w, uint32_t h, struct dsp_buf *b)
{
    memset(b, 0, sizeof(*b));
    if ((b->pixels = dumb(d, w, h, &b->handle, &b->pitch,
                          &b->size)) == NULL)
        return -1;
    if (drmModeAddFB(d->fd, w, h, 24, 32, b->pitch, b->handle,
                     &b->fb) != 0) {
        int err = errno;

        munmap(b->pixels, b->size);
        (void)drmModeDestroyDumbBuffer(d->fd, b->handle);
        memset(b, 0, sizeof(*b));
        errno = err;
        return -1;
    }
    b->width = w;
    b->height = h;
    return 0;
}

int dsp_destroy(struct dsp *d, struct dsp_buf *b)
{
    if (b->pixels != NULL)
        munmap(b->pixels, b->size);
    if (b->fb != 0)
        (void)drmModeRmFB(d->fd, b->fb);
    if (b->handle != 0)
        (void)drmModeDestroyDumbBuffer(d->fd, b->handle);
    memset(b, 0, sizeof(*b));
    return 0;
}

static void cursor_apply(struct dsp *d)
{
    if (!d->shown || d->cur_handle == 0)
        return;
    if (!d->cur_on) {
        if (d->cur_set)
            (void)drmModeSetCursor(d->fd, d->crtc, 0, 0, 0);
        d->cur_set = 0;
        return;
    }
    if (!d->cur_set) {
        if (drmModeSetCursor2(d->fd, d->crtc, d->cur_handle,
                              DSP_CURSOR_SIZE, DSP_CURSOR_SIZE,
                              d->cur_hx, d->cur_hy) != 0 &&
            drmModeSetCursor(d->fd, d->crtc, d->cur_handle,
                             DSP_CURSOR_SIZE, DSP_CURSOR_SIZE) != 0)
            return;
        d->cur_set = 1;
    }
    (void)drmModeMoveCursor(d->fd, d->crtc, d->cur_x - d->cur_hx,
                            d->cur_y - d->cur_hy);
}

/* A present shown without a flip event: the eventfd says so. */
static void fake_presented(struct dsp *d)
{
    uint64_t one = 1;

    d->presenting = 1;
    (void)write(d->ev, &one, sizeof(one));
}

int dsp_present(struct dsp *d, struct dsp_buf *b, const struct dsp_rect *r,
                int n)
{
    if (d->mode < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!d->shown) {
        if (drmModeSetCrtc(d->fd, d->crtc, b->fb, 0, 0, &d->conn, 1,
                           &d->modes[d->mode]) != 0)
            return -1;
        d->shown = 1;
        d->cur_set = 0;
        cursor_apply(d);
        fake_presented(d);
        return 0;
    }
    if (drmModePageFlip(d->fd, d->crtc, b->fb, DRM_MODE_PAGE_FLIP_EVENT,
                        d) == 0) {
        d->presenting = 1;
        return 0;
    }
    /* No flips here: the buffer shown by setting the mode again. */
    if (drmModeSetCrtc(d->fd, d->crtc, b->fb, 0, 0, &d->conn, 1,
                       &d->modes[d->mode]) != 0)
        return -1;
    if (n > 0) {
        drmModeClip clips[16];
        int k = n < 16 ? n : 16;

        for (int i = 0; i < k; i++) {
            clips[i].x1 = (uint16_t)r[i].x;
            clips[i].y1 = (uint16_t)r[i].y;
            clips[i].x2 = (uint16_t)(r[i].x + (int32_t)r[i].w);
            clips[i].y2 = (uint16_t)(r[i].y + (int32_t)r[i].h);
        }
        (void)drmModeDirtyFB(d->fd, b->fb, clips, (uint32_t)k);
    }
    fake_presented(d);
    return 0;
}

static void on_flip(int fd, unsigned int seq, unsigned int sec,
                    unsigned int usec, void *ud)
{
    struct dsp *d = ud;

    (void)fd;
    (void)seq;
    (void)sec;
    (void)usec;
    d->flipped = 1;
}

int dsp_event(struct dsp *d, struct dsp_event *ev, int timeout_ms)
{
    drmEventContext ctx;
    struct pollfd p[2];
    uint64_t v;

    memset(&ctx, 0, sizeof(ctx));
    ctx.version = 2;
    ctx.page_flip_handler = on_flip;
    for (;;) {
        if (read(d->ev, &v, sizeof(v)) == (ssize_t)sizeof(v)) {
            d->presenting = 0;
            ev->type = DSP_EV_PRESENTED;
            return 1;
        }
        p[0].fd = d->fd;
        p[0].events = POLLIN;
        p[1].fd = d->ev;
        p[1].events = POLLIN;
        if (poll(p, 2, timeout_ms) < 0)
            return errno == EINTR ? 0 : -1;
        if ((p[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            return -1;
        if ((p[1].revents & POLLIN) != 0)
            continue;
        if ((p[0].revents & POLLIN) == 0)
            return 0;
        d->flipped = 0;
        if (drmHandleEvent(d->fd, &ctx) != 0)
            return errno == EAGAIN ? 0 : -1;
        if (d->flipped) {
            d->presenting = 0;
            ev->type = DSP_EV_PRESENTED;
            return 1;
        }
        timeout_ms = 0;
    }
}

int dsp_state(struct dsp *d, struct dsp_state *st)
{
    struct dsp_event ev;
    int r;

    while ((r = dsp_event(d, &ev, 0)) > 0)
        ;
    st->presenting = d->presenting;
    return r < 0 ? -1 : 0;
}

int dsp_cursor_image(struct dsp *d, const uint32_t *argb, int hx, int hy)
{
    uint32_t pitch;

    if (d->cur_handle == 0 &&
        (d->cur_map = dumb(d, DSP_CURSOR_SIZE, DSP_CURSOR_SIZE,
                           &d->cur_handle, &pitch, &d->cur_size)) == NULL) {
        d->cur_handle = 0;
        return -1;
    }
    memcpy(d->cur_map, argb,
           (size_t)DSP_CURSOR_SIZE * DSP_CURSOR_SIZE * sizeof(*argb));
    d->cur_hx = hx;
    d->cur_hy = hy;
    d->cur_set = 0;                     /* the new image set again */
    cursor_apply(d);
    return 0;
}

int dsp_cursor_move(struct dsp *d, int x, int y, int visible)
{
    d->cur_x = x;
    d->cur_y = y;
    d->cur_on = visible;
    cursor_apply(d);
    return 0;
}

int dsp_probe(const char *card, FILE *f)
{
    struct dsp d;
    drmVersion *v;

    memset(&d, 0, sizeof(d));
    d.fd = -1;
    if (open_card(&d, card) != 0)
        return -1;
    v = drmGetVersion(d.fd);
    fprintf(f, "card: %s (%s)\noutput: %s\n", d.path,
            v != NULL ? v->name : "?", d.name);
    if (v != NULL)
        drmFreeVersion(v);
    for (int m = 0; m < d.nmodes; m++)
        fprintf(f, "  %ux%u@%u%s%s\n", d.modes[m].hdisplay,
                d.modes[m].vdisplay, d.modes[m].vrefresh,
                (d.flags[m] & DSP_MODE_CURRENT) != 0 ? " current" : "",
                (d.flags[m] & DSP_MODE_PREFERRED) != 0 ? " preferred" : "");
    close(d.fd);
    return 0;
}
