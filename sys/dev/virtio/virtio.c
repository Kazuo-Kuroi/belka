/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Split virtqueues. See <dev/virtio/virtiovar.h>.
 *
 * The descriptor table and the available ring share one page and the
 * used ring has another, both from the page allocator so that their
 * physical addresses are what the device is given. Free descriptors are
 * kept on a list threaded through their next fields.
 *
 * Ordering: the device must see a chain's descriptors before the
 * available index that publishes it, and the index before the notify
 * write; on the completion side the used index is read before the
 * entries it covers. amd64 orders ordinary stores and loads, and an
 * uncached store is not passed by earlier stores, so compiler barriers
 * suffice except after publishing the index, where a full barrier
 * orders the update before a notification or a used-index check.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/intr.h>
#include <sys/kmem.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <net/net_profile.h>

#include <machine/atomic.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/hat.h>
#include <vm/page.h>

#include "dev/pci/pcivar.h"
#include "dev/virtio/virtiovar.h"

static int vq_reap(struct virtqueue *);

/*
 * A buffer given to or taken back from the device. Only a device that
 * negotiated VIRTIO_F_ACCESS_PLATFORM goes through the IOMMU; any other
 * uses physical addresses, and loading for it would only cost the
 * IOMMU's invalidations.
 */
static int
vio_load(struct virtio_softc *sc, paddr_t pa, size_t len)
{
        if (!virtio_has_feature(sc, VIRTIO_F_ACCESS_PLATFORM))
                return 0;
        return pci_dma_load(sc->vs_pci, pa, len);
}

static void
vio_unload(struct virtio_softc *sc, paddr_t pa, size_t len)
{
        if (virtio_has_feature(sc, VIRTIO_F_ACCESS_PLATFORM))
                pci_dma_unload(sc->vs_pci, pa, len);
}

/* Unload the pages of the descriptors from first up to (not) stop. */
static void
vq_unload(struct virtqueue *vq, uint16_t first, uint16_t stop)
{
        for (uint16_t i = first; i != stop; i = vq->vq_desc[i].next)
                vio_unload(vq->vq_sc, vq->vq_desc[i].addr,
                    vq->vq_desc[i].len);
}

int
vq_init(struct virtqueue *vq, int size)
{
        struct page *ring, *used;

        if (size <= 0 || size > VIRTIO_MAXQSIZE)
                return -1;
        if ((ring = page_alloc(0, PA_ZERO)) == NULL ||
            (used = page_alloc(0, PA_ZERO)) == NULL)
                panic("vq_init: out of memory");

        spinlock_init(&vq->vq_lock, "virtqueue");
        sv_init(&vq->vq_space, "vq_space");
        vq->vq_size = (uint16_t)size;
        vq->vq_desc = page_to_kva(ring);
        vq->vq_avail = (volatile struct vring_avail *)(volatile void *)
            ((volatile char *)vq->vq_desc + 16 * size);
        vq->vq_used = page_to_kva(used);
        /* The rings, the device's for as long as the queue is. */
        if (vio_load(vq->vq_sc, page_to_pa(ring), PAGESIZE) != 0 ||
            vio_load(vq->vq_sc, page_to_pa(used), PAGESIZE) != 0)
                panic("vq_init: cannot give the rings to the device");
        vq->vq_cookie = kmem_zalloc((size_t)size * sizeof(void *), KM_SLEEP);
        for (int i = 0; i < size; i++)
                vq->vq_desc[i].next = (uint16_t)(i + 1);
        vq->vq_free_head = 0;
        vq->vq_nfree = (uint16_t)size;
        vq->vq_last_used = 0;
        vq->vq_unnotified = 0;
        return 0;
}

/* Optional two-entry TX tables. Called before the device is ready. */
void
vq_alloc_indirect(struct virtqueue *vq)
{
        struct page *tables;

        if (!virtio_has_feature(vq->vq_sc, VIRTIO_F_INDIRECT_DESC) ||
            vq->vq_size < 2 ||
            vq->vq_size * sizeof(*vq->vq_indirect) > PAGESIZE)
                return;
        tables = page_alloc(0, PA_ZERO);
        if (tables == NULL)
                return;
        if (vio_load(vq->vq_sc, page_to_pa(tables), PAGESIZE) != 0) {
                page_free(tables, 0);
                return;
        }
        vq->vq_indirect = page_to_kva(tables);
}

/* Descriptors a request needs: one per page each segment touches. */
int
vq_descriptors_needed(const struct vq_seg *segs, int nsegs)
{
        int n = 0;

        for (int i = 0; i < nsegs; i++) {
                uintptr_t start = (uintptr_t)segs[i].vs_buf;
                uintptr_t end = start + segs[i].vs_len;

                if (segs[i].vs_len == 0)
                        continue;
                n += (int)((((end - 1) & ~(uintptr_t)PAGEOFFSET) -
                    (start & ~(uintptr_t)PAGEOFFSET)) / PAGESIZE) + 1;
        }
        return n;
}

/*
 * Prepare a chain without publishing it. The caller holds vq_lock and has
 * checked that all its descriptors fit. A mapping failure leaves the free
 * list and cookies intact.
 */
static int
vq_prepare(struct virtqueue *vq, const struct vq_seg *segs, int nout,
    int nin, void *cookie, int need)
{
        uint16_t head, idx, prev = 0;

        head = idx = vq->vq_free_head;
        for (int i = 0; i < nout + nin; i++) {
                uintptr_t va = (uintptr_t)segs[i].vs_buf;
                size_t left = segs[i].vs_len;
                uint16_t flags = i >= nout ? VRING_DESC_F_WRITE : 0;

                while (left > 0) {
                        size_t off = va & PAGEOFFSET;
                        size_t chunk = PAGESIZE - off < left ?
                            PAGESIZE - off : left;
                        volatile struct vring_desc *d = &vq->vq_desc[idx];
                        paddr_t pa;

                        if (hat_kextract(va, &pa) != 0)
                                panic("vq_submit: buffer %p is not mapped",
                                    (void *)va);
                        /* Each page the device's until it is done. */
                        if (vio_load(vq->vq_sc, pa, chunk) != 0) {
                                vq_unload(vq, head, idx);
                                return -1;
                        }
                        d->addr = pa;
                        d->len = (uint32_t)chunk;
                        d->flags = flags | VRING_DESC_F_NEXT;
                        prev = idx;
                        idx = d->next;
                        va += chunk;
                        left -= chunk;
                }
        }
        vq->vq_desc[prev].flags &= (uint16_t)~VRING_DESC_F_NEXT;
        vq->vq_free_head = idx;
        vq->vq_nfree = (uint16_t)(vq->vq_nfree - need);
        vq->vq_cookie[head] = cookie;

        return head;
}

/* Map two page-contained readable buffers using a single ring descriptor. */
static int
vq_prepare_indirect(struct virtqueue *vq, const struct vq_seg *segs,
    void *cookie)
{
        uint16_t head = vq->vq_free_head;
        volatile struct vring_desc *d = &vq->vq_desc[head];
        struct vring_desc *table = vq->vq_indirect[head];

        for (int i = 0; i < 2; i++) {
                paddr_t pa;

                if (hat_kextract((uintptr_t)segs[i].vs_buf, &pa) != 0)
                        panic("vq_submit: buffer %p is not mapped",
                            segs[i].vs_buf);
                if (vio_load(vq->vq_sc, pa, segs[i].vs_len) != 0) {
                        if (i != 0)
                                vio_unload(vq->vq_sc, table[0].addr,
                                    table[0].len);
                        return -1;
                }
                table[i] = (struct vring_desc){ pa, (uint32_t)segs[i].vs_len,
                    i == 0 ? VRING_DESC_F_NEXT : 0, i == 0 ? 1 : 0 };
        }
        d->addr = kva_to_phys(table);
        d->len = sizeof(*vq->vq_indirect);
        d->flags = VRING_DESC_F_INDIRECT;
        vq->vq_free_head = d->next;
        vq->vq_nfree--;
        vq->vq_cookie[head] = cookie;
        return head;
}

/* Notify after the available index is visible. vq_lock is held. */
static void
vq_kick(struct virtqueue *vq)
{
        vq->vq_unnotified = 0;
        *vq->vq_notify = vq->vq_index;
#ifdef BELKA_NET_PROFILE
        if (net_profile_enabled && vq->vq_sc->vs_type == VIRTIO_ID_NET) {
                if (vq->vq_index == 0)
                        NP_INC(rx_kicks);
                else
                        NP_INC(tx_kicks);
        }
#endif
}

/*
 * Count across 16-bit ring wrap. There are at most vq_size outstanding
 * requests, so a used index at or beyond the most recent kick's boundary
 * falls in the interval [boundary, avail].
 */
static int
vq_kicked_work_done(struct virtqueue *vq, uint16_t avail, uint16_t used)
{
        uint16_t boundary = (uint16_t)(avail - vq->vq_unnotified);

        return (uint16_t)(used - boundary) <= vq->vq_unnotified;
}

/* Make the new entries visible and decide whether to kick. */
static void
vq_publish(struct virtqueue *vq, uint16_t idx, unsigned int batch)
{
        membar_producer();
        vq->vq_avail->idx = idx;
        membar_sync();
        /*
         * Check used after publishing. With notified work still in
         * flight, its completion will flush the pending notification.
         */
        if (batch == 1 || ++vq->vq_unnotified >= batch ||
            vq_kicked_work_done(vq, idx, vq->vq_used->idx))
                vq_kick(vq);
}

/*
 * Queue a request of nout device-readable segments followed by nin
 * device-writable ones, waiting for free descriptors if wait (else
 * returning 1 if there are too few now), then publish it with the
 * requested notification policy. An indirect request has two readable
 * buffers, each contained in one page. The cookie is passed to the
 * completion callback. Returns 0, or -1 if it cannot fit or be mapped.
 */
static int
vq_submit1(struct virtqueue *vq, const struct vq_seg *segs, int nout,
    int nin, void *cookie, int wait, unsigned int batch, int indirect)
{
        int need = vq_descriptors_needed(segs, nout + nin);
        uint16_t idx;
        int head, s;

        if (need == 0 || need > vq->vq_size)
                return -1;
        if (indirect) {
                if (vq->vq_indirect == NULL || need != 2 ||
                    segs[0].vs_len == 0 || segs[1].vs_len == 0)
                        return -1;
                need = 1;
        }
        s = spin_lock(&vq->vq_lock);
        /* The device may be done before its interrupt thread runs. */
        if (!wait && vq->vq_nfree < need)
                (void)vq_reap(vq);
        while (vq->vq_nfree < need) {
                if (!wait) {
                        spin_unlock(&vq->vq_lock, s);
                        return 1;
                }
                sv_wait(&vq->vq_space, &vq->vq_lock, s);
                s = spin_lock(&vq->vq_lock);
        }

        head = indirect ? vq_prepare_indirect(vq, segs, cookie) :
            vq_prepare(vq, segs, nout, nin, cookie, need);
        if (head < 0) {
                spin_unlock(&vq->vq_lock, s);
                return -1;
        }
        idx = vq->vq_avail->idx;
        vq->vq_avail->ring[idx % vq->vq_size] = (uint16_t)head;
        vq_publish(vq, (uint16_t)(idx + 1), batch);
        spin_unlock(&vq->vq_lock, s);
        return 0;
}

/* Thread context only: may wait for descriptors. */
int
vq_submit(struct virtqueue *vq, const struct vq_seg *segs, int nout,
    int nin, void *cookie)
{
        return vq_submit1(vq, segs, nout, nin, cookie, 1, 1, 0);
}

/* Never waits (for STREAMS procedures): 1 if the ring is full now. */
int
vq_trysubmit(struct virtqueue *vq, const struct vq_seg *segs, int nout,
    int nin, void *cookie)
{
        return vq_submit1(vq, segs, nout, nin, cookie, 0, 1, 0);
}

/*
 * Nonblocking and batched, nout readable segments as a chain of direct
 * descriptors, one per page each touches: 0, 1 if there is no room now,
 * or -1.
 */
int
vq_trysubmit_chain(struct virtqueue *vq, const struct vq_seg *segs, int nout,
    void *cookie, unsigned int batch)
{
        return vq_submit1(vq, segs, nout, 0, cookie, 0, batch, 0);
}

/* Nonblocking and batched. Two buffers require one indirect ring entry. */
int
vq_trysubmit_batch_notify(struct virtqueue *vq, const struct vq_seg *segs,
    int nout, void *cookie, unsigned int batch)
{
        if (nout != 1 && nout != 2)
                return -1;
        return vq_submit1(vq, segs, nout, 0, cookie, 0, batch, nout == 2);
}

/*
 * Post independent writable buffers with one index update and notification.
 * Return the number posted. If space or mapping fails, the caller still owns
 * the unposted suffix. A receive producer can use space already reclaimed by
 * the completion callback without waiting or reaping.
 */
unsigned int
vq_submit_rx_batch(struct virtqueue *vq, const struct vq_rxbuf *bufs,
    unsigned int count)
{
        int s = spin_lock(&vq->vq_lock);
        uint16_t idx = vq->vq_avail->idx;
        unsigned int posted;

        for (posted = 0; posted < count; posted++) {
                int need = vq_descriptors_needed(&bufs[posted].vr_seg, 1);
                int head;

                if (need == 0 || need > vq->vq_nfree)
                        break;
                head = vq_prepare(vq, &bufs[posted].vr_seg, 0, 1,
                    bufs[posted].vr_cookie, need);
                if (head < 0)
                        break;
                vq->vq_avail->ring[idx % vq->vq_size] = (uint16_t)head;
                idx++;
        }
        if (posted != 0)
                vq_publish(vq, idx, 1);
        spin_unlock(&vq->vq_lock, s);
        return posted;
}

/* Unload a request's data and return its slot count and last ring slot. */
static unsigned int
vq_unload_chain(struct virtqueue *vq, uint16_t id, uint16_t *last)
{
        unsigned int n = 1;

        *last = id;
        if ((vq->vq_desc[id].flags & VRING_DESC_F_INDIRECT) != 0) {
                const struct vring_desc *table = vq->vq_indirect[id];

                for (int i = 0; i < 2; i++)
                        vio_unload(vq->vq_sc, table[i].addr, table[i].len);
                return n;
        }
        for (;;) {
                volatile struct vring_desc *d = &vq->vq_desc[*last];

                vio_unload(vq->vq_sc, d->addr, d->len);
                if ((d->flags & VRING_DESC_F_NEXT) == 0)
                        return n;
                *last = d->next;
                n++;
        }
}

/*
 * Collect completed requests: return each chain to the free list and
 * call the completion callback. vq_lock is held. Returns nonzero if
 * anything had completed.
 */
static int
vq_reap(struct virtqueue *vq)
{
        int claimed = 0;

        while (vq->vq_last_used != vq->vq_used->idx) {
                volatile struct vring_used_elem *e;
                uint16_t id, last;
                unsigned int n;
                uint32_t len;
                void *cookie;

                membar_consumer();
                e = &vq->vq_used->ring[vq->vq_last_used % vq->vq_size];
                id = (uint16_t)e->id;
                len = e->len;
                cookie = vq->vq_cookie[id];
                vq->vq_cookie[id] = NULL;

                n = vq_unload_chain(vq, id, &last);
                vq->vq_desc[last].next = vq->vq_free_head;
                vq->vq_free_head = id;
                vq->vq_nfree = (uint16_t)(vq->vq_nfree + n);
                vq->vq_last_used++;
                vq->vq_completed++;
                claimed = 1;
                if (vq->vq_done != NULL)
                        vq->vq_done(cookie, len);
        }
        if (vq->vq_unnotified != 0) {
                uint16_t avail = vq->vq_avail->idx;

                if (vq->vq_last_used == avail)
                        vq->vq_unnotified = 0;
                else if (vq_kicked_work_done(vq, avail, vq->vq_last_used)) {
                        membar_sync();
                        vq_kick(vq);
                }
        }
        if (claimed)
                (void)sv_broadcast(&vq->vq_space);
        return claimed;
}

int
vq_intr(void *arg)
{
        struct virtqueue *vq = arg;
        int s = spin_lock(&vq->vq_lock);
        int claimed = vq_reap(vq);

#ifdef BELKA_NET_PROFILE
        if (net_profile_enabled && vq->vq_sc->vs_type == VIRTIO_ID_NET) {
                if (vq->vq_index == 0)
                        NP_INC(rx_irqs);
                else
                        NP_INC(tx_irqs);
        }
#endif
        spin_unlock(&vq->vq_lock, s);
        return claimed;
}

/* Stop completion-driven kicks before reset, once producers have stopped. */
void
vq_cancel_notify(struct virtqueue *vq)
{
        int s = spin_lock(&vq->vq_lock);

        vq->vq_unnotified = 0;
        spin_unlock(&vq->vq_lock, s);
}

/*
 * Let go of the queue's interrupt (the device reset first): on return
 * its handler is not running, and nothing reaps the queue any more.
 */
void
vq_release_intr(struct virtqueue *vq)
{
        if (vq->vq_intr != NULL) {
                intr_disestablish(vq->vq_intr);
                vq->vq_intr = NULL;
        }
}

/*
 * Take the queue apart, the device reset and its interrupt let go: each
 * request still queued has its pages unloaded and its cookie passed to
 * drop, and the rings are taken from the device and freed.
 */
void
vq_teardown(struct virtqueue *vq, void (*drop)(void *))
{
        paddr_t ring = kva_to_phys((const void *)(uintptr_t)vq->vq_desc);
        paddr_t used = kva_to_phys((const void *)(uintptr_t)vq->vq_used);

        vq_release_intr(vq);
        for (uint16_t id = 0; id < vq->vq_size; id++) {
                void *cookie = vq->vq_cookie[id];
                uint16_t last;

                if (cookie == NULL)
                        continue;
                (void)vq_unload_chain(vq, id, &last);
                vq->vq_cookie[id] = NULL;
                if (drop != NULL)
                        drop(cookie);
        }
        vio_unload(vq->vq_sc, ring, PAGESIZE);
        vio_unload(vq->vq_sc, used, PAGESIZE);
        if (vq->vq_indirect != NULL) {
                paddr_t tables = kva_to_phys(vq->vq_indirect);

                vio_unload(vq->vq_sc, tables, PAGESIZE);
                page_free(pa_to_page(tables), 0);
        }
        page_free(pa_to_page(ring), 0);
        page_free(pa_to_page(used), 0);
        kmem_free(vq->vq_cookie, (size_t)vq->vq_size * sizeof(void *));
        memset(vq, 0, sizeof(*vq));
}
