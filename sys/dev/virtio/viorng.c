/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * Virtio entropy device. One queue, whose buffers the device fills with
 * random bytes; they go into the kernel's pool (kern/kern_random.c).
 * A kernel thread asks for a buffer at attach, a few more over the
 * first seconds, and then one a minute: the pool needs little, and a
 * host's device may be slow or rate-limited.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/random.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include "dev/virtio/virtioreg.h"
#include "dev/virtio/virtiovar.h"

#define VIORNG_BUF      64              /* bytes asked for at once */
#define VIORNG_EARLY    8               /* buffers in the first seconds */
#define VIORNG_PERIOD   (60 * HZ)       /* then one this often */

struct viorng_softc {
        struct virtio_softc *vr_virtio;
        struct virtqueue *vr_vq;
        struct sema     vr_wake;        /* a buffer came back, the time came,
                                           or a detach */
        struct sema     vr_exited;
        volatile int    vr_filled;      /* the device gave the buffer back */
        volatile int    vr_due;         /* the next buffer's time came */
        volatile int    vr_stopping;
        toid_t          vr_timer;
        uint32_t        vr_len;         /* the device's count */
        uint8_t         vr_buf[VIORNG_BUF];
        uint64_t        vr_bytes;       /* given to the pool, in all */
};

/* Completion: from the queue's interrupt thread, with vq_lock held. */
static void
viorng_done(void *cookie, uint32_t len)
{
        struct viorng_softc *vr = cookie;

        vr->vr_len = len;
        __atomic_store_n(&vr->vr_filled, 1, __ATOMIC_RELEASE);
        vsema(&vr->vr_wake);
}

static void
viorng_tick(void *arg)
{
        struct viorng_softc *vr = arg;

        __atomic_store_n(&vr->vr_due, 1, __ATOMIC_RELEASE);
        vsema(&vr->vr_wake);
}

/* Wait for *flag, or a detach; whether it was the flag. */
static int
viorng_wait(struct viorng_softc *vr, volatile int *flag)
{
        while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE) && !vr->vr_stopping)
                psema(&vr->vr_wake);
        if (vr->vr_stopping)
                return 0;
        *flag = 0;
        return 1;
}

static void
viorng_thread(void *arg)
{
        struct viorng_softc *vr = arg;
        unsigned int n = 0;

        while (!vr->vr_stopping) {
                struct vq_seg seg;

                seg.vs_buf = vr->vr_buf;
                seg.vs_len = sizeof(vr->vr_buf);
                if (vq_submit(vr->vr_vq, &seg, 0, 1, vr) != 0) {
                        printf("viorng: the device took no buffer; stopped\n");
                        break;
                }
                if (!viorng_wait(vr, &vr->vr_filled))
                        break;
                if (vr->vr_len > sizeof(vr->vr_buf))
                        vr->vr_len = sizeof(vr->vr_buf);
                rnd_add(vr->vr_buf, vr->vr_len);
                vr->vr_bytes += vr->vr_len;
                memset(vr->vr_buf, 0, sizeof(vr->vr_buf));
                if (++n == 1)
                        printf("viorng: entropy device, %u bytes to the pool\n",
                            (unsigned int)vr->vr_len);
                vr->vr_timer = timeout(viorng_tick, vr,
                    n < VIORNG_EARLY ? HZ / 2 : VIORNG_PERIOD);
                if (!viorng_wait(vr, &vr->vr_due))
                        break;
        }
        vsema(&vr->vr_exited);
        kthread_exit();
}

int
viorng_attach(struct virtio_softc *sc)
{
        struct viorng_softc *vr;

        if (virtio_negotiate(sc, 0) == 0) {
                printf("viorng: feature negotiation failed\n");
                return -1;
        }
        vr = kmem_zalloc(sizeof(*vr), KM_SLEEP);
        vr->vr_virtio = sc;
        sema_init(&vr->vr_wake, 0, "viorng");
        sema_init(&vr->vr_exited, 0, "viorngexit");
        vr->vr_vq = virtio_alloc_vq(sc, 0, 4, viorng_done, "viorng");
        if (vr->vr_vq == NULL) {
                kmem_free(vr, sizeof(*vr));
                return -1;
        }
        sc->vs_child = vr;
        virtio_ready(sc);
        if (kthread_create(viorng_thread, vr, PRI_KERNEL, "viorng") == NULL) {
                printf("viorng: no thread\n");
                return -1;
        }
        return 0;
}

static void
viorng_nofree(void *cookie __unused)
{
}

/*
 * Let the device go (virtio_pci_detach, for a user claim): reset, so no
 * more DMA; the thread stopped; the queue taken apart. Attached again
 * when the claim ends.
 */
int
viorng_detach(struct virtio_softc *sc)
{
        struct viorng_softc *vr = sc->vs_child;

        virtio_reset(sc);
        vq_release_intr(vr->vr_vq);
        vr->vr_stopping = 1;
        vsema(&vr->vr_wake);
        psema(&vr->vr_exited);
        (void)untimeout(vr->vr_timer);
        vq_teardown(vr->vr_vq, viorng_nofree);
        sc->vs_child = NULL;
        kmem_free(vr, sizeof(*vr));
        return 0;
}
