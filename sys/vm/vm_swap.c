/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Swap: the disks anonymous pages are written out to (<sys/swap.h>).
 *
 * Each swap device is a range of a disk (a block device: a partition
 * or a whole disk), cut into pages, with a bitmap of the pages in use.
 * A slot names a page on a device: the device's index plus one in the
 * top four bits, the page in the rest. Pages are written and read
 * whole, synchronously, through the disk's blkdev.
 *
 * swap_lock, a mutex, guards the table and the bitmaps. A device is
 * only removed once none of its slots is in use, so the I/O, done
 * without the lock, always finds its device there.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/param.h>
#include <sys/pathname.h>
#include <sys/swap.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include <machine/param.h>

#include <vm/anon.h>
#include <vm/page.h>
#include <vm/pageout.h>

#define SWAP_MAXDEV     8
#define SLOT_SHIFT      28
#define SLOT_IDXMASK    ((UINT32_C(1) << SLOT_SHIFT) - 1)
#define SLOT(dev, idx)  ((swapslot_t)(((dev) + 1) << SLOT_SHIFT) | (idx))
#define SLOT_DEV(s)     ((int)((s) >> SLOT_SHIFT) - 1)
#define SLOT_IDX(s)     ((s) & SLOT_IDXMASK)
#define SWAP_BLOCK      512             /* the unit of sr_start, sr_length */

struct swapdev {
        struct blkdev   *sd_bd;
        char            *sd_path;       /* as it was added */
        off_t           sd_start;       /* in SWAP_BLOCKs */
        off_t           sd_length;
        uint64_t        sd_first;       /* the disk's sector of page 0 */
        uint32_t        sd_npages;
        uint32_t        sd_nfree;
        uint32_t        sd_hint;        /* where to look first */
        uint64_t        *sd_map;        /* a bit for each page: in use */
        struct anon     **sd_owner;     /* each page's anon, for removal */
        int             sd_flags;       /* ST_INDEL */
};

static struct mutex swap_lock;
static struct swapdev *swapdevs[SWAP_MAXDEV];
static int swap_ndev;
static int swap_next;                   /* the device to try first */

void
swap_init(void)
{
        mutex_init(&swap_lock, "swap");
}

/* Whether any swap device is configured. */
int
swap_configured(void)
{
        return swap_ndev > 0;
}

/* Whether bd, a part of it, or the disk it is part of, is swapped on. */
int
swap_busy(const struct blkdev *bd)
{
        int busy = 0;

        mutex_lock(&swap_lock);
        for (int i = 0; i < SWAP_MAXDEV && !busy; i++) {
                const struct blkdev *s = swapdevs[i] != NULL ?
                    swapdevs[i]->sd_bd : NULL;

                busy = s != NULL && (s == bd || s->bd_parent == bd ||
                    bd->bd_parent == s);
        }
        mutex_unlock(&swap_lock);
        return busy;
}

/* A free page on some device, marked in use; 0 if all are full. */
swapslot_t
swap_alloc(void)
{
        swapslot_t slot = 0;

        mutex_lock(&swap_lock);
        for (int k = 0; k < SWAP_MAXDEV && slot == 0; k++) {
                int d = (swap_next + k) % SWAP_MAXDEV;
                struct swapdev *sd = swapdevs[d];
                uint32_t nwords;

                if (sd == NULL || sd->sd_nfree == 0 ||
                    (sd->sd_flags & ST_INDEL) != 0)
                        continue;
                nwords = (sd->sd_npages + 63) / 64;
                for (uint32_t w = 0; w < nwords && slot == 0; w++) {
                        uint32_t at = (sd->sd_hint / 64 + w) % nwords;
                        uint64_t bits = sd->sd_map[at];

                        if (bits == UINT64_MAX)
                                continue;
                        for (int b = 0; b < 64; b++) {
                                uint32_t idx = at * 64 + (uint32_t)b;

                                if ((bits & (UINT64_C(1) << b)) != 0 ||
                                    idx >= sd->sd_npages)
                                        continue;
                                sd->sd_map[at] |= UINT64_C(1) << b;
                                sd->sd_nfree--;
                                sd->sd_hint = idx + 1;
                                slot = SLOT(d, idx);
                                break;
                        }
                }
                /* Spread the pages over the devices. */
                swap_next = (d + 1) % SWAP_MAXDEV;
        }
        mutex_unlock(&swap_lock);
        return slot;
}

static struct swapdev *
slot_dev(swapslot_t slot)
{
        int d = SLOT_DEV(slot);
        struct swapdev *sd = d >= 0 && d < SWAP_MAXDEV ? swapdevs[d] : NULL;

        if (sd == NULL || SLOT_IDX(slot) >= sd->sd_npages)
                panic("swap: slot %#x names no page", (unsigned int)slot);
        return sd;
}

void
swap_free(swapslot_t slot)
{
        struct swapdev *sd;
        uint32_t idx;

        if (slot == 0)
                return;
        mutex_lock(&swap_lock);
        sd = slot_dev(slot);
        idx = SLOT_IDX(slot);
        if ((sd->sd_map[idx / 64] & (UINT64_C(1) << (idx % 64))) == 0)
                panic("swap: slot %#x freed twice", (unsigned int)slot);
        sd->sd_map[idx / 64] &= ~(UINT64_C(1) << (idx % 64));
        sd->sd_owner[idx] = NULL;
        sd->sd_nfree++;
        mutex_unlock(&swap_lock);
}

static int
swap_io(swapslot_t slot, struct page *pp, int write)
{
        struct swapdev *sd;
        uint64_t sector;
        size_t nsec;

        mutex_lock(&swap_lock);
        sd = slot_dev(slot);
        mutex_unlock(&swap_lock);
        nsec = PAGESIZE / sd->sd_bd->bd_secsize;
        sector = sd->sd_first + (uint64_t)SLOT_IDX(slot) * nsec;
        return write ? blkdev_write(sd->sd_bd, sector, page_to_kva(pp), nsec) :
            blkdev_read(sd->sd_bd, sector, page_to_kva(pp), nsec);
}

int
swap_write(swapslot_t slot, struct page *pp)
{
        return swap_io(slot, pp, 1);
}

int
swap_read(swapslot_t slot, struct page *pp)
{
        return swap_io(slot, pp, 0);
}

/* --- swapctl. --- */

/* The disk a path names, with the path copied in; or an error. */
static int
swap_lookup(const char *upath, char **pathp, struct blkdev **bdp)
{
        char *path = kmem_alloc(MAXPATHLEN, KM_SLEEP);
        struct vnode *vp;
        int error;

        if ((error = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0 ||
            (error = lookupname(path, FOLLOW, &vp)) != 0) {
                kmem_free(path, MAXPATHLEN);
                return error;
        }
        *bdp = vp->v_type == VBLK ? devfs_blkdev(vp) : NULL;
        VN_RELE(vp);
        if (*bdp == NULL) {
                kmem_free(path, MAXPATHLEN);
                return ENOTBLK;
        }
        *pathp = path;
        return 0;
}

/* Whether a file system is mounted on bd, a part of it or its disk. */
static int
swap_mounted(const struct blkdev *bd)
{
        char *path = kmem_alloc(MAXPATHLEN, KM_SLEEP);
        int busy = vfs_mntpt_of(bd->bd_name, path, MAXPATHLEN) == 0 ||
            (bd->bd_parent != NULL &&
            vfs_mntpt_of(bd->bd_parent->bd_name, path, MAXPATHLEN) == 0);
        struct blkdev *p;

        for (int i = 0; !busy && (p = blkdev_index(i)) != NULL; i++)
                busy = p->bd_parent == bd &&
                    vfs_mntpt_of(p->bd_name, path, MAXPATHLEN) == 0;
        kmem_free(path, MAXPATHLEN);
        return busy;
}

/*
 * Swap on bd from block start for length blocks (0: to its end), named
 * path (MAXPATHLEN bytes of kmem, which the device keeps, or which is
 * freed if it is refused).
 */
int
swap_add_disk(struct blkdev *bd, char *path, off_t start, off_t length)
{
        struct swapdev *sd;
        uint64_t disk_blocks = bd->bd_nsectors * bd->bd_secsize / SWAP_BLOCK;
        uint64_t npages, room;
        size_t mapsize;
        int error = 0, d;

        if (start < 0 || length < 0 || bd->bd_secsize > PAGESIZE ||
            ((uint64_t)start * SWAP_BLOCK) % bd->bd_secsize != 0 ||
            (uint64_t)start >= disk_blocks)
                error = EINVAL;
        else if (bd->bd_readonly)
                error = EROFS;
        else if (swap_mounted(bd))
                error = EBUSY;
        room = disk_blocks - (uint64_t)start;
        if (length == 0 || (uint64_t)length > room)
                length = (off_t)room;
        npages = (uint64_t)length * SWAP_BLOCK / PAGESIZE;
        if (npages > SLOT_IDXMASK)
                npages = SLOT_IDXMASK;
        if (error == 0 && npages == 0)
                error = EINVAL;
        if (error != 0) {
                kmem_free(path, MAXPATHLEN);
                return error;
        }
        mapsize = (npages + 63) / 64 * sizeof(uint64_t);
        sd = kmem_zalloc(sizeof(*sd), KM_SLEEP);
        sd->sd_bd = bd;
        sd->sd_path = path;
        sd->sd_start = start;
        sd->sd_length = length;
        sd->sd_first = (uint64_t)start * SWAP_BLOCK / bd->bd_secsize;
        sd->sd_npages = sd->sd_nfree = (uint32_t)npages;
        sd->sd_map = kmem_zalloc(mapsize, KM_SLEEP);
        sd->sd_owner = kmem_zalloc(npages * sizeof(*sd->sd_owner), KM_SLEEP);

        /* Once it is in the table, under the lock: no disk twice. */
        mutex_lock(&swap_lock);
        for (d = 0; d < SWAP_MAXDEV && error == 0; d++) {
                const struct blkdev *s = swapdevs[d] != NULL ?
                    swapdevs[d]->sd_bd : NULL;

                if (s != NULL && (s == bd || s->bd_parent == bd ||
                    bd->bd_parent == s))
                        error = EBUSY;
        }
        for (d = 0; error == 0 && d < SWAP_MAXDEV && swapdevs[d] != NULL;
            d++)
                continue;
        if (error == 0 && d == SWAP_MAXDEV)
                error = ENOSPC;
        if (error == 0) {
                swapdevs[d] = sd;
                swap_ndev++;
        }
        mutex_unlock(&swap_lock);
        if (error != 0) {
                kmem_free(sd->sd_map, mapsize);
                kmem_free(sd->sd_owner, npages * sizeof(*sd->sd_owner));
                kmem_free(path, MAXPATHLEN);
                kmem_free(sd, sizeof(*sd));
                return error;
        }
        printf("swap: %s (%s), %u pages\n", sd->sd_path, bd->bd_name,
            sd->sd_npages);
        return 0;
}

static int
swap_add(const struct swapres *sr)
{
        struct blkdev *bd;
        char *path;
        int error;

        if ((error = swap_lookup(sr->sr_name, &path, &bd)) != 0)
                return error;
        return swap_add_disk(bd, path, sr->sr_start, sr->sr_length);
}

/* Record ap as the owner of slot, which it has just been written to. */
void
swap_set_owner(swapslot_t slot, struct anon *ap)
{
        mutex_lock(&swap_lock);
        slot_dev(slot)->sd_owner[SLOT_IDX(slot)] = ap;
        mutex_unlock(&swap_lock);
}

/*
 * Bring every page out on device d back in (anon_swapin), with the
 * device marked ST_INDEL so that no page goes out to it meanwhile. 0,
 * or ENOMEM if memory (with the other devices) cannot hold them.
 */
static int
swap_drain(int d)
{
        struct swapdev *sd = swapdevs[d];
        int tries = 0;

        for (uint32_t idx = 0; idx < sd->sd_npages; idx++) {
                struct anon *ap;
                int error;

                mutex_lock(&swap_lock);
                ap = (sd->sd_map[idx / 64] & (UINT64_C(1) << (idx % 64))) != 0 ?
                    sd->sd_owner[idx] : NULL;
                mutex_unlock(&swap_lock);
                if (ap == NULL)
                        continue;
                if ((error = anon_swapin(ap, SLOT(d, idx))) == ENOMEM) {
                        if (++tries > 16 || page_wait() != 0)
                                return ENOMEM;
                        idx--;          /* that one again */
                        continue;
                }
                tries = 0;
        }
        return 0;
}

/*
 * No more swap on bd (from block start, if not 0). Its pages are brought
 * back in first; EBUSY if they cannot all be.
 */
int
swap_remove_disk(struct blkdev *bd, off_t start)
{
        struct swapdev *sd = NULL;
        int error = 0, d;

        mutex_lock(&swap_lock);
        for (d = 0; d < SWAP_MAXDEV; d++)
                if (swapdevs[d] != NULL && swapdevs[d]->sd_bd == bd &&
                    (start == 0 || swapdevs[d]->sd_start == start) &&
                    (swapdevs[d]->sd_flags & ST_INDEL) == 0)
                        break;
        if (d == SWAP_MAXDEV) {
                mutex_unlock(&swap_lock);
                return EINVAL;
        }
        swapdevs[d]->sd_flags |= ST_INDEL;
        mutex_unlock(&swap_lock);

        (void)swap_drain(d);

        mutex_lock(&swap_lock);
        if (swapdevs[d]->sd_nfree != swapdevs[d]->sd_npages) {
                swapdevs[d]->sd_flags &= ~ST_INDEL;
                error = EBUSY;          /* pages are still out on it */
        } else {
                sd = swapdevs[d];
                swapdevs[d] = NULL;
                swap_ndev--;
        }
        mutex_unlock(&swap_lock);
        if (sd != NULL) {
                kmem_free(sd->sd_map, (sd->sd_npages + 63) / 64 *
                    sizeof(uint64_t));
                kmem_free(sd->sd_owner, sd->sd_npages * sizeof(*sd->sd_owner));
                kmem_free(sd->sd_path, MAXPATHLEN);
                kmem_free(sd, sizeof(*sd));
        }
        return error;
}

static int
swap_remove(const struct swapres *sr)
{
        struct blkdev *bd;
        char *path;
        int error;

        if ((error = swap_lookup(sr->sr_name, &path, &bd)) != 0)
                return error;
        kmem_free(path, MAXPATHLEN);
        return swap_remove_disk(bd, sr->sr_start);
}

/*
 * SC_LIST: as many entries as the caller's table has room for, taken
 * under the lock and copied out after it (a copy may fault, and a fault
 * may need the pager, which takes the lock).
 */
static int
swap_list(void *uarg, uint64_t *rv)
{
        struct swaptable *ut = uarg;
        struct swapent se[SWAP_MAXDEV];
        char *paths = kmem_alloc(SWAP_MAXDEV * MAXPATHLEN, KM_SLEEP);
        int n, have = 0, filled = 0, error;

        if ((error = copyin(&ut->swt_n, &n, sizeof(n))) != 0 || n < 0) {
                kmem_free(paths, SWAP_MAXDEV * MAXPATHLEN);
                return error != 0 ? error : EINVAL;
        }
        mutex_lock(&swap_lock);
        for (int d = 0; d < SWAP_MAXDEV; d++) {
                struct swapdev *sd = swapdevs[d];

                if (sd == NULL)
                        continue;
                memset(&se[have], 0, sizeof(se[have]));
                se[have].ste_start = sd->sd_start;
                se[have].ste_length = sd->sd_length;
                se[have].ste_pages = (long)sd->sd_npages;
                se[have].ste_free = (long)sd->sd_nfree;
                se[have].ste_flags = sd->sd_flags;
                memcpy(paths + have * MAXPATHLEN, sd->sd_path,
                    strlen(sd->sd_path) + 1);
                have++;
        }
        mutex_unlock(&swap_lock);
        for (int i = 0; i < have && filled < n && error == 0; i++) {
                char *upath;
                const char *kpath = paths + i * MAXPATHLEN;

                if ((error = copyin(&ut->swt_ent[filled].ste_path, &upath,
                    sizeof(upath))) != 0 ||
                    (error = copyout(kpath, upath, strlen(kpath) + 1)) != 0)
                        break;
                se[i].ste_path = upath;
                if ((error = copyout(&se[i], &ut->swt_ent[filled],
                    sizeof(se[i]))) == 0)
                        filled++;
        }
        kmem_free(paths, SWAP_MAXDEV * MAXPATHLEN);
        *rv = (uint64_t)filled;
        return error;
}

static int
swap_usage(void *uarg)
{
        struct swapusage su = { 0, 0, 0 };

        mutex_lock(&swap_lock);
        for (int d = 0; d < SWAP_MAXDEV; d++) {
                if (swapdevs[d] == NULL)
                        continue;
                su.stu_max += swapdevs[d]->sd_npages;
                su.stu_allocated += swapdevs[d]->sd_npages -
                    swapdevs[d]->sd_nfree;
        }
        mutex_unlock(&swap_lock);
        su.stu_used = su.stu_allocated;
        return copyout(&su, uarg, sizeof(su));
}

/* swapctl(cmd, arg), through uadmin(A_SWAPCTL, cmd, arg). */
int
swapctl(int cmd, void *uarg, uint64_t *rv)
{
        struct swapres sr;
        int error;

        switch (cmd) {
        case SC_ADD:
        case SC_REMOVE:
                if (!CRED_ISROOT(CRED()))
                        return EPERM;
                if ((error = copyin(uarg, &sr, sizeof(sr))) != 0)
                        return error;
                return cmd == SC_ADD ? swap_add(&sr) : swap_remove(&sr);
        case SC_GETNSWP:
                *rv = (uint64_t)swap_ndev;
                return 0;
        case SC_LIST:
                return swap_list(uarg, rv);
        case SC_GETUSAGE:
                return swap_usage(uarg);
        default:
                return EINVAL;
        }
}

/* Whether swap records ap as the owner of slot, which is in use. */
int
swap_owner_is(swapslot_t slot, const struct anon *ap)
{
        struct swapdev *sd;
        uint32_t idx = SLOT_IDX(slot);
        int is;

        mutex_lock(&swap_lock);
        sd = slot_dev(slot);
        is = (sd->sd_map[idx / 64] & (UINT64_C(1) << (idx % 64))) != 0 &&
            sd->sd_owner[idx] == ap;
        mutex_unlock(&swap_lock);
        return is;
}
