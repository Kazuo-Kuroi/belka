/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * audiodtest: audiod, as rc.d started it, over its socket, with QEMU's
 * HDA its one device (test-boot). The handshake and the requests'
 * checks; a port's ring as given; a 48 kHz port played at its rate,
 * woken at its fill point, the device audiod's while it plays; a
 * 44.1 kHz mono float port beside it; a dropout when one is starved,
 * and the other on; stop, flush and drain; the levels and the device
 * chosen; a ring spoiled by its client (and not shrunk: tmpfs keeps a
 * mapped file whole), and a body too long; another user's port; and
 * the device let go once nothing plays. -v: the rates measured.
 */

#define _DEFAULT_SOURCE

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../lib/libaport/aport_proto.h"

static int failures;
static int verbose;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("audiodtest: %d: %s (errno %d)\n",       \
                            __LINE__, #expr, errno);                    \
                        failures++;                                     \
                }                                                       \
        } while (0)

struct conn {
        int             s;
        uint32_t        seq;
        int             wakes, drops, drained, closed;
        struct ap_dropout drop;
        /* The port. */
        struct ap_ring  *ring;
        uint8_t         *data;
        size_t          size;
        int             fd;
        uint32_t        frames, fb, rate, channels, encoding;
        uint64_t        written;        /* frames of the tone */
};

static int64_t
now_ns(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void
sleep_ms(int ms)
{
        struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

        nanosleep(&ts, NULL);
}

static int
conn_open(struct conn *c)
{
        struct sockaddr_un sa;

        memset(c, 0, sizeof(*c));
        c->fd = -1;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strcpy(sa.sun_path, AP_SOCKET);
        if ((c->s = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
                return -1;
        if (connect(c->s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
                close(c->s);
                return -1;
        }
        return 0;
}

static void
conn_close(struct conn *c)
{
        if (c->ring != NULL)
                munmap(c->ring, c->size);
        if (c->fd >= 0)
                close(c->fd);
        close(c->s);
        c->ring = NULL;
}

/* An event, counted. */
static void
event(struct conn *c, const struct ap_hdr *h, const void *body)
{
        switch (h->h_type) {
        case AP_EV_WAKE:
                c->wakes++;
                break;
        case AP_EV_DROPOUT:
                c->drops++;
                memcpy(&c->drop, body, sizeof(c->drop));
                break;
        case AP_EV_DRAINED:
                c->drained++;
                break;
        }
}

/* The next message, an event counted: 0, or -1 (closed, or error). */
static int
conn_next(struct conn *c, struct ap_hdr *h, void *buf, int *fd)
{
        if (ap_recv(c->s, h, buf, AP_MAXBODY, fd) != 0) {
                c->closed = 1;
                return -1;
        }
        if (h->h_seq == 0)
                event(c, h, buf);
        return 0;
}

/* A request: the reply's error (or -1); its body into out. */
static int
req(struct conn *c, uint32_t type, const void *body, size_t len, void *out,
    size_t outlen, int *fdp)
{
        static uint8_t buf[AP_MAXBODY];
        struct ap_hdr h;
        uint32_t seq = ++c->seq;
        int fd;

        if (ap_send(c->s, type, seq, 0, body, len, -1, 0) != 0)
                return -1;
        for (;;) {
                if (conn_next(c, &h, buf, &fd) != 0)
                        return -1;
                if (h.h_seq == 0)
                        continue;
                if (h.h_seq != seq || h.h_type != type) {
                        if (fd >= 0)
                                close(fd);
                        return -1;
                }
                if (out != NULL && h.h_len <= outlen)
                        memcpy(out, buf, h.h_len);
                if (fdp != NULL)
                        *fdp = fd;
                else if (fd >= 0)
                        close(fd);
                return h.h_error;
        }
}

/* Events for up to ms; 0 when the socket closes. */
static int
pump(struct conn *c, int ms)
{
        static uint8_t buf[AP_MAXBODY];
        int64_t end = now_ns() + (int64_t)ms * 1000000;
        struct pollfd p = { c->s, POLLIN, 0 };

        while (!c->closed) {
                int64_t left = (end - now_ns()) / 1000000;
                struct ap_hdr h;
                int fd;

                if (left <= 0)
                        return 1;
                if (poll(&p, 1, (int)left) <= 0)
                        continue;
                if (conn_next(c, &h, buf, &fd) == 0 && fd >= 0)
                        close(fd);
        }
        return 0;
}

static int
hello(struct conn *c)
{
        struct ap_hello hi = { AP_VERSION, 0 }, out;

        memset(&out, 0, sizeof(out));
        return req(c, AP_HELLO, &hi, sizeof(hi), &out, sizeof(out), NULL) ||
            out.version != AP_VERSION;
}

static int
port_open(struct conn *c, uint32_t enc, uint32_t rate, uint32_t ch,
    uint32_t frames, uint32_t fillpoint)
{
        struct ap_open o = { { enc, rate, ch }, frames, fillpoint };
        struct ap_opened op;
        void *m;
        int err;

        memset(&op, 0, sizeof(op));
        if ((err = req(c, AP_OPEN, &o, sizeof(o), &op, sizeof(op),
            &c->fd)) != 0)
                return err;
        if (c->fd < 0 || (m = mmap(NULL, op.size, PROT_READ | PROT_WRITE,
            MAP_SHARED, c->fd, 0)) == MAP_FAILED)
                return -1;
        c->ring = m;
        c->size = op.size;
        c->data = (uint8_t *)m + c->ring->r_dataoff;
        c->frames = op.frames;
        c->fb = op.framebytes;
        c->rate = rate;
        c->channels = ch;
        c->encoding = enc;
        return 0;
}

/* The tone (440 Hz) into the ring, up to max frames: how many. */
static uint32_t
port_fill(struct conn *c, uint32_t max)
{
        uint64_t r = __atomic_load_n(&c->ring->r_read, __ATOMIC_ACQUIRE);
        uint64_t w = c->ring->r_write;
        uint32_t room = c->frames - (uint32_t)(w - r), n = 0;

        for (; n < room && n < max; n++, w++, c->written++) {
                double v = 0.25 * sin(2 * M_PI * 440 * (double)c->written /
                    c->rate);
                uint8_t *p = c->data + (w % c->frames) * c->fb;

                for (uint32_t ch = 0; ch < c->channels; ch++) {
                        if (c->encoding == AP_S16) {
                                int16_t s = (int16_t)(v * 32767);

                                memcpy(p + 2 * ch, &s, 2);
                        } else {
                                float f = (float)v;

                                memcpy(p + 4 * ch, &f, 4);
                        }
                }
        }
        __atomic_store_n(&c->ring->r_write, w, __ATOMIC_RELEASE);
        return n;
}

static uint64_t
rd(const struct conn *c)
{
        return __atomic_load_n(&c->ring->r_read, __ATOMIC_ACQUIRE);
}

/* Both ports fed at each wake for ms; feed2: the second too. */
static void
play(struct conn *a, struct conn *b, int ms, int feeda)
{
        int64_t end = now_ns() + (int64_t)ms * 1000000;
        struct pollfd p[2] = { { a->s, POLLIN, 0 }, { b ? b->s : -1, POLLIN, 0 } };
        static uint8_t buf[AP_MAXBODY];

        while (now_ns() < end) {
                struct ap_hdr h;
                int fd;

                if (poll(p, 2, 20) <= 0)
                        continue;
                for (int i = 0; i < 2; i++) {
                        struct conn *c = i == 0 ? a : b;

                        if (c == NULL || (p[i].revents & POLLIN) == 0)
                                continue;
                        if (conn_next(c, &h, buf, &fd) != 0)
                                return;
                        if (fd >= 0)
                                close(fd);
                        if (h.h_type == AP_EV_WAKE && (i == 1 || feeda))
                                (void)port_fill(c, c->frames);
                }
        }
}

static struct ap_devices devs;

static int
devices(struct conn *c)
{
        memset(&devs, 0, sizeof(devs));
        return req(c, AP_DEVICES, NULL, 0, &devs, sizeof(devs), NULL);
}

static void
test_requests(struct conn *c)
{
        struct ap_hello bad = { 99, 0 };
        struct ap_open o;
        uint32_t four = 0;

        CHECK(req(c, AP_DEVICES, NULL, 0, NULL, 0, NULL) == EPROTO);
        CHECK(req(c, AP_HELLO, &bad, sizeof(bad), NULL, 0, NULL) ==
            EPROTONOSUPPORT);
        CHECK(req(c, AP_HELLO, &four, sizeof(four), NULL, 0, NULL) ==
            EINVAL);
        CHECK(hello(c) == 0);
        CHECK(req(c, 77, NULL, 0, NULL, 0, NULL) == EINVAL);
        CHECK(req(c, AP_START, NULL, 0, NULL, 0, NULL) == EBADF);
        CHECK(req(c, AP_FLUSH, NULL, 0, NULL, 0, NULL) == EBADF);

        CHECK(port_open(c, AP_S16, 22050, 2, 4800, 0) == EINVAL);
        CHECK(port_open(c, AP_S16, 48000, 3, 4800, 0) == EINVAL);
        CHECK(port_open(c, 9, 48000, 2, 4800, 0) == EINVAL);
        CHECK(port_open(c, AP_S16, 48000, 2, 100, 0) == EINVAL);
        CHECK(port_open(c, AP_S16, 48000, 2, AP_MAXFRAMES + 1, 0) == EINVAL);
        CHECK(port_open(c, AP_S16, 48000, 2, 4800, 4801) == EINVAL);
        memset(&o, 0, sizeof(o));
        CHECK(req(c, AP_OPEN, &o, 4, NULL, 0, NULL) == EINVAL);

        CHECK(devices(c) == 0);
        CHECK(devs.n == 2 && devs.dev[0].unit == 0);
        CHECK(strcmp(devs.dev[0].name, "hda") == 0);
        CHECK(devs.dev[1].unit == 1 &&
            strcmp(devs.dev[1].name, "hda-in") == 0 &&
            (devs.dev[1].flags & AP_DEV_CAPTURE) != 0);
        CHECK((devs.dev[0].flags & AP_DEV_CAPTURE) == 0);
        CHECK((devs.dev[0].flags & (AP_DEV_CURRENT | AP_DEV_BUSY)) == 0);
        CHECK(devs.dev[0].volmin < devs.dev[0].volmax);
}

static void
test_ring(struct conn *c)
{
        struct stat st;
        struct ap_opened op;
        struct ap_open o = { { AP_S16, 48000, 2 }, 4800, 0 };
        int fd = -1;

        CHECK(port_open(c, AP_S16, 48000, 2, 4800, 0) == 0);
        if (c->ring == NULL)
                return;
        CHECK(c->ring->r_magic == AP_RING_MAGIC);
        CHECK(c->ring->r_version == AP_VERSION);
        CHECK(c->ring->r_frames == 4800 && c->fb == 4);
        CHECK(c->ring->r_framebytes == 4);
        CHECK(c->ring->r_dataoff == sizeof(struct ap_ring));
        CHECK(c->ring->r_fillpoint == 2400);
        CHECK(c->ring->r_read == 0 && c->ring->r_write == 0);
        CHECK(fstat(c->fd, &st) == 0 &&
            (uint64_t)st.st_size == c->size &&
            c->size >= sizeof(struct ap_ring) + 4800 * 4);
        CHECK(req(c, AP_OPEN, &o, sizeof(o), &op, sizeof(op), &fd) == EBUSY);
        CHECK(fd < 0);
        /* Stopped: nothing taken. */
        (void)port_fill(c, c->frames);
        sleep_ms(50);
        CHECK(rd(c) == 0);
}

static void
test_play(struct conn *a, struct conn *b)
{
        struct ap_volume v;
        uint64_t r0, r1, b0;
        int64_t t0, t1;
        int fd;

        CHECK(req(a, AP_START, NULL, 0, NULL, 0, NULL) == 0);
        t0 = now_ns();
        r0 = rd(a);
        play(a, NULL, 500, 1);
        t1 = now_ns();
        r1 = rd(a);
        if (verbose)
                printf("audiodtest: 48 kHz port: %llu frames in %lld ms, "
                    "%d wakes\n", (unsigned long long)(r1 - r0),
                    (long long)((t1 - t0) / 1000000), a->wakes);
        CHECK(r1 > r0);
        if (r1 > r0) {
                double rate = (double)(r1 - r0) * 1e9 / (double)(t1 - t0);

                CHECK(rate > 40000 && rate < 56000);
        }
        CHECK(a->wakes >= 5);
        CHECK(a->drops == 0 && a->ring->r_dropped == 0);
        /* The timing: even, at or before r_read, about now. */
        {
                uint32_t s1, s2;
                uint64_t f;
                int64_t t;

                do {
                        s1 = __atomic_load_n(&a->ring->r_seq,
                            __ATOMIC_ACQUIRE);
                        f = a->ring->r_tframe;
                        t = a->ring->r_ttime;
                        s2 = __atomic_load_n(&a->ring->r_seq,
                            __ATOMIC_ACQUIRE);
                } while (s1 != s2 || (s1 & 1) != 0);
                CHECK(s1 > 0 && f <= rd(a) && f > 0);
                CHECK(t > now_ns() - 200000000 && t < now_ns() + 200000000);
        }
        CHECK(devices(a) == 0 && devs.n == 2 &&
            (devs.dev[0].flags & AP_DEV_CURRENT) != 0);
        fd = open("/dev/audio/0", O_RDWR);
        CHECK(fd < 0 && errno == EBUSY);
        if (fd >= 0)
                close(fd);

        /* Beside it, 44.1 kHz mono float. */
        CHECK(port_open(b, AP_F32, 44100, 1, 22050, 0) == 0);
        if (b->ring == NULL)
                return;
        CHECK(b->fb == 4);
        (void)port_fill(b, b->frames);
        v.level = -600;
        v.mute = 0;
        CHECK(req(b, AP_SETVOL, &v, sizeof(v), NULL, 0, NULL) == 0);
        v.level = 100;
        CHECK(req(b, AP_SETVOL, &v, sizeof(v), NULL, 0, NULL) == EINVAL);
        CHECK(req(b, AP_START, NULL, 0, NULL, 0, NULL) == 0);
        t0 = now_ns();
        b0 = rd(b);
        play(a, b, 500, 1);
        t1 = now_ns();
        {
                double rate = (double)(rd(b) - b0) * 1e9 / (double)(t1 - t0);

                if (verbose)
                        printf("audiodtest: 44.1 kHz port: %.0f frames "
                            "a second\n", rate);
                CHECK(rate > 37000 && rate < 52000);
        }
        CHECK(b->drops == 0 && a->drops == 0);

        /* a starved: its dropout; b on. */
        b0 = rd(b);
        play(a, b, 400, 0);
        CHECK(a->drops == 1 && a->ring->r_dropped > 0);
        CHECK(a->drop.total > 0 && a->drop.frame == a->ring->r_write);
        CHECK(b->drops == 0 && rd(b) > b0 + 10000);
        /* Fed again, it plays; starved again, a second. */
        (void)port_fill(a, a->frames);
        play(a, b, 200, 1);
        CHECK(a->drops == 1);
        play(a, b, 300, 0);
        CHECK(a->drops == 2);
        if (verbose)
                printf("audiodtest: dropped %llu frames in two dropouts\n",
                    (unsigned long long)a->ring->r_dropped);

        /* Stop, flush; b, its ring full, half a second's. */
        (void)port_fill(b, b->frames);
        CHECK(req(a, AP_FLUSH, NULL, 0, NULL, 0, NULL) == EBUSY);
        CHECK(req(a, AP_STOP, NULL, 0, NULL, 0, NULL) == 0);
        (void)port_fill(a, a->frames);
        r0 = rd(a);
        sleep_ms(60);
        CHECK(rd(a) == r0 && a->ring->r_write == r0 + a->frames);
        CHECK(req(a, AP_FLUSH, NULL, 0, NULL, 0, NULL) == 0);
        CHECK(rd(a) == a->ring->r_write);

        /* b drained: all of it played, then stopped. */
        (void)port_fill(b, b->frames);
        CHECK(req(b, AP_DRAIN, NULL, 0, NULL, 0, NULL) == 0);
        for (int i = 0; i < 100 && b->drained == 0; i++)
                (void)pump(b, 20);
        CHECK(b->drained == 1);
        CHECK(b->drops == 0);
        CHECK(rd(b) == b->ring->r_write);
        b0 = rd(b);
        sleep_ms(50);
        CHECK(rd(b) == b0);
}

static void
test_devices(struct conn *c)
{
        struct ap_devvol dv;
        struct ap_unit u = { 7 };
        struct ap_volume old;

        CHECK(req(c, AP_SETDEVICE, &u, sizeof(u), NULL, 0, NULL) == ENODEV);
        u.unit = 0;
        CHECK(req(c, AP_SETDEVICE, &u, sizeof(u), NULL, 0, NULL) == 0);
        CHECK(devices(c) == 0 && devs.n == 2);
        old = devs.dev[0].volume;
        memset(&dv, 0, sizeof(dv));
        dv.unit = 9;
        CHECK(req(c, AP_DEVVOL, &dv, sizeof(dv), NULL, 0, NULL) == ENODEV);
        dv.unit = 0;
        dv.volume.level = -1000000;
        dv.volume.mute = 1;
        CHECK(req(c, AP_DEVVOL, &dv, sizeof(dv), NULL, 0, NULL) == 0);
        CHECK(devices(c) == 0 && devs.n == 2);
        CHECK(devs.dev[0].volume.level == devs.dev[0].volmin);
        CHECK(devs.dev[0].volume.mute == 1);
        dv.volume = old;
        CHECK(req(c, AP_DEVVOL, &dv, sizeof(dv), NULL, 0, NULL) == 0);
        CHECK(devices(c) == 0 && devs.dev[0].volume.level == old.level &&
            devs.dev[0].volume.mute == old.mute);
}

/* Clients that misbehave: the server goes on. */
static void
test_spoilers(void)
{
        struct conn c, d;
        struct ap_hdr h = { AP_DEVICES, AP_MAXBODY + 1, 1, 0 };

        /* Its write index far past the ring: a dropout, no harm. */
        CHECK(conn_open(&c) == 0 && hello(&c) == 0);
        CHECK(port_open(&c, AP_S16, 48000, 2, 4800, 0) == 0);
        if (c.ring != NULL) {
                c.ring->r_write = (uint64_t)1 << 40;
                CHECK(req(&c, AP_START, NULL, 0, NULL, 0, NULL) == 0);
                (void)pump(&c, 200);
                CHECK(c.drops == 1 && rd(&c) == 0);
                /* Not to be cut while the server has it mapped. */
                CHECK(ftruncate(c.fd, 0) != 0 && errno == ETXTBSY);
                CHECK(pump(&c, 100) == 1);
        }
        conn_close(&c);

        /* A body longer than any: put off. */
        CHECK(conn_open(&d) == 0 && hello(&d) == 0);
        CHECK(write(d.s, &h, sizeof(h)) == (ssize_t)sizeof(h));
        CHECK(pump(&d, 1000) == 0);
        conn_close(&d);

        /* Gone mid-play, without a word. */
        CHECK(conn_open(&d) == 0 && hello(&d) == 0);
        CHECK(port_open(&d, AP_S16, 48000, 2, 4800, 0) == 0);
        if (d.ring != NULL) {
                (void)port_fill(&d, d.frames);
                CHECK(req(&d, AP_START, NULL, 0, NULL, 0, NULL) == 0);
        }
        conn_close(&d);

        CHECK(conn_open(&c) == 0 && hello(&c) == 0 && devices(&c) == 0);
        conn_close(&c);
}

/* Any user may play. */
static void
test_user(void)
{
        pid_t pid = fork();
        int st = -1;

        if (pid == 0) {
                struct conn c;

                if (setgid(100) != 0 || setuid(100) != 0)
                        _exit(2);
                if (conn_open(&c) != 0 || hello(&c) != 0)
                        _exit(3);
                if (port_open(&c, AP_S32, 48000, 2, 960, 0) != 0)
                        _exit(4);
                (void)port_fill(&c, c.frames);
                if (req(&c, AP_DRAIN, NULL, 0, NULL, 0, NULL) != 0)
                        _exit(5);
                for (int i = 0; i < 50 && c.drained == 0; i++)
                        (void)pump(&c, 20);
                _exit(c.drained == 1 ? 0 : 6);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int
main(int argc, char **argv)
{
        struct conn a, b;
        int fd = -1, i;

        verbose = argc > 1 && strcmp(argv[1], "-v") == 0;

        for (i = 0; i < 50 && access(AP_SOCKET, F_OK) != 0; i++)
                sleep_ms(100);
        CHECK(conn_open(&a) == 0);
        if (a.s < 0) {
                printf("audiodtest: %d failures\n", failures);
                return 1;
        }
        test_requests(&a);
        test_ring(&a);
        CHECK(conn_open(&b) == 0 && hello(&b) == 0);
        test_play(&a, &b);
        test_devices(&a);
        conn_close(&a);
        conn_close(&b);
        test_spoilers();
        test_user();

        /* Nothing plays: the device let go. */
        for (i = 0; i < 40; i++) {
                if ((fd = open("/dev/audio/0", O_RDWR)) >= 0 ||
                    errno != EBUSY)
                        break;
                sleep_ms(100);
        }
        CHECK(fd >= 0 && i >= 5);
        if (fd >= 0)
                close(fd);
        printf("audiodtest: %d failures\n", failures);
        return failures != 0;
}
