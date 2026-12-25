/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Virtio block device driver.
 *
 * One request queue. Each request is a 16-byte header the device
 * reads, the data, and a status byte the device writes. A transfer
 * from blkdev_strategy is started and left: the queue's interrupt
 * thread ends it with biodone(), so as many are in flight as the queue
 * has room for. A flush, and a transfer that needs a bounce page,
 * sleep on a semaphore in the request instead. Sectors are always 512 bytes in the virtio
 * block protocol, whatever the device's preferred block size.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <machine/param.h>
#include <vm/page.h>

#include "dev/virtio/virtioreg.h"
#include "dev/virtio/virtiovar.h"

#define VIOBLK_SECSIZE  512
#define VIOBLK_MAXIO    (64 * 1024)
#define VIOBLK_MAXREAD  (256 * 1024)
#define VIOBLK_QSIZE    128

/* The header must be exactly what the device reads. */
struct vioblk_req {
        uint32_t        vr_type;
        uint32_t        vr_reserved;
        uint64_t        vr_sector;
        uint8_t         vr_status;      /* written by the device */
        struct sema     vr_done;
        struct buf      *vr_bp;         /* a started transfer, or NULL */
        struct kmem_zone *vr_zone;
};

CTASSERT(offsetof(struct vioblk_req, vr_status) == 16);
CTASSERT(KMEM_ALIGN % 16 == 0);     /* the request header fits in one page */

struct vioblk_softc {
        struct virtio_softc *vb_virtio;
        struct virtqueue *vb_vq;
        struct kmem_zone *vb_reqzone;
        int vb_one_segment;
        struct blkdev   vb_bd;
};

static void vioblk_done(void *, uint32_t);
static int vioblk_data(struct blkdev *, uint32_t, uint64_t, void *, size_t);
static int vioblk_io(struct vioblk_softc *, uint32_t, uint64_t, void *,
    size_t);
static int vioblk_read(struct blkdev *, uint64_t, void *, size_t);
static int vioblk_write(struct blkdev *, uint64_t, const void *, size_t);
static int vioblk_flush(struct blkdev *);
static void vioblk_strategy(struct blkdev *, struct buf *);

static const struct blkdev_ops vioblk_ops = {
        vioblk_read, vioblk_write, vioblk_flush, vioblk_strategy
};

static int
vioblk_status(uint8_t status)
{
        switch (status) {
        case VIRTIO_BLK_S_OK:
                return 0;
        case VIRTIO_BLK_S_UNSUPP:
                return EOPNOTSUPP;
        default:
                return EIO;
        }
}

/* Completion, from the queue's interrupt thread with vq_lock held. */
static void
vioblk_done(void *cookie, uint32_t len __unused)
{
        struct vioblk_req *vr = cookie;
        struct buf *bp = vr->vr_bp;

        if (bp == NULL) {
                vsema(&vr->vr_done);
                return;
        }
        bp->b_error = vioblk_status(vr->vr_status);
        kmem_zone_free(vr->vr_zone, vr);
        biodone(bp);
}

/*
 * Put a request on the queue (waiting for room): for bp, ended by
 * vioblk_done, or with bp NULL, its request returned for the caller to
 * wait on. NULL if the queue refused it.
 */
static struct vioblk_req *
vioblk_submit(struct vioblk_softc *vb, uint32_t type, uint64_t sector,
    void *buf, size_t len, struct buf *bp)
{
        struct vioblk_req *vr = kmem_zone_alloc(vb->vb_reqzone, KM_SLEEP);
        struct vq_seg segs[3];
        int nseg = 0, nout;

        vr->vr_type = type;
        vr->vr_reserved = 0;
        vr->vr_sector = sector;
        vr->vr_status = 0xff;
        vr->vr_bp = bp;
        vr->vr_zone = vb->vb_reqzone;
        sema_init(&vr->vr_done, 0, "vioblk");

        segs[nseg].vs_buf = vr;
        segs[nseg++].vs_len = 16;
        if (type == VIRTIO_BLK_T_OUT) {
                segs[nseg].vs_buf = buf;
                segs[nseg++].vs_len = len;
        }
        nout = nseg;
        if (type == VIRTIO_BLK_T_IN) {
                segs[nseg].vs_buf = buf;
                segs[nseg++].vs_len = len;
        }
        segs[nseg].vs_buf = &vr->vr_status;
        segs[nseg++].vs_len = 1;

        if (vq_submit(vb->vb_vq, segs, nout, nseg - nout, vr) != 0) {
                kmem_zone_free(vb->vb_reqzone, vr);
                return NULL;
        }
        return vr;
}

/* Issue one request and wait for it. Returns 0 or an errno value. */
static int
vioblk_io(struct vioblk_softc *vb, uint32_t type, uint64_t sector,
    void *buf, size_t len)
{
        struct vioblk_req *vr = vioblk_submit(vb, type, sector, buf, len,
            NULL);
        uint8_t status;

        if (vr == NULL)
                return EINVAL;
        psema(&vr->vr_done);
        status = vr->vr_status;
        kmem_zone_free(vb->vb_reqzone, vr);
        return vioblk_status(status);
}

/*
 * Start bp. A device taking one data descriptor gets a bounce page for
 * a buffer that crosses one, waited for here.
 */
static void
vioblk_strategy(struct blkdev *bd, struct buf *bp)
{
        struct vioblk_softc *vb = bd->bd_softc;
        uint32_t type = (bp->b_ioflags & BIO_READ) != 0 ? VIRTIO_BLK_T_IN :
            VIRTIO_BLK_T_OUT;

        if (vb->vb_one_segment && bp->b_bcount >
            PAGESIZE - ((uintptr_t)bp->b_data & PAGEOFFSET)) {
                bp->b_error = vioblk_data(bd, type, (uint64_t)bp->b_blkno,
                    bp->b_data, bp->b_bcount / VIOBLK_SECSIZE);
                biodone(bp);
                return;
        }
        if (vioblk_submit(vb, type, (uint64_t)bp->b_blkno, bp->b_data,
            bp->b_bcount, bp) == NULL) {
                bp->b_error = EINVAL;
                biodone(bp);
        }
}

static int
vioblk_data(struct blkdev *bd, uint32_t type, uint64_t sector, void *buf,
    size_t nsec)
{
        struct vioblk_softc *vb = bd->bd_softc;
        size_t bytes = nsec * VIOBLK_SECSIZE;
        struct page *page;
        unsigned char *bounce;
        int error;

        if (!vb->vb_one_segment || bytes <= PAGESIZE - ((uintptr_t)buf & PAGEOFFSET))
                return vioblk_io(vb, type, sector, buf, bytes);
        /* A device allowing one data descriptor needs a page-aligned buffer. */
        page = page_alloc(0, 0);
        if (page == NULL)
                return ENOMEM;
        bounce = page_to_kva(page);
        if (type == VIRTIO_BLK_T_OUT)
                memcpy(bounce, buf, bytes);
        error = vioblk_io(vb, type, sector, bounce, bytes);
        if (error == 0 && type == VIRTIO_BLK_T_IN)
                memcpy(buf, bounce, bytes);
        page_free(page, 0);
        return error;
}

static int
vioblk_read(struct blkdev *bd, uint64_t sector, void *buf, size_t nsec)
{
        return vioblk_data(bd, VIRTIO_BLK_T_IN, sector, buf, nsec);
}

static int
vioblk_write(struct blkdev *bd, uint64_t sector, const void *buf,
    size_t nsec)
{
        /* The device only reads the buffer. */
        return vioblk_data(bd, VIRTIO_BLK_T_OUT, sector, (void *)(uintptr_t)buf,
            nsec);
}

static int
vioblk_flush(struct blkdev *bd)
{
        struct vioblk_softc *vb = bd->bd_softc;

        if (!virtio_has_feature(vb->vb_virtio, VIRTIO_BLK_F_FLUSH))
                return EOPNOTSUPP;
        return vioblk_io(vb, VIRTIO_BLK_T_FLUSH, 0, NULL, 0);
}

int
vioblk_attach(struct virtio_softc *sc)
{
        struct vioblk_softc *vb;
        uint64_t features;
        size_t maxio;
        unsigned segments;
        uint32_t size_max = PAGESIZE, seg_max = 0;

        features = virtio_negotiate(sc,
            ((uint64_t)1 << VIRTIO_BLK_F_SIZE_MAX) |
            ((uint64_t)1 << VIRTIO_BLK_F_SEG_MAX) |
            ((uint64_t)1 << VIRTIO_BLK_F_RO) |
            ((uint64_t)1 << VIRTIO_BLK_F_BLK_SIZE) |
            ((uint64_t)1 << VIRTIO_BLK_F_FLUSH));
        if (features == 0) {
                printf("vioblk: feature negotiation failed\n");
                return -1;
        }
        if (virtio_has_feature(sc, VIRTIO_BLK_F_SIZE_MAX))
                size_max = virtio_cfg_read(sc, VIRTIO_BLK_CFG_SIZE_MAX, 4);
        if (size_max < VIOBLK_SECSIZE) {
                printf("vioblk: segment limit smaller than a sector\n");
                return -1;
        }
        if (virtio_has_feature(sc, VIRTIO_BLK_F_SEG_MAX)) {
                seg_max = virtio_cfg_read(sc, VIRTIO_BLK_CFG_SEG_MAX, 4);
                if (seg_max == 0)
                        seg_max = 1;
        }

        vb = kmem_zalloc(sizeof(*vb), KM_SLEEP);
        vb->vb_virtio = sc;
        vb->vb_vq = virtio_alloc_vq(sc, 0, VIOBLK_QSIZE, vioblk_done,
            "vioblk");
        if (vb->vb_vq == NULL) {
                kmem_free(vb, sizeof(*vb));
                return -1;
        }
        if (vb->vb_vq->vq_size < 3) {
                printf("vioblk: queue too small for a data request\n");
                kmem_free(vb, sizeof(*vb));
                return -1;
        }
        /*
         * Header and status use two entries. Allow an extra descriptor
         * for an unaligned data buffer at the maximum request size.
         */
        segments = vb->vb_vq->vq_size - 2;
        if (seg_max != 0 && segments > seg_max)
                segments = seg_max;
        vb->vb_one_segment = segments == 1;
        maxio = vb->vb_one_segment ? PAGESIZE : (segments - 1) * PAGESIZE;
        if (size_max < PAGESIZE)
                maxio = size_max - size_max % VIOBLK_SECSIZE;
        vb->vb_reqzone = kmem_zone_init(sizeof(struct vioblk_req), "vioblk");
        sc->vs_child = vb;

        vb->vb_bd.bd_secsize = VIOBLK_SECSIZE;
        vb->vb_bd.bd_nsectors = virtio_cfg_read64(sc,
            VIRTIO_BLK_CFG_CAPACITY);
        vb->vb_bd.bd_maxio = maxio < VIOBLK_MAXIO ? maxio : VIOBLK_MAXIO;
        if (seg_max != 0 && maxio > vb->vb_bd.bd_maxio)
                vb->vb_bd.bd_maxread = maxio < VIOBLK_MAXREAD ? maxio : VIOBLK_MAXREAD;
        vb->vb_bd.bd_readonly = virtio_has_feature(sc, VIRTIO_BLK_F_RO);
        vb->vb_bd.bd_ops = &vioblk_ops;
        vb->vb_bd.bd_softc = vb;
        virtio_ready(sc);
        return blkdev_register(&vb->vb_bd, "vd") == 0 ? 0 : -1;
}
