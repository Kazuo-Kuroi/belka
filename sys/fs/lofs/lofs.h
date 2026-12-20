/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-19
 * SPDX-License-Identifier: MIT
 */

/*
 * lofs, the loopback file system: an existing directory shown again at
 * another mount point (a bind mount), after the idea of Solaris's lofs.
 *
 * Each lofs vnode stands for one vnode of the file system underneath,
 * which it holds, and passes every operation to it. A mount shows one
 * directory of one file system:
 *
 * - The directory may be in any file system, and the mount point in any
 *   other; a directory that is itself in a loopback mount is shown by
 *   what it stands for, so lofs never stacks on lofs.
 * - Lookups do not cross mount points below the directory: a directory
 *   with a file system mounted on it shows what is in it underneath, as
 *   Linux's plain bind does. So every vnode underneath belongs to the
 *   one file system in vfs_under, which refuses to unmount while the
 *   loopback mount exists.
 * - Each vnode underneath has at most one lofs vnode per mount, found
 *   in a hash on lm_lock, so that a directory has one identity: a
 *   chroot(2) into a loopback mount stops ".." at its root as it would
 *   anywhere, and "/" and "." compare equal where they should. ".." at
 *   the root of a mount is the root itself, as lookup expects.
 * - Directories, regular files and symbolic links are wrapped. Device
 *   files, FIFOs and sockets are not: a lookup returns the vnode
 *   underneath itself, so that a FIFO or a socket's name meets the same
 *   node by either path, and a device keeps its own vnode.
 * - Names it shows are cached in the name cache under the directory
 *   underneath (the mount is VFS_NODNLC, so lookup caches none under
 *   lofs vnodes), and its own changes purge them there; so changes made
 *   by either path are seen by the other.
 * - A read-only mount refuses every change with EROFS, as a read-only
 *   file system does; files may still be opened and mapped for reading.
 * - mmap(2), exec and record locks use the vnode underneath
 *   (vn_realvp()): pages, v_nmap and locks belong to the file, so a
 *   mapping holds the file and not the loopback mount.
 *
 * lofs vnodes are shared vnodes (vn_alloc()) that VOP_INACTIVE tears
 * down: they keep no pages and are not cached once unreferenced, so an
 * idle mount holds only its root and the directory underneath.
 *
 * lm_lock, a mutex, guards the hash and lm_nnodes. It is taken alone,
 * apart from vn_alloc(), which may be called under it; VN_RELE of a
 * vnode underneath is always done with it dropped.
 */

#ifndef _FS_LOFS_LOFS_H_
#define _FS_LOFS_LOFS_H_

#include <sys/synch.h>
#include <sys/vnode.h>

#define LOFS_NHASH      64

/* VFS_MOUNT's argument. */
struct lofs_args {
        struct vnode    *la_vp;         /* the directory, held by the caller */
        const char      *la_path;       /* its name, for the mount table */
        int             la_rdonly;
};

struct lnode {
        struct lnode    *ln_next;       /* hash chain, under lm_lock */
        struct vnode    *ln_vnode;      /* ours */
        struct vnode    *ln_real;       /* underneath, held */
};

struct lmount {
        struct mutex    lm_lock;
        struct vfs      *lm_vfs;
        struct vnode    *lm_root;       /* held by the mount */
        uint32_t        lm_nnodes;      /* in the hash */
        struct lnode    *lm_hash[LOFS_NHASH];
};

#define VTOLN(vp)       ((struct lnode *)(vp)->v_data)
#define VFSTOLM(vfsp)   ((struct lmount *)(vfsp)->vfs_data)

extern const struct vnodeops lofs_vnodeops;

int lofs_node(struct lmount *, struct vnode *, struct vnode **);
int lofs_node_free(struct vnode *, int);

#endif /* _FS_LOFS_LOFS_H_ */
