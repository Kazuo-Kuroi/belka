/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dosfs mount operations and the in-core node table.
 *
 * The boot sector's parameters say where the FATs, the root directory
 * and the clusters are; the FAT type follows from the number of
 * clusters alone, as the specification has it. A volume not cleanly
 * unmounted (its FAT[1] clean bit clear) is mounted read-only, as ext2
 * is. A read-write mount clears the bit until unmount.
 *
 * A node lives while its vnode keeps its identity: one with an entry
 * stays cached when its last reference goes; one removed is freed then,
 * its clusters with it.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/buf.h>
#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/stat.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include <vm/pvn.h>

#include "fs/dosfs/dosfs.h"

static int dosfs_mount(struct vfs *, const void *, struct cred *);
static int dosfs_unmount(struct vfs *, struct cred *);
static int dosfs_root(struct vfs *, struct vnode **);
static int dosfs_statvfs(struct vfs *, struct statvfs *);
static int dosfs_sync(struct vfs *, struct cred *);

const struct vfsops dosfs_vfsops = {
        dosfs_mount, dosfs_unmount, dosfs_root, dosfs_statvfs, dosfs_sync
};

#define DOS_FILEID      (1ull << 63)

static unsigned int
dhash(uint64_t id)
{
        return (unsigned int)((id ^ id >> 32) % 64);
}

static void
dhash_insert(struct dosmount *dm, struct dosnode *dp)
{
        dp->d_hnext = dm->dm_hash[dhash(dp->d_id)];
        dm->dm_hash[dhash(dp->d_id)] = dp;
}

static void
dhash_remove(struct dosmount *dm, struct dosnode *dp)
{
        for (struct dosnode **l = &dm->dm_hash[dhash(dp->d_id)]; *l != NULL;
            l = &(*l)->d_hnext) {
                if (*l == dp) {
                        *l = dp->d_hnext;
                        break;
                }
        }
}

static struct dosnode *
dhash_find(struct dosmount *dm, uint64_t id)
{
        for (struct dosnode *dp = dm->dm_hash[dhash(id)]; dp != NULL;
            dp = dp->d_hnext)
                if (dp->d_id == id)
                        return dp;
        return NULL;
}

static void
dfree_incore(struct dosmount *dm, struct dosnode *dp)
{
        dhash_remove(dm, dp);
        dm->dm_nnodes--;
        kmem_free(dp, sizeof(*dp));
}

/* A file's node number: where its entry is. */
static uint64_t
file_id(uint32_t dirclust, uint32_t off)
{
        return DOS_FILEID | (uint64_t)dirclust << 32 | off / DOS_DIRENT_SIZE;
}

static struct dosnode *
node_incore(struct dosmount *dm, uint64_t id, enum vtype type)
{
        struct dosnode *dp = kmem_zalloc(sizeof(*dp), KM_SLEEP);

        dp->d_mnt = dm;
        dp->d_id = id;
        mrinit(&dp->d_rwlock, "dosnode");
        mutex_init(&dp->d_maplock, "dosmap");
        dhash_insert(dm, dp);
        dm->dm_nnodes++;
        /* May reclaim other nodes, never one of ours: dm_lock is held. */
        dp->d_vnode = vn_alloc(dm->dm_vfs, type, &dosfs_vnodeops, dp);
        return dp;
}

/* The entry's attributes and times, into dp. */
static void
node_fromentry(struct dosnode *dp, const struct dos_dirent *de)
{
        dp->d_attr = de->de_attr;
        dp->d_ntres = de->de_ntres;
        dp->d_ctenth = de->de_ctenth;
        dp->d_ctime = de->de_ctime;
        dp->d_cdate = de->de_cdate;
        dp->d_adate = de->de_adate;
        dp->d_mtime = de->de_mtime;
        dp->d_mdate = de->de_mdate;
}

/*
 * The directory whose first cluster is cl (0, or FAT32's root cluster:
 * the root), held. dm_lock is held.
 */
int
dosfs_vget_dir(struct dosmount *dm, uint32_t cl, struct dosnode **dpp)
{
        int isroot = cl == 0 || (dm->dm_fattype == 32 &&
            cl == dm->dm_rootclust);
        uint64_t id = isroot ? DOS_ROOTID : cl;
        struct dosnode *dp;
        uint32_t n;
        int error;

        if ((dp = dhash_find(dm, id)) != NULL) {
                VN_HOLD(DTOV(dp));
                *dpp = dp;
                return 0;
        }
        if (isroot) {
                cl = dm->dm_fattype == 32 ? dm->dm_rootclust : 0;
                n = 0;
        } else if (cl < DOS_CLUST_FIRST || cl > dm->dm_maxclust) {
                return EIO;
        }
        if (cl != 0 && (error = dosfs_chainlen(dm, cl, &n)) != 0)
                return error;
        dp = node_incore(dm, id, VDIR);
        dp->d_start = cl;
        dp->d_attr = DOS_ATTR_DIR;
        dp->d_size = cl == 0 ? (uint64_t)dm->dm_rootents * DOS_DIRENT_SIZE :
            (uint64_t)n * dm->dm_csize;
        if (isroot)
                DTOV(dp)->v_flag |= VROOT;
        *dpp = dp;
        return 0;
}

/*
 * The file or directory of entry f in directory dirp, held; a
 * directory's entry, unless it is "." or "..", is noted in its node.
 * dm_lock is held.
 */
int
dosfs_vget(struct dosmount *dm, struct dosnode *dirp, const struct dos_found *f,
    struct dosnode **dpp)
{
        const struct dos_dirent *de = &f->fd_de;
        struct dosnode *dp;
        uint64_t id;
        int error;

        if ((de->de_attr & DOS_ATTR_DIR) != 0) {
                int dot = de->de_name[0] == '.';

                if (dosfs_cluster(de) == 0 && !dot)
                        return EIO;     /* a directory with no cluster */
                if ((error = dosfs_vget_dir(dm, dosfs_cluster(de), &dp)) != 0)
                        return error;
                if (!dot && (DTOV(dp)->v_flag & VROOT) == 0) {
                        dp->d_dirclust = dirp->d_start;
                        dp->d_diroff = f->fd_off;
                        dp->d_hasent = 1;
                        node_fromentry(dp, de);
                }
                *dpp = dp;
                return 0;
        }
        id = file_id(dirp->d_start, f->fd_off);
        if ((dp = dhash_find(dm, id)) != NULL) {
                VN_HOLD(DTOV(dp));
                *dpp = dp;
                return 0;
        }
        dp = node_incore(dm, id, VREG);
        dp->d_dirclust = dirp->d_start;
        dp->d_diroff = f->fd_off;
        dp->d_hasent = 1;
        dp->d_start = dosfs_cluster(de);
        dp->d_size = de->de_size;
        node_fromentry(dp, de);
        *dpp = dp;
        return 0;
}

/*
 * dp's entry moved (renamed): to offset off of the directory whose first
 * cluster is dirclust. A file's node number moves with it.
 */
void
dosfs_rehash(struct dosnode *dp, uint32_t dirclust, uint32_t off)
{
        struct dosmount *dm = dp->d_mnt;

        dp->d_dirclust = dirclust;
        dp->d_diroff = off;
        dp->d_hasent = 1;
        if (DTOV(dp)->v_type == VDIR)
                return;
        dhash_remove(dm, dp);
        dp->d_id = file_id(dirclust, off);
        dhash_insert(dm, dp);
}


/*
 * dp's entry is gone (removed, or replaced by a rename): it leaves the
 * table, so a new file in its slot is not taken for it, and is freed
 * when its last reference goes.
 */
void
dosfs_delete(struct dosnode *dp)
{
        dp->d_deleted = 1;
        dhash_remove(dp->d_mnt, dp);
}

/* Write dp's entry from the node (delayed). dm_lock is held. */
int
dosfs_update(struct dosnode *dp)
{
        struct dosmount *dm = dp->d_mnt;
        struct dos_dirent *de;
        uint32_t sec, off;
        struct buf *bp;
        int error;

        if (dm->dm_ronly || !dp->d_hasent || dp->d_deleted)
                return 0;
        if ((error = dosfs_entsec(dm, dp->d_dirclust, dp->d_diroff, &sec,
            &off)) != 0 || (error = dosfs_bread(dm, sec, &bp)) != 0)
                return error;
        de = (struct dos_dirent *)(void *)((char *)bp->b_data + off);
        de->de_attr = dp->d_attr;
        de->de_ntres = dp->d_ntres;
        de->de_ctenth = dp->d_ctenth;
        de->de_ctime = dp->d_ctime;
        de->de_cdate = dp->d_cdate;
        de->de_adate = dp->d_adate;
        de->de_mtime = dp->d_mtime;
        de->de_mdate = dp->d_mdate;
        dosfs_setcluster(de, dp->d_start);
        de->de_size = DTOV(dp)->v_type == VDIR ? 0 : (uint32_t)dp->d_size;
        bdwrite(bp);
        return 0;
}

/*
 * The last reference went; dm_lock is held. A node with an entry stays
 * cached; one removed has its clusters freed, and leaves core.
 */
static int
inactive_locked_vp(struct vnode *vp)
{
        struct dosnode *dp = VTOD(vp);
        struct dosmount *dm = dp->d_mnt;

        if (vp->v_count != 0 || !dp->d_deleted)
                return VN_INACTIVE_CACHE;
        if (!dm->dm_ronly && dp->d_start != 0) {
                if (vp->v_type == VREG)
                        (void)pvn_trunc(vp, 0);
                (void)dosfs_clfree(dm, dp->d_start);
        }
        dfree_incore(dm, dp);
        vp->v_data = NULL;
        return VN_INACTIVE_NOCACHE;
}

/* VN_RELE for callers that hold dm_lock. */
void
dosfs_rele_locked(struct dosnode *dp)
{
        vn_rele_inactive(DTOV(dp), inactive_locked_vp);
}

/* VOP_INACTIVE's work, for callers that hold dm_lock. */
int
dosfs_inactive_vp(struct vnode *vp)
{
        return inactive_locked_vp(vp);
}

/* The node number of entry f of directory dirp, as dosfs_vget gives it. */
uint64_t
dosfs_nodeid(const struct dosmount *dm, const struct dosnode *dirp,
    const struct dos_found *f)
{
        uint32_t cl = dosfs_cluster(&f->fd_de);

        if ((f->fd_de.de_attr & DOS_ATTR_DIR) == 0)
                return file_id(dirp->d_start, f->fd_off);
        if (cl == 0 || (dm->dm_fattype == 32 && cl == dm->dm_rootclust))
                return DOS_ROOTID;
        return cl;
}

/*
 * The vnode cache wants vp for another file: drop the node from core,
 * as ext2fs_reclaim does (see there for why it may run under our own
 * dm_lock).
 */
int
dosfs_reclaim(struct vnode *vp, int flags)
{
        struct dosnode *dp = VTOD(vp);
        struct dosmount *dm = dp->d_mnt;
        int mine = mutex_owned(&dm->dm_lock);

        if (!mine) {
                if ((flags & VRC_NOWAIT) != 0) {
                        if (!mutex_trylock(&dm->dm_lock))
                                return EBUSY;
                } else {
                        mutex_lock(&dm->dm_lock);
                }
        }
        if (vp->v_count != 0 || dp->d_deleted) {
                if (!mine)
                        mutex_unlock(&dm->dm_lock);
                return EBUSY;
        }
        dfree_incore(dm, dp);
        vp->v_data = NULL;
        if (!mine)
                mutex_unlock(&dm->dm_lock);
        return 0;
}

/* FAT32's FSInfo: the free count and where to look next. dm_lock held. */
int
dosfs_fsinfo_update(struct dosmount *dm)
{
        struct buf *bp;
        uint8_t *p;
        int error;

        dm->dm_dirty = 0;
        if (dm->dm_ronly || dm->dm_fsinfo == 0)
                return 0;
        if ((error = dosfs_bread(dm, dm->dm_fsinfo, &bp)) != 0)
                return error;
        p = bp->b_data;
        if (dosfs_le32(p + FSI_LEADSIG) == FSI_LEADSIG_VAL &&
            dosfs_le32(p + FSI_STRUCSIG) == FSI_STRUCSIG_VAL) {
                dosfs_setle32(p + FSI_FREE_COUNT, dm->dm_free);
                dosfs_setle32(p + FSI_NXT_FREE, dm->dm_nextfree);
                bdwrite(bp);
        } else {
                brelse(bp);
        }
        return 0;
}

/* The boot sector's parameters, checked, into dm. */
static int
dosfs_bpb(struct dosmount *dm, const uint8_t *bs)
{
        struct blkdev *dev = dm->dm_dev;
        uint32_t bps = dosfs_le16(bs + BPB_BYTSPERSEC);
        uint32_t spc = bs[BPB_SECPERCLUS];
        uint32_t rsvd = dosfs_le16(bs + BPB_RSVDSECCNT);
        uint32_t nfats = bs[BPB_NUMFATS];
        uint32_t rootents = dosfs_le16(bs + BPB_ROOTENTCNT);
        uint32_t totsec = dosfs_le16(bs + BPB_TOTSEC16);
        uint32_t fatsz = dosfs_le16(bs + BPB_FATSZ16);
        uint32_t rootsecs, datasecs, nclust, fatents;

        if (bs[BS_SIGNATURE] != 0x55 || bs[BS_SIGNATURE + 1] != 0xaa ||
            (bs[0] != 0xeb && bs[0] != 0xe9))
                return EINVAL;
        if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0 ||
            bps < dev->bd_secsize || bps % dev->bd_secsize != 0) {
                printf("dosfs: %s: sectors of %u bytes on a disk's of %u\n",
                    dev->bd_name, bps, dev->bd_secsize);
                return EINVAL;
        }
        if (spc == 0 || (spc & (spc - 1)) != 0 || bps * spc > 65536 ||
            rsvd == 0 || nfats == 0)
                return EINVAL;
        if (totsec == 0)
                totsec = dosfs_le32(bs + BPB_TOTSEC32);
        if (fatsz == 0)
                fatsz = dosfs_le32(bs + BPB_FATSZ32);
        if (totsec == 0 || fatsz == 0)
                return EINVAL;
        rootsecs = (rootents * DOS_DIRENT_SIZE + bps - 1) / bps;
        if ((uint64_t)rsvd + (uint64_t)nfats * fatsz + rootsecs >= totsec)
                return EINVAL;
        datasecs = totsec - (rsvd + nfats * fatsz + rootsecs);
        nclust = datasecs / spc;
        if (nclust == 0)
                return EINVAL;
        if ((uint64_t)totsec * (bps / dev->bd_secsize) > dev->bd_nsectors) {
                printf("dosfs: %s: the file system is larger than the "
                    "disk\n", dev->bd_name);
                return EINVAL;
        }

        dm->dm_fattype = nclust <= DOS_FAT12_MAXCLUST ? 12 :
            nclust <= DOS_FAT16_MAXCLUST ? 16 : 32;
        dm->dm_secsize = bps;
        dm->dm_devper = bps / dev->bd_secsize;
        dm->dm_spc = spc;
        dm->dm_csize = bps * spc;
        dm->dm_fatsec = rsvd;
        dm->dm_fatsecs = fatsz;
        dm->dm_nfats = nfats;
        dm->dm_mirror = 1;
        dm->dm_rootsec = rsvd + nfats * fatsz;
        dm->dm_rootsecs = rootsecs;
        dm->dm_rootents = rootents;
        dm->dm_datasec = dm->dm_rootsec + rootsecs;
        dm->dm_maxclust = nclust + 1;
        if (dm->dm_maxclust > DOS_FAT32_MASK - 16)
                return EINVAL;
        fatents = (uint32_t)((uint64_t)fatsz * bps * 8 /
            (dm->dm_fattype == 12 ? 12 : dm->dm_fattype));
        if (fatents < dm->dm_maxclust + 1)
                return EINVAL;
        if (dm->dm_fattype == 32) {
                uint32_t ext = dosfs_le16(bs + BPB_EXTFLAGS);
                uint32_t fsinfo = dosfs_le16(bs + BPB_FSINFO);

                if (rootents != 0 || dosfs_le16(bs + BPB_FSVER) != 0)
                        return EINVAL;
                dm->dm_rootclust = dosfs_le32(bs + BPB_ROOTCLUS);
                if (dm->dm_rootclust < DOS_CLUST_FIRST ||
                    dm->dm_rootclust > dm->dm_maxclust)
                        return EINVAL;
                if ((ext & BPB_EXTFLAGS_NOMIRROR) != 0) {
                        dm->dm_mirror = 0;
                        dm->dm_activefat = ext & BPB_EXTFLAGS_ACTIVE;
                        if (dm->dm_activefat >= nfats)
                                return EINVAL;
                }
                if (fsinfo >= 1 && fsinfo < rsvd)
                        dm->dm_fsinfo = fsinfo;
        } else if (rootents == 0) {
                return EINVAL;
        }
        return 0;
}

static int
dosfs_mount(struct vfs *vfsp, const void *data, struct cred *cr __unused)
{
        const struct dosfs_args *args = data;
        struct dosmount *dm;
        struct dosnode *root;
        struct blkdev *dev;
        struct buf *bp;
        int error, clean;

        if (args == NULL || args->da_dev == NULL)
                return EINVAL;
        if ((dev = blkdev_lookup(args->da_dev)) == NULL)
                return ENXIO;
        /* One mount per disk, as for ext2fs. vfs_mutex is held. */
        for (struct vfs *v = rootvfs; v != NULL; v = v->vfs_next)
                if (v->vfs_op == &dosfs_vfsops &&
                    ((struct dosmount *)v->vfs_data)->dm_dev == dev)
                        return EBUSY;
        if (dev->bd_secsize > 4096)
                return EINVAL;
        if ((error = bread(dev, 0, dev->bd_secsize < 512 ? 512 :
            dev->bd_secsize, &bp)) != 0)
                return error;
        dm = kmem_zalloc(sizeof(*dm), KM_SLEEP);
        dm->dm_dev = dev;
        dm->dm_vfs = vfsp;
        dm->dm_ronly = args->da_rdonly || dev->bd_readonly;
        mutex_init(&dm->dm_lock, "dosfs");
        error = dosfs_bpb(dm, bp->b_data);
        brelse(bp);
        if (error != 0) {
                printf("dosfs: %s: not a FAT file system\n", dev->bd_name);
                goto fail;
        }

        mutex_lock(&dm->dm_lock);
        dm->dm_nextfree = DOS_CLUST_FIRST;
        if (dm->dm_fsinfo != 0) {
                if ((error = dosfs_bread(dm, dm->dm_fsinfo, &bp)) != 0)
                        goto fail_locked;
                if (dosfs_le32((uint8_t *)bp->b_data + FSI_LEADSIG) ==
                    FSI_LEADSIG_VAL && dosfs_le32((uint8_t *)bp->b_data +
                    FSI_STRUCSIG) == FSI_STRUCSIG_VAL) {
                        uint32_t next = dosfs_le32((uint8_t *)bp->b_data +
                            FSI_NXT_FREE);

                        if (next >= DOS_CLUST_FIRST && next <= dm->dm_maxclust)
                                dm->dm_nextfree = next;
                } else {
                        dm->dm_fsinfo = 0;
                }
                brelse(bp);
        }
        if ((error = dosfs_count_free(dm)) != 0 ||
            (error = dosfs_isclean(dm, &clean)) != 0)
                goto fail_locked;
        if (!dm->dm_ronly && !clean) {
                printf("dosfs: %s: not cleanly unmounted; mounting "
                    "read-only\n", dev->bd_name);
                dm->dm_ronly = 1;
        }
        if (!dm->dm_ronly) {
                if ((error = dosfs_setclean(dm, 0)) != 0 ||
                    (error = dosfs_fsinfo_update(dm)) != 0)
                        goto fail_locked;
                mutex_unlock(&dm->dm_lock);
                if ((error = bflush(dev)) != 0)
                        goto fail;
                mutex_lock(&dm->dm_lock);
        }
        error = dosfs_vget_dir(dm, 0, &root);
        mutex_unlock(&dm->dm_lock);
        if (error != 0)
                goto fail;
        vfsp->vfs_data = dm;
        vfsp->vfs_bsize = dm->dm_csize;
        snprintf(vfsp->vfs_special, sizeof(vfsp->vfs_special), "/dev/%s",
            dev->bd_name);
        if (dm->dm_ronly)
                vfsp->vfs_flag |= VFS_RDONLY;
        printf("dosfs: %s: FAT%u, %u clusters of %u bytes, %u free%s\n",
            dev->bd_name, dm->dm_fattype, dm->dm_maxclust - 1, dm->dm_csize,
            dm->dm_free, dm->dm_ronly ? ", read-only" : "");
        return 0;

fail_locked:
        mutex_unlock(&dm->dm_lock);
fail:
        (void)bflush(dev);
        binval(dev);
        kmem_free(dm, sizeof(*dm));
        return error != 0 ? error : EINVAL;
}

static int
dosfs_unmount(struct vfs *vfsp, struct cred *cr __unused)
{
        struct dosmount *dm = vfsp->vfs_data;
        struct dosnode *root = NULL;
        int error = 0;

        /* As ext2fs_unmount: only the root may be left, held once. */
        mutex_lock(&dm->dm_lock);
        for (int h = 0; h < 64; h++) {
                for (struct dosnode *dp = dm->dm_hash[h]; dp != NULL;
                    dp = dp->d_hnext) {
                        if (dp->d_id != DOS_ROOTID ||
                            DTOV(dp)->v_count != 1) {
                                mutex_unlock(&dm->dm_lock);
                                return EBUSY;
                        }
                        root = dp;
                }
        }
        /* A removed file still open is out of the table, but in core. */
        if (dm->dm_nnodes != (root != NULL ? 1u : 0u)) {
                mutex_unlock(&dm->dm_lock);
                return EBUSY;
        }
        if (root != NULL) {
                struct vnode *vp = DTOV(root);

                dfree_incore(dm, root);
                vp->v_data = NULL;
                vn_gone(vp);
        }
        if (dm->dm_nnodes != 0)
                panic("dosfs_unmount: %u nodes left in core", dm->dm_nnodes);
        if (!dm->dm_ronly) {
                error = dosfs_fsinfo_update(dm);
                if (error == 0)
                        error = dosfs_setclean(dm, 1);
        }
        mutex_unlock(&dm->dm_lock);
        if (error == 0)
                error = bflush(dm->dm_dev);
        binval(dm->dm_dev);
        kmem_free(dm, sizeof(*dm));
        return error;
}

static int
dosfs_root(struct vfs *vfsp, struct vnode **vpp)
{
        struct dosmount *dm = vfsp->vfs_data;
        struct dosnode *dp;
        int error;

        mutex_lock(&dm->dm_lock);
        error = dosfs_vget_dir(dm, 0, &dp);
        mutex_unlock(&dm->dm_lock);
        if (error == 0)
                *vpp = DTOV(dp);
        return error;
}

static int
dosfs_statvfs(struct vfs *vfsp, struct statvfs *sp)
{
        struct dosmount *dm = vfsp->vfs_data;

        memset(sp, 0, sizeof(*sp));
        mutex_lock(&dm->dm_lock);
        sp->f_bsize = sp->f_frsize = dm->dm_csize;
        sp->f_blocks = dm->dm_maxclust - 1;
        sp->f_bfree = sp->f_bavail = dm->dm_free;
        mutex_unlock(&dm->dm_lock);
        sp->f_fsid = vfsp->vfs_fsid;
        memcpy(sp->f_basetype, "dosfs", 6);
        sp->f_namemax = DOS_MAXNAMLEN;
        return 0;
}

static int
dosfs_sync(struct vfs *vfsp, struct cred *cr __unused)
{
        struct dosmount *dm = vfsp->vfs_data;
        int error = 0;

        vn_flush_vfs(vfsp);
        mutex_lock(&dm->dm_lock);
        if (!dm->dm_ronly && (dm->dm_dirty || vfs_shutting_down))
                error = dosfs_fsinfo_update(dm);
        /* The system is stopping: clean, as on unmount. */
        if (error == 0 && vfs_shutting_down)
                error = dosfs_setclean(dm, 1);
        mutex_unlock(&dm->dm_lock);
        if (error == 0)
                error = bflush(dm->dm_dev);
        return error;
}
