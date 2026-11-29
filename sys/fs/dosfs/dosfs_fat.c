/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dosfs: the file allocation table, and the cluster chains it holds.
 *
 * FAT entries are read and written through the buffer cache, a FAT
 * sector at a time; a FAT12 entry may straddle two sectors. Every copy
 * of the FAT is written, unless a FAT32 volume says only its active
 * copy is in use. dm_lock is held throughout, but for dosfs_bmap, which
 * readers of a file use under d_rwlock alone: the chain of a file being
 * read cannot change, and the buffer cache keeps each read whole.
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

#include "fs/dosfs/dosfs.h"

/* The first sector of cluster cl. */
uint64_t
dosfs_clsec(const struct dosmount *dm, uint32_t cl)
{
        return dm->dm_datasec + (uint64_t)(cl - DOS_CLUST_FIRST) * dm->dm_spc;
}

/* FAT sector sec, read. */
int
dosfs_bread(struct dosmount *dm, uint32_t sec, struct buf **bpp)
{
        return bread(dm->dm_dev, (daddr_t)sec * dm->dm_devper, dm->dm_secsize,
            bpp);
}

/* FAT sector sec, not read: the caller fills all of it. */
struct buf *
dosfs_getblk(struct dosmount *dm, uint32_t sec)
{
        return getblk(dm->dm_dev, (daddr_t)sec * dm->dm_devper,
            dm->dm_secsize);
}

/* Where cl's entry is in FAT copy n: its sector, and its byte there. */
static void
fat_where(const struct dosmount *dm, uint32_t n, uint32_t cl, uint32_t *sec,
    uint32_t *off)
{
        uint32_t byte;

        switch (dm->dm_fattype) {
        case 12:
                byte = cl + cl / 2;
                break;
        case 16:
                byte = cl * 2;
                break;
        default:
                byte = cl * 4;
                break;
        }
        *sec = dm->dm_fatsec + n * dm->dm_fatsecs + byte / dm->dm_secsize;
        *off = byte % dm->dm_secsize;
}

/* The copy to read: the first, or the one active. */
static uint32_t
fat_readcopy(const struct dosmount *dm)
{
        return dm->dm_mirror ? 0 : dm->dm_activefat;
}

/* Byte off of FAT sector sec, and the one after it, which may be next. */
static int
fat12_pair(struct dosmount *dm, uint32_t sec, uint32_t off, uint8_t b[2])
{
        struct buf *bp;
        int error;

        if ((error = dosfs_bread(dm, sec, &bp)) != 0)
                return error;
        b[0] = ((uint8_t *)bp->b_data)[off];
        if (off + 1 < dm->dm_secsize) {
                b[1] = ((uint8_t *)bp->b_data)[off + 1];
                brelse(bp);
                return 0;
        }
        brelse(bp);
        if ((error = dosfs_bread(dm, sec + 1, &bp)) != 0)
                return error;
        b[1] = ((uint8_t *)bp->b_data)[0];
        brelse(bp);
        return 0;
}

/* Cluster cl's FAT entry. */
int
dosfs_fat_get(struct dosmount *dm, uint32_t cl, uint32_t *val)
{
        uint32_t sec, off;
        struct buf *bp;
        uint8_t *p, b[2];
        int error;

        if (cl > dm->dm_maxclust)
                return EIO;
        fat_where(dm, fat_readcopy(dm), cl, &sec, &off);
        if (dm->dm_fattype == 12) {
                if ((error = fat12_pair(dm, sec, off, b)) != 0)
                        return error;
                *val = (uint32_t)(b[0] | b[1] << 8);
                *val = (cl & 1) != 0 ? *val >> 4 : *val & 0xfff;
                return 0;
        }
        if ((error = dosfs_bread(dm, sec, &bp)) != 0)
                return error;
        p = (uint8_t *)bp->b_data + off;
        if (dm->dm_fattype == 16)
                *val = dosfs_le16(p);
        else
                *val = dosfs_le32(p) & DOS_FAT32_MASK;
        brelse(bp);
        return 0;
}

/* One byte of FAT sector sec set, under a mask. */
static int
fat_setbyte(struct dosmount *dm, uint32_t sec, uint32_t off, uint8_t mask,
    uint8_t v)
{
        struct buf *bp;
        uint8_t *p;
        int error;

        if ((error = dosfs_bread(dm, sec, &bp)) != 0)
                return error;
        p = (uint8_t *)bp->b_data + off;
        *p = (uint8_t)((*p & ~mask) | (v & mask));
        bdwrite(bp);
        return 0;
}

/* Cluster cl's FAT entry set, in every copy in use. */
int
dosfs_fat_set(struct dosmount *dm, uint32_t cl, uint32_t val)
{
        int error = 0;

        if (cl > dm->dm_maxclust)
                return EIO;
        for (uint32_t n = 0; n < dm->dm_nfats && error == 0; n++) {
                uint32_t sec, off;
                struct buf *bp;
                uint8_t *p;

                if (!dm->dm_mirror && n != dm->dm_activefat)
                        continue;
                fat_where(dm, n, cl, &sec, &off);
                if (dm->dm_fattype == 12) {
                        uint32_t v = val & 0xfff;
                        uint32_t sec2 = sec, off2 = off + 1;

                        if (off2 == dm->dm_secsize) {
                                sec2 = sec + 1;
                                off2 = 0;
                        }
                        if ((cl & 1) != 0) {
                                error = fat_setbyte(dm, sec, off, 0xf0,
                                    (uint8_t)(v << 4));
                                if (error == 0)
                                        error = fat_setbyte(dm, sec2, off2,
                                            0xff, (uint8_t)(v >> 4));
                        } else {
                                error = fat_setbyte(dm, sec, off, 0xff,
                                    (uint8_t)v);
                                if (error == 0)
                                        error = fat_setbyte(dm, sec2, off2,
                                            0x0f, (uint8_t)(v >> 8));
                        }
                        continue;
                }
                if ((error = dosfs_bread(dm, sec, &bp)) != 0)
                        break;
                p = (uint8_t *)bp->b_data + off;
                if (dm->dm_fattype == 16) {
                        p[0] = (uint8_t)val;
                        p[1] = (uint8_t)(val >> 8);
                } else {
                        /* The top four bits are reserved: kept. */
                        dosfs_setle32(p, (dosfs_le32(p) & ~DOS_FAT32_MASK) |
                            (val & DOS_FAT32_MASK));
                }
                bdwrite(bp);
        }
        return error;
}

/* Whether val ends a chain (or is bad: either way, there is no next). */
int
dosfs_is_eoc(const struct dosmount *dm, uint32_t val)
{
        switch (dm->dm_fattype) {
        case 12:
                return val >= 0xff7;
        case 16:
                return val >= 0xfff7;
        default:
                return val >= 0x0ffffff7;
        }
}

/* The value that ends a chain. */
static uint32_t
fat_eoc(const struct dosmount *dm)
{
        return dm->dm_fattype == 12 ? 0xfff : dm->dm_fattype == 16 ? 0xffff :
            DOS_EOC;
}

/* Whether val names a cluster of the volume. */
static int
cl_valid(const struct dosmount *dm, uint32_t val)
{
        return val >= DOS_CLUST_FIRST && val <= dm->dm_maxclust;
}

/* Count the free clusters into dm_free, a FAT sector at a time. */
int
dosfs_count_free(struct dosmount *dm)
{
        uint32_t nfree = 0, per, cl;
        int error;

        if (dm->dm_fattype == 12) {
                for (cl = DOS_CLUST_FIRST; cl <= dm->dm_maxclust; cl++) {
                        uint32_t v;

                        if ((error = dosfs_fat_get(dm, cl, &v)) != 0)
                                return error;
                        nfree += v == 0;
                }
                dm->dm_free = nfree;
                return 0;
        }
        per = dm->dm_secsize / (dm->dm_fattype / 8);
        for (uint32_t s = 0; s < dm->dm_fatsecs; s++) {
                uint32_t first = s * per, sec;
                struct buf *bp;

                if (first > dm->dm_maxclust)
                        break;
                sec = dm->dm_fatsec + fat_readcopy(dm) * dm->dm_fatsecs + s;
                if ((error = dosfs_bread(dm, sec, &bp)) != 0)
                        return error;
                for (uint32_t i = 0; i < per; i++) {
                        const uint8_t *p = (const uint8_t *)bp->b_data +
                            i * (dm->dm_fattype / 8);
                        uint32_t v;

                        cl = first + i;
                        if (cl < DOS_CLUST_FIRST)
                                continue;
                        if (cl > dm->dm_maxclust)
                                break;
                        v = dm->dm_fattype == 16 ? dosfs_le16(p) :
                            dosfs_le32(p) & DOS_FAT32_MASK;
                        nfree += v == 0;
                }
                brelse(bp);
        }
        dm->dm_free = nfree;
        return 0;
}

/*
 * A free cluster, made the end of a chain and linked after prev (if not
 * 0). ENOSPC if there is none.
 */
int
dosfs_clalloc(struct dosmount *dm, uint32_t prev, uint32_t *clp)
{
        uint32_t n = dm->dm_maxclust - DOS_CLUST_FIRST + 1;
        uint32_t cl = dm->dm_nextfree;
        int error;

        if (dm->dm_free == 0)
                return ENOSPC;
        for (uint32_t i = 0; i < n; i++, cl++) {
                uint32_t v;

                if (!cl_valid(dm, cl))
                        cl = DOS_CLUST_FIRST;
                if ((error = dosfs_fat_get(dm, cl, &v)) != 0)
                        return error;
                if (v != 0)
                        continue;
                if ((error = dosfs_fat_set(dm, cl, fat_eoc(dm))) != 0)
                        return error;
                if (prev != 0 && (error = dosfs_fat_set(dm, prev, cl)) != 0) {
                        (void)dosfs_fat_set(dm, cl, 0);
                        return error;
                }
                dm->dm_free--;
                dm->dm_nextfree = cl + 1;
                dm->dm_dirty = 1;
                *clp = cl;
                return 0;
        }
        /* The count was wrong; it is now right. */
        dm->dm_free = 0;
        return ENOSPC;
}

/* Free the chain from cl. */
int
dosfs_clfree(struct dosmount *dm, uint32_t cl)
{
        for (uint32_t n = 0; cl_valid(dm, cl) && n <= dm->dm_maxclust; n++) {
                uint32_t next;
                int error;

                if ((error = dosfs_fat_get(dm, cl, &next)) != 0 ||
                    (error = dosfs_fat_set(dm, cl, 0)) != 0)
                        return error;
                dm->dm_free++;
                dm->dm_dirty = 1;
                if (cl < dm->dm_nextfree)
                        dm->dm_nextfree = cl;
                if (dosfs_is_eoc(dm, next))
                        return 0;
                if (!cl_valid(dm, next))
                        return EIO;
                cl = next;
        }
        return 0;
}

/*
 * Walk dp's chain to file cluster fc from what the chain cache knows;
 * *dcp is its disk cluster. ENOENT past the chain's end. d_maplock is
 * held.
 */
static int
bmap_locked(struct dosnode *dp, uint32_t fc, uint32_t *dcp)
{
        struct dosmount *dm = dp->d_mnt;
        uint32_t cur, dc;
        int error;

        if (dp->d_start == 0)
                return ENOENT;
        if (dp->d_dc != 0 && dp->d_fc <= fc) {
                cur = dp->d_fc;
                dc = dp->d_dc;
        } else {
                cur = 0;
                dc = dp->d_start;
        }
        if (!cl_valid(dm, dc))
                return EIO;
        while (cur < fc) {
                uint32_t next;

                if ((error = dosfs_fat_get(dm, dc, &next)) != 0)
                        return error;
                if (dosfs_is_eoc(dm, next)) {
                        dp->d_fc = cur;
                        dp->d_dc = dc;
                        return ENOENT;
                }
                if (!cl_valid(dm, next))
                        return EIO;
                dc = next;
                cur++;
        }
        dp->d_fc = cur;
        dp->d_dc = dc;
        *dcp = dc;
        return 0;
}

/* dp's file cluster fc, as a disk cluster; ENOENT past the chain. */
int
dosfs_bmap(struct dosnode *dp, uint32_t fc, uint32_t *dcp)
{
        int error;

        mutex_lock(&dp->d_maplock);
        error = bmap_locked(dp, fc, dcp);
        mutex_unlock(&dp->d_maplock);
        return error;
}

/* The clusters in the chain from start. */
int
dosfs_chainlen(struct dosmount *dm, uint32_t start, uint32_t *np)
{
        uint32_t n = 0, cl = start;
        int error;

        while (cl_valid(dm, cl)) {
                uint32_t next;

                if (++n > dm->dm_maxclust)
                        return EIO;             /* a loop */
                if ((error = dosfs_fat_get(dm, cl, &next)) != 0)
                        return error;
                if (dosfs_is_eoc(dm, next))
                        break;
                if (!cl_valid(dm, next))
                        return EIO;
                cl = next;
        }
        *np = n;
        return 0;
}

/* Write zeroes over cluster cl, straight to the disk. */
static int
cl_zero_raw(struct dosmount *dm, uint32_t cl)
{
        uint64_t sec = dosfs_clsec(dm, cl) * dm->dm_devper;
        size_t ss = dm->dm_dev->bd_secsize;
        size_t left = dm->dm_csize;
        void *z = kmem_zalloc(PAGESIZE, KM_SLEEP);
        int error = 0;

        while (left > 0 && error == 0) {
                size_t n = left < PAGESIZE ? left : PAGESIZE;

                error = blkdev_write(dm->dm_dev, sec, z, n / ss);
                sec += n / ss;
                left -= n;
        }
        kmem_free(z, PAGESIZE);
        return error;
}

/* Zeroes over cluster cl through the buffer cache (a directory's). */
void
dosfs_clzero(struct dosmount *dm, uint32_t cl)
{
        uint32_t sec = (uint32_t)dosfs_clsec(dm, cl);

        for (uint32_t i = 0; i < dm->dm_spc; i++) {
                struct buf *bp = dosfs_getblk(dm, sec + i);

                bclrbuf(bp);
                bdwrite(bp);
        }
}

/*
 * Grow dp's chain to hold file cluster lastfc. A directory's new
 * clusters are zeroed in the buffer cache. A file's are dropped from
 * the buffer cache (a freed directory's sectors may still be there) and
 * zeroed on the disk, but for those wholly inside page keep, which the
 * caller is filling and will write. On failure the chain is as it was.
 * dm_lock and, for a file, d_rwlock (alone) are held.
 */
int
dosfs_extend(struct dosnode *dp, uint32_t lastfc, int64_t keep)
{
        struct dosmount *dm = dp->d_mnt;
        int isreg = DTOV(dp)->v_type == VREG;
        uint32_t have, last = 0, first = 0, cl;
        int error;

        mutex_lock(&dp->d_maplock);
        if (dp->d_start == 0) {
                have = 0;
        } else {
                /* The chain's end: the cache stops there on ENOENT. */
                error = bmap_locked(dp, lastfc, &cl);
                if (error == 0) {
                        mutex_unlock(&dp->d_maplock);
                        return 0;
                }
                if (error != ENOENT) {
                        mutex_unlock(&dp->d_maplock);
                        return error;
                }
                have = dp->d_fc + 1;
                last = dp->d_dc;
        }
        for (uint32_t fc = have; fc <= lastfc; fc++) {
                if ((error = dosfs_clalloc(dm, last, &cl)) != 0)
                        goto undo;
                if (first == 0)
                        first = cl;
                if (dp->d_start == 0)
                        dp->d_start = cl;
                last = cl;
                dp->d_fc = fc;
                dp->d_dc = cl;
                if (!isreg) {
                        dosfs_clzero(dm, cl);
                        continue;
                }
                for (uint32_t i = 0; i < dm->dm_spc * dm->dm_devper; i++)
                        binvalblk(dm->dm_dev, (daddr_t)(dosfs_clsec(dm, cl) *
                            dm->dm_devper + i));
                if (keep >= 0 && dm->dm_csize <= PAGESIZE &&
                    (uint64_t)fc * dm->dm_csize / PAGESIZE == (uint64_t)keep)
                        continue;
                if ((error = cl_zero_raw(dm, cl)) != 0)
                        goto undo;
        }
        mutex_unlock(&dp->d_maplock);
        return 0;
undo:
        /* Cut the chain where it was, and free what was added. */
        if (first != 0) {
                if (have == 0) {
                        dp->d_start = 0;
                } else {
                        uint32_t prev;

                        dp->d_dc = 0;
                        if (bmap_locked(dp, have - 1, &prev) == 0)
                                (void)dosfs_fat_set(dm, prev, fat_eoc(dm));
                }
                (void)dosfs_clfree(dm, first);
        }
        dp->d_fc = 0;
        dp->d_dc = 0;
        mutex_unlock(&dp->d_maplock);
        return error;
}

/*
 * Make dp's size length: clusters past it freed, or, growing, added and
 * zeroed. A file's data is in the page cache: the tail of its last page
 * is zeroed there, and the pages past it tossed, before any cluster is
 * freed; growing, the old last cluster's rest is zeroed through its
 * pages. The caller writes the entry. dm_lock and d_rwlock are held.
 */
int
dosfs_truncate(struct dosnode *dp, uint64_t length)
{
        struct dosmount *dm = dp->d_mnt;
        uint64_t keep = (length + dm->dm_csize - 1) / dm->dm_csize;
        uint64_t have = (dp->d_size + dm->dm_csize - 1) / dm->dm_csize;
        int error;

        if (length > DOS_MAXFILESIZE)
                return EFBIG;
        if (length > dp->d_size) {
                /* The rest of the old last cluster, zeroed. */
                uint64_t end = have * dm->dm_csize;

                if (end > length)
                        end = length;
                for (uint64_t off = dp->d_size; off < end;
                    off = (off / PAGESIZE + 1) * PAGESIZE) {
                        struct page *pp;
                        size_t po = (size_t)(off % PAGESIZE);

                        if ((error = dosfs_getpage(dp, off / PAGESIZE, 0,
                            &pp)) != 0)
                                return error;
                        memset((char *)page_to_kva(pp) + po, 0,
                            PAGESIZE - po);
                        page_setdirty(pp);
                        page_rele(pp);
                }
                if (keep > have && (error = dosfs_extend(dp,
                    (uint32_t)(keep - 1), -1)) != 0)
                        return error;
                dp->d_size = length;
                return 0;
        }
        if (length < dp->d_size && length % PAGESIZE != 0) {
                size_t off = (size_t)(length % PAGESIZE);
                struct page *pp;

                if ((error = dosfs_getpage(dp, length / PAGESIZE, 0,
                    &pp)) != 0)
                        return error;
                memset((char *)page_to_kva(pp) + off, 0, PAGESIZE - off);
                page_setdirty(pp);
                page_rele(pp);
        }
        (void)pvn_trunc(DTOV(dp), (length + PAGESIZE - 1) / PAGESIZE);
        dp->d_size = length;
        mutex_lock(&dp->d_maplock);
        dp->d_fc = 0;
        dp->d_dc = 0;
        if (keep == 0) {
                uint32_t start = dp->d_start;

                dp->d_start = 0;
                mutex_unlock(&dp->d_maplock);
                return start != 0 ? dosfs_clfree(dm, start) : 0;
        }
        {
                uint32_t last, next;

                error = bmap_locked(dp, (uint32_t)(keep - 1), &last);
                mutex_unlock(&dp->d_maplock);
                if (error == ENOENT)
                        return 0;               /* already shorter */
                if (error != 0 ||
                    (error = dosfs_fat_get(dm, last, &next)) != 0)
                        return error;
                if (dosfs_is_eoc(dm, next))
                        return 0;
                if ((error = dosfs_fat_set(dm, last, fat_eoc(dm))) != 0)
                        return error;
                return cl_valid(dm, next) ? dosfs_clfree(dm, next) : 0;
        }
}

/*
 * The volume's clean bit, in FAT[1] (FAT16 and FAT32; FAT12 has none
 * and is always clean). Cleared while mounted read-write.
 */
int
dosfs_isclean(struct dosmount *dm, int *clean)
{
        uint32_t v;
        int error;

        *clean = 1;
        if (dm->dm_fattype == 12)
                return 0;
        if ((error = dosfs_fat_get(dm, 1, &v)) != 0)
                return error;
        *clean = (v & (dm->dm_fattype == 16 ? DOS_FAT16_CLEAN :
            DOS_FAT32_CLEAN)) != 0;
        return 0;
}

int
dosfs_setclean(struct dosmount *dm, int clean)
{
        uint32_t v, bit = dm->dm_fattype == 16 ? DOS_FAT16_CLEAN :
            DOS_FAT32_CLEAN;
        int error;

        if (dm->dm_fattype == 12 || dm->dm_ronly)
                return 0;
        if ((error = dosfs_fat_get(dm, 1, &v)) != 0)
                return error;
        return dosfs_fat_set(dm, 1, clean ? v | bit : v & ~bit);
}
