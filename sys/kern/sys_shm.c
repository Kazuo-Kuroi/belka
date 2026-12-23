/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V shared memory (<sys/shm.h>): shmsys (52), with System V's
 * operations SHMAT, SHMCTL, SHMDT and SHMGET.
 *
 * A segment is an anonymous map of its own (vm/anon.h), which the
 * segment holds while it exists. An attach is a shared segvn segment
 * over that map (segvn_create_shm); every piece of an attach, made by
 * fork or a split, holds the segment, and a piece unmapped, by shmdt,
 * munmap, exec or exit, lets it go, so shm_nattch counts them. A segment
 * removed (IPC_RMID) loses its key at once and goes with its last
 * attach.
 *
 * The limits: a segment at most a quarter of memory, and all of them at
 * most half; IPC_SLOTS segments.
 *
 * Locking: shm_lock guards the table. The address space's lock comes
 * first (segvn holds and lets go of attaches under it), so neither
 * shmat nor shmdt holds shm_lock while it maps or unmaps.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/shm.h>
#include <sys/synch.h>
#include <sys/sysent.h>
#include <sys/systm.h>

#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/anon.h>
#include <vm/as.h>
#include <vm/page.h>
#include <vm/seg.h>
#include <vm/seg_vn.h>

struct shmseg {
        struct shmid_ds ds;
        struct anon_map *amp;
        size_t          npages;
        int             inuse;
        int             removed;        /* IPC_RMID: goes when unattached */
};

static struct mutex shm_lock;
static struct shmseg shm_segs[IPC_SLOTS];       /* shm_lock */
static size_t shm_pages;                        /* in all, shm_lock */

void
shm_init(void)
{
        mutex_init(&shm_lock, "shm");
}

/* The segment with id, or NULL. shm_lock is held. */
static struct shmseg *
shm_find(int id)
{
        struct shmseg *sp;

        if (id < 0)
                return NULL;
        sp = &shm_segs[IPC_SLOT(id)];
        if (!sp->inuse || sp->removed ||
            IPC_ID(sp->ds.shm_perm.seq, IPC_SLOT(id)) != id)
                return NULL;
        return sp;
}

/* A segment removed and unattached goes; its pages are given back. */
static struct anon_map *
shm_free_locked(struct shmseg *sp)
{
        struct anon_map *amp = sp->amp;

        shm_pages -= sp->npages;
        sp->amp = NULL;
        sp->inuse = 0;
        sp->removed = 0;
        return amp;
}

void
shm_attach_hold(void *arg)
{
        struct shmseg *sp = arg;

        mutex_lock(&shm_lock);
        sp->ds.shm_nattch++;
        mutex_unlock(&shm_lock);
}

void
shm_attach_rele(void *arg)
{
        struct shmseg *sp = arg;
        struct anon_map *amp = NULL;

        mutex_lock(&shm_lock);
        sp->ds.shm_dtime = ipc_now();
        if (curproc != NULL)
                sp->ds.shm_lpid = curproc->p_pid;
        if (--sp->ds.shm_nattch == 0 && sp->removed)
                amp = shm_free_locked(sp);
        mutex_unlock(&shm_lock);
        if (amp != NULL)
                amap_rele(amp);
}

/* The access the low nine bits of a get call's flags ask for. */
static int
shm_wanted(int flags)
{
        return (((flags >> 6) | (flags >> 3) | flags) & 07) << 6;
}

static int
shm_get(key_t key, size_t size, int flags, uint64_t *rv)
{
        struct cred *cr = CRED();
        struct shmseg *sp = NULL, *free = NULL;
        size_t npages, max = page_managed() / 4;
        int error, slot;

        mutex_lock(&shm_lock);
        for (slot = 0; slot < IPC_SLOTS; slot++) {
                struct shmseg *s = &shm_segs[slot];

                if (!s->inuse) {
                        if (free == NULL)
                                free = s;
                        continue;
                }
                if (key != IPC_PRIVATE && !s->removed &&
                    s->ds.shm_perm.key == key) {
                        sp = s;
                        break;
                }
        }
        if (sp != NULL) {
                if ((flags & (IPC_CREAT | IPC_EXCL)) ==
                    (IPC_CREAT | IPC_EXCL))
                        error = EEXIST;
                else if ((error = ipc_access(&sp->ds.shm_perm,
                    shm_wanted(flags), cr)) == 0 && size > sp->ds.shm_segsz)
                        error = EINVAL;
                if (error == 0)
                        rv[0] = (uint64_t)IPC_ID(sp->ds.shm_perm.seq,
                            (int)(sp - shm_segs));
                mutex_unlock(&shm_lock);
                return error;
        }
        if (key != IPC_PRIVATE && (flags & IPC_CREAT) == 0) {
                mutex_unlock(&shm_lock);
                return ENOENT;
        }
        npages = btop(pround(size));
        if (size == 0 || size > VM_USER_MAX || npages > max) {
                mutex_unlock(&shm_lock);
                return EINVAL;
        }
        if (free == NULL || shm_pages + npages > page_managed() / 2) {
                mutex_unlock(&shm_lock);
                return ENOSPC;
        }
        sp = free;
        sp->inuse = 1;
        sp->removed = 0;
        sp->npages = npages;
        sp->amp = amap_alloc(npages);
        shm_pages += npages;
        sp->ds.shm_perm.seq++;
        ipc_perm_init(&sp->ds.shm_perm, key, flags, cr);
        sp->ds.shm_segsz = size;
        sp->ds.shm_cpid = curproc->p_pid;
        sp->ds.shm_lpid = 0;
        sp->ds.shm_nattch = 0;
        sp->ds.shm_atime = sp->ds.shm_dtime = 0;
        sp->ds.shm_ctime = ipc_now();
        rv[0] = (uint64_t)IPC_ID(sp->ds.shm_perm.seq, (int)(sp - shm_segs));
        mutex_unlock(&shm_lock);
        return 0;
}

static int
shm_at(int id, uint64_t addr, int flags, uint64_t *rv)
{
        struct segvn_shmargs a;
        struct as *as = curproc->p_as;
        struct shmseg *sp;
        size_t len;
        int error;

        if ((flags & ~(SHM_RDONLY | SHM_RND)) != 0)
                return EINVAL;
        if (addr != 0) {
                if ((flags & SHM_RND) != 0)
                        addr &= ~(uint64_t)(SHMLBA - 1);
                else if ((addr & (SHMLBA - 1)) != 0)
                        return EINVAL;
        }
        mutex_lock(&shm_lock);
        if ((sp = shm_find(id)) == NULL) {
                mutex_unlock(&shm_lock);
                return EINVAL;
        }
        if ((error = ipc_access(&sp->ds.shm_perm,
            (flags & SHM_RDONLY) != 0 ? 0400 : 0600, CRED())) != 0) {
                mutex_unlock(&shm_lock);
                return error;
        }
        /* This attach's hold, taken now, for the segment to carry. */
        sp->ds.shm_nattch++;
        a.amp = sp->amp;
        a.shm = sp;
        len = ptob(sp->npages);
        mutex_unlock(&shm_lock);

        a.prot = PROT_READ | ((flags & SHM_RDONLY) != 0 ? 0 : PROT_WRITE);
        a.maxprot = a.prot | PROT_EXEC;
        if (addr != 0) {
                if (addr + len < addr || addr + len > VM_USER_MAX)
                        error = EINVAL;
                else
                        error = as_map(as, (vaddr_t)addr, len,
                            segvn_create_shm, &a);
                if (error == ENOMEM || error == EEXIST)
                        error = EINVAL;
        } else {
                vaddr_t va;

                error = as_map_anywhere(as, len, 0, segvn_create_shm, &a,
                    &va);
                addr = va;
        }
        if (error != 0) {
                shm_attach_rele(sp);
                return error;
        }
        mutex_lock(&shm_lock);
        sp->ds.shm_atime = ipc_now();
        sp->ds.shm_lpid = curproc->p_pid;
        mutex_unlock(&shm_lock);
        rv[0] = addr;
        return 0;
}

#define SHMDT_PIECES    16

/* Every piece of the attach made at addr, unmapped. */
static int
shm_dt(uint64_t addr)
{
        struct as *as = curproc->p_as;
        vaddr_t start[SHMDT_PIECES];
        size_t len[SHMDT_PIECES];
        int n, found = 0;

        do {
                n = 0;
                mraccess(&as->a_lock);
                for (struct seg *seg = as->a_segs; seg != NULL &&
                    n < SHMDT_PIECES; seg = seg->s_next) {
                        void *shm;
                        vaddr_t base;

                        if (segvn_shm_info(seg, &shm, &base) &&
                            base == (vaddr_t)addr) {
                                start[n] = seg->s_base;
                                len[n++] = seg->s_size;
                        }
                }
                mrunlock(&as->a_lock);
                for (int i = 0; i < n; i++)
                        (void)as_unmap(as, start[i], len[i]);
                found |= n > 0;
        } while (n == SHMDT_PIECES);
        return found ? 0 : EINVAL;
}

static int
shm_ctl(int id, int cmd, uint64_t ubuf)
{
        struct cred *cr = CRED();
        struct anon_map *amp = NULL;
        struct shmid_ds ds;
        struct shmseg *sp;
        int error = 0;

        if (cmd == IPC_SET && (error = copyin((const void *)(uintptr_t)ubuf,
            &ds, sizeof(ds))) != 0)
                return error;
        mutex_lock(&shm_lock);
        if ((sp = shm_find(id)) == NULL) {
                mutex_unlock(&shm_lock);
                return EINVAL;
        }
        switch (cmd) {
        case IPC_STAT:
                if ((error = ipc_access(&sp->ds.shm_perm, 0400, cr)) == 0)
                        ds = sp->ds;
                break;
        case IPC_SET:
                if ((error = ipc_perm_set(&sp->ds.shm_perm, &ds.shm_perm,
                    cr)) == 0)
                        sp->ds.shm_ctime = ipc_now();
                break;
        case IPC_RMID:
                if (!ipc_owner(&sp->ds.shm_perm, cr)) {
                        error = EPERM;
                        break;
                }
                sp->removed = 1;
                sp->ds.shm_perm.key = IPC_PRIVATE;
                sp->ds.shm_ctime = ipc_now();
                if (sp->ds.shm_nattch == 0)
                        amp = shm_free_locked(sp);
                break;
        default:
                error = EINVAL;
                break;
        }
        mutex_unlock(&shm_lock);
        if (amp != NULL)
                amap_rele(amp);
        if (error == 0 && cmd == IPC_STAT)
                error = copyout(&ds, (void *)(uintptr_t)ubuf, sizeof(ds));
        return error;
}

/* SHMIDS: the segments' ids, as ipcs lists them. */
static int
shm_ids(uint64_t ubuf, unsigned int nbuf, uint64_t un)
{
        int ids[IPC_SLOTS];
        unsigned int n = 0;

        mutex_lock(&shm_lock);
        for (int slot = 0; slot < IPC_SLOTS; slot++)
                if (shm_segs[slot].inuse && !shm_segs[slot].removed)
                        ids[n++] = IPC_ID(shm_segs[slot].ds.shm_perm.seq, slot);
        mutex_unlock(&shm_lock);
        return ipc_ids_out(ids, n, ubuf, nbuf, un);
}

/* shmsys(op, ...): System V's shared memory calls. */
int
sys_shmsys(const uint64_t *args, uint64_t *rv)
{
        switch ((int)args[0]) {
        case SHMAT:
                return shm_at((int)args[1], args[2], (int)args[3], rv);
        case SHMCTL:
                return shm_ctl((int)args[1], (int)args[2], args[3]);
        case SHMDT:
                return shm_dt(args[1]);
        case SHMGET:
                return shm_get((key_t)args[1], (size_t)args[2], (int)args[3],
                    rv);
        case SHMIDS:
                return shm_ids(args[1], (unsigned int)args[2], args[3]);
        default:
                return EINVAL;
        }
}
