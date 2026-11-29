/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dosfs: the FAT file system (FAT12, FAT16 and FAT32, with long names),
 * as on an EFI system partition, a memory card or a USB stick.
 *
 * Written from Microsoft's published FAT specification (FAT32 File
 * System Specification, version 1.03) and its long file name
 * description; no code is taken from another implementation.
 *
 * The on-disk format has no inodes, owners or modes. A file is its
 * directory entry: its first cluster, its size, its attributes and
 * times. So:
 * - a directory is known by its first cluster, which never changes
 *   (the root, which may have none, is 1);
 * - any other file by where its entry is: its directory's first
 *   cluster and the entry's offset there. Its node number changes when
 *   it is renamed, as it does on every FAT implementation;
 * - everything is owned by the superuser; directories are 0755 and
 *   files 0644, or 0444 with the read-only attribute, which chmod sets
 *   and clears;
 * - there are no hard or symbolic links, and no special files;
 * - times are kept as UTC, to the two seconds FAT has.
 *
 * A file removed while it is open keeps its clusters until the last
 * reference goes, as on any POSIX file system.
 *
 * Locking (see doc/design/lock-order.md):
 * - dm_lock (a mutex, one per mount) serialises the FAT, every
 *   directory, the free cluster count, and the in-core node table.
 * - d_rwlock (an mrlock, one per node) guards a regular file's data and
 *   its cluster chain: readers share it, writers and truncation take it
 *   alone. Order: d_rwlock, then dm_lock.
 * - d_maplock (a mutex, one per node) guards the node's chain cache,
 *   which readers holding d_rwlock shared both use and move. Taken
 *   after dm_lock when both are held.
 *
 * Directories and the FAT are read and written through the buffer
 * cache a sector at a time; file data is in the page cache, read and
 * written straight to the disk (dosfs_pages.c).
 */

#ifndef _FS_DOSFS_DOSFS_H_
#define _FS_DOSFS_DOSFS_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/synch.h>
#include <sys/types.h>
#include <sys/vnode.h>

struct blkdev;
struct buf;
struct page;
struct uio;
struct vfs;

/* The boot sector's BIOS parameter block, by byte offset. */
#define BPB_BYTSPERSEC          11      /* 2 bytes */
#define BPB_SECPERCLUS          13
#define BPB_RSVDSECCNT          14      /* 2 */
#define BPB_NUMFATS             16
#define BPB_ROOTENTCNT          17      /* 2 */
#define BPB_TOTSEC16            19      /* 2 */
#define BPB_MEDIA               21
#define BPB_FATSZ16             22      /* 2 */
#define BPB_TOTSEC32            32      /* 4 */
#define BPB_FATSZ32             36      /* 4, FAT32 only from here */
#define BPB_EXTFLAGS            40      /* 2 */
#define BPB_FSVER               42      /* 2 */
#define BPB_ROOTCLUS            44      /* 4 */
#define BPB_FSINFO              48      /* 2 */
#define BS_SIGNATURE            510     /* 0x55 0xaa */

#define BPB_EXTFLAGS_NOMIRROR   0x0080  /* only the active FAT is used */
#define BPB_EXTFLAGS_ACTIVE     0x000f

/* The FAT32 FSInfo sector. */
#define FSI_LEADSIG             0       /* 0x41615252 */
#define FSI_STRUCSIG            484     /* 0x61417272 */
#define FSI_FREE_COUNT          488
#define FSI_NXT_FREE            492
#define FSI_TRAILSIG            508     /* 0xaa550000 */
#define FSI_LEADSIG_VAL         0x41615252u
#define FSI_STRUCSIG_VAL        0x61417272u
#define FSI_TRAILSIG_VAL        0xaa550000u
#define FSI_UNKNOWN             0xffffffffu

/* Cluster numbers and FAT entries. */
#define DOS_CLUST_FIRST         2
#define DOS_FAT12_MAXCLUST      4084    /* clusters below 4085: FAT12 */
#define DOS_FAT16_MAXCLUST      65524   /* below 65525: FAT16 */
#define DOS_FAT32_MASK          0x0fffffffu
#define DOS_EOC                 0x0fffffffu  /* end of chain, as written */
#define DOS_ROOTID              1       /* the root's node number */

/* The clean and error bits of FAT[1]. */
#define DOS_FAT16_CLEAN         0x8000u
#define DOS_FAT16_NOERR         0x4000u
#define DOS_FAT32_CLEAN         0x08000000u
#define DOS_FAT32_NOERR         0x04000000u

/* A directory entry; 32 bytes on disk, all naturally aligned. */
struct dos_dirent {
        uint8_t         de_name[11];    /* 8 + 3, space-padded */
        uint8_t         de_attr;
        uint8_t         de_ntres;       /* the case of the short name */
        uint8_t         de_ctenth;      /* creation time, 10 ms units */
        uint16_t        de_ctime;
        uint16_t        de_cdate;
        uint16_t        de_adate;
        uint16_t        de_clushi;      /* FAT32: the high 16 bits */
        uint16_t        de_mtime;
        uint16_t        de_mdate;
        uint16_t        de_cluslo;
        uint32_t        de_size;
};

#define DOS_DIRENT_SIZE         32
#define DOS_DE_FREE             0xe5    /* de_name[0]: a deleted entry */
#define DOS_DE_END              0x00    /* de_name[0]: none from here */
#define DOS_DE_KANJI            0x05    /* de_name[0]: stands for 0xe5 */

/* de_attr. */
#define DOS_ATTR_RDONLY         0x01
#define DOS_ATTR_HIDDEN         0x02
#define DOS_ATTR_SYSTEM         0x04
#define DOS_ATTR_VOLUME         0x08
#define DOS_ATTR_DIR            0x10
#define DOS_ATTR_ARCHIVE        0x20
#define DOS_ATTR_LFN            0x0f    /* a long name entry */
#define DOS_ATTR_LFN_MASK       0x3f

/* de_ntres: the short name's parts are lower case. */
#define DOS_NTRES_LCBASE        0x08
#define DOS_NTRES_LCEXT         0x10

/*
 * A long name entry overlays a directory entry: 13 UTF-16 units in
 * three runs, at these byte offsets.
 */
#define LFN_ORD                 0       /* sequence; 0x40: the last */
#define LFN_NAME1               1       /* 5 units */
#define LFN_ATTR                11
#define LFN_TYPE                12      /* 0 */
#define LFN_CHKSUM              13
#define LFN_NAME2               14      /* 6 units */
#define LFN_CLUSLO              26      /* 0 */
#define LFN_NAME3               28      /* 2 units */
#define LFN_LAST                0x40
#define LFN_CHARS               13
#define DOS_MAXNAMLEN           255     /* UTF-16 units */
#define DOS_MAXNAMBYTES         (DOS_MAXNAMLEN * 3)     /* as UTF-8 */
#define DOS_MAXLFN              20      /* entries for 255 units */

#define DOS_MAXFILESIZE         0xffffffffu

/* Mount argument: the block device by name. */
struct dosfs_args {
        const char      *da_dev;
        int             da_rdonly;
};

/* One mounted file system. */
struct dosmount {
        struct mutex    dm_lock;
        struct vfs      *dm_vfs;
        struct blkdev   *dm_dev;
        int             dm_ronly;
        unsigned int    dm_fattype;     /* 12, 16 or 32 */
        uint32_t        dm_secsize;     /* bytes per FAT sector */
        uint32_t        dm_devper;      /* disk sectors per FAT sector */
        uint32_t        dm_spc;         /* sectors per cluster */
        uint32_t        dm_csize;       /* bytes per cluster */
        uint32_t        dm_fatsec;      /* the first FAT's first sector */
        uint32_t        dm_fatsecs;     /* sectors per FAT */
        uint32_t        dm_nfats;
        int             dm_mirror;      /* write every FAT */
        uint32_t        dm_activefat;   /* else this one */
        uint32_t        dm_rootsec;     /* FAT12/16: the root's sectors */
        uint32_t        dm_rootsecs;
        uint32_t        dm_rootents;
        uint32_t        dm_rootclust;   /* FAT32: the root's cluster */
        uint32_t        dm_datasec;     /* cluster 2's first sector */
        uint32_t        dm_maxclust;    /* the highest cluster number */
        uint32_t        dm_fsinfo;      /* FAT32: FSInfo's sector, or 0 */
        uint32_t        dm_free;        /* free clusters */
        uint32_t        dm_nextfree;    /* where to look for one */
        int             dm_dirty;       /* FSInfo to be written */
        struct dosnode  *dm_hash[64];
        uint32_t        dm_nnodes;      /* in core */
};

/* One in-core file or directory. */
struct dosnode {
        struct vnode    *d_vnode;
        struct dosnode  *d_hnext;
        struct dosmount *d_mnt;
        uint64_t        d_id;           /* its node number */
        struct mrlock   d_rwlock;
        struct mutex    d_maplock;
        uint32_t        d_dirclust;     /* its entry: the directory's */
        uint32_t        d_diroff;       /*  first cluster, the offset */
        int             d_hasent;       /* those are known (not the root) */
        int             d_deleted;      /* its entry is gone */
        uint32_t        d_start;        /* its first cluster, or 0 */
        uint64_t        d_size;         /* a directory's: its clusters' */
        uint8_t         d_attr;
        uint8_t         d_ntres;
        uint8_t         d_ctenth;
        uint16_t        d_ctime, d_cdate, d_adate, d_mtime, d_mdate;
        uint32_t        d_fc;           /* the chain cache: file cluster */
        uint32_t        d_dc;           /*  d_fc is disk cluster d_dc */
};

#define VTOD(vp)        ((struct dosnode *)(vp)->v_data)
#define DTOV(dp)        ((dp)->d_vnode)

/* A directory entry found, with its name. */
struct dos_found {
        struct dos_dirent fd_de;
        uint32_t        fd_off;         /* the short entry's offset */
        uint32_t        fd_first;       /* the first of its long ones */
        size_t          fd_namelen;
        char            fd_name[DOS_MAXNAMBYTES + 1];   /* UTF-8 */
};

extern const struct vnodeops dosfs_vnodeops;

/* dosfs_vfsops.c */
int dosfs_vget_dir(struct dosmount *, uint32_t, struct dosnode **);
int dosfs_vget(struct dosmount *, struct dosnode *, const struct dos_found *,
    struct dosnode **);
void dosfs_rele_locked(struct dosnode *);
int dosfs_reclaim(struct vnode *, int);
int dosfs_inactive_vp(struct vnode *);
uint64_t dosfs_nodeid(const struct dosmount *, const struct dosnode *,
    const struct dos_found *);
int dosfs_update(struct dosnode *);
void dosfs_rehash(struct dosnode *, uint32_t, uint32_t);
void dosfs_delete(struct dosnode *);
void dosfs_clzero(struct dosmount *, uint32_t);
int dosfs_fsinfo_update(struct dosmount *);

/* dosfs_fat.c */
uint64_t dosfs_clsec(const struct dosmount *, uint32_t);
int dosfs_bread(struct dosmount *, uint32_t, struct buf **);
struct buf *dosfs_getblk(struct dosmount *, uint32_t);
int dosfs_fat_get(struct dosmount *, uint32_t, uint32_t *);
int dosfs_fat_set(struct dosmount *, uint32_t, uint32_t);
int dosfs_is_eoc(const struct dosmount *, uint32_t);
int dosfs_count_free(struct dosmount *);
int dosfs_clalloc(struct dosmount *, uint32_t, uint32_t *);
int dosfs_clfree(struct dosmount *, uint32_t);
int dosfs_bmap(struct dosnode *, uint32_t, uint32_t *);
int dosfs_chainlen(struct dosmount *, uint32_t, uint32_t *);
int dosfs_extend(struct dosnode *, uint32_t, int64_t);
int dosfs_truncate(struct dosnode *, uint64_t);
int dosfs_setclean(struct dosmount *, int);
int dosfs_isclean(struct dosmount *, int *);

/* dosfs_lookup.c */
int dosfs_dirlook(struct dosnode *, const char *, struct dos_found *);
int dosfs_dirnext(struct dosnode *, uint32_t *, struct dos_found *);
int dosfs_direnter(struct dosnode *, const char *, struct dos_dirent *,
    uint32_t *);
int dosfs_dirremove(struct dosnode *, const struct dos_found *);
int dosfs_dirempty(struct dosnode *);
int dosfs_dirinit(struct dosnode *, uint32_t, uint32_t);
int dosfs_dotdot(struct dosmount *, uint32_t, uint32_t *);
int dosfs_setdotdot(struct dosmount *, uint32_t, uint32_t);
int dosfs_entsec(struct dosmount *, uint32_t, uint32_t, uint32_t *,
    uint32_t *);
int dosfs_readdir_uio(struct dosnode *, struct uio *, int *);
int dosfs_namecheck(const char *);

/* dosfs_pages.c */
int dosfs_getpage(struct dosnode *, uint64_t, int, struct page **);
int dosfs_flushpages(struct dosnode *);

/* dosfs_subr.c */
uint32_t dosfs_cluster(const struct dos_dirent *);
void dosfs_setcluster(struct dos_dirent *, uint32_t);
void dosfs_settime(uint64_t, uint16_t *, uint16_t *);
uint64_t dosfs_gettime(uint16_t, uint16_t);
uint64_t dosfs_now(void);
uint16_t dosfs_le16(const uint8_t *);
uint32_t dosfs_le32(const uint8_t *);
void dosfs_setle32(uint8_t *, uint32_t);

#endif /* _FS_DOSFS_DOSFS_H_ */
