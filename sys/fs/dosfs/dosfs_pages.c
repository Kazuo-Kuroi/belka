/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dosfs file data in the page cache.
 *
 * A page holds part of a cluster, one cluster, or several, as the
 * cluster size is above, at or below the page size. Pages are read and
 * written straight to the disk, the parts of a page on clusters that
 * follow each other on disk in one request.
 *
 * Only clusters inside the file are read or written; on reading, the
 * rest of the page, and every byte past the file's end, is zeroed, so
 * whatever a cluster held past the end never shows. A FAT file has no
 * holes: the write path gives the file every cluster up to what it
 * writes before the page is written back (dosfs_extend).
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/vnode.h>

#include <machine/param.h>

#include <vm/page.h>
#include <vm/pvn.h>

#include "fs/dosfs/dosfs.h"

/*
 * Read or write the parts of pp inside the file; on reading, zero the
 * rest. d_rwlock is held.
 */
static int
page_transfer(struct dosnode *dp, struct page *pp, int writing)
{
        struct dosmount *dm = dp->d_mnt;
        struct blkdev *dev = dm->dm_dev;
        char *va = page_to_kva(pp);
        uint64_t base = pp->p_index * (uint64_t)PAGESIZE;
        uint64_t inside = (dp->d_size + dm->dm_csize - 1) / dm->dm_csize *
            dm->dm_csize;
        uint64_t runsec = 0;
        size_t runoff = 0, runlen = 0, ss = dev->bd_secsize;
        int error = 0;

        for (size_t off = 0; off <= PAGESIZE && error == 0;) {
                uint64_t pos = base + off, sec = 0;
                size_t len = 0;
                uint32_t dc;

                if (off < PAGESIZE) {
                        size_t coff = (size_t)(pos % dm->dm_csize);

                        len = dm->dm_csize - coff;
                        if (len > PAGESIZE - off)
                                len = PAGESIZE - off;
                        if (pos < inside) {
                                error = dosfs_bmap(dp, (uint32_t)(pos /
                                    dm->dm_csize), &dc);
                                if (error == ENOENT)
                                        error = EIO;    /* chain too short */
                                if (error != 0)
                                        break;
                                sec = dosfs_clsec(dm, dc) * dm->dm_devper +
                                    coff / ss;
                        }
                }
                /* The run so far ends here unless this part follows it. */
                if (runlen != 0 && (sec == 0 ||
                    sec != runsec + runlen / ss)) {
                        error = writing ?
                            blkdev_write(dev, runsec, va + runoff,
                            runlen / ss) :
                            blkdev_read(dev, runsec, va + runoff,
                            runlen / ss);
                        runlen = 0;
                }
                if (off == PAGESIZE)
                        break;
                if (sec == 0) {
                        if (!writing)
                                memset(va + off, 0, len);
                } else {
                        if (runlen == 0) {
                                runsec = sec;
                                runoff = off;
                        }
                        runlen += len;
                }
                off += len;
        }
        if (error == 0 && !writing && base + PAGESIZE > dp->d_size) {
                size_t keep = dp->d_size > base ? (size_t)(dp->d_size - base) :
                    0;

                memset(va + keep, 0, PAGESIZE - keep);
        }
        return error;
}

/*
 * Page idx of dp's file, held and filled. With overwrite, the caller is
 * about to store into every byte, so it is not read. d_rwlock is held.
 */
int
dosfs_getpage(struct dosnode *dp, uint64_t idx, int overwrite,
    struct page **ppp)
{
        struct page *pp;
        int isnew, error;

        if ((pp = page_lookup_create(DTOV(dp), idx, &isnew)) == NULL)
                return ENOMEM;
        if (isnew) {
                if (!overwrite && (error = page_transfer(dp, pp, 0)) != 0) {
                        page_abort(pp);
                        return error;
                }
                page_unbusy(pp);
        }
        *ppp = pp;
        return 0;
}

/* Write every dirty page of dp back. d_rwlock is held. */
int
dosfs_flushpages(struct dosnode *dp)
{
        struct page *pp;
        int error = 0;

        if (dp->d_mnt->dm_ronly)
                return 0;
        while ((pp = pvn_getdirty(DTOV(dp))) != NULL) {
                int e = page_transfer(dp, pp, 1);

                page_write_done(pp, e);
                if (e != 0) {
                        error = e;
                        break;
                }
        }
        return error;
}
