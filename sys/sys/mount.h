/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-16
 * SPDX-License-Identifier: MIT
 */

/*
 * mount(2) and umount(2), System V's:
 *
 *   mount(spec, dir, mflag, fstype, dataptr, datalen)
 *   umount(file)
 *
 * mflag must have MS_DATA, so that fstype names the type ("ext2fs",
 * "dosfs", "xfs", "iso9660", "tmpfs", "lofs"). System V's older form uses
 * a type number. spec names a block device for ext2fs, dosfs, xfs or
 * iso9660, a label for tmpfs, or for lofs, the loopback file system, an
 * absolute path to the directory to show again at dir (a bind mount;
 * MS_RDONLY makes that view read-only; ELOOP if dir is the directory or
 * below it). dir must be absolute. dataptr and datalen are ignored but
 * for xfs, which takes either none (datalen 0) or a struct
 * xfs_mount_data (datalen its size), and lofs, which takes none or a
 * struct lofs_mount_data. umount takes the mount point or, for a disk,
 * its block device. Only the superuser may do either.
 */

#ifndef _SYS_MOUNT_H_
#define _SYS_MOUNT_H_

#define MS_RDONLY       0x01    /* read-only */
#define MS_FSS          0x02    /* old: fstype is a number (refused) */
#define MS_DATA         0x04    /* fstype is a name; data follows */
#define MS_NOSUID       0x10    /* exec ignores set-id bits */
#define MS_REMOUNT      0x20    /* (refused: not yet) */

/*
 * xfs's options. A read-only mount refuses a dirty journal unless
 * XFS_MOUNT_RECOVER asks for it to be replayed first, which writes to
 * the device. XFS_MOUNT_WRITER opts into the writer on geometries
 * outside the ordinary read-write profile.
 */
#define XFS_MOUNT_VERSION       1
#define XFS_MOUNT_RECOVER       0x01    /* replay a dirty journal */
#define XFS_MOUNT_WRITER        0x02    /* experimental V4 geometry */

struct xfs_mount_data {
        unsigned int    xmd_version;    /* XFS_MOUNT_VERSION */
        unsigned int    xmd_flags;
};

/*
 * lofs's option: the directory to show is the one open on lmd_fd, and
 * spec (still an absolute path) only names it in the mount table. A
 * program that opened it with a user's permissions shows only what
 * that user could reach, with no window for the path to change between
 * its check and the mount.
 */
#define LOFS_MOUNT_VERSION      1

struct lofs_mount_data {
        unsigned int    lmd_version;    /* LOFS_MOUNT_VERSION */
        int             lmd_fd;
};

#endif /* _SYS_MOUNT_H_ */
