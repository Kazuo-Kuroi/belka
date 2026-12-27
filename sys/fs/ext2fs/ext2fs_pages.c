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
 * A read first starts the pages it covers, and for a sequential reader
 * RA_WINDOWS clusters past them, as read-ahead: whole uncached pages
 * below the end of the file whose blocks follow one another on disk,
 * up to RA_CLUSTER pages a request, started and left. The pages stay
 * busy until their request is done, so a reader reaching one waits for
 * it. A read-ahead that fails, or that cannot get memory without
 * sleeping, leaves its pages out of the cache, and the reader reads
 * them on demand, reporting any error itself.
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
 * writes only blocks inside the file: the write path allocates a block
 * before it stores into it, and truncation zeroes the tail of the last
 * page and tosses the pages past it before it frees any block, so a
 * page never reaches a block that is no longer the file's.
 *
 * Shared mappings store into pages without the write path, so write-back
 * first prepares each dirty page (page_prepare): it takes the page from
 * every mapping, so that a later store faults and dirties it again;
 * zeroes the part of the last page past the end of the file, which a
 * mapping may have written but which is not the file's; and gives a disk
 * block to each hole in the page whose bytes are not all zero, which
 * needs i_rwlock held for update. A page some mapping keeps (a locked
 * one, which cannot be taken) is written and left dirty, and a flush
 * takes only the pages dirty when it began, so it ends. Growing the file
 * zeroes the cached tail of its last page first (ext2fs_zerotail), so
 * the bytes a mapping left there never become the file's.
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

#include <machine/atomic.h>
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

#define RA_CLUSTER      ((1024u * 1024) / PAGESIZE)
#define RA_WINDOWS      2

struct ext2ra {
        uint32_t        count;
        char            *data;
        struct buf      b;
        struct page     *pages[RA_CLUSTER];
};

static void
ra_done(struct buf *bp)
{
        struct ext2ra *ra = bp->b_private;
        int error = bp->b_error;

        /* Last page first: a reader waiting on the first wakes to them all. */
        for (uint32_t i = ra->count; i-- > 0;) {
                if (error == 0) {
                        memcpy(page_to_kva(ra->pages[i]),
                            ra->data + (size_t)i * PAGESIZE, PAGESIZE);
                        page_unbusy_rele(ra->pages[i]);
                } else {
                        page_abort(ra->pages[i]);
                }
        }
        kmem_free(ra->data, (size_t)ra->count * PAGESIZE);
        kmem_free(ra, sizeof(*ra));
}

/*
 * Disk block of the first block of page idx if all of its blocks follow
 * one another on disk, else 0. i_rwlock is held.
 */
static uint32_t
page_pbn(struct ext2inode *ip, uint64_t idx)
{
        uint32_t bpp = PAGESIZE / ip->i_mnt->em_bsize;
        uint32_t first = 0;

        for (uint32_t i = 0; i < bpp; i++) {
                uint32_t pbn;

                if (ext2fs_bmap(ip, idx * bpp + i, &pbn, 0, NULL) != 0 ||
                    pbn == 0 || (i != 0 && pbn != first + i))
                        return 0;
                if (i == 0)
                        first = pbn;
        }
        return first;
}

/*
 * Start reading up to limit pages from page idx. Returns the page after
 * the last one started, idx + 1 if page idx is cached, or idx to stop:
 * the end of the file, a hole, or no memory.
 */
static uint64_t
ra_start(struct ext2inode *ip, uint64_t idx, uint64_t limit)
{
        struct ext2mount *em = ip->i_mnt;
        uint64_t whole = ip->i_size / PAGESIZE;
        uint32_t bpp = PAGESIZE / em->em_bsize;
        uint32_t pbn0, count = 0;
        struct ext2ra *ra;

        if (idx >= whole)
                return idx;
        if (limit > whole - idx)
                limit = whole - idx;
        if (limit > RA_CLUSTER)
                limit = RA_CLUSTER;
        if ((ra = kmem_alloc(sizeof(*ra), KM_NOSLEEP)) == NULL)
                return idx;
        pbn0 = 0;
        while (count < limit) {
                uint32_t pbn = page_pbn(ip, idx + count);

                if (pbn == 0 || (count != 0 && pbn != pbn0 + count * bpp))
                        break;
                if ((ra->pages[count] = page_trycreate(ITOV(ip),
                    idx + count)) == NULL)
                        break;
                if (count == 0)
                        pbn0 = pbn;
                count++;
        }
        if ((ra->count = count) == 0) {
                kmem_free(ra, sizeof(*ra));
                /* Cached goes on; a hole or a split page stops. */
                return page_pbn(ip, idx) != 0 ? idx + 1 : idx;
        }
        if ((ra->data = kmem_alloc((size_t)count * PAGESIZE,
            KM_NOSLEEP)) != NULL) {
                bioinit(&ra->b);
                ra->b.b_iodone = ra_done;
                ra->b.b_private = ra;
                ra->b.b_dev = em->em_dev;
                ra->b.b_blkno = (daddr_t)pbn0 * em->em_devsects;
                ra->b.b_data = ra->data;
                ra->b.b_bcount = (size_t)count * PAGESIZE;
                ra->b.b_ioflags = BIO_READ;
                blkdev_strategy(&ra->b);
                return idx + count;
        }
        for (uint32_t i = 0; i < count; i++)
                page_abort(ra->pages[i]);
        kmem_free(ra, sizeof(*ra));
        return idx;
}

/*
 * A read of npages pages from page idx is about to start: start those
 * pages, and with sequential the next RA_WINDOWS clusters past them,
 * from wherever the last read-ahead reached. i_rwlock is held.
 */
void
ext2fs_readahead(struct ext2inode *ip, uint64_t idx, uint64_t npages,
    int sequential)
{
        uint64_t until = idx + npages + (sequential ? RA_WINDOWS * RA_CLUSTER : 0);
        uint64_t at = sequential ? atomic_load_64(&ip->i_raend) : idx;

        if (npages <= 1 && !sequential)
                return;
        if (at < idx || at > until)
                at = idx;
        while (at < until) {
                uint64_t got = ra_start(ip, at, until - at);

                if (got == at)
                        break;
                at = got;
        }
        if (sequential)
                atomic_swap_64(&ip->i_raend, at);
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

/*
 * Zero the cached tail of ip's last page, past the end of the file,
 * before the file grows over it. i_rwlock is held for update.
 */
void
ext2fs_zerotail(struct ext2inode *ip)
{
        size_t off = (size_t)(ip->i_size % PAGESIZE);
        struct page *pp;

        if (off == 0 ||
            (pp = page_lookup(ITOV(ip), ip->i_size / PAGESIZE)) == NULL)
                return;
        memset((char *)page_to_kva(pp) + off, 0, PAGESIZE - off);
        page_rele(pp);
}

/* Whether the n bytes at p are all zero. */
static int
all_zero(const char *p, size_t n)
{
        for (size_t i = 0; i < n; i++)
                if (p[i] != 0)
                        return 0;
        return 1;
}

/*
 * Ready dirty page pp for writing back (see the top of the file): take
 * it from every mapping (*kept if some mapping keeps it), zero it past
 * the end of the file, and give its holes holding data disk blocks
 * (*grew if any). i_rwlock is held for update.
 */
static int
page_prepare(struct ext2inode *ip, struct page *pp, int *kept, int *grew)
{
        struct ext2mount *em = ip->i_mnt;
        uint32_t bpp = PAGESIZE / em->em_bsize;
        uint64_t lbn0 = pp->p_index * bpp;
        uint64_t eofblk = (ip->i_size + em->em_bsize - 1) / em->em_bsize;
        char *va = page_to_kva(pp);
        int error = 0;

        *kept = pvn_unmap(pp) != 0;
        if (pp->p_index == ip->i_size / PAGESIZE)
                memset(va + ip->i_size % PAGESIZE, 0,
                    PAGESIZE - ip->i_size % PAGESIZE);
        for (uint32_t i = 0; i < bpp && lbn0 + i < eofblk; i++) {
                uint32_t pbn;
                int isnew;

                if ((error = ext2fs_bmap(ip, lbn0 + i, &pbn, 0, NULL)) != 0)
                        break;
                if (pbn != 0 ||
                    all_zero(va + (size_t)i * em->em_bsize, em->em_bsize))
                        continue;
                mutex_lock(&em->em_lock);
                error = ext2fs_bmap(ip, lbn0 + i, &pbn, 1, &isnew);
                mutex_unlock(&em->em_lock);
                if (error != 0)
                        break;
                if (isnew)
                        binvalblk(em->em_dev, (daddr_t)pbn * em->em_devsects);
                *grew = 1;
        }
        return error;
}

/* A written page is done; one some mapping keeps stays dirty. */
static void
page_done(struct page *pp, int kept, int error)
{
        if (error == 0 && kept)
                page_setdirty(pp);
        page_write_done(pp, error);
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
        uint8_t         kept[WB_PAGES];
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
                page_done(w->pages[i], w->kept[i], error);
        w->nblk = w->npages = 0;
        w->started = 0;
        return error;
}

/* Write pp back by itself; it is dirty again if that fails. */
static int
flush_one(struct ext2inode *ip, struct page *pp, int kept)
{
        int error = page_transfer(ip, pp, 1);

        page_done(pp, kept, error);
        return error;
}

/* The next of the left pages dirty when the flush began, or NULL. */
static struct page *
next_dirty(struct vnode *vp, uint32_t *left)
{
        if (*left == 0)
                return NULL;
        (*left)--;
        return pvn_getdirty(vp);
}

/*
 * Write every page of ip dirty now back. i_rwlock is held for update;
 * em_lock is not.
 */
int
ext2fs_flushpages(struct ext2inode *ip)
{
        struct ext2mount *em = ip->i_mnt;
        struct vnode *vp = ITOV(ip);
        struct wbatch *wb = NULL;
        struct page *pp;
        uint32_t cur = 0, left = pvn_ndirty(vp);
        int error = 0, grew = 0, kept;

        if (em->em_ronly)
                return 0;
        if ((pp = next_dirty(vp, &left)) == NULL)
                return 0;
        if (left != 0 &&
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
                        if ((error = page_prepare(ip, pp, &kept,
                            &grew)) != 0) {
                                page_write_done(pp, error);
                                break;
                        }
                        if ((error = flush_one(ip, pp, kept)) != 0)
                                break;
                } while ((pp = next_dirty(vp, &left)) != NULL);
                goto out;
        }
        for (; pp != NULL; pp = error == 0 ? next_dirty(vp, &left) : NULL) {
                struct wbatch *w = &wb[cur];
                uint32_t first, n, pbn;
                int kind, e;

                if ((e = page_prepare(ip, pp, &kept, &grew)) != 0 ||
                    (e = page_run(ip, pp, &kind, &first, &n, &pbn)) != 0) {
                        page_write_done(pp, e);
                        error = e;
                        break;
                }
                if (kind == RUN_NONE) {
                        page_done(pp, kept, 0);
                        continue;
                }
                if (kind == RUN_MANY) {
                        error = flush_one(ip, pp, kept);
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
                w->kept[w->npages] = (uint8_t)kept;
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
out:
        if (grew) {
                /* The new blocks are the inode's: record them. */
                mutex_lock(&em->em_lock);
                if (ext2fs_iupdate(ip) != 0 && error == 0)
                        error = EIO;
                mutex_unlock(&em->em_lock);
        }
        return error;
}
