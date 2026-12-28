/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-14
 * SPDX-License-Identifier: MIT
 */

/*
 * devfs: the device names, mounted on /dev, until there are device
 * special files on disk. A fixed directory:
 *
 *   console    the console terminal (kern_cons.c)
 *   null       reads end of file, takes every write
 *   zero       reads zeros, takes every write
 *   tty        opens the caller's controlling terminal (ENXIO if none)
 *   ptmx       opens the master of a new pseudo-terminal (kern/tty_pty.c)
 *   pts/       pts/N: each pseudo-terminal slave whose master is open
 *   input/     input/eventN: each keyboard and pointing device, as an
 *              input event device (dev/input/evdev.c)
 *      audio/N an audio device's ring, for its one owner (dev/audio)
 *   mnttab     the mount table, as text (vfs_mnttab); /etc/mnttab links
 *              here, as Solaris makes the table the kernel's
 *   vd0, ...   each disk (blkdev), a block device that mount(2) is given;
 *              it cannot be read or written through yet
 *
 * Its vnodes are private and static but for the console's and the
 * slaves', which belong to their drivers, so it is mounted once.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/cons.h>
#include <sys/cred.h>
#include <sys/dirent.h>
#include <sys/dnlc.h>
#include <sys/errno.h>
#include <sys/evdev.h>
#include <dev/audio/audio.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/mkdev.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/pty.h>
#include <sys/random.h>
#include <sys/specvn.h>
#include <sys/strsubr.h>
#include <sys/systm.h>
#include <sys/trace.h>
#include <sys/uether.h>
#include <sys/tty.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include <machine/atomic.h>

#include <vm/seg_dev.h>

#include "dev/pci/pcivar.h"

enum { DV_ROOT, DV_PTS, DV_NULL, DV_ZERO, DV_TTY, DV_PTMX, DV_MNTTAB,
    DV_RANDOM, DV_URANDOM, DV_MSGBUF, DV_TRACE, DV_PCI, DV_UE0, DV_UE1,
    DV_UE2, DV_UE3, DV_INPUT, DV_SHM, DV_AUDIO, DV_N };

/* /dev/pci's nodes: a PCI function each (dev/pci/pci_user.c). */
#define DV_MAXPCI       256
static struct specattr dv_pciattr[DV_MAXPCI];
static struct vnode dv_pcivn[DV_MAXPCI];
static unsigned int dv_npci;
static void pci_node_name(unsigned int, char *, size_t);

/* /dev/input's nodes: an input event device each (dev/input/evdev.c). */
static struct specattr dv_inattr[EVDEV_MAX];
static struct vnode dv_invn[EVDEV_MAX];

/* /dev/audio's nodes: an audio device each (dev/audio/audio.c). */
static struct specattr dv_auattr[AUDIO_MAX];
static struct vnode dv_auvn[AUDIO_MAX];

/* Drivers' terminals, at the root by their names (kern/tty_dev.c). */
static struct specattr dv_ttyattr[TTYDEV_MAX];
static struct vnode dv_ttyvn[TTYDEV_MAX];
static const struct vnodeops devfs_ttyops;

static struct specattr dv_attr[DV_N];
static struct vnode dv_vn[DV_N];
/* The disks' nodes, made when devfs is mounted, after the disks are found. */
static struct specattr dv_blkattr[BLKDEV_MAX];
static struct vnode dv_blkvn[BLKDEV_MAX];
static int dv_nblk;

/* A clone node for each STREAMS device (strdevsw), made at mount. */
static struct specattr dv_strattr[STRDEV_MAX];
static struct vnode dv_strvn[STRDEV_MAX];
static volatile int dv_nstr;
static struct mutex dv_strlock;         /* nodes made after the mount */
static struct vfs *devfs_vfs;
static struct mutex dv_tracelock;       /* dv_traceopens */
static unsigned int dv_traceopens;      /* /dev/trace's opens */

static const struct vnodeops devfs_dirops, devfs_memops, devfs_cloneops,
    devfs_mntops, devfs_blkops, devfs_msgops, devfs_traceops, devfs_pciops,
    devfs_ueops, devfs_inops, devfs_auops;

/* The root's names, in order; NULL: the console's own vnode. */
static const struct {
        const char      *name;
        int             node;           /* -1: the console */
} devfs_names[] = {
        { "console", -1 },
        { "null", DV_NULL },
        { "zero", DV_ZERO },
        { "random", DV_RANDOM },
        { "urandom", DV_URANDOM },
        { "tty", DV_TTY },
        { "ptmx", DV_PTMX },
        { "mnttab", DV_MNTTAB },
        { "msgbuf", DV_MSGBUF },
        { "trace", DV_TRACE },
        { "pts", DV_PTS },
        { "pci", DV_PCI },
        { "uether0", DV_UE0 },
        { "uether1", DV_UE1 },
        { "uether2", DV_UE2 },
        { "uether3", DV_UE3 },
        { "input", DV_INPUT },
        { "shm", DV_SHM },              /* a tmpfs goes over it */
        { "audio", DV_AUDIO },
};
#define NNAMES  (sizeof(devfs_names) / sizeof(devfs_names[0]))

static int
devfs_mount(struct vfs *vfsp, const void *data __unused,
    struct cred *cr __unused)
{
        static const struct {
                enum vtype      type;
                mode_t          mode;
                dev_t           rdev;
                const struct vnodeops *ops;
        } setup[DV_N] = {
                [DV_ROOT] = { VDIR, 0755, 0, &devfs_dirops },
                [DV_PTS] = { VDIR, 0755, 0, &devfs_dirops },
                [DV_PCI] = { VDIR, 0755, 0, &devfs_dirops },
                [DV_INPUT] = { VDIR, 0755, 0, &devfs_dirops },
                [DV_SHM] = { VDIR, 0755, 0, &devfs_dirops },
                [DV_AUDIO] = { VDIR, 0755, 0, &devfs_dirops },
                [DV_NULL] = { VCHR, 0666, makedev(DEV_MEM_MAJOR, 0),
                    &devfs_memops },
                [DV_ZERO] = { VCHR, 0666, makedev(DEV_MEM_MAJOR, 1),
                    &devfs_memops },
                [DV_RANDOM] = { VCHR, 0666, makedev(DEV_MEM_MAJOR, 8),
                    &devfs_memops },
                [DV_URANDOM] = { VCHR, 0666, makedev(DEV_MEM_MAJOR, 9),
                    &devfs_memops },
                [DV_TTY] = { VCHR, 0666, makedev(DEV_TTY_MAJOR, 0),
                    &devfs_cloneops },
                [DV_PTMX] = { VCHR, 0666, makedev(DEV_PTM_MAJOR, 0xffff),
                    &devfs_cloneops },
                [DV_MNTTAB] = { VREG, 0444, 0, &devfs_mntops },
                [DV_MSGBUF] = { VREG, 0444, 0, &devfs_msgops },
                [DV_TRACE] = { VREG, 0666, 0, &devfs_traceops },
                [DV_UE0] = { VCHR, 0600, makedev(DEV_UETHER_MAJOR, 0),
                    &devfs_ueops },
                [DV_UE1] = { VCHR, 0600, makedev(DEV_UETHER_MAJOR, 1),
                    &devfs_ueops },
                [DV_UE2] = { VCHR, 0600, makedev(DEV_UETHER_MAJOR, 2),
                    &devfs_ueops },
                [DV_UE3] = { VCHR, 0600, makedev(DEV_UETHER_MAJOR, 3),
                    &devfs_ueops },
        };

        if (devfs_vfs != NULL)
                return EBUSY;
        devfs_vfs = vfsp;
        mutex_init(&dv_tracelock, "devtrace");
        mutex_init(&dv_strlock, "devstr");
        for (int i = 0; i < DV_N; i++) {
                specattr_init(&dv_attr[i], setup[i].mode, 0, 0,
                    setup[i].rdev);
                vn_init(&dv_vn[i], vfsp, setup[i].type, setup[i].ops,
                    &dv_attr[i]);
                VN_HOLD(&dv_vn[i]);     /* never released */
        }
        for (dv_nblk = 0; dv_nblk < BLKDEV_MAX; dv_nblk++) {
                struct blkdev *bd = blkdev_index(dv_nblk);

                if (bd == NULL)
                        break;
                specattr_init(&dv_blkattr[dv_nblk], 0600, 0, 0,
                    makedev(DEV_BLK_MAJOR, (uint32_t)dv_nblk));
                vn_init(&dv_blkvn[dv_nblk], vfsp, VBLK, &devfs_blkops,
                    &dv_blkattr[dv_nblk]);
                VN_HOLD(&dv_blkvn[dv_nblk]);   /* never released */
        }
        for (dv_nstr = 0; dv_nstr < nstrdev; dv_nstr++) {
                struct strdev *sd = &strdevsw[dv_nstr];

                specattr_init(&dv_strattr[dv_nstr], sd->d_mode, 0, 0,
                    makedev(sd->d_major, sd->d_unit << 24));
                vn_init(&dv_strvn[dv_nstr], vfsp, VCHR, &devfs_cloneops,
                    &dv_strattr[dv_nstr]);
                VN_HOLD(&dv_strvn[dv_nstr]);   /* never released */
        }
        for (dv_npci = 0; dv_npci < pci_ndevices() && dv_npci < DV_MAXPCI;
            dv_npci++) {
                specattr_init(&dv_pciattr[dv_npci], 0600, 0, 0,
                    makedev(DEV_PCI_MAJOR, dv_npci));
                vn_init(&dv_pcivn[dv_npci], vfsp, VCHR, &devfs_pciops,
                    &dv_pciattr[dv_npci]);
                VN_HOLD(&dv_pcivn[dv_npci]);   /* never released */
        }
        for (unsigned int i = 0; i < EVDEV_MAX; i++) {
                specattr_init(&dv_inattr[i], 0600, 0, 0,
                    makedev(DEV_INPUT_MAJOR, i));
                vn_init(&dv_invn[i], vfsp, VCHR, &devfs_inops,
                    &dv_inattr[i]);
                VN_HOLD(&dv_invn[i]);           /* never released */
        }
        for (unsigned int i = 0; i < AUDIO_MAX; i++) {
                specattr_init(&dv_auattr[i], 0600, 0, 0,
                    makedev(DEV_AUDIO_MAJOR, i));
                vn_init(&dv_auvn[i], vfsp, VCHR, &devfs_auops,
                    &dv_auattr[i]);
                VN_HOLD(&dv_auvn[i]);           /* never released */
        }
        for (unsigned int i = 0; i < TTYDEV_MAX; i++) {
                specattr_init(&dv_ttyattr[i], 0600, 0, 0,
                    makedev(DEV_TTYDEV_MAJOR, i));
                vn_init(&dv_ttyvn[i], vfsp, VCHR, &devfs_ttyops,
                    &dv_ttyattr[i]);
                VN_HOLD(&dv_ttyvn[i]);          /* never released */
        }
        dv_vn[DV_ROOT].v_flag |= VROOT;
        pty_setvfs(vfsp);
        vfsp->vfs_bsize = PAGESIZE;
        return 0;
}

static int
devfs_unmount(struct vfs *vfsp __unused, struct cred *cr __unused)
{
        return EBUSY;
}

static int
devfs_root(struct vfs *vfsp __unused, struct vnode **vpp)
{
        *vpp = &dv_vn[DV_ROOT];
        VN_HOLD(*vpp);
        return 0;
}

static int
devfs_statvfs(struct vfs *vfsp, struct statvfs *sp)
{
        memset(sp, 0, sizeof(*sp));
        sp->f_bsize = sp->f_frsize = PAGESIZE;
        sp->f_fsid = vfsp->vfs_fsid;
        memcpy(sp->f_basetype, "devfs", 6);
        sp->f_namemax = MAXNAMELEN - 1;
        return 0;
}

static int
devfs_sync(struct vfs *vfsp __unused, struct cred *cr __unused)
{
        return 0;
}

const struct vfsops devfs_vfsops = {
        devfs_mount, devfs_unmount, devfs_root, devfs_statvfs, devfs_sync
};

/* --- The directories. --- */

static int
devfs_open(struct vnode **vpp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
devfs_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
devfs_dirrw(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return EISDIR;
}

static int
devfs_lookup(struct vnode *dvp, const char *nm, struct vnode **vpp,
    struct cred *cr __unused)
{
        if (strcmp(nm, ".") == 0) {
                *vpp = dvp;
                VN_HOLD(dvp);
                return 0;
        }
        if (dvp == &dv_vn[DV_PTS]) {
                unsigned int n = 0;

                if (strcmp(nm, "..") == 0) {
                        *vpp = &dv_vn[DV_ROOT];
                        VN_HOLD(*vpp);
                        return 0;
                }
                for (const char *c = nm; *c != '\0'; c++) {
                        if (*c < '0' || *c > '9' || n > PTY_MAX ||
                            (c == nm && *c == '0' && c[1] != '\0'))
                                return ENOENT;
                        n = n * 10 + (unsigned int)(*c - '0');
                }
                return pty_lookup(n, vpp);
        }
        if (dvp == &dv_vn[DV_SHM]) {
                if (strcmp(nm, "..") != 0)
                        return ENOENT;          /* empty, until mounted on */
                *vpp = &dv_vn[DV_ROOT];
                VN_HOLD(*vpp);
                return 0;
        }
        if (dvp == &dv_vn[DV_INPUT]) {
                unsigned int n = 0;

                if (strcmp(nm, "..") == 0) {
                        *vpp = &dv_vn[DV_ROOT];
                        VN_HOLD(*vpp);
                        return 0;
                }
                if (strncmp(nm, "event", 5) != 0 || nm[5] == '\0' ||
                    (nm[5] == '0' && nm[6] != '\0'))
                        return ENOENT;
                for (const char *c = nm + 5; *c != '\0'; c++) {
                        if (*c < '0' || *c > '9' || n >= EVDEV_MAX)
                                return ENOENT;
                        n = n * 10 + (unsigned int)(*c - '0');
                }
                if (n >= EVDEV_MAX || evdev_unit(n) == NULL)
                        return ENOENT;
                *vpp = &dv_invn[n];
                VN_HOLD(*vpp);
                return 0;
        }
        if (dvp == &dv_vn[DV_AUDIO]) {
                if (strcmp(nm, "..") == 0) {
                        *vpp = &dv_vn[DV_ROOT];
                        VN_HOLD(*vpp);
                        return 0;
                }
                if (nm[0] < '0' || nm[0] >= '0' + AUDIO_MAX || nm[1] != '\0' ||
                    audio_unit((unsigned int)(nm[0] - '0')) == NULL)
                        return ENOENT;
                *vpp = &dv_auvn[nm[0] - '0'];
                VN_HOLD(*vpp);
                return 0;
        }
        if (dvp == &dv_vn[DV_PCI]) {
                char name[16];

                if (strcmp(nm, "..") == 0) {
                        *vpp = &dv_vn[DV_ROOT];
                        VN_HOLD(*vpp);
                        return 0;
                }
                for (unsigned int i = 0; i < dv_npci; i++) {
                        pci_node_name(i, name, sizeof(name));
                        if (strcmp(nm, name) == 0) {
                                *vpp = &dv_pcivn[i];
                                VN_HOLD(*vpp);
                                return 0;
                        }
                }
                return ENOENT;
        }
        for (size_t i = 0; i < NNAMES; i++) {
                if (strcmp(nm, devfs_names[i].name) != 0)
                        continue;
                *vpp = devfs_names[i].node < 0 ? cons_vnode() :
                    &dv_vn[devfs_names[i].node];
                if (devfs_names[i].node >= 0)
                        VN_HOLD(*vpp);
                return 0;
        }
        for (int i = 0; i < dv_nblk; i++) {
                if (strcmp(nm, blkdev_index(i)->bd_name) == 0) {
                        *vpp = &dv_blkvn[i];
                        VN_HOLD(*vpp);
                        return 0;
                }
        }
        for (int i = 0; i < dv_nstr; i++) {
                if (!strdevsw[i].d_gone &&
                    strcmp(nm, strdevsw[i].d_name) == 0) {
                        *vpp = &dv_strvn[i];
                        VN_HOLD(*vpp);
                        return 0;
                }
        }
        if (dvp == &dv_vn[DV_ROOT]) {
                for (unsigned int i = 0; i < TTYDEV_MAX; i++) {
                        char name[TTYDEV_NAMELEN];

                        if (ttydev_unit(i, name) != NULL &&
                            strcmp(nm, name) == 0) {
                                *vpp = &dv_ttyvn[i];
                                VN_HOLD(*vpp);
                                return 0;
                        }
                }
        }
        return ENOENT;
}

/* Put one record at position idx; 0, or -1 if it does not fit. */
static int
devfs_dirent(struct uio *uio, off_t idx, ino_t ino, const char *name,
    int *errorp)
{
        char rec[DIRENT_RECLEN(MAXNAMELEN)];
        struct dirent *d = (struct dirent *)(void *)rec;
        size_t len = strlen(name), reclen = DIRENT_RECLEN(len);

        if ((ssize_t)reclen > uio->uio_resid)
                return -1;
        memset(rec, 0, reclen);
        d->d_ino = ino;
        d->d_off = idx + 1;
        d->d_reclen = (uint16_t)reclen;
        memcpy(d->d_name, name, len + 1);
        if ((*errorp = uiomove(rec, reclen, UIO_READ, uio)) != 0)
                return -1;
        uio->uio_offset = idx + 1;
        return 0;
}

/*
 * Positions: 0 ".", 1 "..", then the root's names, or in pts the slave
 * of index position - 2 if its master is open.
 */
static int
devfs_readdir(struct vnode *vp, struct uio *uio, int *eofp,
    struct cred *cr __unused)
{
        const struct specattr *sa = vp->v_data;
        int error = 0;

        *eofp = 0;
        for (off_t idx = uio->uio_offset; error == 0; idx++) {
                char name[16];
                ino_t ino;
                unsigned int n;

                if (idx == 0) {
                        snprintf(name, sizeof(name), ".");
                        ino = sa->sa_ino;
                } else if (idx == 1) {
                        snprintf(name, sizeof(name), "..");
                        ino = dv_attr[DV_ROOT].sa_ino;
                } else if (vp == &dv_vn[DV_ROOT]) {
                        size_t k = (size_t)(idx - 2);

                        const size_t ttys = NNAMES + (size_t)dv_nblk +
                            (size_t)dv_nstr;

                        if (k >= ttys + TTYDEV_MAX) {
                                *eofp = 1;
                                break;
                        }
                        if (k >= ttys) {
                                char tname[TTYDEV_NAMELEN];

                                k -= ttys;
                                if (ttydev_unit((unsigned int)k, tname) ==
                                    NULL)
                                        continue;       /* a free unit */
                                snprintf(name, sizeof(name), "%s", tname);
                                ino = dv_ttyattr[k].sa_ino;
                        } else if (k >= NNAMES + (size_t)dv_nblk) {
                                k -= NNAMES + (size_t)dv_nblk;
                                if (strdevsw[k].d_gone)
                                        continue;       /* unregistered */
                                snprintf(name, sizeof(name), "%s",
                                    strdevsw[k].d_name);
                                ino = dv_strattr[k].sa_ino;
                        } else if (k >= NNAMES) {
                                k -= NNAMES;
                                snprintf(name, sizeof(name), "%s",
                                    blkdev_index((int)k)->bd_name);
                                ino = dv_blkattr[k].sa_ino;
                        } else {
                                snprintf(name, sizeof(name), "%s",
                                    devfs_names[k].name);
                                ino = devfs_names[k].node < 0 ? 1 :
                                    dv_attr[devfs_names[k].node].sa_ino;
                        }
                } else if (vp == &dv_vn[DV_SHM]) {
                        *eofp = 1;
                        break;
                } else if (vp == &dv_vn[DV_INPUT]) {
                        if (idx - 2 >= EVDEV_MAX) {
                                *eofp = 1;
                                break;
                        }
                        if (evdev_unit((unsigned int)(idx - 2)) == NULL)
                                continue;       /* a free unit */
                        snprintf(name, sizeof(name), "event%u",
                            (unsigned int)(idx - 2));
                        ino = dv_inattr[idx - 2].sa_ino;
                } else if (vp == &dv_vn[DV_AUDIO]) {
                        if (idx - 2 >= AUDIO_MAX) {
                                *eofp = 1;
                                break;
                        }
                        if (audio_unit((unsigned int)(idx - 2)) == NULL)
                                continue;       /* a free unit */
                        snprintf(name, sizeof(name), "%u",
                            (unsigned int)(idx - 2));
                        ino = dv_auattr[idx - 2].sa_ino;
                } else if (vp == &dv_vn[DV_PCI]) {
                        if ((size_t)(idx - 2) >= dv_npci) {
                                *eofp = 1;
                                break;
                        }
                        pci_node_name((unsigned int)(idx - 2), name,
                            sizeof(name));
                        ino = dv_pciattr[idx - 2].sa_ino;
                } else {
                        if (pty_next((unsigned int)(idx - 2), &n) != 0) {
                                *eofp = 1;
                                break;
                        }
                        idx = (off_t)n + 2;
                        snprintf(name, sizeof(name), "%u", n);
                        ino = 1000 + n;
                }
                if (devfs_dirent(uio, idx, ino, name, &error) != 0)
                        break;
        }
        return error;
}

static int
devfs_inactive(struct vnode *vp, struct cred *cr __unused)
{
        vn_inactive_done(vp);
        return VN_INACTIVE_CACHE;
}

static const struct vnodeops devfs_dirops = {
        devfs_open, devfs_close, devfs_dirrw, devfs_dirrw, spec_getattr,
        spec_setattr, spec_access, devfs_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, devfs_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL, NULL
};

/* --- null, zero, random and urandom (kern/kern_random.c). --- */

static int
mem_read(struct vnode *vp, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        static const char zeros[512];
        int error = 0;

        if (vp == &dv_vn[DV_NULL])
                return 0;
        if (vp == &dv_vn[DV_RANDOM] || vp == &dv_vn[DV_URANDOM])
                return rnd_read(uio);
        while (uio->uio_resid > 0 && error == 0) {
                size_t n = uio->uio_resid < (ssize_t)sizeof(zeros) ?
                    (size_t)uio->uio_resid : sizeof(zeros);

                error = uiomove((void *)(uintptr_t)zeros, n, UIO_READ, uio);
        }
        return error;
}

static int
mem_write(struct vnode *vp, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        if (vp == &dv_vn[DV_RANDOM] || vp == &dv_vn[DV_URANDOM])
                return rnd_write(uio);
        uio->uio_offset += uio->uio_resid;
        while (uio->uio_iovcnt > 0) {
                uio->uio_iov->iov_base = (char *)uio->uio_iov->iov_base +
                    uio->uio_iov->iov_len;
                uio->uio_iov->iov_len = 0;
                uio->uio_iov++;
                uio->uio_iovcnt--;
        }
        uio->uio_resid = 0;
        return 0;
}

static const struct vnodeops devfs_memops = {
        devfs_open, devfs_close, mem_read, mem_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL, NULL
};

/* --- tty and ptmx: an open makes the file another vnode's. --- */

static int
clone_open(struct vnode **vpp, int flags, struct cred *cr)
{
        struct vnode *vp;

        if (*vpp == &dv_vn[DV_PTMX])
                return ptm_clone(vpp, flags, cr);
        if (*vpp >= &dv_strvn[0] && *vpp < &dv_strvn[dv_nstr]) {
                struct strdev *sd = &strdevsw[*vpp - &dv_strvn[0]];

                if (sd->d_gone)
                        return ENXIO;   /* unregistered since its lookup */
                return str_clone(sd, vpp, flags, cr);
        }
        /* /dev/tty: the session's terminal, opened in its own right. */
        if ((vp = tty_ctty_vnode(curproc->p_sid)) == NULL)
                return ENXIO;
        VN_RELE(*vpp);
        *vpp = vp;
        return VOP_OPEN(vpp, flags, cr);
}

static int
clone_rw(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return ENXIO;           /* never open as itself */
}

static const struct vnodeops devfs_cloneops = {
        clone_open, devfs_close, clone_rw, clone_rw, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL, NULL
};

/*
 * A STREAMS device registered after the mount (kern/str_conf.c): its
 * node made, or, for an entry it takes over, brought up to date. The
 * node is ready before dv_nstr counts it.
 */
void
devfs_strdev_added(int i)
{
        struct strdev *sd = &strdevsw[i];

        if (devfs_vfs == NULL)
                return;                 /* the mount makes them all */
        mutex_lock(&dv_strlock);
        if (i < dv_nstr) {
                dv_strattr[i].sa_mode = sd->d_mode;
                dv_strattr[i].sa_rdev = makedev(sd->d_major,
                    sd->d_unit << 24);
        } else {
                for (; dv_nstr <= i; dv_nstr++) {
                        struct strdev *n = &strdevsw[dv_nstr];

                        specattr_init(&dv_strattr[dv_nstr], n->d_mode, 0, 0,
                            makedev(n->d_major, n->d_unit << 24));
                        vn_init(&dv_strvn[dv_nstr], devfs_vfs, VCHR,
                            &devfs_cloneops, &dv_strattr[dv_nstr]);
                        VN_HOLD(&dv_strvn[dv_nstr]);
                        membar_producer();
                }
        }
        mutex_unlock(&dv_strlock);
}

/* A STREAMS device unregistered: lookups must not find it in the cache. */
void
devfs_strdev_removed(const char *name)
{
        if (devfs_vfs != NULL)
                dnlc_remove(&dv_vn[DV_ROOT], name);
}

/* --- mnttab: the mount table, made afresh for each read. --- */

static int
mnt_read(struct vnode *vp __unused, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        size_t len = vfs_mnttab(NULL, 0), room = len + 1;
        char *buf;
        int error = 0;

        if (uio->uio_offset < 0)
                return EINVAL;
        buf = kmem_alloc(room, KM_SLEEP);
        /* A mount since the first call may make it longer: cut it there. */
        len = vfs_mnttab(buf, room);
        if (len > room)
                len = room;
        if ((uint64_t)uio->uio_offset < len) {
                size_t n = len - (size_t)uio->uio_offset;

                if ((ssize_t)n > uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                error = uiomove(buf + uio->uio_offset, n, UIO_READ, uio);
        }
        kmem_free(buf, room);
        return error;
}

static int
mnt_write(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return EROFS;
}

static const struct vnodeops devfs_mntops = {
        devfs_open, devfs_close, mnt_read, mnt_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL, NULL
};

/* --- msgbuf: what the kernel has printed, for dmesg. --- */

/* The buffer as it is at each read, read from the offset on. */
static int
msg_read(struct vnode *vp __unused, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        char *buf;
        size_t len;
        int error = 0;

        if (uio->uio_offset < 0)
                return EINVAL;
        buf = kmem_alloc(MSGBUF_SIZE, KM_SLEEP);
        len = msgbuf_copy(buf, MSGBUF_SIZE);
        if ((uint64_t)uio->uio_offset < len) {
                size_t n = len - (size_t)uio->uio_offset;

                if ((ssize_t)n > uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                error = uiomove(buf + uio->uio_offset, n, UIO_READ, uio);
        }
        kmem_free(buf, MSGBUF_SIZE);
        return error;
}

static const struct vnodeops devfs_msgops = {
        devfs_open, devfs_close, msg_read, mnt_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL, NULL
};

/* --- trace: process activity tracing (kern/kern_trace.c). --- */


static int
trace_open(struct vnode **vpp __unused, int flags __unused,
    struct cred *cr __unused)
{
        mutex_lock(&dv_tracelock);
        dv_traceopens++;
        mutex_unlock(&dv_tracelock);
        return 0;
}

/* The last close ends the session. */
static int
trace_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        int last;

        mutex_lock(&dv_tracelock);
        last = --dv_traceopens == 0;
        mutex_unlock(&dv_tracelock);
        if (last)
                trace_dev_close();
        return 0;
}

static int
trace_read(struct vnode *vp __unused, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        return trace_dev_read(uio);
}

static int
trace_ioctl(struct vnode *vp __unused, unsigned long cmd, uint64_t arg,
    int flags __unused, struct cred *cr, int64_t *rvalp __unused)
{
        return trace_dev_ioctl(cmd, arg, cr);
}

static const struct vnodeops devfs_traceops = {
        trace_open, trace_close, trace_read, mnt_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, trace_ioctl, NULL,
        NULL
};

/* --- uether<N>: user Ethernet interfaces' drivers (net/uether.c). --- */

static unsigned int
ue_unit(const struct vnode *vp)
{
        const struct specattr *sa = vp->v_data;

        return (unsigned int)minor(sa->sa_rdev);
}

static int
uen_open(struct vnode **vpp, int flags, struct cred *cr)
{
        return uether_open(ue_unit(*vpp), flags, cr);
}

static int
uen_close(struct vnode *vp, int flags __unused, struct cred *cr __unused)
{
        uether_close(ue_unit(vp));
        return 0;
}

static int
uen_read(struct vnode *vp, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        return uether_read(ue_unit(vp), uio);
}

static int
uen_write(struct vnode *vp, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        return uether_write(ue_unit(vp), uio);
}

static int
uen_ioctl(struct vnode *vp, unsigned long cmd, uint64_t arg,
    int flags __unused, struct cred *cr __unused, int64_t *rvalp __unused)
{
        return uether_ioctl(ue_unit(vp), cmd, arg);
}

static int
uen_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        return uether_poll(ue_unit(vp), events, reventsp, phpp);
}

static const struct vnodeops devfs_ueops = {
        uen_open, uen_close, uen_read, uen_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, uen_poll, uen_ioctl, NULL,
        NULL
};

/* --- pci: PCI function handles (dev/pci/pci_user.c). --- */

/* Node i's name: bus:device.function, as in "0:31.6". */
static void
pci_node_name(unsigned int i, char *buf, size_t len)
{
        const struct pci_dev *pd = pci_device(i);

        snprintf(buf, len, "%u:%02u.%u", pd->pd_bus, pd->pd_dev, pd->pd_fn);
}

static struct pci_dev *
pci_of(struct vnode *vp)
{
        return pci_device((unsigned int)(vp - dv_pcivn));
}

static int
pcin_open(struct vnode **vpp, int flags, struct cred *cr)
{
        return pciu_open(pci_of(*vpp), flags, cr);
}

static int
pcin_close(struct vnode *vp, int flags, struct cred *cr __unused)
{
        pciu_close(pci_of(vp), flags);
        return 0;
}

static int
pcin_read(struct vnode *vp, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        /* The claim's file reads its interrupts; FWRITE marks it. */
        return pciu_read(pci_of(vp), uio, FWRITE);
}

static int
pcin_ioctl(struct vnode *vp, unsigned long cmd, uint64_t arg, int flags,
    struct cred *cr, int64_t *rvalp __unused)
{
        return pciu_ioctl(pci_of(vp), cmd, arg, flags, cr);
}

static int
pcin_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        return pciu_poll(pci_of(vp), events, reventsp, phpp);
}

static int
pcin_map(struct vnode *vp, off_t off, size_t len, unsigned int prot,
    int flags, struct segdev_crargs *a)
{
        return pciu_map(pci_of(vp), off, len, prot, flags, a);
}

static const struct vnodeops devfs_pciops = {
        pcin_open, pcin_close, pcin_read, mnt_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, pcin_poll, pcin_ioctl,
        pcin_map, NULL
};

/*
 * --- input: input event devices (dev/input/evdev.c). ---
 *
 * An open of /dev/input/eventN makes the file a private vnode of its
 * own, with a client of the device (a queue, a grab of its own, revoked
 * alone); its attributes are the node's when it was opened. The node
 * itself is only looked up, opened and given its owner and mode.
 */

struct inclient {
        struct vnode    ic_vn;
        struct specattr ic_attr;
        struct evdev_client *ic_client;
};

#define VTOIC(vp)       ((struct inclient *)(void *)(vp))

static const struct vnodeops devfs_inclops;

static int
inn_open(struct vnode **vpp, int flags __unused, struct cred *cr __unused)
{
        /* Held while the client is made, so an unplug cannot free it. */
        struct evdev *ev = evdev_hold((unsigned int)(*vpp - dv_invn));
        struct specattr *na = (*vpp)->v_data;
        struct inclient *ic;

        if (ev == NULL)
                return ENXIO;
        ic = kmem_zalloc(sizeof(*ic), KM_SLEEP);
        specattr_init(&ic->ic_attr, na->sa_mode, na->sa_uid, na->sa_gid,
            na->sa_rdev);
        ic->ic_attr.sa_ino = na->sa_ino;
        vn_init(&ic->ic_vn, devfs_vfs, VCHR, &devfs_inclops, &ic->ic_attr);
        ic->ic_client = evdev_attach(ev);
        evdev_rele(ev);
        VN_HOLD(&ic->ic_vn);
        VN_RELE(*vpp);
        *vpp = &ic->ic_vn;
        return 0;
}

static int
inn_rw(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return ENXIO;                   /* only an open reads */
}

/* revoke(2): the device's every open (its clients) revoked. */
static int
inn_revoke(struct vnode *vp, struct cred *cr __unused)
{
        struct evdev *ev = evdev_hold((unsigned int)(vp - dv_invn));

        if (ev == NULL)
                return 0;               /* gone: its opens are revoked */
        evdev_revoke_all(ev);
        evdev_rele(ev);
        return 0;
}

static const struct vnodeops devfs_inops = {
        inn_open, devfs_close, inn_rw, inn_rw, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL,
        inn_revoke
};

static int
incl_open(struct vnode **vpp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
incl_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
incl_read(struct vnode *vp, struct uio *uio, int ioflag,
    struct cred *cr __unused)
{
        return evdev_read(VTOIC(vp)->ic_client, uio, ioflag);
}

static int
incl_write(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return EINVAL;
}

static int
incl_ioctl(struct vnode *vp, unsigned long cmd, uint64_t arg,
    int flags __unused, struct cred *cr, int64_t *rvalp __unused)
{
        return evdev_ioctl(VTOIC(vp)->ic_client, cmd, arg, CRED_ISROOT(cr));
}

static int
incl_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        return evdev_poll(VTOIC(vp)->ic_client, events, reventsp, phpp);
}

/* The file's last reference: the client goes, and the vnode. */
static int
incl_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct inclient *ic = VTOIC(vp);

        evdev_detach(ic->ic_client);
        vn_destroy(&ic->ic_vn);
        kmem_free(ic, sizeof(*ic));
        return VN_INACTIVE_NOCACHE;
}

static const struct vnodeops devfs_inclops = {
        incl_open, incl_close, incl_read, incl_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, incl_inactive,
        spec_putpage, spec_reclaim, spec_getpage, incl_poll, incl_ioctl,
        NULL, NULL
};

/*
 * --- Drivers' terminals (kern/tty_dev.c). ---
 *
 * The node is the terminal's own, as a pty slave's is: opens, reads,
 * writes and ioctls go to the line discipline. The first open makes it
 * the terminal's vnode, for /dev/tty.
 */

static struct tty *
ttyn_tty(struct vnode *vp)
{
        return ttydev_unit((unsigned int)(vp - dv_ttyvn), NULL);
}

static int
ttyn_open(struct vnode **vpp, int flags, struct cred *cr __unused)
{
        struct tty *tp = ttyn_tty(*vpp);

        if (tp == NULL)
                return ENXIO;
        mutex_lock(&tp->t_lock);
        if (tp->t_vnode == NULL)
                tp->t_vnode = *vpp;
        tp->t_hungup = 0;
        mutex_unlock(&tp->t_lock);
        tty_open(tp, flags);
        return 0;
}

static int
ttyn_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
ttyn_read(struct vnode *vp, struct uio *uio, int ioflag,
    struct cred *cr __unused)
{
        struct tty *tp = ttyn_tty(vp);

        return tp == NULL ? ENXIO : tty_read(tp, uio, ioflag);
}

static int
ttyn_write(struct vnode *vp, struct uio *uio, int ioflag,
    struct cred *cr __unused)
{
        struct tty *tp = ttyn_tty(vp);

        return tp == NULL ? ENXIO : tty_write(tp, uio, ioflag);
}

static int
ttyn_ioctl(struct vnode *vp, unsigned long cmd, uint64_t arg, int flag,
    struct cred *cr, int64_t *rvalp __unused)
{
        struct tty *tp = ttyn_tty(vp);

        return tp == NULL ? ENXIO : tty_ioctl(tp, cmd, arg, flag, cr);
}

static int
ttyn_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        struct tty *tp = ttyn_tty(vp);

        if (tp == NULL)
                return ENXIO;
        return tty_poll(tp, events, reventsp, phpp);
}

static const struct vnodeops devfs_ttyops = {
        ttyn_open, ttyn_close, ttyn_read, ttyn_write, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, ttyn_poll, ttyn_ioctl,
        NULL, NULL
};

/*
 * --- audio: audio devices (dev/audio/audio.c). ---
 *
 * As /dev/input's: an open of /dev/audio/N makes the file a private
 * vnode holding the device's one open (EBUSY to another), which ends
 * with the file's last reference.
 */

struct auopen {
        struct vnode    ao_vn;
        struct specattr ao_attr;
        struct audio_device *ao_dev;
};

#define VTOAO(vp)       ((struct auopen *)(void *)(vp))

static const struct vnodeops devfs_auopops;

static int
aun_open(struct vnode **vpp, int flags __unused, struct cred *cr __unused)
{
        struct specattr *na = (*vpp)->v_data;
        struct audio_device *dev;
        struct auopen *ao;
        int error;

        if ((error = audio_open((unsigned int)(*vpp - dv_auvn), &dev)) != 0)
                return error;
        ao = kmem_zalloc(sizeof(*ao), KM_SLEEP);
        specattr_init(&ao->ao_attr, na->sa_mode, na->sa_uid, na->sa_gid,
            na->sa_rdev);
        ao->ao_attr.sa_ino = na->sa_ino;
        vn_init(&ao->ao_vn, devfs_vfs, VCHR, &devfs_auopops, &ao->ao_attr);
        ao->ao_dev = dev;
        VN_HOLD(&ao->ao_vn);
        VN_RELE(*vpp);
        *vpp = &ao->ao_vn;
        return 0;
}

static int
aun_rw(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return ENXIO;                   /* only an open has the device */
}

static const struct vnodeops devfs_auops = {
        aun_open, devfs_close, aun_rw, aun_rw, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL, NULL
};

static int
auop_open(struct vnode **vpp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
auop_close(struct vnode *vp __unused, int flags __unused,
    struct cred *cr __unused)
{
        return 0;
}

static int
auop_rw(struct vnode *vp __unused, struct uio *uio __unused,
    int ioflag __unused, struct cred *cr __unused)
{
        return EINVAL;                  /* the ring is mapped */
}

static int
auop_ioctl(struct vnode *vp, unsigned long cmd, uint64_t arg,
    int flags __unused, struct cred *cr __unused, int64_t *rvalp __unused)
{
        return audio_ioctl(VTOAO(vp)->ao_dev, cmd, arg);
}

static int
auop_poll(struct vnode *vp, short events, short *reventsp,
    struct pollhead **phpp, struct cred *cr __unused)
{
        return audio_poll(VTOAO(vp)->ao_dev, events, reventsp, phpp);
}

static int
auop_map(struct vnode *vp, off_t off, size_t len, unsigned int prot,
    int flags __unused, struct segdev_crargs *a)
{
        return audio_map(VTOAO(vp)->ao_dev, off, len, prot, a);
}

/* The file's last reference: the open ends, and the vnode goes. */
static int
auop_inactive(struct vnode *vp, struct cred *cr __unused)
{
        struct auopen *ao = VTOAO(vp);

        audio_close(ao->ao_dev);
        vn_destroy(&ao->ao_vn);
        kmem_free(ao, sizeof(*ao));
        return VN_INACTIVE_NOCACHE;
}

static const struct vnodeops devfs_auopops = {
        auop_open, auop_close, auop_rw, auop_rw, spec_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, auop_inactive,
        spec_putpage, spec_reclaim, spec_getpage, auop_poll, auop_ioctl,
        auop_map, NULL
};

/* --- the disks. --- */

/*
 * A disk's node reads and writes the disk itself, unbuffered, for the
 * tools that make and check file systems. A part of a sector is read
 * whole, changed, and written back. Writing is refused while the disk,
 * the disk it is part of, or a part of it is mounted, as the mounted
 * file system's cache would undo it or be undone.
 */

/*
 * Bytes per transfer: blkdev_strategy splits one into the disk's own
 * request size and starts the pieces together, so a large chunk keeps
 * several requests in flight for a single reader or writer.
 */
#define BLK_CHUNK       (1024 * 1024)

static struct blkdev *
blk_of(struct vnode *vp)
{
        return blkdev_index((int)(vp - dv_blkvn));
}

static int
blk_rw(struct vnode *vp, struct uio *uio, int ioflag __unused,
    struct cred *cr __unused)
{
        struct blkdev *bd = blk_of(vp);
        uint64_t size = bd->bd_nsectors * bd->bd_secsize;
        ssize_t start = uio->uio_resid;
        enum blkdev_claim claim = uio->uio_rw == UIO_WRITE ?
            BLKDEV_RAW_WRITE : BLKDEV_RAW_READ;
        size_t ss = bd->bd_secsize;
        char *buf;
        int error = 0;

        if (uio->uio_offset < 0)
                return EINVAL;
        if (claim == BLKDEV_RAW_WRITE && bd->bd_readonly)
                return EROFS;
        if ((error = blkdev_claim(bd, claim)) != 0)
                return error;
        buf = kmem_alloc(BLK_CHUNK, KM_SLEEP);
        while (uio->uio_resid > 0 && (uint64_t)uio->uio_offset < size &&
            error == 0) {
                uint64_t off = (uint64_t)uio->uio_offset;
                uint64_t first = off / ss;
                size_t skip = (size_t)(off % ss);
                size_t n = BLK_CHUNK - skip, nsec;

                if (n > (size_t)uio->uio_resid)
                        n = (size_t)uio->uio_resid;
                if (n > size - off)
                        n = (size_t)(size - off);
                nsec = (skip + n + ss - 1) / ss;
                if (uio->uio_rw == UIO_READ) {
                        if ((error = blkdev_read(bd, first, buf, nsec)) == 0)
                                error = uiomove(buf + skip, n, UIO_READ, uio);
                        continue;
                }
                /* A partial first or last sector is read first. */
                if ((skip != 0 || (skip + n) % ss != 0) &&
                    (error = blkdev_read(bd, first, buf, nsec)) != 0)
                        break;
                if ((error = uiomove(buf + skip, n, UIO_WRITE, uio)) == 0)
                        error = blkdev_write(bd, first, buf, nsec);
        }
        kmem_free(buf, BLK_CHUNK);
        blkdev_unclaim(bd, claim);
        /* At the end: a short write, or none at all. */
        if (error == 0 && uio->uio_rw == UIO_WRITE && uio->uio_resid == start &&
            start > 0)
                error = ENOSPC;
        return error;
}

/* A disk's size and sector size, for lseek and the tools. */
static int
blk_getattr(struct vnode *vp, struct vattr *va, struct cred *cr)
{
        struct blkdev *bd = blk_of(vp);
        int error;

        if ((error = spec_getattr(vp, va, cr)) != 0)
                return error;
        va->va_size = (off_t)(bd->bd_nsectors * bd->bd_secsize);
        va->va_blksize = bd->bd_secsize;
        return 0;
}

static const struct vnodeops devfs_blkops = {
        devfs_open, devfs_close, blk_rw, blk_rw, blk_getattr,
        spec_setattr, spec_access, spec_lookup, spec_create, spec_name1,
        spec_link, spec_rename, spec_mkdir, spec_name1, spec_readdir,
        spec_symlink, spec_readlink, spec_fsync, devfs_inactive,
        spec_putpage, spec_reclaim, spec_getpage, fs_poll, NULL, NULL, NULL
};

/* The disk vp is devfs's node for, or NULL (mount(2), umount(2)). */
struct blkdev *
devfs_blkdev(struct vnode *vp)
{
        for (int i = 0; i < dv_nblk; i++)
                if (vp == &dv_blkvn[i])
                        return blkdev_index(i);
        return NULL;
}
