/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * The mount table: mounting, unmounting, the root file system, and
 * crossing mount points. See <sys/vfs.h>.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/cred.h>
#include <sys/dirent.h>
#include <sys/dnlc.h>
#include <sys/errno.h>
#include <sys/flock.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/pathname.h>
#include <sys/proc.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

extern const struct vfsops tmpfs_vfsops;
extern const struct vfsops ext2fs_vfsops;
extern const struct vfsops xfs_vfsops;
extern const struct vfsops dosfs_vfsops;
extern const struct vfsops iso9660_vfsops;
extern const struct vfsops devfs_vfsops;
extern const struct vfsops procfs_vfsops;
extern const struct vfsops lofs_vfsops;

const struct vfssw vfssw[] = {
        { "tmpfs", &tmpfs_vfsops },
        { "ext2fs", &ext2fs_vfsops },
        { "dosfs", &dosfs_vfsops },
        { "devfs", &devfs_vfsops },
        { "proc", &procfs_vfsops },
        { "xfs", &xfs_vfsops },
        { "iso9660", &iso9660_vfsops },
        { "lofs", &lofs_vfsops },
        { NULL, NULL }
};

struct vfs *rootvfs;
static struct mutex vfs_mutex;
static uint64_t vfs_next_fsid = 1;

static int vfs_type(const char *);

static int
vfs_type(const char *name)
{
        for (int i = 0; vfssw[i].vsw_name != NULL; i++) {
                if (strcmp(vfssw[i].vsw_name, name) == 0)
                        return i;
        }
        return -1;
}

/* Write back every mounted file system (sync). */
void
vfs_syncall(void)
{
        mutex_lock(&vfs_mutex);
        for (struct vfs *vfsp = rootvfs; vfsp != NULL; vfsp = vfsp->vfs_next)
                (void)VFS_SYNC(vfsp, kcred);
        mutex_unlock(&vfs_mutex);
}

/*
 * The last write-back before the system stops (uadmin A_SHUTDOWN):
 * with vfs_shutting_down set, each file system also records that it
 * was left clean, as an unmount would, though files are still open.
 */
int vfs_shutting_down;

void
vfs_shutdown(void)
{
        vfs_shutting_down = 1;
        vfs_syncall();
}

void
vfs_init(void)
{
        mutex_init(&vfs_mutex, "vfs");
        dnlc_init();
        reclock_init();
}

/*
 * Find the name dvp gives vp, a directory in it, by reading dvp: an
 * entry with vp's inode number that looks up to vp. 0, with the name in
 * name (MAXNAMELEN bytes), or an error (ENOENT: vp is no longer there).
 */
static int
vfs_name_in(struct vnode *dvp, struct vnode *vp, char *name)
{
        char *buf = kmem_alloc(2048, KM_SLEEP);
        struct vattr va;
        struct iovec iov;
        struct uio uio;
        int eof = 0, error, found = 0;

        va.va_mask = AT_ALL;
        if ((error = VOP_GETATTR(vp, &va, kcred)) != 0)
                goto out;
        uio.uio_offset = 0;
        while (!eof && !found) {
                size_t used, pos = 0;

                iov.iov_base = buf;
                iov.iov_len = 2048;
                uio.uio_iov = &iov;
                uio.uio_iovcnt = 1;
                uio.uio_resid = 2048;
                uio.uio_segflg = UIO_SYSSPACE;
                uio.uio_limit = UIO_NOLIMIT;
                uio.uio_rw = UIO_READ;
                if ((error = VOP_READDIR(dvp, &uio, &eof, kcred)) != 0)
                        goto out;
                used = 2048 - (size_t)uio.uio_resid;
                if (used == 0)
                        break;
                while (pos < used && !found) {
                        struct dirent *d = (struct dirent *)(void *)(buf + pos);
                        struct vnode *cvp;

                        pos += d->d_reclen;
                        if ((uint64_t)d->d_ino != (uint64_t)va.va_nodeid ||
                            strcmp(d->d_name, ".") == 0 ||
                            strcmp(d->d_name, "..") == 0 ||
                            strlen(d->d_name) >= MAXNAMELEN)
                                continue;
                        if (VOP_LOOKUP(dvp, d->d_name, &cvp, kcred) != 0)
                                continue;
                        if (cvp == vp) {
                                memcpy(name, d->d_name, strlen(d->d_name) + 1);
                                found = 1;
                        }
                        VN_RELE(cvp);
                }
        }
        error = found ? 0 : ENOENT;
out:
        kmem_free(buf, 2048);
        return error;
}

/*
 * The path of directory vp from top (a process's root, or rootdir), in
 * buf of size bytes: found by climbing from vp by ".." (and, at a
 * mounted root, to the directory it covers) and finding each
 * directory's name in its parent, all as the kernel, so the directories
 * on the way need not be readable or searchable. 0; ERANGE if it does
 * not fit in size, ENAMETOOLONG if it is longer than MAXPATHLEN, ENOENT
 * if vp has been removed or is not under top.
 */
int
vn_path(struct vnode *vp, struct vnode *top, char *buf, size_t size)
{
        struct vnode *up;
        char *path, *name;
        size_t pos, n;
        int climbs = 0, error = 0;

        path = kmem_alloc(MAXPATHLEN + MAXNAMELEN, KM_SLEEP);
        name = path + MAXPATHLEN;
        pos = MAXPATHLEN - 1;
        path[pos] = '\0';
        VN_HOLD(vp);
        while (vp != top) {
                if (vp == rootdir || ++climbs > MAXPATHLEN / 2) {
                        error = ENOENT;
                        break;
                }
                if ((vp->v_flag & VROOT) != 0) {
                        if ((up = vp->v_vfsp->vfs_vnodecovered) == NULL) {
                                error = ENOENT;
                                break;
                        }
                        VN_HOLD(up);
                        VN_RELE(vp);
                        vp = up;
                        continue;
                }
                if ((error = VOP_LOOKUP(vp, "..", &up, kcred)) != 0)
                        break;
                if (up == vp || vfs_name_in(up, vp, name) != 0) {
                        VN_RELE(up);
                        error = ENOENT;
                        break;
                }
                n = strlen(name);
                if (n + 1 > pos) {
                        VN_RELE(up);
                        error = ENAMETOOLONG;
                        break;
                }
                pos -= n;
                memcpy(path + pos, name, n);
                path[--pos] = '/';
                VN_RELE(vp);
                vp = up;
        }
        VN_RELE(vp);
        if (error == 0) {
                if (pos == MAXPATHLEN - 1)
                        path[--pos] = '/';      /* top itself */
                n = MAXPATHLEN - pos;           /* with its NUL */
                if (n > size)
                        error = ERANGE;
                else
                        memcpy(buf, path + pos, n);
        }
        kmem_free(path, MAXPATHLEN + MAXNAMELEN);
        return error;
}

/*
 * The mount table names mount points from the system's root. A mount
 * made in a chroot(2) gives path from the process's root, so put the
 * path of that root in front (vn_path). Returns a kmem string, or NULL
 * to record path as given: no chroot, or the root's place cannot be
 * found (it was removed, or is deeper than MAXPATHLEN).
 */
static char *
vfs_mntpath(const char *path)
{
        struct proc *p = curproc;
        struct vnode *vp;
        char *buf, *full = NULL;
        size_t n, plen = strlen(path);

        if (p == NULL)
                return NULL;
        mutex_lock(&p->p_lock);
        vp = p->p_rdir;
        if (vp != NULL)
                VN_HOLD(vp);
        mutex_unlock(&p->p_lock);
        if (vp == NULL)
                return NULL;
        buf = kmem_alloc(MAXPATHLEN, KM_SLEEP);
        if (vn_path(vp, rootdir, buf, MAXPATHLEN) == 0) {
                /* The root's path; "" for rootdir itself. */
                n = strcmp(buf, "/") == 0 ? 0 : strlen(buf);
                if (n + plen + 1 <= MAXPATHLEN) {
                        if (n > 0 && strcmp(path, "/") == 0)
                                plen = 0;       /* the root itself */
                        full = kmem_alloc(n + plen + 1, KM_SLEEP);
                        memcpy(full, buf, n);
                        memcpy(full + n, path, plen + 1);
                }
        }
        VN_RELE(vp);
        kmem_free(buf, MAXPATHLEN);
        return full;
}

/*
 * Record a new mount for the mount table: where, when, and, unless the
 * file system named its device in vfs_special, its type.
 */
static void
vfs_note(struct vfs *vfsp, const char *path)
{
        struct timespec ts;
        size_t len = strlen(path) + 1;

        if (vfsp->vfs_special[0] == '\0')
                snprintf(vfsp->vfs_special, sizeof(vfsp->vfs_special), "%s",
                    vfssw[vfsp->vfs_fstype].vsw_name);
        vfsp->vfs_mntpt = kmem_alloc(len, KM_SLEEP);
        memcpy(vfsp->vfs_mntpt, path, len);
        gethrestime(&ts);
        vfsp->vfs_mtime = ts.tv_sec;
}

int
vfs_claim_device(struct vfs *vfsp, struct blkdev *bd)
{
        int error = blkdev_claim(bd, BLKDEV_IN_USE);

        if (error == 0)
                vfsp->vfs_blkdev = bd;
        return error;
}

static void
vfs_drop_device(struct vfs *vfsp)
{
        if (vfsp->vfs_blkdev != NULL) {
                blkdev_unclaim(vfsp->vfs_blkdev, BLKDEV_IN_USE);
                vfsp->vfs_blkdev = NULL;
        }
}

/* Make a file system of type fstype the root, and set rootdir. */
int
vfs_mountroot(const char *fstype, const void *data)
{
        int t = vfs_type(fstype);
        struct vfs *vfsp;
        int error;

        if (t < 0)
                return ENODEV;
        vfsp = kmem_zalloc(sizeof(*vfsp), KM_SLEEP);
        vfsp->vfs_op = vfssw[t].vsw_vfsops;
        vfsp->vfs_fstype = t;
        vfsp->vfs_fsid = vfs_next_fsid++;
        if ((error = VFS_MOUNT(vfsp, data, kcred)) == 0 &&
            (error = VFS_ROOT(vfsp, &rootdir)) != 0)
                (void)VFS_UNMOUNT(vfsp, kcred);
        if (error != 0) {
                vfs_drop_device(vfsp);
                kmem_free(vfsp, sizeof(*vfsp));
                return error;
        }
        vfs_note(vfsp, "/");
        rootvfs = vfsp;
        printf("vfs: root is %s\n", fstype);
        return 0;
}

/* Mount a file system of type fstype on the directory path. */
int
vfs_mount(const char *fstype, const char *path, const void *data)
{
        return vfs_mount_named(fstype, path, data, NULL, 0);
}

/*
 * The same, with special the name the mount table gives it if the file
 * system names no device of its own (mount(2) passes what it was given,
 * "swap" for a tmpfs, as System V records it), and vflag the VFS_NOSUID
 * a mount may ask for (MS_NOSUID).
 */
int
vfs_mount_named(const char *fstype, const char *path, const void *data,
    const char *special, uint32_t vflag)
{
        int t = vfs_type(fstype);
        struct vnode *vp;
        struct vfs *vfsp;
        char *full;
        int error;

        if (t < 0)
                return ENODEV;
        if ((error = lookupname(path, FOLLOW, &vp)) != 0)
                return error;
        if (vp->v_type != VDIR) {
                VN_RELE(vp);
                return ENOTDIR;
        }
        full = vfs_mntpath(path);       /* before vfs_mutex: it reads */

        mutex_lock(&vfs_mutex);
        /*
         * Lookup crosses mount points, so a path already mounted on
         * names the mounted root; as in System V, mounting over a root
         * is refused.
         */
        if (vp->v_vfsmountedhere != NULL || (vp->v_flag & VROOT) != 0) {
                mutex_unlock(&vfs_mutex);
                VN_RELE(vp);
                if (full != NULL)
                        kmem_free(full, strlen(full) + 1);
                return EBUSY;
        }
        vfsp = kmem_zalloc(sizeof(*vfsp), KM_SLEEP);
        vfsp->vfs_op = vfssw[t].vsw_vfsops;
        vfsp->vfs_fstype = t;
        vfsp->vfs_fsid = vfs_next_fsid++;
        vfsp->vfs_vnodecovered = vp;    /* keeps our reference, if mounted */
        if ((error = VFS_MOUNT(vfsp, data, kcred)) != 0) {
                vfs_drop_device(vfsp);
                mutex_unlock(&vfs_mutex);
                kmem_free(vfsp, sizeof(*vfsp));
                VN_RELE(vp);
                if (full != NULL)
                        kmem_free(full, strlen(full) + 1);
                return error;
        }
        vfsp->vfs_flag |= vflag & VFS_NOSUID;
        if (special != NULL && vfsp->vfs_special[0] == '\0')
                snprintf(vfsp->vfs_special, sizeof(vfsp->vfs_special), "%s",
                    special);
        vfs_note(vfsp, full != NULL ? full : path);
        if (full != NULL)
                kmem_free(full, strlen(full) + 1);
        vfsp->vfs_next = rootvfs->vfs_next;
        rootvfs->vfs_next = vfsp;
        vp->v_vfsmountedhere = vfsp;
        mutex_unlock(&vfs_mutex);
        /* Cached names below the covered directory are now hidden. */
        dnlc_purge_vp(vp);
        return 0;
}

/*
 * Unmount the file system whose root path names. EBUSY if it is the
 * root, has something mounted inside it, is shown by a loopback mount
 * (vfs_under), or has vnodes in use.
 */
int
vfs_unmount(const char *path)
{
        struct vnode *vp, *covered;
        struct vfs *vfsp, **link;
        int error;

        if ((error = lookupname(path, FOLLOW, &vp)) != 0)
                return error;
        if ((vp->v_flag & VROOT) == 0) {
                VN_RELE(vp);
                return EINVAL;
        }
        vfsp = vp->v_vfsp;
        VN_RELE(vp);
        if (vfsp == rootvfs)
                return EBUSY;

        mutex_lock(&vfs_mutex);
        for (struct vfs *v = rootvfs; v != NULL; v = v->vfs_next) {
                if ((v->vfs_vnodecovered != NULL &&
                    v->vfs_vnodecovered->v_vfsp == vfsp) ||
                    v->vfs_under == vfsp) {
                        mutex_unlock(&vfs_mutex);
                        return EBUSY;
                }
        }
        /*
         * Write back the file system's pages and reclaim its cached
         * vnodes, so that only vnodes in use remain for the file system
         * to find. A vnode that bdflush holds for a moment while writing
         * it back makes the unmount fail once, so try for a while.
         */
        dnlc_purge_vfsp(vfsp);
        for (int tries = 0;; tries++) {
                vn_flush_vfs(vfsp);
                vn_purge_vfs(vfsp);
                if ((error = VFS_UNMOUNT(vfsp, kcred)) == 0)
                        break;
                if (error != EBUSY || tries == 20) {
                        mutex_unlock(&vfs_mutex);
                        return error;
                }
                delay(1);
        }
        for (link = &rootvfs->vfs_next; *link != NULL;
            link = &(*link)->vfs_next) {
                if (*link == vfsp) {
                        *link = vfsp->vfs_next;
                        break;
                }
        }
        covered = vfsp->vfs_vnodecovered;
        covered->v_vfsmountedhere = NULL;
        vfs_drop_device(vfsp);
        mutex_unlock(&vfs_mutex);
        VN_RELE(covered);
        if (vfsp->vfs_resource != NULL)
                kmem_free(vfsp->vfs_resource, strlen(vfsp->vfs_resource) + 1);
        kmem_free(vfsp->vfs_mntpt, strlen(vfsp->vfs_mntpt) + 1);
        kmem_free(vfsp, sizeof(*vfsp));
        return 0;
}

/*
 * The mount point of the file system on the disk named dev ("vd1"), in
 * buf; ENXIO (System V's answer) if it is not mounted.
 */
int
vfs_mntpt_of(const char *dev, char *buf, size_t len)
{
        char special[VFS_SPECSZ];
        int error = ENXIO;

        snprintf(special, sizeof(special), "/dev/%s", dev);
        mutex_lock(&vfs_mutex);
        for (struct vfs *vfsp = rootvfs; vfsp != NULL;
            vfsp = vfsp->vfs_next) {
                if (strcmp(vfsp->vfs_special, special) == 0) {
                        if (strlen(vfsp->vfs_mntpt) < len) {
                                memcpy(buf, vfsp->vfs_mntpt,
                                    strlen(vfsp->vfs_mntpt) + 1);
                                error = 0;
                        } else {
                                error = ENAMETOOLONG;
                        }
                        break;
                }
        }
        mutex_unlock(&vfs_mutex);
        return error;
}

/*
 * While *vpp has a file system mounted on it, replace it by that file
 * system's root. Holds vfs_mutex across each step so an unmount cannot
 * slip in between reading v_vfsmountedhere and taking the root.
 */
int
vfs_traverse(struct vnode **vpp)
{
        while ((*vpp)->v_vfsmountedhere != NULL) {
                struct vnode *root;
                int error;

                mutex_lock(&vfs_mutex);
                if ((*vpp)->v_vfsmountedhere == NULL) {
                        mutex_unlock(&vfs_mutex);
                        break;
                }
                error = VFS_ROOT((*vpp)->v_vfsmountedhere, &root);
                mutex_unlock(&vfs_mutex);
                if (error != 0)
                        return error;
                VN_RELE(*vpp);
                *vpp = root;
        }
        return 0;
}

int
vfs_statvfs_path(const char *path, struct statvfs *sp)
{
        struct vnode *vp;
        int error;

        if ((error = lookupname(path, FOLLOW, &vp)) != 0)
                return error;
        error = vfs_statvfs(vp->v_vfsp, sp);
        VN_RELE(vp);
        return error;
}

/* A file system's statistics, with the flags the generic layer keeps. */
int
vfs_statvfs(struct vfs *vfsp, struct statvfs *sp)
{
        int error;

        if ((error = VFS_STATVFS(vfsp, sp)) != 0)
                return error;
        if ((vfsp->vfs_flag & VFS_RDONLY) != 0)
                sp->f_flag |= ST_RDONLY;
        return 0;
}

/*
 * The mount table as text, System V's /etc/mnttab: a line per mounted
 * file system, root first, of special, mount point, type, options and
 * the time it was mounted, separated by tabs. Up to len bytes go into
 * buf; returns the length of the whole table.
 */
#define MNTTAB_LINESZ   (2 * MAXPATHLEN + FSTYPSZ + 48)

size_t
vfs_mnttab(char *buf, size_t len)
{
        char *line = kmem_alloc(MNTTAB_LINESZ, KM_SLEEP);
        size_t n = 0;

        mutex_lock(&vfs_mutex);
        for (struct vfs *vfsp = rootvfs; vfsp != NULL;
            vfsp = vfsp->vfs_next) {
                int k;

                k = snprintf(line, MNTTAB_LINESZ, "%s\t%s\t%s\t%s%s\t%jd\n",
                    vfsp->vfs_resource != NULL ? vfsp->vfs_resource :
                    vfsp->vfs_special, vfsp->vfs_mntpt,
                    vfssw[vfsp->vfs_fstype].vsw_name,
                    (vfsp->vfs_flag & VFS_RDONLY) != 0 ? "ro" : "rw",
                    (vfsp->vfs_flag & VFS_NOSUID) != 0 ? ",nosuid" : "",
                    (intmax_t)vfsp->vfs_mtime);
                if (k < 0)
                        continue;
                if ((size_t)k >= MNTTAB_LINESZ)
                        k = MNTTAB_LINESZ - 1;
                if (n < len)
                        memcpy(buf + n, line,
                            (size_t)k < len - n ? (size_t)k : len - n);
                n += (size_t)k;
        }
        mutex_unlock(&vfs_mutex);
        kmem_free(line, MNTTAB_LINESZ);
        return n;
}
