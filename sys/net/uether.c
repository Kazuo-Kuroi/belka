/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * User Ethernet interfaces (<sys/uether.h>): Ethernet interfaces whose
 * driver is a user process.
 *
 * Each unit is an Ethernet DLPI provider (net/dlether.c), /dev/ue<N>,
 * like any Ethernet driver's. It is registered when /dev/uether<N> is
 * first opened, and taken away at the owner's close unless a stream
 * still has it open (the IP stack's, plumbed): then it stays, dropping
 * its frames, for the next owner. Its transmit routine copies each
 * frame into a ring of UETHER_QUEUE that the owning process reads
 * (dropping it when the ring is full or no process owns the unit); what
 * the process writes is handed to dlether_input as a received frame.
 * The owner is the one open of /dev/uether<N> (devfs).
 *
 * Locks: ue_lock (a spin lock, since the transmit routine may not wait)
 * covers the ring and the owner mark; readers sleep on ue_sv with it.
 * uether_lock (a mutex) makes opens and closes take turns, and is held
 * across registering and unregistering the interface.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/dlether.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mkdev.h>
#include <sys/poll.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/uether.h>
#include <sys/uio.h>

struct uether {
        struct dlether  ue_dl;
        struct spinlock ue_lock;
        struct sv       ue_sv;
        struct pollhead ue_ph;
        int             ue_owned;
        int             ue_registered;  /* /dev/ue<N> is there */
        int             ue_promisc;     /* the stack wants every frame */
        int             ue_allmulti;    /* every group frame */
        int             ue_nmulti;
        uint8_t         ue_multi[UETHER_MAXMULTI][ETHER_ADDRLEN];
        int             ue_changed;     /* since the owner last asked */
        unsigned int    ue_head, ue_count;      /* the ring */
        uint16_t        ue_len[UETHER_QUEUE];
        uint8_t         *ue_buf;                /* UETHER_QUEUE frames */
};

static struct uether uether_units[UETHER_UNITS];
static struct mutex uether_lock;
static int uether_ready;

/* The stack sends a frame: queued for the owner to read, or dropped. */
static int
ue_output(struct dlether *de, const uint8_t *frame, size_t len)
{
        struct uether *ue = de->de_softc;
        int s, queued = 0;

        if (len > ETHER_MAXFRAME)
                return -1;
        s = spin_lock(&ue->ue_lock);
        if (ue->ue_owned && ue->ue_count < UETHER_QUEUE) {
                unsigned int slot = (ue->ue_head + ue->ue_count) %
                    UETHER_QUEUE;

                memcpy(ue->ue_buf + (size_t)slot * ETHER_MAXFRAME, frame,
                    len);
                ue->ue_len[slot] = (uint16_t)len;
                ue->ue_count++;
                queued = 1;
                sv_broadcast(&ue->ue_sv);
        }
        spin_unlock(&ue->ue_lock, s);
        if (!queued)
                return -1;
        pollwakeup(&ue->ue_ph);
        return 0;
}

/*
 * The stack's streams want every frame (on) or no longer (off): told to
 * the owner, by POLLPRI and UETHER_GETSTATE, as its device is its to set.
 * From a stream's put or close, with de_lock held: it may not wait.
 */
static void
ue_promisc(struct dlether *de, int on)
{
        struct uether *ue = de->de_softc;
        int s = spin_lock(&ue->ue_lock);

        ue->ue_promisc = on != 0;
        ue->ue_changed = 1;
        spin_unlock(&ue->ue_lock, s);
        pollwakeup(&ue->ue_ph);
}

/*
 * The groups the stack's streams want (or all of them): told to the
 * owner, as for promiscuity. With de_lock held: it may not wait.
 */
static void
ue_multi(struct dlether *de, const uint8_t (*list)[ETHER_ADDRLEN], int n,
    int all)
{
        struct uether *ue = de->de_softc;
        int s = spin_lock(&ue->ue_lock);

        if (n > UETHER_MAXMULTI) {
                n = 0;
                all = 1;
        }
        ue->ue_allmulti = all != 0;
        ue->ue_nmulti = n;
        memcpy(ue->ue_multi, list, (size_t)n * ETHER_ADDRLEN);
        ue->ue_changed = 1;
        spin_unlock(&ue->ue_lock, s);
        pollwakeup(&ue->ue_ph);
}

void
uether_init(void)
{
        mutex_init(&uether_lock, "uether");
        for (unsigned int i = 0; i < UETHER_UNITS; i++) {
                struct uether *ue = &uether_units[i];

                snprintf(ue->ue_dl.de_name, sizeof(ue->ue_dl.de_name),
                    "ue%u", i);
                ue->ue_dl.de_output = ue_output;
                ue->ue_dl.de_promisc = ue_promisc;
                ue->ue_dl.de_multi = ue_multi;
                ue->ue_dl.de_softc = ue;
                spinlock_init(&ue->ue_lock, "uether");
                sv_init(&ue->ue_sv, "uether");
                pollhead_init(&ue->ue_ph);
                ue->ue_buf = kmem_alloc((size_t)UETHER_QUEUE *
                    ETHER_MAXFRAME, KM_SLEEP);
        }
        uether_ready = 1;
}

/* The driver's side opened: by the superuser, one process at a time. */
int
uether_open(unsigned int unit, int flags __unused, struct cred *cr)
{
        struct uether *ue;
        int error = 0, s;

        if (!uether_ready || unit >= UETHER_UNITS)
                return ENXIO;
        if (!CRED_ISROOT(cr))
                return EPERM;
        ue = &uether_units[unit];
        mutex_lock(&uether_lock);
        s = spin_lock(&ue->ue_lock);
        if (ue->ue_owned) {
                error = EBUSY;
        } else {
                ue->ue_owned = 1;
                ue->ue_head = ue->ue_count = 0;
                ue->ue_changed = 1;             /* as it stands */
        }
        spin_unlock(&ue->ue_lock, s);
        /* The interface comes with its first owner. */
        if (error == 0 && !ue->ue_registered) {
                if (dlether_register(&ue->ue_dl, DEV_UE_MAJOR, unit) == 0) {
                        ue->ue_registered = 1;
                } else {
                        s = spin_lock(&ue->ue_lock);
                        ue->ue_owned = 0;
                        spin_unlock(&ue->ue_lock, s);
                        error = ENOSPC;
                }
        }
        mutex_unlock(&uether_lock);
        return error;
}

/* Its last close: the interface drops its frames until the next owner. */
void
uether_close(unsigned int unit)
{
        struct uether *ue;
        int s;

        if (!uether_ready || unit >= UETHER_UNITS)
                return;
        ue = &uether_units[unit];
        mutex_lock(&uether_lock);
        s = spin_lock(&ue->ue_lock);
        ue->ue_owned = 0;
        ue->ue_count = 0;
        sv_broadcast(&ue->ue_sv);
        spin_unlock(&ue->ue_lock, s);
        /* And goes with its last, unless a stream still has it. */
        if (ue->ue_registered && dlether_unregister(&ue->ue_dl) == 0)
                ue->ue_registered = 0;
        mutex_unlock(&uether_lock);
        pollwakeup(&ue->ue_ph);
}

/* One frame to send, waiting for one; cut to the buffer if it is short. */
int
uether_read(unsigned int unit, struct uio *uio)
{
        uint8_t frame[ETHER_MAXFRAME];
        struct uether *ue;
        size_t len;
        int s;

        if (!uether_ready || unit >= UETHER_UNITS)
                return ENXIO;
        ue = &uether_units[unit];
        s = spin_lock(&ue->ue_lock);
        while (ue->ue_count == 0 && ue->ue_owned) {
                if (sv_wait_sig(&ue->ue_sv, &ue->ue_lock, s) != 0)
                        return EINTR;
                s = spin_lock(&ue->ue_lock);
        }
        if (!ue->ue_owned) {
                spin_unlock(&ue->ue_lock, s);
                return EIO;
        }
        len = ue->ue_len[ue->ue_head];
        memcpy(frame, ue->ue_buf + (size_t)ue->ue_head * ETHER_MAXFRAME,
            len);
        ue->ue_head = (ue->ue_head + 1) % UETHER_QUEUE;
        ue->ue_count--;
        spin_unlock(&ue->ue_lock, s);
        if ((size_t)uio->uio_resid < len)
                len = (size_t)uio->uio_resid;
        return uiomove(frame, len, UIO_READ, uio);
}

/* One frame the interface received, to the streams that want it. */
int
uether_write(unsigned int unit, struct uio *uio)
{
        uint8_t frame[ETHER_MAXFRAME];
        size_t len = (size_t)uio->uio_resid;
        int error;

        if (!uether_ready || unit >= UETHER_UNITS)
                return ENXIO;
        if (len < ETHER_HDRLEN || len > ETHER_MAXFRAME)
                return EINVAL;
        if ((error = uiomove(frame, len, UIO_WRITE, uio)) != 0)
                return error;
        dlether_input(&uether_units[unit].ue_dl, frame, len);
        return 0;
}

int
uether_ioctl(unsigned int unit, unsigned long cmd, uint64_t arg)
{
        struct uether_addr ua;
        struct uether_state us;
        struct uether *ue;
        int error, s;

        if (!uether_ready || unit >= UETHER_UNITS)
                return ENXIO;
        switch (cmd) {
        case UETHER_SETADDR:
                if ((error = copyin((void *)(uintptr_t)arg, &ua,
                    sizeof(ua))) != 0)
                        return error;
                if ((ua.ua_addr[0] & 1) != 0)
                        return EINVAL;  /* not a group address */
                memcpy(uether_units[unit].ue_dl.de_addr, ua.ua_addr,
                    ETHER_ADDRLEN);
                return 0;
        case UETHER_GETSTATE:
                ue = &uether_units[unit];
                memset(&us, 0, sizeof(us));
                s = spin_lock(&ue->ue_lock);
                if (ue->ue_promisc)
                        us.us_flags |= UETHER_PROMISC;
                if (ue->ue_allmulti)
                        us.us_flags |= UETHER_ALLMULTI;
                us.us_nmulti = (uint32_t)ue->ue_nmulti;
                memcpy(us.us_multi, ue->ue_multi,
                    (size_t)ue->ue_nmulti * ETHER_ADDRLEN);
                ue->ue_changed = 0;
                spin_unlock(&ue->ue_lock, s);
                return copyout(&us, (void *)(uintptr_t)arg, sizeof(us));
        default:
                return EINVAL;
        }
}

int
uether_poll(unsigned int unit, short events, short *reventsp,
    struct pollhead **phpp)
{
        struct uether *ue;
        short rev;
        int s;

        if (!uether_ready || unit >= UETHER_UNITS)
                return ENXIO;
        ue = &uether_units[unit];
        rev = events & (POLLOUT | POLLWRNORM);
        s = spin_lock(&ue->ue_lock);
        if (ue->ue_count != 0)
                rev |= events & (POLLIN | POLLRDNORM);
        if (ue->ue_changed)
                rev |= events & POLLPRI;
        spin_unlock(&ue->ue_lock, s);
        *reventsp = rev;
        *phpp = &ue->ue_ph;
        return 0;
}
