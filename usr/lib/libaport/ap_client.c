/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * libaport: a client's side. Events that come while a request waits
 * for its reply are kept, in order, for ap_event; a wake already kept
 * is not kept twice.
 */

#define _DEFAULT_SOURCE

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "aport.h"

#define NKEPT   16

struct aport {
        int             s;
        int             gone;
        uint32_t        seq;
        /* Events kept: a ring of them. */
        struct ap_event kept[NKEPT];
        unsigned int    kfirst, kcount;
        /* The port. */
        struct ap_ring  *ring;
        uint8_t         *data;
        size_t          size;
        uint32_t        frames, framebytes;
        uint64_t        written;        /* r_write: ours */
        int             started;
        int             rec;            /* a recording port */
        uint8_t         buf[AP_MAXBODY];        /* a message's body */
};

static int
gone(struct aport *ap)
{
        ap->gone = 1;
        errno = EPIPE;
        return -1;
}

struct aport *
ap_connect(const char *path)
{
        struct sockaddr_un sa;
        struct aport *ap;
        int e;

        if (path == NULL && (path = getenv(AP_SOCKET_ENV)) == NULL)
                path = AP_SOCKET;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        if (strlen(path) >= sizeof(sa.sun_path)) {
                errno = ENAMETOOLONG;
                return NULL;
        }
        strcpy(sa.sun_path, path);
        if ((ap = calloc(1, sizeof(*ap))) == NULL)
                return NULL;
        if ((ap->s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
                goto fail;
        if (connect(ap->s, (struct sockaddr *)&sa, sizeof(sa)) != 0)
                goto fail;
        {
                struct ap_hello hi = { AP_VERSION, 0 }, out;
                struct ap_hdr h;
                int fd;

                if (ap_send(ap->s, AP_HELLO, ++ap->seq, 0, &hi, sizeof(hi),
                    -1, 0) != 0 ||
                    ap_recv(ap->s, &h, &out, sizeof(out), &fd) != 0) {
                        if (errno == 0)
                                errno = EPIPE;
                        goto fail;
                }
                if (fd >= 0)
                        close(fd);
                if (h.h_error != 0 || h.h_len != sizeof(out) ||
                    out.version != AP_VERSION) {
                        errno = h.h_error != 0 ? h.h_error : EPROTO;
                        goto fail;
                }
        }
        return ap;
fail:
        e = errno;
        if (ap->s >= 0)
                close(ap->s);
        free(ap);
        errno = e;
        return NULL;
}

void
ap_close(struct aport *ap)
{
        if (ap == NULL)
                return;
        if (ap->ring != NULL)
                munmap(ap->ring, ap->size);
        close(ap->s);
        free(ap);
}

int
ap_fd(const struct aport *ap)
{
        return ap->s;
}

static void
keep(struct aport *ap, const struct ap_hdr *h, const void *body)
{
        struct ap_event *ev;

        if (h->h_type == AP_EV_WAKE)
                for (unsigned int i = 0; i < ap->kcount; i++)
                        if (ap->kept[(ap->kfirst + i) % NKEPT].type ==
                            AP_EV_WAKE)
                                return;
        if (ap->kcount == NKEPT) {      /* the oldest goes */
                ap->kfirst = (ap->kfirst + 1) % NKEPT;
                ap->kcount--;
        }
        ev = &ap->kept[(ap->kfirst + ap->kcount++) % NKEPT];
        memset(ev, 0, sizeof(*ev));
        ev->type = h->h_type;
        if (h->h_type == AP_EV_DROPOUT &&
            h->h_len == sizeof(ev->dropout))
                memcpy(&ev->dropout, body, sizeof(ev->dropout));
}

/* One message in; an event kept. 0, or -1 (gone). */
static int
take(struct aport *ap, struct ap_hdr *h, void *buf, int *fd)
{
        if (ap->gone)
                return gone(ap);
        if (ap_recv(ap->s, h, buf, AP_MAXBODY, fd) != 0)
                return gone(ap);
        if (h->h_seq == 0)
                keep(ap, h, buf);
        return 0;
}

/* A request and its reply (its body into out, its descriptor *fdp). */
static int
request(struct aport *ap, uint32_t type, const void *body, size_t len,
    void *out, size_t outlen, int *fdp)
{
        uint32_t seq = ++ap->seq;
        struct ap_hdr h;
        int fd;

        if (fdp != NULL)
                *fdp = -1;
        if (ap->gone)
                return gone(ap);
        if (ap_send(ap->s, type, seq, 0, body, len, -1, 0) != 0)
                return gone(ap);
        for (;;) {
                if (take(ap, &h, ap->buf, &fd) != 0)
                        return -1;
                if (h.h_seq == 0)
                        continue;
                if (h.h_seq != seq || h.h_type != type) {
                        if (fd >= 0)
                                close(fd);
                        return gone(ap);        /* out of step */
                }
                if (h.h_error != 0) {
                        if (fd >= 0)
                                close(fd);
                        errno = h.h_error;
                        return -1;
                }
                if (out != NULL)
                        memcpy(out, ap->buf,
                            h.h_len < outlen ? h.h_len : outlen);
                if (fdp != NULL)
                        *fdp = fd;
                else if (fd >= 0)
                        close(fd);
                return 0;
        }
}

static int
port_open(struct aport *ap, uint32_t type, const struct ap_format *f,
    uint32_t frames, uint32_t fillpoint)
{
        struct ap_open o;
        struct ap_opened op;
        void *m;
        int fd, e;

        if (ap->ring != NULL) {
                errno = EBUSY;
                return -1;
        }
        memset(&o, 0, sizeof(o));
        o.format = *f;
        o.frames = frames;
        o.fillpoint = fillpoint;
        memset(&op, 0, sizeof(op));
        if (request(ap, type, &o, sizeof(o), &op, sizeof(op), &fd) != 0)
                return -1;
        if (fd < 0) {
                errno = EPROTO;
                return -1;
        }
        m = mmap(NULL, op.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        e = errno;
        close(fd);
        if (m == MAP_FAILED) {
                errno = e;
                return -1;
        }
        ap->ring = m;
        ap->size = op.size;
        ap->frames = op.frames;
        ap->framebytes = op.framebytes;
        if (ap->ring->r_magic != AP_RING_MAGIC ||
            ap->ring->r_frames != op.frames ||
            (uint64_t)ap->ring->r_dataoff + (uint64_t)op.frames *
            op.framebytes > op.size) {
                munmap(m, op.size);
                ap->ring = NULL;
                errno = EPROTO;
                return -1;
        }
        ap->data = (uint8_t *)m + ap->ring->r_dataoff;
        ap->written = 0;
        ap->started = 0;
        ap->rec = type == AP_OPENREC;
        return 0;
}

int
ap_open(struct aport *ap, const struct ap_format *f, uint32_t frames,
    uint32_t fillpoint)
{
        return port_open(ap, AP_OPEN, f, frames, fillpoint);
}

int
ap_record_open(struct aport *ap, const struct ap_format *f, uint32_t frames,
    uint32_t fillpoint)
{
        return port_open(ap, AP_OPENREC, f, frames, fillpoint);
}

uint32_t
ap_readable(struct aport *ap)
{
        uint64_t r;

        if (ap->ring == NULL || !ap->rec)
                return 0;
        r = __atomic_load_n(&ap->ring->r_read, __ATOMIC_ACQUIRE);
        if (r < ap->written || r - ap->written > ap->frames)
                return 0;               /* not the server's: none */
        return (uint32_t)(r - ap->written);
}

uint32_t
ap_read(struct aport *ap, void *dst, uint32_t n)
{
        uint8_t *p = dst;
        uint32_t have = ap_readable(ap), done = 0;

        if (n > have)
                n = have;
        while (done < n) {
                uint32_t off = (uint32_t)((ap->written + done) % ap->frames);
                uint32_t k = ap->frames - off;

                if (k > n - done)
                        k = n - done;
                memcpy(p + (size_t)done * ap->framebytes,
                    ap->data + (size_t)off * ap->framebytes,
                    (size_t)k * ap->framebytes);
                done += k;
        }
        ap->written += done;
        __atomic_store_n(&ap->ring->r_write, ap->written, __ATOMIC_RELEASE);
        return done;
}

int
ap_record(struct aport *ap, void *dst, uint32_t n)
{
        uint8_t *p = dst;
        struct ap_event ev;

        if (ap->ring == NULL || !ap->rec) {
                errno = EBADF;
                return -1;
        }
        for (;;) {
                uint32_t k = ap_read(ap, p, n);

                p += (size_t)k * ap->framebytes;
                n -= k;
                if (n == 0)
                        return 0;
                if (!ap->started && ap_start(ap) != 0)
                        return -1;
                if (ap_readable(ap) == 0 && ap_event(ap, &ev, -1) < 0)
                        return -1;
        }
}

uint32_t
ap_frames(const struct aport *ap)
{
        return ap->frames;
}

uint32_t
ap_framebytes(const struct aport *ap)
{
        return ap->framebytes;
}

uint32_t
ap_fillable(struct aport *ap)
{
        uint64_t r;

        if (ap->ring == NULL)
                return 0;
        if (ap->rec)
                return 0;
        r = __atomic_load_n(&ap->ring->r_read, __ATOMIC_ACQUIRE);
        if (r > ap->written || ap->written - r > ap->frames)
                return 0;               /* not the server's: none */
        return ap->frames - (uint32_t)(ap->written - r);
}

uint32_t
ap_write(struct aport *ap, const void *src, uint32_t n)
{
        const uint8_t *p = src;
        uint32_t room = ap_fillable(ap), done = 0;

        if (n > room)
                n = room;
        while (done < n) {
                uint32_t off = (uint32_t)((ap->written + done) % ap->frames);
                uint32_t k = ap->frames - off;

                if (k > n - done)
                        k = n - done;
                memcpy(ap->data + (size_t)off * ap->framebytes,
                    p + (size_t)done * ap->framebytes,
                    (size_t)k * ap->framebytes);
                done += k;
        }
        ap->written += done;
        __atomic_store_n(&ap->ring->r_write, ap->written, __ATOMIC_RELEASE);
        return done;
}

int
ap_play(struct aport *ap, const void *src, uint32_t n)
{
        const uint8_t *p = src;
        struct ap_event ev;

        if (ap->ring == NULL) {
                errno = EBADF;
                return -1;
        }
        for (;;) {
                uint32_t k = ap_write(ap, p, n);

                p += (size_t)k * ap->framebytes;
                n -= k;
                if (n == 0)
                        return 0;
                if (!ap->started && ap_start(ap) != 0)
                        return -1;
                /* No room: wait to be woken (another event, look again). */
                if (ap_fillable(ap) == 0 && ap_event(ap, &ev, -1) < 0)
                        return -1;
        }
}

int
ap_start(struct aport *ap)
{
        if (request(ap, AP_START, NULL, 0, NULL, 0, NULL) != 0)
                return -1;
        ap->started = 1;
        return 0;
}

int
ap_stop(struct aport *ap)
{
        if (request(ap, AP_STOP, NULL, 0, NULL, 0, NULL) != 0)
                return -1;
        ap->started = 0;
        return 0;
}

int
ap_flush(struct aport *ap)
{
        return request(ap, AP_FLUSH, NULL, 0, NULL, 0, NULL);
}

int
ap_drain(struct aport *ap)
{
        struct ap_event ev;

        /* Drained events from before are not this drain's. */
        for (unsigned int i = 0; i < ap->kcount; i++)
                if (ap->kept[(ap->kfirst + i) % NKEPT].type ==
                    AP_EV_DRAINED)
                        ap->kept[(ap->kfirst + i) % NKEPT].type = 0;
        if (request(ap, AP_DRAIN, NULL, 0, NULL, 0, NULL) != 0)
                return -1;
        ap->started = 1;
        do {
                if (ap_event(ap, &ev, -1) < 0)
                        return -1;
        } while (ev.type != AP_EV_DRAINED);
        ap->started = 0;
        return 0;
}

int
ap_setvol(struct aport *ap, int32_t level, int mute)
{
        struct ap_volume v = { level, mute != 0 };

        return request(ap, AP_SETVOL, &v, sizeof(v), NULL, 0, NULL);
}

uint64_t
ap_written(const struct aport *ap)
{
        return ap->written;
}

uint64_t
ap_dropped(const struct aport *ap)
{
        return ap->ring == NULL ? 0 :
            __atomic_load_n(&ap->ring->r_dropped, __ATOMIC_ACQUIRE);
}

int
ap_position(struct aport *ap, uint64_t *frame, int64_t *ns)
{
        struct ap_ring *r = ap->ring;

        if (r == NULL) {
                errno = EBADF;
                return -1;
        }
        for (int tries = 0; tries < 1000; tries++) {
                uint32_t s1 = __atomic_load_n(&r->r_seq, __ATOMIC_ACQUIRE);
                uint64_t f = __atomic_load_n(&r->r_tframe, __ATOMIC_RELAXED);
                int64_t t = __atomic_load_n(&r->r_ttime, __ATOMIC_RELAXED);

                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if ((s1 & 1) != 0 ||
                    __atomic_load_n(&r->r_seq, __ATOMIC_RELAXED) != s1)
                        continue;
                if (s1 == 0 || t == 0) {
                        errno = EAGAIN;
                        return -1;
                }
                *frame = f;
                *ns = t;
                return 0;
        }
        errno = EAGAIN;
        return -1;
}

static int64_t
now_ms(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int
ap_event(struct aport *ap, struct ap_event *ev, int ms)
{
        int64_t end = now_ms() + ms;

        for (;;) {
                struct pollfd p = { ap->s, POLLIN, 0 };
                struct ap_hdr h;
                int left = -1, fd, n;

                while (ap->kcount > 0) {
                        *ev = ap->kept[ap->kfirst];
                        ap->kfirst = (ap->kfirst + 1) % NKEPT;
                        ap->kcount--;
                        if (ev->type != 0)
                                return 1;
                }
                if (ap->gone)
                        return gone(ap);
                if (ms >= 0 && (left = (int)(end - now_ms())) < 0)
                        left = 0;
                if ((n = poll(&p, 1, left)) < 0 && errno != EINTR)
                        return -1;
                if (n == 0)
                        return 0;
                if (n < 0)
                        continue;
                if (take(ap, &h, ap->buf, &fd) != 0)
                        return -1;
                if (fd >= 0)
                        close(fd);
        }
}

int
ap_devices(struct aport *ap, struct ap_devices *d)
{
        memset(d, 0, sizeof(*d));
        return request(ap, AP_DEVICES, NULL, 0, d, sizeof(*d), NULL);
}

int
ap_setdevice(struct aport *ap, uint32_t unit)
{
        struct ap_unit u = { unit };

        return request(ap, AP_SETDEVICE, &u, sizeof(u), NULL, 0, NULL);
}

int
ap_devvol(struct aport *ap, uint32_t unit, int32_t level, int mute)
{
        struct ap_devvol dv;

        memset(&dv, 0, sizeof(dv));
        dv.unit = unit;
        dv.volume.level = level;
        dv.volume.mute = mute != 0;
        return request(ap, AP_DEVVOL, &dv, sizeof(dv), NULL, 0, NULL);
}
