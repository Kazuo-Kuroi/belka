/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Memory management system calls: brk, mmap, munmap, and mprotect.
 *
 * mmap places a mapping without MAP_FIXED at the first free range at or
 * above the hint, or above VM_MMAP_BASE, finding and mapping it in one
 * locked step.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/resource.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/as.h>
#include <vm/hat.h>
#include <vm/seg_dev.h>
#include <vm/seg_vn.h>

/*
 * brk(addr): set the break. Below the start of the heap (the end of the
 * program's data) is ENOMEM, as in UnixWare. So is growing past
 * RLIMIT_DATA, or past RLIMIT_VMEM in all.
 */
int
sys_brk(const uint64_t *args, uint64_t *rv __unused)
{
        struct proc *p = curproc;
        struct as *as = p->p_as;
        vaddr_t addr = (vaddr_t)args[0];
        size_t newsize;
        int error;

        mutex_lock(&as->a_brklock);
        mutex_lock(&p->p_lock);
        if (addr < as->a_brkbase || addr >= USRSTACK - VM_STACK_SIZE) {
                mutex_unlock(&p->p_lock);
                mutex_unlock(&as->a_brklock);
                return ENOMEM;
        }
        newsize = pround(addr) - as->a_brkbase;
        if ((rlim_t)newsize > p->p_rlimit[RLIMIT_DATA].rlim_cur ||
            (newsize > as->a_brksize &&
            p->p_rlimit[RLIMIT_VMEM].rlim_cur != RLIM_INFINITY &&
            (rlim_t)(as_size(p->p_as) + newsize - as->a_brksize) >
            p->p_rlimit[RLIMIT_VMEM].rlim_cur)) {
                mutex_unlock(&p->p_lock);
                mutex_unlock(&as->a_brklock);
                return ENOMEM;
        }
        error = as_brk(p->p_as, as->a_brkbase, as->a_brksize, newsize);
        if (error == 0)
                as->a_brksize = newsize;
        mutex_unlock(&p->p_lock);
        mutex_unlock(&as->a_brklock);
        return error;
}

/*
 * A device's memory (vop_map): shared only, at the device's offsets, in
 * a segment that the device can take back (<vm/seg_dev.h>).
 */
static int
mmap_device(struct proc *p, struct file *fp, vaddr_t addr, size_t len,
    unsigned int prot, int flags, off_t off, uint64_t *rv)
{
        struct vnode *vp = fp->f_vnode;
        struct segdev_crargs a;
        int error;

        if (vp->v_op->vop_map == NULL)
                return ENODEV;
        if ((flags & MAP_TYPE) != MAP_SHARED)
                return EINVAL;
        if ((error = vp->v_op->vop_map(vp, off, len, prot, fp->f_flag,
            &a)) != 0)
                return error;
        if ((flags & MAP_FIXED) != 0) {
                if ((addr & PAGEOFFSET) != 0) {
                        devmap_rele(a.dm);
                        return EINVAL;
                }
                (void)as_unmap(p->p_as, addr, len);
                error = as_map(p->p_as, addr, len, segdev_create, &a);
        } else {
                error = as_map_anywhere(p->p_as, len, addr, segdev_create, &a,
                    &addr);
        }
        devmap_rele(a.dm);              /* the segment holds its own */
        if (error == 0)
                rv[0] = addr;
        return error;
}

/* mmap(addr, len, prot, flags, fd, off) */
int
sys_mmap(const uint64_t *args, uint64_t *rv)
{
        struct proc *p = curproc;
        vaddr_t addr = (vaddr_t)args[0];
        size_t len = (size_t)args[1];
        unsigned int prot = (unsigned int)args[2];
        int flags = (int)args[3], fd = (int)args[4];
        off_t off = (off_t)args[5];
        int type = flags & MAP_TYPE;
        struct segvn_crargs a;
        struct file *fp = NULL;
        rlim_t vmem;
        int error;

        if (len == 0 || (prot & ~PROT_ALL) != 0 ||
            (type != MAP_SHARED && type != MAP_PRIVATE) ||
            (flags & ~(MAP_TYPE | MAP_FIXED | MAP_ANON)) != 0 ||
            (off & PAGEOFFSET) != 0 || len > VM_USER_MAX)
                return EINVAL;
        len = pround(len);
        vmem = rlimit_cur(p, RLIMIT_VMEM);
        if (vmem != RLIM_INFINITY && (rlim_t)(as_size(p->p_as) + len) > vmem)
                return ENOMEM;
        a.type = type;
        a.prot = prot;
        a.maxprot = PROT_ALL;
        a.offset = off;
        a.vp = NULL;
        if ((flags & MAP_ANON) == 0) {
                if ((fp = fd_get(p, fd)) == NULL)
                        return EBADF;
                if (fp->f_vnode->v_type != VREG) {
                        error = mmap_device(p, fp, addr, len, prot, flags, off,
                            rv);
                        frele(fp);
                        return error;
                }
                if ((fp->f_flag & FREAD) == 0) {
                        frele(fp);
                        return EACCES;
                }
                a.vp = vn_realvp(fp->f_vnode);  /* the file's pages (lofs) */
                /*
                 * A shared mapping writes the file: it needs a descriptor
                 * open for writing and a file system that writes dirty
                 * pages back.
                 */
                if (type == MAP_SHARED && ((fp->f_flag & FWRITE) == 0 ||
                    a.vp->v_vfsp == NULL ||
                    (a.vp->v_vfsp->vfs_flag & VFS_MAPWRITE) == 0))
                        a.maxprot &= ~(unsigned int)PROT_WRITE;
        }
        if ((flags & MAP_FIXED) != 0) {
                if ((addr & PAGEOFFSET) != 0) {
                        error = EINVAL;
                        goto out;
                }
                (void)as_unmap(p->p_as, addr, len);
                error = as_map(p->p_as, addr, len, segvn_create, &a);
        } else {
                error = as_map_anywhere(p->p_as, len, addr, segvn_create, &a,
                    &addr);
        }
        if (error == 0)
                rv[0] = addr;
out:
        if (fp != NULL)
                frele(fp);      /* the segment holds the vnode */
        return error;
}

#define MSYNC_BATCH     16

/*
 * msync(addr, len, flags): the range must be mapped (ENOMEM). MS_SYNC
 * writes back each file a shared mapping in it maps, whole (VOP_PUTPAGE,
 * from which it returns written). MS_ASYNC leaves the writing to the
 * flusher, and MS_INVALIDATE has nothing to do: mappings and read() and
 * write() see the same pages.
 */
int
sys_msync(const uint64_t *args, uint64_t *rv __unused)
{
        struct as *as = curproc->p_as;
        vaddr_t addr = (vaddr_t)args[0], va, end;
        size_t len = (size_t)args[1];
        int flags = (int)args[2], error = 0;

        if ((addr & PAGEOFFSET) != 0 ||
            (flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) != 0 ||
            (flags & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC))
                return EINVAL;
        if (len > VM_USER_MAX)
                return ENOMEM;
        len = pround(len);
        end = addr + len;
        if (end < addr || end > VM_USER_MAX)
                return ENOMEM;
        for (va = addr; va < end && error == 0;) {
                struct vnode *vps[MSYNC_BATCH];
                unsigned int n = 0;

                mraccess(&as->a_lock);
                while (va < end && n < MSYNC_BATCH) {
                        struct seg *seg = as_findseg(as, va);
                        struct vnode *vp;
                        unsigned int i;

                        if (seg == NULL) {
                                error = ENOMEM;
                                break;
                        }
                        va = seg->s_base + seg->s_size;
                        if ((flags & MS_SYNC) == 0 ||
                            (vp = segvn_shared_vnode(seg)) == NULL)
                                continue;
                        for (i = 0; i < n && vps[i] != vp; i++)
                                ;
                        if (i == n) {
                                VN_HOLD(vp);
                                vps[n++] = vp;
                        }
                }
                mrunlock(&as->a_lock);
                for (unsigned int i = 0; i < n; i++) {
                        int e = VOP_PUTPAGE(vps[i], 0, CRED());

                        if (error == 0 && e != 0)
                                error = EIO;
                        VN_RELE(vps[i]);
                }
        }
        return error;
}

int
sys_munmap(const uint64_t *args, uint64_t *rv __unused)
{
        vaddr_t addr = (vaddr_t)args[0];

        if ((addr & PAGEOFFSET) != 0 || args[1] == 0)
                return EINVAL;
        return as_unmap(curproc->p_as, addr, pround((size_t)args[1]));
}

int
sys_mprotect(const uint64_t *args, uint64_t *rv __unused)
{
        vaddr_t addr = (vaddr_t)args[0];

        if ((addr & PAGEOFFSET) != 0 || args[1] == 0 ||
            (args[2] & ~(uint64_t)PROT_ALL) != 0)
                return EINVAL;
        return as_setprot(curproc->p_as, addr, pround((size_t)args[1]),
            (unsigned int)args[2]);
}

/*
 * memcntl(addr, len, cmd, arg, attr, mask), System V's 131: lock a range
 * (MC_LOCK) or unlock it (MC_UNLOCK), page-aligned and mapped throughout;
 * lock the whole address space (MC_LOCKAS, with arg MCL_CURRENT and or
 * MCL_FUTURE) or unlock it (MC_UNLOCKAS), with addr and len 0. attr and
 * mask, which select segments by type in System V, must be 0. Locking
 * is the superuser's, or within the caller's RLIMIT_MEMLOCK in all.
 */
int
sys_memcntl(const uint64_t *args, uint64_t *rv __unused)
{
        struct as *as = curproc->p_as;
        vaddr_t addr = (vaddr_t)args[0];
        size_t len = (size_t)args[1], limit;
        int cmd = (int)args[2], arg = (int)args[3];
        rlim_t lim;

        if (args[4] != 0 || args[5] != 0)
                return EINVAL;
        lim = rlimit_cur(curproc, RLIMIT_MEMLOCK);
        limit = CRED_ISROOT(CRED()) || lim >= SIZE_MAX ? SIZE_MAX :
            (size_t)lim;
        switch (cmd) {
        case MC_LOCK:
        case MC_UNLOCK:
                if ((addr & PAGEOFFSET) != 0 || arg != 0)
                        return EINVAL;
                if (len == 0)
                        return 0;
                if (len > SIZE_MAX - PAGEOFFSET)
                        return ENOMEM;
                return as_lock(as, addr, pround(len), cmd == MC_LOCK, limit);
        case MC_LOCKAS:
                if (addr != 0 || len != 0 || arg == 0 ||
                    (arg & ~(MCL_CURRENT | MCL_FUTURE)) != 0)
                        return EINVAL;
                return as_lockall(as, ((arg & MCL_CURRENT) != 0 ?
                    AS_LKCURRENT : 0) | ((arg & MCL_FUTURE) != 0 ?
                    AS_LKFUTURE : 0), limit);
        case MC_UNLOCKAS:
                if (addr != 0 || len != 0 || arg != 0)
                        return EINVAL;
                as_unlockall(as);
                return 0;
        default:
                return EINVAL;
        }
}

/*
 * mincore(addr, len, vec): for each page of the range, bit 0 of its
 * byte in vec says whether it is in memory and mapped in this process
 * now. A page held in the page cache but not mapped here counts as out:
 * touching it would fault, though not wait for the disk. The range must
 * be mapped throughout (ENOMEM). The answer is gone by the time it is
 * read; it is a hint.
 */
int
sys_mincore(const uint64_t *args, uint64_t *rv __unused)
{
        struct as *as = curproc->p_as;
        vaddr_t va = (vaddr_t)args[0], end;
        size_t len = (size_t)args[1];
        unsigned char *uvec = (unsigned char *)(uintptr_t)args[2];
        unsigned char buf[256];
        int error = 0;

        if ((va & PAGEOFFSET) != 0)
                return EINVAL;
        if (len == 0)
                return 0;
        if (len > SIZE_MAX - PAGEOFFSET || va + pround(len) < va)
                return ENOMEM;
        end = va + pround(len);
        while (va < end && error == 0) {
                size_t n = 0;

                /* Copied out without a_lock: copyout may fault. */
                mraccess(&as->a_lock);
                while (va < end && n < sizeof(buf)) {
                        struct seg *seg = as_findseg(as, va);

                        if (seg == NULL) {
                                error = ENOMEM;
                                break;
                        }
                        buf[n++] = hat_probe(as->a_hat, va, NULL, NULL) ?
                            1 : 0;
                        va += PAGESIZE;
                }
                mrunlock(&as->a_lock);
                if (n != 0 && error == 0)
                        error = copyout(buf, uvec, n);
                uvec += n;
        }
        return error;
}
