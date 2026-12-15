/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * Input event devices (<sys/evdev.h>, <sys/input.h>): each keyboard and
 * pointing device's events, queued for the processes that read its
 * /dev/input/eventN.
 *
 * A device's queue is a ring of EVDEV_QLEN records. A driver's events
 * go in as it sends them, stamped with the time of the frame's first,
 * but a reader sees only whole frames: ev_ready counts the records up
 * to the last EV_SYN/SYN_REPORT, ev_count those after it as well. When
 * the ring is full the queue is emptied, the frame being sent is let
 * go to its end, and the next read starts with EV_SYN/SYN_DROPPED: the
 * reader has lost events and asks for the keys' state (EVIOCGKEY). The
 * keys' and LEDs' state is kept apart from the queue, so it is right
 * whatever was lost.
 *
 * Drivers send from their interrupt paths, so the queue is under a spin
 * lock, and records are copied out of it before uiomove.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/evdev.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/uio.h>

#define READ_BATCH      64              /* records copied out at a time */

static struct mutex evdev_tablock;      /* registering */
static struct evdev *evdev_tab[EVDEV_MAX];
static unsigned int evdev_n;
static int evdev_ready;

static void
evdev_setup(void)
{
        if (!evdev_ready) {
                mutex_init(&evdev_tablock, "evdev");
                evdev_ready = 1;
        }
}

static void
bit_set(uint8_t *b, unsigned int n)
{
        b[n / 8] |= (uint8_t)(1u << (n % 8));
}

static void
bit_clr(uint8_t *b, unsigned int n)
{
        b[n / 8] &= (uint8_t)~(1u << (n % 8));
}

static int
bit_isset(const uint8_t *b, unsigned int n)
{
        return (b[n / 8] >> (n % 8)) & 1;
}

void
evdev_init(struct evdev *ev, const char *name, uint16_t bus, uint16_t vendor,
    uint16_t product)
{
        memset(ev, 0, sizeof(*ev));
        snprintf(ev->ev_name, sizeof(ev->ev_name), "%s", name);
        ev->ev_id.bustype = bus;
        ev->ev_id.vendor = vendor;
        ev->ev_id.product = product;
        ev->ev_unit = -1;
        spinlock_init(&ev->ev_lock, "evdev");
        sv_init(&ev->ev_sv, "evdev");
        pollhead_init(&ev->ev_ph);
        bit_set(ev->ev_types, EV_SYN);
}

void
evdev_support(struct evdev *ev, unsigned int type, unsigned int code)
{
        bit_set(ev->ev_types, type);
        if (type == EV_KEY && code <= KEY_MAX)
                bit_set(ev->ev_keys, code);
        else if (type == EV_REL && code <= REL_MAX)
                bit_set(ev->ev_rels, code);
        else if (type == EV_LED && code <= LED_MAX)
                bit_set(ev->ev_leds, code);
}

void
evdev_abs(struct evdev *ev, unsigned int code, int32_t min, int32_t max,
    int32_t res)
{
        if (code > ABS_MAX)
                return;
        bit_set(ev->ev_types, EV_ABS);
        bit_set(ev->ev_abss, code);
        ev->ev_abs[code].minimum = min;
        ev->ev_abs[code].maximum = max;
        ev->ev_abs[code].resolution = res;
        ev->ev_abs[code].value = min;
}

void
evdev_prop(struct evdev *ev, unsigned int prop)
{
        if (prop <= INPUT_PROP_MAX)
                bit_set(ev->ev_props, prop);
}

int
evdev_register(struct evdev *ev)
{
        evdev_setup();
        mutex_lock(&evdev_tablock);
        if (evdev_n >= EVDEV_MAX) {
                mutex_unlock(&evdev_tablock);
                return -1;
        }
        ev->ev_unit = (int)evdev_n;
        evdev_tab[evdev_n++] = ev;
        mutex_unlock(&evdev_tablock);
        return ev->ev_unit;
}

struct evdev *
evdev_unit(unsigned int n)
{
        struct evdev *ev = NULL;

        evdev_setup();
        mutex_lock(&evdev_tablock);
        if (n < evdev_n)
                ev = evdev_tab[n];
        mutex_unlock(&evdev_tablock);
        return ev;
}

/* One record into the ring, or the queue lost if it is full. Locked. */
static void
enqueue(struct evdev *ev, unsigned int type, unsigned int code,
    int32_t value)
{
        struct input_event *e;

        if (ev->ev_skip)
                return;
        if (ev->ev_count == EVDEV_QLEN) {
                ev->ev_head = ev->ev_count = ev->ev_ready = 0;
                ev->ev_dropped = 1;
                ev->ev_skip = type != EV_SYN;
                return;
        }
        if (ev->ev_count == ev->ev_ready) {
                struct timespec ts;

                gethrestime(&ts);
                ev->ev_ftime.tv_sec = ts.tv_sec;
                ev->ev_ftime.tv_usec = ts.tv_nsec / 1000;
        }
        e = &ev->ev_q[(ev->ev_head + ev->ev_count) % EVDEV_QLEN];
        e->time = ev->ev_ftime;
        e->type = (uint16_t)type;
        e->code = (uint16_t)code;
        e->value = value;
        ev->ev_count++;
}

void
evdev_push(struct evdev *ev, unsigned int type, unsigned int code,
    int32_t value)
{
        int s;

        if (type > EV_MAX || !bit_isset(ev->ev_types, type) ||
            (type == EV_KEY && (code > KEY_MAX ||
            !bit_isset(ev->ev_keys, code))) ||
            (type == EV_REL && (code > REL_MAX ||
            !bit_isset(ev->ev_rels, code))) ||
            (type == EV_LED && (code > LED_MAX ||
            !bit_isset(ev->ev_leds, code))) ||
            (type == EV_ABS && (code > ABS_MAX ||
            !bit_isset(ev->ev_abss, code))))
                return;                 /* not one it said it sends */
        s = spin_lock(&ev->ev_lock);
        if (type == EV_KEY && code <= KEY_MAX) {
                if (value != 0)
                        bit_set(ev->ev_keydown, code);
                else
                        bit_clr(ev->ev_keydown, code);
        } else if (type == EV_LED && code <= LED_MAX) {
                if (value != 0)
                        bit_set(ev->ev_ledon, code);
                else
                        bit_clr(ev->ev_ledon, code);
        } else if (type == EV_ABS) {
                ev->ev_abs[code].value = value;
        }
        if (ev->ev_opens > 0)
                enqueue(ev, type, code, value);
        spin_unlock(&ev->ev_lock, s);
}

void
evdev_sync(struct evdev *ev)
{
        int s = spin_lock(&ev->ev_lock), wake = 0;

        if (ev->ev_opens > 0) {
                if (ev->ev_skip)
                        ev->ev_skip = 0;        /* the lost frame's end */
                else if (ev->ev_count > ev->ev_ready) {
                        enqueue(ev, EV_SYN, SYN_REPORT, 0);
                        ev->ev_ready = ev->ev_count;
                }
                wake = ev->ev_ready > 0 || ev->ev_dropped;
                if (wake)
                        sv_broadcast(&ev->ev_sv);
        }
        spin_unlock(&ev->ev_lock, s);
        if (wake)
                pollwakeup(&ev->ev_ph);
}

int
evdev_grabbed(struct evdev *ev)
{
        int s = spin_lock(&ev->ev_lock), g = ev->ev_grab;

        spin_unlock(&ev->ev_lock, s);
        return g;
}

int
evdev_open(struct evdev *ev)
{
        int s = spin_lock(&ev->ev_lock);

        if (ev->ev_opens++ == 0) {
                ev->ev_head = ev->ev_count = ev->ev_ready = 0;
                ev->ev_dropped = ev->ev_skip = 0;
        }
        spin_unlock(&ev->ev_lock, s);
        return 0;
}

void
evdev_close(struct evdev *ev)
{
        int s = spin_lock(&ev->ev_lock);

        if (ev->ev_opens > 0 && --ev->ev_opens == 0)
                ev->ev_grab = 0;
        sv_broadcast(&ev->ev_sv);
        spin_unlock(&ev->ev_lock, s);
}

static int
readable(const struct evdev *ev)
{
        return ev->ev_ready > 0 || ev->ev_dropped;
}

int
evdev_read(struct evdev *ev, struct uio *uio, int ioflag)
{
        struct input_event buf[READ_BATCH];
        size_t moved = 0;
        int error = 0, s;

        if ((size_t)uio->uio_resid < sizeof(buf[0]))
                return EINVAL;
        while ((size_t)uio->uio_resid >= sizeof(buf[0])) {
                unsigned int n = 0, want;

                want = (unsigned int)((size_t)uio->uio_resid /
                    sizeof(buf[0]));
                if (want > READ_BATCH)
                        want = READ_BATCH;
                s = spin_lock(&ev->ev_lock);
                while (!readable(ev) && moved == 0) {
                        if ((ioflag & IO_NONBLOCK) != 0) {
                                spin_unlock(&ev->ev_lock, s);
                                return EAGAIN;
                        }
                        if (sv_wait_sig(&ev->ev_sv, &ev->ev_lock, s) != 0)
                                return EINTR;
                        s = spin_lock(&ev->ev_lock);
                }
                if (ev->ev_dropped) {
                        buf[n].time = ev->ev_ftime;
                        buf[n].type = EV_SYN;
                        buf[n].code = SYN_DROPPED;
                        buf[n].value = 0;
                        n++;
                        ev->ev_dropped = 0;
                }
                while (n < want && ev->ev_ready > 0) {
                        buf[n++] = ev->ev_q[ev->ev_head];
                        ev->ev_head = (ev->ev_head + 1) % EVDEV_QLEN;
                        ev->ev_ready--;
                        ev->ev_count--;
                }
                spin_unlock(&ev->ev_lock, s);
                if (n == 0)
                        break;
                if ((error = uiomove(buf, n * sizeof(buf[0]), UIO_READ,
                    uio)) != 0)
                        break;
                moved += n;
        }
        return error;
}

int
evdev_poll(struct evdev *ev, short events, short *reventsp,
    struct pollhead **phpp)
{
        int s = spin_lock(&ev->ev_lock);

        *reventsp = readable(ev) ? events & (POLLIN | POLLRDNORM) : 0;
        spin_unlock(&ev->ev_lock, s);
        *phpp = &ev->ev_ph;
        return 0;
}

/* Copy len bytes of a bitmap or string out, at most the ioctl's length. */
static int
give(uint64_t arg, unsigned long cmd, const void *p, size_t len)
{
        size_t max = EVIOC_LEN(cmd);

        if (len > max)
                len = max;
        return copyout(p, (void *)(uintptr_t)arg, len);
}

int
evdev_ioctl(struct evdev *ev, unsigned long cmd, uint64_t arg)
{
        uint8_t state[EVDEV_BITS(KEY_MAX)];
        unsigned int nr = EVIOC_NR(cmd);
        int s, v;

        if ((cmd & 0xff00) != ('E' << 8))
                return ENOTTY;
        if (cmd == EVIOCGVERSION) {
                v = EV_VERSION;
                return copyout(&v, (void *)(uintptr_t)arg, sizeof(v));
        }
        if (cmd == EVIOCGID)
                return copyout(&ev->ev_id, (void *)(uintptr_t)arg,
                    sizeof(ev->ev_id));
        if (cmd == EVIOCGRAB) {
                s = spin_lock(&ev->ev_lock);
                if (arg != 0 && ev->ev_grab) {
                        spin_unlock(&ev->ev_lock, s);
                        return EBUSY;
                }
                ev->ev_grab = arg != 0;
                spin_unlock(&ev->ev_lock, s);
                return 0;
        }
        if ((cmd & EVIOC_OUT) == 0)
                return ENOTTY;
        switch (nr) {
        case 0x06:                                      /* EVIOCGNAME */
                return give(arg, cmd, ev->ev_name, strlen(ev->ev_name) + 1);
        case 0x09:                                      /* EVIOCGPROP */
                return give(arg, cmd, ev->ev_props, sizeof(ev->ev_props));
        case 0x18:                                      /* EVIOCGKEY */
        case 0x19:                                      /* EVIOCGLED */
                s = spin_lock(&ev->ev_lock);
                if (nr == 0x18)
                        memcpy(state, ev->ev_keydown, sizeof(ev->ev_keydown));
                else
                        memcpy(state, ev->ev_ledon, sizeof(ev->ev_ledon));
                spin_unlock(&ev->ev_lock, s);
                return give(arg, cmd, state, nr == 0x18 ?
                    sizeof(ev->ev_keydown) : sizeof(ev->ev_ledon));
        }
        if (nr >= 0x40 && nr <= 0x40 + ABS_MAX) {       /* EVIOCGABS */
                struct input_absinfo ai;

                if (!bit_isset(ev->ev_abss, nr - 0x40))
                        return EINVAL;
                s = spin_lock(&ev->ev_lock);
                ai = ev->ev_abs[nr - 0x40];
                spin_unlock(&ev->ev_lock, s);
                return give(arg, cmd, &ai, sizeof(ai));
        }
        if (nr >= 0x20 && nr <= 0x20 + EV_MAX) {        /* EVIOCGBIT */
                switch (nr - 0x20) {
                case 0:
                        return give(arg, cmd, ev->ev_types,
                            sizeof(ev->ev_types));
                case EV_KEY:
                        return give(arg, cmd, ev->ev_keys,
                            sizeof(ev->ev_keys));
                case EV_REL:
                        return give(arg, cmd, ev->ev_rels,
                            sizeof(ev->ev_rels));
                case EV_LED:
                        return give(arg, cmd, ev->ev_leds,
                            sizeof(ev->ev_leds));
                case EV_ABS:
                        return give(arg, cmd, ev->ev_abss,
                            sizeof(ev->ev_abss));
                default:
                        memset(state, 0, sizeof(state));
                        return give(arg, cmd, state, EVIOC_LEN(cmd) <
                            sizeof(state) ? EVIOC_LEN(cmd) : sizeof(state));
                }
        }
        return ENOTTY;
}

size_t
evdev_take(struct evdev *ev, struct input_event *out, size_t n)
{
        size_t got = 0;
        int s = spin_lock(&ev->ev_lock);

        while (got < n && ev->ev_ready > 0) {
                out[got++] = ev->ev_q[ev->ev_head];
                ev->ev_head = (ev->ev_head + 1) % EVDEV_QLEN;
                ev->ev_ready--;
                ev->ev_count--;
        }
        spin_unlock(&ev->ev_lock, s);
        return got;
}

/* --- The self-test: a device of its own, read through a made-up uio. --- */

static size_t
st_read(struct evdev *ev, struct input_event *out, size_t n)
{
        struct iovec iov = { out, n * sizeof(*out) };
        struct uio uio;

        memset(&uio, 0, sizeof(uio));
        uio.uio_iov = &iov;
        uio.uio_iovcnt = 1;
        uio.uio_resid = (ssize_t)(n * sizeof(*out));
        uio.uio_segflg = UIO_SYSSPACE;
        uio.uio_rw = UIO_READ;
        uio.uio_limit = UIO_NOLIMIT;
        if (evdev_read(ev, &uio, IO_NONBLOCK) != 0)
                return 0;
        return n - (size_t)uio.uio_resid / sizeof(*out);
}

int
evdev_selftest(void)
{
        static struct evdev ev;
        static struct input_event out[EVDEV_QLEN + 8];
        int bad = 0;
        size_t n;

#define EVT(c, msg) do {                                                \
                if (!(c)) {                                             \
                        printf("selftest: evdev: %s\n", (msg));         \
                        bad++;                                          \
                }                                                       \
        } while (0)
        evdev_init(&ev, "selftest", BUS_USB, 1, 2);
        evdev_support(&ev, EV_KEY, KEY_A);
        evdev_support(&ev, EV_REL, REL_X);

        /* Nobody reading: nothing queued, but the keys' state kept. */
        evdev_push(&ev, EV_KEY, KEY_A, 1);
        evdev_sync(&ev);
        EVT(ev.ev_count == 0 && bit_isset(ev.ev_keydown, KEY_A),
            "state kept, nothing queued while closed");

        (void)evdev_open(&ev);
        EVT(st_read(&ev, out, 4) == 0, "an empty queue reads nothing");
        evdev_push(&ev, EV_REL, REL_X, -3);
        evdev_push(&ev, EV_REL, REL_Y, 9);      /* not supported: dropped */
        EVT(st_read(&ev, out, 4) == 0, "half a frame is not readable");
        evdev_push(&ev, EV_KEY, KEY_A, 0);
        evdev_sync(&ev);
        n = st_read(&ev, out, 8);
        EVT(n == 3 && out[0].type == EV_REL && out[0].code == REL_X &&
            out[0].value == -3 && out[1].type == EV_KEY &&
            out[1].value == 0 && out[2].type == EV_SYN &&
            out[2].code == SYN_REPORT &&
            out[0].time.tv_sec == out[2].time.tv_sec &&
            out[0].time.tv_usec == out[2].time.tv_usec,
            "a frame: REL_X, KEY_A up, SYN_REPORT, one time");
        EVT(!bit_isset(ev.ev_keydown, KEY_A), "KEY_A up in the state");

        /* Two frames, read one record at a time. */
        evdev_push(&ev, EV_REL, REL_X, 1);
        evdev_sync(&ev);
        evdev_push(&ev, EV_REL, REL_X, 2);
        evdev_sync(&ev);
        n = st_read(&ev, out, 1);
        n += st_read(&ev, out + 1, 3);
        EVT(n == 4 && out[0].value == 1 && out[2].value == 2,
            "two frames, read in pieces");

        /* Overrun: SYN_DROPPED first, then only frames sent after. */
        for (unsigned int i = 0; i < EVDEV_QLEN; i++) {
                evdev_push(&ev, EV_REL, REL_X, (int32_t)i);
                evdev_sync(&ev);
        }
        evdev_push(&ev, EV_REL, REL_X, 7777);
        evdev_sync(&ev);
        n = st_read(&ev, out, EVDEV_QLEN + 8);
        EVT(n >= 3 && out[0].type == EV_SYN && out[0].code == SYN_DROPPED &&
            out[n - 2].value == 7777 && out[n - 1].code == SYN_REPORT,
            "an overrun reads SYN_DROPPED, then the frames after it");

        /* Grab, once; released by the last close. */
        EVT(evdev_ioctl(&ev, EVIOCGRAB, 1) == 0 && evdev_grabbed(&ev),
            "grabbed");
        EVT(evdev_ioctl(&ev, EVIOCGRAB, 1) == EBUSY, "grabbed twice");
        evdev_close(&ev);
        EVT(!evdev_grabbed(&ev) && ev.ev_opens == 0,
            "the last close lets the grab go");
#undef EVT
        return bad;
}
