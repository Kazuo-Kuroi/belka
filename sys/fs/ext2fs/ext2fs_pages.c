/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * ext2fs file data in the page cache.
 *
 * Regular files keep their data in the page cache of their vnode; the
 * buffer cache holds only metadata, directories, and symbolic links. A
 * page covers PAGESIZE / block size file blocks (a file system block is
 * never larger than a page). Pages are read straight from the device,
 * coalescing blocks that are adjacent on disk.
 *
 * Write-back gathers dirty pages whose blocks follow one another on disk
 * into one request of up to WB_BYTES, copied into a staging buffer, and
 * keeps up to WB_INFLIGHT such requests started at once. The pages stay
 * busy until their request is done, so a page dirtied again cannot have
 * a second write of the same blocks overtake the first. A page whose
 * blocks are not contiguous on disk, or a flush when the staging buffers
 * cannot be had without sleeping, is written a page at a time.
 *
 * Blocks past the end of the file, and holes, read as zeroes. Write-back
 * writes only blocks inside the file that have disk blocks: the write
 * path allocates a block before it stores into it, and truncation zeroes
 * the tail of the last page and tosses the pages past it before it
 * frees any block, so a page never reaches a block that is no longer
 * the file's.
 *
 * A freed directory or indirect block may still sit in the buffer cache
 * when it is reallocated as file data; the write path discards it
 * (binvalblk) so that a delayed write cannot land on the new data.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <sys/vnode.h>

#include <machine/param.h>

#include <vm/page.h>
#include <vm/pvn.h>

#include "fs/ext2fs/ext2fs.h"

/*
 * Run blocks [first, first + n) of page pp, which map to consecutive
 * disk blocks from pbn, through read or write.
 */
static int
page_io(struct ext2inode *ip, struct page *pp, uint32_t first, uint32_t n,
    uint32_t pbn, int writing)
{
        struct ext2mount *em = ip->i_mnt;
        char *va = (char *)page_to_kva(pp) + (size_t)first * em->em_bsize;
        uint64_t sector = (uint64_t)pbn * em->em_devsects;
        size_t nsec = (size_t)n * em->em_devsects;

        if (writing)
                return blkdev_write(em->em_dev, sector, va, nsec);
        return blkdev_read(em->em_dev, sector, va, nsec);
}

/*
 * Read or write every block of pp that is inside the file and has a
 * disk block; on reading, zero the rest. i_rwlock is held.
 */
static int
page_transfer(struct ext2inode *ip, struct page *pp, int writing)
{
        struct ext2mount *em = ip->i_mnt;
        uint32_t bpp = PAGESIZE / em->em_bsize;
        uint64_t lbn0 = pp->p_index * bpp;
        uint64_t eofblk = (ip->i_size + em->em_bsize - 1) / em->em_bsize;
        uint32_t run = 0, runpbn = 0, runfirst = 0;
        int error = 0;

        for (uint32_t i = 0; i <= bpp && error == 0; i++) {
                uint32_t pbn = 0;

                if (i < bpp && lbn0 + i < eofblk &&
                    (error = ext2fs_bmap(ip, lbn0 + i, &pbn, 0, NULL)) != 0)
                        break;
                if (run != 0 && (pbn == 0 || pbn != runpbn + run)) {
                        error = page_io(ip, pp, runfirst, run, runpbn,
                            writing);
                        run = 0;
                }
                if (i == bpp)
                        break;
                if (pbn == 0) {
                        if (!writing)
                                memset((char *)page_to_kva(pp) +
                                    (size_t)i * em->em_bsize, 0, em->em_bsize);
                        continue;
                }
                if (run == 0) {
                        runfirst = i;
                        runpbn = pbn;
                }
                run++;
        }
        return error;
}

/*
 * Return page idx of ip's file, held and filled. With overwrite, the
 * caller is about to store into every byte of a new page, so it is not
 * read. i_rwlock is held.
 */
int
ext2fs_getpage(struct ext2inode *ip, uint64_t idx, int overwrite,
    struct page **ppp)
{
        struct page *pp;
        int isnew, error;

        if ((pp = page_lookup_create(ITOV(ip), idx, &isnew)) == NULL)
                return ENOMEM;
        if (isnew) {
                if (!overwrite &&
                    (error = page_transfer(ip, pp, 0)) != 0) {
                        page_abort(pp);
                        return error;
                }
                page_unbusy(pp);
        }
        *ppp = pp;
        return 0;
}

#define WB_BYTES        (256u * 1024)
#define WB_PAGES        (WB_BYTES / PAGESIZE)
#define WB_INFLIGHT     4

/* One write-back request: disk blocks from pbn, and the pages in it. */
struct wbatch {
        char            *stage;
        uint32_t        pbn;
        uint32_t        nblk;           /* 0 if empty */
        uint32_t        npages;
        int             started;
        struct page     *pages[WB_PAGES];
        struct buf      b;
};

enum { RUN_NONE, RUN_ONE, RUN_MANY };

/*
 * How the blocks of pp inside the file map to disk: none, one run of n
 * blocks from page block first at disk block pbn, or several runs.
 */
static int
page_run(struct ext2inode *ip, struct page *pp, int *kind, uint32_t *first,
    uint32_t *n, uint32_t *pbn)
{
        struct ext2mount *em = ip->i_mnt;
        uint32_t bpp = PAGESIZE / em->em_bsize;
        uint64_t lbn0 = pp->p_index * bpp;
        uint64_t eofblk = (ip->i_size + em->em_bsize - 1) / em->em_bsize;
        int error;

        *kind = RUN_NONE;
        *n = 0;
        for (uint32_t i = 0; i < bpp && lbn0 + i < eofblk; i++) {
                uint32_t b;

                if ((error = ext2fs_bmap(ip, lbn0 + i, &b, 0, NULL)) != 0)
                        return error;
                if (b == 0)
                        continue;
                if (*kind == RUN_NONE) {
                        *kind = RUN_ONE;
                        *first = i;
                        *pbn = b;
                        *n = 1;
                } else if (*first + *n == i && *pbn + *n == b) {
                        (*n)++;
                } else {
                        *kind = RUN_MANY;
                        return 0;
                }
        }
        return 0;
}

static void
wb_start(struct ext2mount *em, struct wbatch *w)
{
        if (w->nblk == 0 || w->started)
                return;
        bioinit(&w->b);
        w->b.b_dev = em->em_dev;
        w->b.b_blkno = (daddr_t)w->pbn * em->em_devsects;
        w->b.b_data = w->stage;
        w->b.b_bcount = (size_t)w->nblk * em->em_bsize;
        w->b.b_ioflags = 0;
        w->started = 1;
        blkdev_strategy(&w->b);
}

/* Wait for w's request and finish its pages; dirty again if it failed. */
static int
wb_finish(struct wbatch *w)
{
        int error;

        if (!w->started)
                return 0;
        error = biowait(&w->b);
        for (uint32_t i = 0; i < w->npages; i++)
                page_write_done(w->pages[i], error);
        w->nblk = w->npages = 0;
        w->started = 0;
        return error;
}

/* Write pp back by itself; it is dirty again if that fails. */
static int
flush_one(struct ext2inode *ip, struct page *pp)
{
        int error = page_transfer(ip, pp, 1);

        page_write_done(pp, error);
        return error;
}

/* Write every dirty page of ip back. i_rwlock is held. */
int
ext2fs_flushpages(struct ext2inode *ip)
{
        struct ext2mount *em = ip->i_mnt;
        struct vnode *vp = ITOV(ip);
        struct wbatch *wb = NULL;
        struct page *pp;
        uint32_t cur = 0;
        int error = 0;

        if (em->em_ronly)
                return 0;
        if ((pp = pvn_getdirty(vp)) == NULL)
                return 0;
        if (pvn_ndirty(vp) != 0 &&
            (wb = kmem_zalloc(WB_INFLIGHT * sizeof(*wb), KM_NOSLEEP)) != NULL)
                for (int i = 0; i < WB_INFLIGHT; i++)
                        if ((wb[i].stage = kmem_alloc(WB_BYTES,
                            KM_NOSLEEP)) == NULL) {
                                while (--i >= 0)
                                        kmem_free(wb[i].stage, WB_BYTES);
                                kmem_free(wb, WB_INFLIGHT * sizeof(*wb));
                                wb = NULL;
                                break;
                        }
        if (wb == NULL) {
                /* A page at a time; a failed page is left for a later pass. */
                do {
                        if ((error = flush_one(ip, pp)) != 0)
                                break;
                } while ((pp = pvn_getdirty(vp)) != NULL);
                return error;
        }
        for (; pp != NULL; pp = error == 0 ? pvn_getdirty(vp) : NULL) {
                struct wbatch *w = &wb[cur];
                uint32_t first, n, pbn;
                int kind, e;

                if ((e = page_run(ip, pp, &kind, &first, &n, &pbn)) != 0) {
                        page_write_done(pp, e);
                        error = e;
                        break;
                }
                if (kind == RUN_NONE) {
                        page_write_done(pp, 0);
                        continue;
                }
                if (kind == RUN_MANY) {
                        error = flush_one(ip, pp);
                        continue;
                }
                if (w->nblk != 0 && (pbn != w->pbn + w->nblk ||
                    (size_t)(w->nblk + n) * em->em_bsize > WB_BYTES ||
                    w->npages == WB_PAGES)) {
                        wb_start(em, w);
                        cur = (cur + 1) % WB_INFLIGHT;
                        w = &wb[cur];
                        /* The slot's last request first: its buffer is reused. */
                        error = wb_finish(w);
                }
                if (w->nblk == 0)
                        w->pbn = pbn;
                memcpy(w->stage + (size_t)w->nblk * em->em_bsize,
                    (char *)page_to_kva(pp) + (size_t)first * em->em_bsize,
                    (size_t)n * em->em_bsize);
                w->nblk += n;
                w->pages[w->npages++] = pp;
        }
        wb_start(em, &wb[cur]);
        for (int i = 0; i < WB_INFLIGHT; i++) {
                int e = wb_finish(&wb[i]);

                if (error == 0)
                        error = e;
                kmem_free(wb[i].stage, WB_BYTES);
        }
        kmem_free(wb, WB_INFLIGHT * sizeof(*wb));
        return error;
}
