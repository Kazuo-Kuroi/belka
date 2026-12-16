/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * libdisplay: the client's side. Each call sends its request and waits
 * for the reply; events that come first are kept, in order, for
 * dsp_event().
 */

#define _DEFAULT_SOURCE

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "display.h"

#define NEVENTS         32

struct dsp {
        int             d_fd;
        uint32_t        d_seq;
        char            d_driver[sizeof(((struct dsp_hello *)0)->driver) + 1];
        struct dsp_event d_ev[NEVENTS];
        unsigned int    d_evhead, d_evcount;
        union {
                struct dsp_hdr  h;
                uint8_t         b[DSP_MAXBODY];
        } d_body;                       /* a reply's or an event's */
};

/* An event kept; the oldest dropped if there is no room. */
static void
keep_event(struct dsp *d, const struct dsp_hdr *h, const void *body)
{
        struct dsp_event *e;

        if (h->h_type != DSP_EV_PRESENTED ||
            h->h_len != sizeof(struct dsp_presented))
                return;                 /* one this does not know */
        if (d->d_evcount == NEVENTS) {
                d->d_evhead = (d->d_evhead + 1) % NEVENTS;
                d->d_evcount--;
        }
        e = &d->d_ev[(d->d_evhead + d->d_evcount++) % NEVENTS];
        e->type = h->h_type;
        memcpy(&e->presented, body, sizeof(e->presented));
}

/*
 * A request and its reply: the reply's body (at most max bytes) into
 * out, its length in *len, and its descriptor in *fd if fd is not NULL.
 * 0, or -1 with errno (the reply's error).
 */
static int
call(struct dsp *d, uint32_t type, const void *req, size_t reqlen,
    void *out, size_t max, size_t *len, int *fd)
{
        uint32_t seq = ++d->d_seq;
        struct dsp_hdr h;
        int got;

        if (seq == 0)
                seq = d->d_seq = 1;
        if (fd != NULL)
                *fd = -1;
        if (dsp_send(d->d_fd, type, seq, 0, req, reqlen, -1) != 0)
                return -1;
        for (;;) {
                if (dsp_recv(d->d_fd, &h, d->d_body.b, sizeof(d->d_body.b),
                    &got) != 0) {
                        if (errno == 0)
                                errno = EPIPE;
                        return -1;
                }
                if (h.h_seq == 0) {
                        if (got >= 0)
                                close(got);
                        keep_event(d, &h, d->d_body.b);
                        continue;
                }
                if (h.h_seq != seq || h.h_type != type) {
                        if (got >= 0)
                                close(got);
                        errno = EPROTO;
                        return -1;
                }
                break;
        }
        if (h.h_error != 0) {
                if (got >= 0)
                        close(got);
                errno = h.h_error;
                return -1;
        }
        if (h.h_len > max) {
                if (got >= 0)
                        close(got);
                errno = EPROTO;
                return -1;
        }
        memcpy(out, d->d_body.b, h.h_len);
        if (len != NULL)
                *len = h.h_len;
        if (fd != NULL)
                *fd = got;
        else if (got >= 0)
                close(got);
        return 0;
}

/* d's connection greeted: 0, or -1 (d's descriptor left to the caller). */
static int
greet(struct dsp *d)
{
        struct dsp_hello hello = { DSP_VERSION, 0, { 0 } };

        if (call(d, DSP_HELLO, &hello, sizeof(hello), &hello, sizeof(hello),
            NULL, NULL) != 0)
                return -1;
        if (hello.version != DSP_VERSION) {
                errno = EPROTONOSUPPORT;
                return -1;
        }
        memcpy(d->d_driver, hello.driver, sizeof(hello.driver));
        return 0;
}

struct dsp *
dsp_open_fd(int fd)
{
        struct dsp *d;
        int e;

        if (fd < 0) {
                errno = EBADF;
                return NULL;
        }
        if ((d = calloc(1, sizeof(*d))) == NULL)
                return NULL;
        d->d_fd = fd;
        if (greet(d) == 0)
                return d;
        e = errno;
        close(fd);
        free(d);
        errno = e;
        return NULL;
}

struct dsp *
dsp_open(const char *path)
{
        struct sockaddr_un sun = { .sun_family = AF_UNIX };
        struct dsp *d;
        const char *env;
        int e;

        if (path == NULL && (env = getenv(DSP_FD_ENV)) != NULL &&
            *env != '\0') {
                char *end;
                long fd = strtol(env, &end, 10);

                if (*end != '\0' || fd < 0 || fd > 1 << 20) {
                        errno = EBADF;
                        return NULL;
                }
                (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC);
                return dsp_open_fd((int)fd);
        }
        if (path == NULL)
                path = DSP_SOCKET;
        if (strlen(path) >= sizeof(sun.sun_path)) {
                errno = ENAMETOOLONG;
                return NULL;
        }
        strcpy(sun.sun_path, path);
        if ((d = calloc(1, sizeof(*d))) == NULL)
                return NULL;
        if ((d->d_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
                goto fail;
        if (connect(d->d_fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
                goto fail;
        if (greet(d) == 0)
                return d;
fail:
        e = errno;
        if (d->d_fd >= 0)
                close(d->d_fd);
        free(d);
        errno = e;
        return NULL;
}

void
dsp_close(struct dsp *d)
{
        close(d->d_fd);
        free(d);
}

int
dsp_fd(const struct dsp *d)
{
        return d->d_fd;
}

const char *
dsp_driver(const struct dsp *d)
{
        return d->d_driver;
}

int
dsp_outputs(struct dsp *d, struct dsp_output *outs, struct dsp_mode *modes,
    unsigned int max)
{
        static uint8_t b[sizeof(uint32_t) + DSP_MAXOUTPUTS *
            (sizeof(struct dsp_output) + DSP_MAXMODES *
            sizeof(struct dsp_mode))];
        size_t len, off = sizeof(uint32_t);
        uint32_t n;

        if (call(d, DSP_OUTPUTS, NULL, 0, b, sizeof(b), &len, NULL) != 0)
                return -1;
        if (len < sizeof(n))
                goto bad;
        memcpy(&n, b, sizeof(n));
        for (uint32_t i = 0; i < n; i++) {
                struct dsp_output o;

                if (len - off < sizeof(o))
                        goto bad;
                memcpy(&o, b + off, sizeof(o));
                off += sizeof(o);
                if (o.nmodes > DSP_MAXMODES ||
                    (len - off) / sizeof(struct dsp_mode) < o.nmodes)
                        goto bad;
                if (i < max) {
                        outs[i] = o;
                        memcpy(modes + (size_t)i * DSP_MAXMODES, b + off,
                            o.nmodes * sizeof(struct dsp_mode));
                }
                off += o.nmodes * sizeof(struct dsp_mode);
        }
        return (int)(n < max ? n : max);
bad:
        errno = EPROTO;
        return -1;
}

int
dsp_setmode(struct dsp *d, uint32_t output, uint32_t mode,
    struct dsp_size *size)
{
        struct dsp_setmode r = { output, mode };

        return call(d, DSP_SETMODE, &r, sizeof(r), size, sizeof(*size), NULL,
            NULL);
}

int
dsp_create(struct dsp *d, uint32_t w, uint32_t h, struct dsp_buf *buf)
{
        struct dsp_create r = { w, h, DSP_FMT_XRGB8888 };
        struct dsp_buffer b;
        void *p;
        int fd;

        if (call(d, DSP_CREATE, &r, sizeof(r), &b, sizeof(b), NULL, &fd) != 0)
                return -1;
        if (fd < 0) {
                errno = EPROTO;
                return -1;
        }
        p = mmap(NULL, (size_t)b.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
            0);
        if (p == MAP_FAILED) {
                int e = errno;
                struct dsp_id id = { b.id };

                close(fd);
                (void)call(d, DSP_DESTROY, &id, sizeof(id), NULL, 0, NULL,
                    NULL);
                errno = e;
                return -1;
        }
        buf->id = b.id;
        buf->width = w;
        buf->height = h;
        buf->pitch = b.pitch;
        buf->size = (size_t)b.size;
        buf->pixels = p;
        buf->fd = fd;
        return 0;
}

int
dsp_destroy(struct dsp *d, struct dsp_buf *buf)
{
        struct dsp_id id = { buf->id };

        (void)munmap(buf->pixels, buf->size);
        close(buf->fd);
        buf->pixels = NULL;
        buf->fd = -1;
        return call(d, DSP_DESTROY, &id, sizeof(id), NULL, 0, NULL, NULL);
}

int
dsp_present(struct dsp *d, const struct dsp_buf *buf,
    const struct dsp_rect *rects, unsigned int n)
{
        struct {
                struct dsp_present p;
                struct dsp_rect r[DSP_MAXRECTS];
        } m;

        if (n > DSP_MAXRECTS)
                n = 0;                  /* too many: the whole buffer */
        m.p.id = buf->id;
        m.p.nrects = n;
        if (n > 0)
                memcpy(m.r, rects, n * sizeof(*rects));
        return call(d, DSP_PRESENT, &m, sizeof(m.p) + n * sizeof(*rects),
            NULL, 0, NULL, NULL);
}

int
dsp_cursor_image(struct dsp *d, const uint32_t *pixels, int hotx, int hoty)
{
        static struct dsp_cursor_image c;

        c.hotx = hotx;
        c.hoty = hoty;
        memcpy(c.pixels, pixels, sizeof(c.pixels));
        return call(d, DSP_CURSOR_IMAGE, &c, sizeof(c), NULL, 0, NULL, NULL);
}

int
dsp_cursor_move(struct dsp *d, int x, int y, int visible)
{
        struct dsp_cursor_move m = { x, y, visible != 0 };

        return call(d, DSP_CURSOR_MOVE, &m, sizeof(m), NULL, 0, NULL, NULL);
}

int
dsp_state(struct dsp *d, struct dsp_state *st)
{
        return call(d, DSP_STATE, NULL, 0, st, sizeof(*st), NULL, NULL);
}

int
dsp_event(struct dsp *d, struct dsp_event *ev, int wait)
{
        struct dsp_hdr h;
        int fd;

        while (d->d_evcount == 0) {
                struct pollfd p = { d->d_fd, POLLIN, 0 };

                if (poll(&p, 1, wait ? -1 : 0) < 0) {
                        if (errno == EINTR)
                                continue;
                        return -1;
                }
                if (p.revents == 0)
                        return 0;
                if (dsp_recv(d->d_fd, &h, d->d_body.b, sizeof(d->d_body.b),
                    &fd) != 0)
                        return -1;
                if (fd >= 0)
                        close(fd);
                if (h.h_seq == 0)
                        keep_event(d, &h, d->d_body.b);
        }
        *ev = d->d_ev[d->d_evhead];
        d->d_evhead = (d->d_evhead + 1) % NEVENTS;
        d->d_evcount--;
        return 1;
}
