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
 * Each open of a device is a client (struct evdev_client) with a queue
 * of its own, a ring of EVDEV_QLEN records, so that two readers both
 * see every event. A driver's events go into each client's queue as it
 * sends them, stamped with the time of the frame's first, but a reader
 * sees only whole frames: ec_ready counts the records up to the last
 * EV_SYN/SYN_REPORT, ec_count those after it as well. When
 * the ring is full the queue is emptied, the frame being sent is let
 * go to its end, and the next read starts with EV_SYN/SYN_DROPPED: the
 * reader has lost events and asks for the keys' state (EVIOCGKEY). The
 * keys' and LEDs' state is kept apart from the queues, so it is right
 * whatever was lost.
 *
 * A grab sends the events to the grabbing client alone. A frame being
 * sent when one begins is lost to the others; one being sent when it
 * ends is skipped by them, so that nobody reads half a frame. A revoked
 * client gets nothing more and answers ENODEV; EVIOCREVOKEALL revokes
 * every client of a device but the caller's, for the superuser.
 *
 * Drivers send from their interrupt paths, so the clients and their
 * queues are under the device's spin lock, and records are copied out
 * before uiomove. All of a device's clients wait on its sv and
 * pollhead, which outlive them.
 *
 * Unplugged (evdev_unregister), a device leaves the table, so its node
 * goes from /dev/input and its unit is the next device's; every client
 * is revoked, as EVIOCREVOKE does, so readers learn at once (ENODEV, a
 * hang-up). The device itself lives on while a client holds it:
 * ev_refs counts the registration and each client, and the last lets
 * the driver's release free it.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/errno.h>
#include <sys/evdev.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/uio.h>

#include <machine/atomic.h>

#define READ_BATCH      64              /* records copied out at a time */

static struct mutex evdev_tablock;      /* registering */
static struct evdev *evdev_tab[EVDEV_MAX];      /* NULL: a free unit */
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

/* The lowest free unit. */
int
evdev_register(struct evdev *ev)
{
        unsigned int n;

        evdev_setup();
        mutex_lock(&evdev_tablock);
        for (n = 0; n < EVDEV_MAX && evdev_tab[n] != NULL; n++)
                continue;
        if (n == EVDEV_MAX) {
                mutex_unlock(&evdev_tablock);
                return -1;
        }
        ev->ev_unit = (int)n;
        ev->ev_refs = 1;                /* the registration's */
        evdev_tab[n] = ev;
        mutex_unlock(&evdev_tablock);
        return ev->ev_unit;
}

struct evdev *
evdev_unit(unsigned int n)
{
        struct evdev *ev = NULL;

        evdev_setup();
        mutex_lock(&evdev_tablock);
        if (n < EVDEV_MAX)
                ev = evdev_tab[n];
        mutex_unlock(&evdev_tablock);
        return ev;
}

struct evdev *
evdev_hold(unsigned int n)
{
        struct evdev *ev = NULL;

        evdev_setup();
        mutex_lock(&evdev_tablock);
        if (n < EVDEV_MAX && (ev = evdev_tab[n]) != NULL)
                (void)atomic_inc_32_nv(&ev->ev_refs);
        mutex_unlock(&evdev_tablock);
        return ev;
}

void
evdev_rele(struct evdev *ev)
{
        if (atomic_dec_32_nv(&ev->ev_refs) == 0 && ev->ev_release != NULL)
                ev->ev_release(ev);
}

void
evdev_kmem_release(struct evdev *ev)
{
        kmem_free(ev, sizeof(*ev));
}

/* One record into a client's ring, or its queue lost if it is full. */
static void
enqueue(struct evdev *ev, struct evdev_client *c, unsigned int type,
    unsigned int code, int32_t value)
{
        struct input_event *e;

        if (c->ec_skip)
                return;
        if (c->ec_count == EVDEV_QLEN) {
                c->ec_head = c->ec_count = c->ec_ready = 0;
                c->ec_dropped = 1;
                c->ec_skip = type != EV_SYN;
                return;
        }
        e = &c->ec_q[(c->ec_head + c->ec_count) % EVDEV_QLEN];
        e->time = ev->ev_ftime;
        e->type = (uint16_t)type;
        e->code = (uint16_t)code;
        e->value = value;
        c->ec_count++;
}

/* Whether c is sent the device's events. Locked. */
static int
delivers(const struct evdev *ev, const struct evdev_client *c)
{
        return !c->ec_revoked && (ev->ev_grab == NULL || ev->ev_grab == c);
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
        if (ev->ev_gone) {
                spin_unlock(&ev->ev_lock, s);
                return;
        }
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
        if (!ev->ev_inframe) {
                struct timespec ts;

                gethrestime(&ts);
                ev->ev_ftime.tv_sec = ts.tv_sec;
                ev->ev_ftime.tv_usec = ts.tv_nsec / 1000;
                ev->ev_inframe = 1;
        }
        for (struct evdev_client *c = ev->ev_clients; c != NULL;
            c = c->ec_next)
                if (delivers(ev, c))
                        enqueue(ev, c, type, code, value);
        spin_unlock(&ev->ev_lock, s);
}

static int
readable(const struct evdev_client *c)
{
        return c->ec_ready > 0 || c->ec_dropped || c->ec_revoked;
}

void
evdev_sync(struct evdev *ev)
{
        int s = spin_lock(&ev->ev_lock), wake = 0;

        for (struct evdev_client *c = ev->ev_clients; c != NULL;
            c = c->ec_next) {
                if (!delivers(ev, c))
                        continue;
                if (c->ec_skip)
                        c->ec_skip = 0;         /* the lost frame's end */
                else if (c->ec_count > c->ec_ready) {
                        enqueue(ev, c, EV_SYN, SYN_REPORT, 0);
                        c->ec_ready = c->ec_count;
                }
                if (readable(c))
                        wake = 1;
        }
        ev->ev_inframe = 0;
        if (wake)
                sv_broadcast(&ev->ev_sv);
        spin_unlock(&ev->ev_lock, s);
        if (wake)
                pollwakeup(&ev->ev_ph);
}

int
evdev_grabbed(struct evdev *ev)
{
        int s = spin_lock(&ev->ev_lock), g = ev->ev_grab != NULL;

        spin_unlock(&ev->ev_lock, s);
        return g;
}

/*
 * The grab ends (c's, which is ev_grab): a frame being sent is skipped
 * by the others, who did not see its start. Locked.
 */
static void
ungrab(struct evdev *ev)
{
        struct evdev_client *g = ev->ev_grab;

        ev->ev_grab = NULL;
        if (!ev->ev_inframe)
                return;
        for (struct evdev_client *c = ev->ev_clients; c != NULL;
            c = c->ec_next)
                if (c != g)
                        c->ec_skip = 1;
}

/* c is revoked: nothing more for it, and its grab ends. Locked. */
static void
revoke(struct evdev *ev, struct evdev_client *c)
{
        c->ec_revoked = 1;
        c->ec_head = c->ec_count = c->ec_ready = 0;
        c->ec_dropped = c->ec_skip = 0;
        if (ev->ev_grab == c)
                ungrab(ev);
}

/* Every client but c (or all, if NULL) revoked: whether any was. Locked. */
static int
revoke_others(struct evdev *ev, struct evdev_client *c)
{
        int any = 0;

        for (struct evdev_client *o = ev->ev_clients; o != NULL;
            o = o->ec_next)
                if (o != c && !o->ec_revoked) {
                        revoke(ev, o);
                        any = 1;
                }
        return any;
}

/* revoke(2) of the device's node: every open of it revoked. */
void
evdev_revoke_all(struct evdev *ev)
{
        int s = spin_lock(&ev->ev_lock), wake = revoke_others(ev, NULL);

        if (wake)
                sv_broadcast(&ev->ev_sv);
        spin_unlock(&ev->ev_lock, s);
        if (wake)
                pollwakeup(&ev->ev_ph);
}

void
evdev_unregister(struct evdev *ev, void (*release)(struct evdev *))
{
        int s;

        mutex_lock(&evdev_tablock);
        if (ev->ev_unit >= 0 && evdev_tab[ev->ev_unit] == ev)
                evdev_tab[ev->ev_unit] = NULL;
        mutex_unlock(&evdev_tablock);
        ev->ev_release = release;
        s = spin_lock(&ev->ev_lock);
        ev->ev_gone = 1;
        ev->ev_inframe = 0;
        for (struct evdev_client *c = ev->ev_clients; c != NULL;
            c = c->ec_next)
                revoke(ev, c);
        sv_broadcast(&ev->ev_sv);
        spin_unlock(&ev->ev_lock, s);
        pollwakeup(&ev->ev_ph);
        evdev_rele(ev);                 /* the registration's */
}

struct evdev_client *
evdev_attach(struct evdev *ev)
{
        struct evdev_client *c = kmem_zalloc(sizeof(*c), KM_SLEEP);
        int s;

        c->ec_ev = ev;
        (void)atomic_inc_32_nv(&ev->ev_refs);
        s = spin_lock(&ev->ev_lock);
        c->ec_skip = ev->ev_inframe;    /* not half a frame */
        c->ec_revoked = ev->ev_gone;    /* opened as it went */
        c->ec_next = ev->ev_clients;
        ev->ev_clients = c;
        spin_unlock(&ev->ev_lock, s);
        return c;
}

void
evdev_detach(struct evdev_client *c)
{
        struct evdev *ev = c->ec_ev;
        struct evdev_client **pp;
        int s = spin_lock(&ev->ev_lock);

        if (ev->ev_grab == c)
                ungrab(ev);
        for (pp = &ev->ev_clients; *pp != NULL; pp = &(*pp)->ec_next)
                if (*pp == c) {
                        *pp = c->ec_next;
                        break;
                }
        spin_unlock(&ev->ev_lock, s);
        kmem_free(c, sizeof(*c));
        evdev_rele(ev);
}

int
evdev_read(struct evdev_client *c, struct uio *uio, int ioflag)
{
        struct evdev *ev = c->ec_ev;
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
                while (!readable(c) && moved == 0) {
                        if ((ioflag & IO_NONBLOCK) != 0) {
                                spin_unlock(&ev->ev_lock, s);
                                return EAGAIN;
                        }
                        if (sv_wait_sig(&ev->ev_sv, &ev->ev_lock, s) != 0)
                                return EINTR;
                        s = spin_lock(&ev->ev_lock);
                }
                if (c->ec_revoked) {
                        spin_unlock(&ev->ev_lock, s);
                        return moved == 0 ? ENODEV : 0;
                }
                if (c->ec_dropped) {
                        buf[n].time = ev->ev_ftime;
                        buf[n].type = EV_SYN;
                        buf[n].code = SYN_DROPPED;
                        buf[n].value = 0;
                        n++;
                        c->ec_dropped = 0;
                }
                while (n < want && c->ec_ready > 0) {
                        buf[n++] = c->ec_q[c->ec_head];
                        c->ec_head = (c->ec_head + 1) % EVDEV_QLEN;
                        c->ec_ready--;
                        c->ec_count--;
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
evdev_poll(struct evdev_client *c, short events, short *reventsp,
    struct pollhead **phpp)
{
        struct evdev *ev = c->ec_ev;
        int s = spin_lock(&ev->ev_lock);

        if (c->ec_revoked)
                *reventsp = POLLERR | POLLHUP;
        else
                *reventsp = readable(c) ? events & (POLLIN | POLLRDNORM) : 0;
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

/* The grab and revoke ioctls, which change the clients. */
static int
clients_ioctl(struct evdev_client *c, unsigned long cmd, uint64_t arg,
    int privileged)
{
        struct evdev *ev = c->ec_ev;
        int error = 0, s, wake = 0;

        if (cmd == EVIOCREVOKEALL && !privileged)
                return EPERM;
        if (cmd == EVIOCREVOKE && arg != 0)
                return EINVAL;
        s = spin_lock(&ev->ev_lock);
        if (cmd == EVIOCGRAB && arg != 0) {
                if (ev->ev_grab != NULL) {
                        error = EBUSY;
                } else {
                        /* A frame being sent is lost to the others. */
                        ev->ev_grab = c;
                        for (struct evdev_client *o = ev->ev_clients;
                            o != NULL; o = o->ec_next)
                                if (o != c)
                                        o->ec_count = o->ec_ready;
                }
        } else if (cmd == EVIOCGRAB) {
                if (ev->ev_grab != c)
                        error = EINVAL;
                else
                        ungrab(ev);
        } else if (cmd == EVIOCREVOKE) {
                revoke(ev, c);
                wake = 1;
        } else {
                wake = revoke_others(ev, c);
        }
        if (wake)
                sv_broadcast(&ev->ev_sv);
        spin_unlock(&ev->ev_lock, s);
        if (wake)
                pollwakeup(&ev->ev_ph);
        return error;
}

int
evdev_ioctl(struct evdev_client *c, unsigned long cmd, uint64_t arg,
    int privileged)
{
        struct evdev *ev = c->ec_ev;
        uint8_t state[EVDEV_BITS(KEY_MAX)];
        unsigned int nr = EVIOC_NR(cmd);
        int s, v;

        if ((cmd & 0xff00) != ('E' << 8))
                return ENOTTY;
        s = spin_lock(&ev->ev_lock);
        v = c->ec_revoked;
        spin_unlock(&ev->ev_lock, s);
        if (v)
                return ENODEV;
        if (cmd == EVIOCGVERSION) {
                v = EV_VERSION;
                return copyout(&v, (void *)(uintptr_t)arg, sizeof(v));
        }
        if (cmd == EVIOCGID)
                return copyout(&ev->ev_id, (void *)(uintptr_t)arg,
                    sizeof(ev->ev_id));
        if (cmd == EVIOCGRAB || cmd == EVIOCREVOKE || cmd == EVIOCREVOKEALL)
                return clients_ioctl(c, cmd, arg, privileged);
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
evdev_take(struct evdev_client *c, struct input_event *out, size_t n)
{
        struct evdev *ev = c->ec_ev;
        size_t got = 0;
        int s = spin_lock(&ev->ev_lock);

        while (got < n && c->ec_ready > 0) {
                out[got++] = c->ec_q[c->ec_head];
                c->ec_head = (c->ec_head + 1) % EVDEV_QLEN;
                c->ec_ready--;
                c->ec_count--;
        }
        spin_unlock(&ev->ev_lock, s);
        return got;
}

/* --- The self-test: a device of its own, read through a made-up uio. --- */

static size_t
st_read(struct evdev_client *c, struct input_event *out, size_t n, int *err)
{
        struct iovec iov = { out, n * sizeof(*out) };
        struct uio uio;
        int e;

        memset(&uio, 0, sizeof(uio));
        uio.uio_iov = &iov;
        uio.uio_iovcnt = 1;
        uio.uio_resid = (ssize_t)(n * sizeof(*out));
        uio.uio_segflg = UIO_SYSSPACE;
        uio.uio_rw = UIO_READ;
        uio.uio_limit = UIO_NOLIMIT;
        e = evdev_read(c, &uio, IO_NONBLOCK);
        if (err != NULL)
                *err = e;
        if (e != 0)
                return 0;
        return n - (size_t)uio.uio_resid / sizeof(*out);
}

static unsigned int st_released;

static void
st_release(struct evdev *ev __unused)
{
        st_released++;
}

int
evdev_selftest(void)
{
        static struct evdev ev, gone, next;
        int unit;
        static struct input_event out[EVDEV_QLEN + 8];
        struct evdev_client *c, *c2;
        struct pollhead *ph;
        short rev;
        int bad = 0, err;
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
        EVT(ev.ev_clients == NULL && bit_isset(ev.ev_keydown, KEY_A),
            "state kept, nothing queued while closed");

        c = evdev_attach(&ev);
        EVT(st_read(c, out, 4, NULL) == 0, "an empty queue reads nothing");
        evdev_push(&ev, EV_REL, REL_X, -3);
        evdev_push(&ev, EV_REL, REL_Y, 9);      /* not supported: dropped */
        EVT(st_read(c, out, 4, NULL) == 0, "half a frame is not readable");
        evdev_push(&ev, EV_KEY, KEY_A, 0);
        evdev_sync(&ev);
        n = st_read(c, out, 8, NULL);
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
        n = st_read(c, out, 1, NULL);
        n += st_read(c, out + 1, 3, NULL);
        EVT(n == 4 && out[0].value == 1 && out[2].value == 2,
            "two frames, read in pieces");

        /* Overrun: SYN_DROPPED first, then only frames sent after. */
        for (unsigned int i = 0; i < EVDEV_QLEN; i++) {
                evdev_push(&ev, EV_REL, REL_X, (int32_t)i);
                evdev_sync(&ev);
        }
        evdev_push(&ev, EV_REL, REL_X, 7777);
        evdev_sync(&ev);
        n = st_read(c, out, EVDEV_QLEN + 8, NULL);
        EVT(n >= 3 && out[0].type == EV_SYN && out[0].code == SYN_DROPPED &&
            out[n - 2].value == 7777 && out[n - 1].code == SYN_REPORT,
            "an overrun reads SYN_DROPPED, then the frames after it");

        /* Two opens: each reads every frame. */
        c2 = evdev_attach(&ev);
        evdev_push(&ev, EV_REL, REL_X, 5);
        evdev_sync(&ev);
        EVT(st_read(c, out, 8, NULL) == 2 && out[0].value == 5 &&
            st_read(c2, out, 8, NULL) == 2 && out[0].value == 5,
            "two opens each read the frame");

        /* A grab: the frame to the grabber alone; once, and its own. */
        EVT(evdev_ioctl(c, EVIOCGRAB, 1, 0) == 0 && evdev_grabbed(&ev),
            "grabbed");
        EVT(evdev_ioctl(c2, EVIOCGRAB, 1, 0) == EBUSY &&
            evdev_ioctl(c, EVIOCGRAB, 1, 0) == EBUSY, "grabbed twice");
        EVT(evdev_ioctl(c2, EVIOCGRAB, 0, 0) == EINVAL,
            "another open cannot let the grab go");
        evdev_push(&ev, EV_REL, REL_X, 6);
        evdev_sync(&ev);
        EVT(st_read(c, out, 8, NULL) == 2 && out[0].value == 6 &&
            st_read(c2, out, 8, NULL) == 0,
            "a grabbed frame goes to the grabber alone");

        /* The grab ending mid-frame: the other skips that frame. */
        evdev_push(&ev, EV_REL, REL_X, 7);
        EVT(evdev_ioctl(c, EVIOCGRAB, 0, 0) == 0 && !evdev_grabbed(&ev),
            "the grab let go");
        evdev_push(&ev, EV_KEY, KEY_A, 1);
        evdev_sync(&ev);
        EVT(st_read(c, out, 8, NULL) == 3 && st_read(c2, out, 8, NULL) == 0,
            "half a frame is not read after a grab");

        /* Revoking: the superuser's, and every open but the caller's. */
        EVT(evdev_ioctl(c2, EVIOCREVOKEALL, 0, 0) == EPERM,
            "EVIOCREVOKEALL is the superuser's");
        EVT(evdev_ioctl(c, EVIOCGRAB, 1, 0) == 0, "grabbed again");
        EVT(evdev_ioctl(c2, EVIOCREVOKEALL, 0, 1) == 0 &&
            !evdev_grabbed(&ev), "a revoked open's grab ends");
        evdev_push(&ev, EV_REL, REL_X, 8);
        evdev_sync(&ev);
        n = st_read(c, out, 8, &err);
        (void)evdev_poll(c, POLLIN, &rev, &ph);
        EVT(n == 0 && err == ENODEV && rev == (POLLERR | POLLHUP) &&
            evdev_ioctl(c, EVIOCGRAB, 1, 0) == ENODEV,
            "a revoked open: ENODEV, POLLERR | POLLHUP");
        EVT(st_read(c2, out, 8, NULL) == 2 && out[0].value == 8,
            "the revoker still reads");
        EVT(evdev_ioctl(c2, EVIOCREVOKE, 0, 0) == 0 &&
            st_read(c2, out, 8, &err) == 0 && err == ENODEV,
            "EVIOCREVOKE ends its own open");

        /* The grabber's close lets the grab go. */
        evdev_detach(c);
        evdev_detach(c2);
        c = evdev_attach(&ev);
        EVT(evdev_ioctl(c, EVIOCGRAB, 1, 0) == 0, "grabbed by a new open");
        evdev_detach(c);
        EVT(!evdev_grabbed(&ev) && ev.ev_clients == NULL,
            "the grabber's close lets the grab go");

        /*
         * Unplugged with a reader, one in the middle of a frame and
         * grabbing: the reader is revoked, the node and its unit go,
         * events after are dropped, and the release waits for the close.
         */
        evdev_init(&gone, "selftest unplugged", BUS_USB, 1, 3);
        evdev_support(&gone, EV_REL, REL_X);
        unit = evdev_register(&gone);
        EVT(unit >= 0 && evdev_unit((unsigned int)unit) == &gone,
            "registered");
        c = evdev_attach(&gone);
        EVT(evdev_ioctl(c, EVIOCGRAB, 1, 0) == 0, "the unplugged grabbed");
        evdev_push(&gone, EV_REL, REL_X, 1);
        st_released = 0;
        evdev_unregister(&gone, st_release);
        EVT(unit < 0 || evdev_unit((unsigned int)unit) == NULL,
            "an unplugged device's unit is free");
        EVT(unit < 0 || evdev_hold((unsigned int)unit) == NULL,
            "an unplugged device cannot be opened");
        EVT(!evdev_grabbed(&gone) && st_released == 0,
            "the grab ends; not released while open");
        evdev_push(&gone, EV_REL, REL_X, 2);
        evdev_sync(&gone);
        n = st_read(c, out, 8, &err);
        (void)evdev_poll(c, POLLIN, &rev, &ph);
        EVT(n == 0 && err == ENODEV && rev == (POLLERR | POLLHUP) &&
            evdev_ioctl(c, EVIOCGRAB, 1, 0) == ENODEV,
            "an unplugged device's reader: ENODEV, POLLERR | POLLHUP");
        /* The next device has its unit while the old is still open. */
        evdev_init(&next, "selftest next", BUS_USB, 1, 4);
        EVT(evdev_register(&next) == unit && evdev_unit((unsigned int)
            unit) == &next, "the next device takes the unit");
        evdev_detach(c);
        EVT(st_released == 1, "released at the last close");
        /* With no reader, the release is at once. */
        evdev_unregister(&next, st_release);
        EVT(st_released == 2 && (unit < 0 ||
            evdev_unit((unsigned int)unit) == NULL),
            "released at once with no reader");
#undef EVT
        return bad;
}
