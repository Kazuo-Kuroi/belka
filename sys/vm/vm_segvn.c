/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * The vnode segment driver. See <vm/seg_vn.h>.
 *
 * Every private or anonymous segment has an anon map from the start,
 * one slot per page. A fault resolves the page in this order:
 *
 * - An anon in the slot: map it. A private segment maps a shared anon
 *   (one fork has not yet copied) read-only, and a write to it copies it
 *   first.
 * - A vnode: get the page from the file (VOP_GETPAGE, which returns it
 *   held). A write to a private mapping copies it into a new anon; any
 *   other access maps the file page itself, read-only if private, and
 *   the mapping keeps the hold until it is unloaded. A shared mapping
 *   maps the page writable only on a write fault, which marks it dirty
 *   for the file system to write back (VOP_PUTPAGE). A read or execute
 *   fault also maps, read-only, the file's pages around it (the aligned
 *   SEGVN_AROUND pages) that are cached and not busy, where nothing is
 *   mapped and no anon stands in, so that a program walking a file or
 *   its text takes a fault per window rather than per page.
 * - Neither: a zero-filled anon.
 *
 * Paging: an anon's lock is held from finding its page (bringing it
 * back from swap if it is out, anon_getpage) until the page is mapped,
 * so the pager cannot take it in between; a new anon is published to
 * the pager only once it is mapped. A fault that cannot get a page
 * waits for the pager (page_wait) with no locks held, and tries again.
 *
 * The slot array is protected by the map's lock, held across the whole
 * fault, so faults on a private or anonymous segment are serialised.
 * Faults on a shared file mapping (no map) can race between LWPs; the
 * loser finds the page already mapped and drops its own hold. A fault
 * on a page that is mapped already (another LWP got there first, or a
 * write to a page about to become writable) keeps that translation.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/ipc.h>
#include <sys/kmem.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/vnode.h>

#include <machine/atomic.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/anon.h>
#include <vm/as.h>
#include <vm/hat.h>
#include <vm/page.h>
#include <vm/pageout.h>
#include <vm/pvn.h>
#include <vm/seg.h>
#include <vm/seg_vn.h>

static int segvn_dup(struct seg *, struct seg *);
static int segvn_unmap(struct seg *, vaddr_t, size_t);
static void segvn_free(struct seg *);
static int segvn_fault(struct seg *, vaddr_t, enum seg_rw);
static int segvn_setprot(struct seg *, unsigned int);
static int segvn_split(struct seg *, vaddr_t);
static int segvn_lock(struct seg *, int);
static int segvn_populate(struct seg *, vaddr_t, size_t);

static const struct seg_ops segvn_ops = {
        segvn_dup, segvn_unmap, segvn_free, segvn_fault, segvn_setprot,
        segvn_split, segvn_lock
};

static struct kmem_zone *segvn_zone;

static struct segvn_data *
segvn_data_alloc(void)
{
        struct segvn_data *svd;

        if (segvn_zone == NULL)
                segvn_zone = kmem_zone_init(sizeof(struct segvn_data),
                    "segvn");
        svd = kmem_zone_alloc(segvn_zone, KM_SLEEP);
        memset(svd, 0, sizeof(*svd));
        return svd;
}

static void
segvn_vnode_hold(struct vnode *vp)
{
        if (vp != NULL) {
                VN_HOLD(vp);
                (void)atomic_inc_32_nv(&vp->v_nmap);
        }
}

static void
segvn_vnode_rele(struct vnode *vp)
{
        if (vp != NULL) {
                (void)atomic_dec_32_nv(&vp->v_nmap);
                VN_RELE(vp);
        }
}

int
segvn_create(struct seg *seg, void *argsp)
{
        const struct segvn_crargs *a = argsp;
        struct segvn_data *svd;

        if ((a->prot & ~a->maxprot) != 0)
                return EACCES;
        if (a->type != MAP_SHARED && a->type != MAP_PRIVATE)
                return EINVAL;
        svd = segvn_data_alloc();
        svd->svd_vp = a->vp;
        svd->svd_offset = a->offset;
        svd->svd_type = a->type;
        svd->svd_prot = a->prot;
        svd->svd_maxprot = a->maxprot;
        svd->svd_anon_index = 0;
        svd->svd_amp = a->vp == NULL || a->type == MAP_PRIVATE ?
            amap_alloc(btop(seg->s_size)) : NULL;
        segvn_vnode_hold(a->vp);
        seg->s_ops = &segvn_ops;
        seg->s_data = svd;
        return 0;
}

/*
 * A System V shared memory attach (sys/kern/sys_shm.c): a shared
 * anonymous segment over the segment's own pages, whose index 0 is the
 * attach's first page. The attach is held already; each piece made of
 * this segment later (fork, a split) holds it again, and each piece
 * freed lets it go, so the segment counts its attaches.
 */
int
segvn_create_shm(struct seg *seg, void *argsp)
{
        const struct segvn_shmargs *a = argsp;
        struct segvn_data *svd;

        if ((a->prot & ~a->maxprot) != 0)
                return EACCES;
        svd = segvn_data_alloc();
        svd->svd_vp = NULL;
        svd->svd_offset = 0;
        svd->svd_type = MAP_SHARED;
        svd->svd_prot = a->prot;
        svd->svd_maxprot = a->maxprot;
        svd->svd_anon_index = 0;
        amap_hold(a->amp);
        svd->svd_amp = a->amp;
        svd->svd_shm = a->shm;
        svd->svd_shmbase = seg->s_base;
        seg->s_ops = &segvn_ops;
        seg->s_data = svd;
        return 0;
}

/* The System V segment seg is a piece of, and where it was attached. */
int
segvn_shm_info(struct seg *seg, void **shmp, vaddr_t *basep)
{
        struct segvn_data *svd = seg->s_data;

        if (seg->s_ops != &segvn_ops || svd->svd_shm == NULL)
                return 0;
        *shmp = svd->svd_shm;
        *basep = svd->svd_shmbase;
        return 1;
}

/*
 * Grow an anonymous segment upwards by len bytes (brk). a_lock is held
 * for update, and the range above must be free.
 */
int
segvn_extend(struct seg *seg, size_t len)
{
        struct segvn_data *svd = seg->s_data;
        struct anon_map *amp = svd->svd_amp;
        size_t need;

        if (svd->svd_vp != NULL || amp == NULL ||
            svd->svd_type != MAP_PRIVATE)
                return EINVAL;
        need = svd->svd_anon_index + btop(seg->s_size + len);
        mutex_lock(&amp->am_lock);
        (void)amap_grow(amp, need);
        mutex_unlock(&amp->am_lock);
        seg->s_size += len;
        /* A locked heap's new pages are locked too, or it does not grow. */
        if ((svd->svd_flags & SVD_LOCKED) != 0 &&
            segvn_populate(seg, seg->s_base + seg->s_size - len, len) != 0) {
                (void)segvn_unmap(seg, seg->s_base + seg->s_size - len, len);
                return EAGAIN;
        }
        return 0;
}

/*
 * hat_unload callback: a page-cache page's mapping held it. The page's
 * identity tells which kind it is, which is sound because an anon page
 * is never freed while still mapped: every path unloads a translation
 * before it releases the anon behind it.
 */
static void
segvn_unloaded(void *arg __unused, vaddr_t va __unused, paddr_t pa)
{
        struct page *pp = pa_to_page(pa);

        if (pp->p_vnode != NULL)
                page_rele(pp);
}

static void
segvn_unload(struct seg *seg, vaddr_t va, size_t npages)
{
        hat_unload(seg->s_as->a_hat, va, npages, segvn_unloaded, NULL);
}

static unsigned int
prot_attr(unsigned int prot)
{
        return ((prot & PROT_WRITE) != 0 ? HAT_WRITE : 0) |
            ((prot & PROT_EXEC) != 0 ? HAT_EXEC : 0);
}

/* The attributes of svd's translations with access prot. */
static unsigned int
seg_attr(const struct segvn_data *svd, unsigned int prot)
{
        return prot_attr(prot) |
            ((svd->svd_flags & SVD_LOCKED) != 0 ? HAT_LOCK : 0);
}

static int
segvn_dup(struct seg *seg, struct seg *nseg)
{
        struct segvn_data *svd = seg->s_data;
        struct segvn_data *nsvd = segvn_data_alloc();

        *nsvd = *svd;
        nsvd->svd_flags &= ~(unsigned int)SVD_LOCKED;   /* not inherited */
        if (svd->svd_amp != NULL) {
                if (svd->svd_type == MAP_PRIVATE) {
                        /*
                         * Share the anons, then make our own mappings of
                         * them read-only, so that whichever side writes
                         * first copies.
                         */
                        nsvd->svd_amp = amap_copy(svd->svd_amp,
                            svd->svd_anon_index, btop(seg->s_size));
                        nsvd->svd_anon_index = 0;
                        if ((svd->svd_prot & PROT_WRITE) != 0)
                                hat_chgprot(seg->s_as->a_hat, seg->s_base,
                                    btop(seg->s_size),
                                    seg_attr(svd, svd->svd_prot &
                                    ~PROT_WRITE));
                } else {
                        amap_hold(svd->svd_amp);
                }
        }
        segvn_vnode_hold(svd->svd_vp);
        if (svd->svd_shm != NULL)
                shm_attach_hold(svd->svd_shm);
        nseg->s_ops = &segvn_ops;
        nseg->s_data = nsvd;
        return 0;
}

/*
 * Release the anons of npages pages from va. A private segment's map is
 * shared only with the other pieces of the same segment after a split,
 * which own other slots; a shared segment's map may be another
 * process's too, and keeps its anons until the last reference goes.
 */
static void
segvn_free_anons(struct seg *seg, vaddr_t va, size_t npages)
{
        struct segvn_data *svd = seg->s_data;

        if (svd->svd_amp != NULL && (svd->svd_type == MAP_PRIVATE ||
            svd->svd_amp->am_ref == 1))
                amap_free_range(svd->svd_amp, svd->svd_anon_index +
                    btop(va - seg->s_base), npages);
}

static int
segvn_split(struct seg *seg, vaddr_t addr)
{
        struct segvn_data *svd = seg->s_data;
        struct segvn_data *nsvd;
        struct seg *nseg;
        size_t off = addr - seg->s_base;

        if (off == 0 || off >= seg->s_size || (off & PAGEOFFSET) != 0)
                return EINVAL;
        nseg = seg_alloc(seg->s_as, addr, seg->s_size - off);
        nsvd = segvn_data_alloc();
        *nsvd = *svd;
        nsvd->svd_offset += (off_t)off;
        nsvd->svd_anon_index += btop(off);
        if (nsvd->svd_amp != NULL)
                amap_hold(nsvd->svd_amp);
        segvn_vnode_hold(svd->svd_vp);
        if (svd->svd_shm != NULL)
                shm_attach_hold(svd->svd_shm);
        nseg->s_ops = &segvn_ops;
        nseg->s_data = nsvd;
        seg->s_size = off;
        return 0;
}

static int
segvn_unmap(struct seg *seg, vaddr_t addr, size_t len)
{
        struct segvn_data *svd = seg->s_data;
        vaddr_t end = seg->s_base + seg->s_size;
        int error;

        segvn_unload(seg, addr, btop(len));
        segvn_free_anons(seg, addr, btop(len));
        if (addr == seg->s_base) {
                seg->s_base += len;
                seg->s_size -= len;
                svd->svd_offset += (off_t)len;
                svd->svd_anon_index += btop(len);
                return 0;
        }
        if (addr + len == end) {
                seg->s_size -= len;
                return 0;
        }
        /* A hole in the middle: split, then drop the front of the tail. */
        if ((error = segvn_split(seg, addr)) != 0)
                return error;
        return segvn_unmap(seg->s_next, addr, len);
}

static void
segvn_free(struct seg *seg)
{
        struct segvn_data *svd = seg->s_data;

        segvn_unload(seg, seg->s_base, btop(seg->s_size));
        if (svd->svd_amp != NULL) {
                segvn_free_anons(seg, seg->s_base, btop(seg->s_size));
                amap_rele(svd->svd_amp);
        }
        segvn_vnode_rele(svd->svd_vp);
        if (svd->svd_shm != NULL)
                shm_attach_rele(svd->svd_shm);
        kmem_zone_free(segvn_zone, svd);
}

static int
segvn_setprot(struct seg *seg, unsigned int prot)
{
        struct segvn_data *svd = seg->s_data;

        if ((prot & ~svd->svd_maxprot) != 0)
                return EACCES;
        svd->svd_prot = prot;
        /* Faults map the pages again with the new protection. */
        segvn_unload(seg, seg->s_base, btop(seg->s_size));
        /* A locked segment's pages are mapped again now, to stay locked. */
        if ((svd->svd_flags & SVD_LOCKED) != 0)
                (void)segvn_populate(seg, seg->s_base, seg->s_size);
        return 0;
}

#define SEGVN_RACED     (-1)    /* the page was mapped already */

/*
 * Map pp at va with attr. A translation of the same page is kept and
 * only given attr, so that LWPs faulting on one page do not take each
 * other's mappings away (two of them doing so in turn can keep both
 * faulting for a long time); one of another page is replaced.
 * Returns FC_OK, FC_NOMEM, or SEGVN_RACED if a translation of pp was
 * there already, which the caller's own hold on pp is not needed for.
 */
static int
segvn_load(struct seg *seg, vaddr_t va, struct page *pp, unsigned int attr)
{
        struct hat *hat = seg->s_as->a_hat;
        unsigned int cur;
        paddr_t pa;
        int r;

        if (hat_probe(hat, va, &pa, &cur) && pa == page_to_pa(pp)) {
                if (cur != attr)
                        hat_chgprot(hat, va, 1, attr);
                return SEGVN_RACED;
        }
        segvn_unload(seg, va, 1);
        r = hat_memload(hat, va, page_to_pa(pp), attr);
        return r == 0 ? FC_OK : r == -1 ? SEGVN_RACED : FC_NOMEM;
}

#define SEGVN_RETRIES   8       /* waits for the pager before giving up */

/* A fault that reads its page in, counted against the process. */
static void
segvn_majflt(void)
{
        struct proc *p = curproc;

        if (p != NULL)
                atomic_add_64(&p->p_majflt, 1);
}
#define SEGVN_AROUND    16      /* pages mapped around a file fault */

/*
 * Map, read-only, the pages of svd's file around va (the aligned
 * SEGVN_AROUND pages within the segment) that are cached and not busy,
 * where nothing is mapped yet and, if the segment has a map, no anon
 * is in the slot (the map's lock held). Each mapping holds its page.
 */
static void
segvn_around(struct seg *seg, vaddr_t va)
{
        struct segvn_data *svd = seg->s_data;
        struct anon_map *amp = svd->svd_amp;
        struct hat *hat = seg->s_as->a_hat;
        unsigned int attr = seg_attr(svd, svd->svd_prot) &
            ~(unsigned int)HAT_WRITE;
        vaddr_t lo = va & ~(vaddr_t)(SEGVN_AROUND * PAGESIZE - 1);
        vaddr_t hi = lo + SEGVN_AROUND * PAGESIZE;
        vaddr_t end = seg->s_base + seg->s_size;

        if (lo < seg->s_base)
                lo = seg->s_base;
        if (hi > end || hi < lo)
                hi = end;
        for (vaddr_t a = lo; a < hi; a += PAGESIZE) {
                size_t idx = btop(a - seg->s_base);
                struct page *pp;
                unsigned int cur;
                paddr_t pa;
                int r;

                if (a == va || hat_probe(hat, a, &pa, &cur))
                        continue;
                if (amp != NULL && svd->svd_anon_index + idx < amp->am_npages &&
                    amp->am_slot[svd->svd_anon_index + idx] != NULL)
                        continue;
                pp = page_lookup_nowait(svd->svd_vp,
                    (uint64_t)(svd->svd_offset + (off_t)ptob(idx)) / PAGESIZE);
                if (pp == NULL)
                        continue;
                if ((r = hat_memload(hat, a, page_to_pa(pp), attr)) != 0) {
                        page_rele(pp);
                        if (r == -2)
                                break;          /* no table page */
                }
        }
}

/*
 * One try at the fault; FC_NOMEM if a page could not be had, which the
 * caller answers by waiting for the pager with no locks held.
 */
static int
segvn_fault1(struct seg *seg, vaddr_t va, enum seg_rw rw)
{
        struct segvn_data *svd = seg->s_data;
        struct anon_map *amp = svd->svd_amp;
        size_t idx = btop(va - seg->s_base);
        unsigned int attr = seg_attr(svd, svd->svd_prot);
        int private = svd->svd_type == MAP_PRIVATE;
        struct anon **slot = NULL;
        struct anon *ap;
        struct page *pp;
        int fc, error;

        if (amp != NULL) {
                mutex_lock(&amp->am_lock);
                if (svd->svd_anon_index + idx >= amp->am_npages)
                        (void)amap_grow(amp, svd->svd_anon_index + idx + 1);
                slot = &amp->am_slot[svd->svd_anon_index + idx];
        }

        if (slot != NULL && (ap = *slot) != NULL) {
                /* Held until the page is mapped: the pager is kept off. */
                anon_lock(ap);
                if (ap->an_page == NULL)
                        segvn_majflt();
                if ((error = anon_getpage(ap)) != 0) {
                        anon_unlock(ap);
                        fc = error == ENOMEM ? FC_NOMEM : FC_OBJERR;
                        goto out;
                }
                if (private && ap->an_ref > 1 && rw == S_WRITE) {
                        struct anon *nap = anon_copy(ap->an_page);

                        if (nap == NULL) {
                                anon_unlock(ap);
                                fc = FC_NOMEM;
                                goto out;
                        }
                        /*
                         * Drop our mapping of the shared anon before our
                         * reference: once released, it may be freed and
                         * its page reused at once by the other process's
                         * copy.
                         */
                        segvn_unload(seg, va, 1);
                        anon_unlock(ap);
                        *slot = nap;
                        anon_rele(ap);
                        if ((fc = segvn_load(seg, va, nap->an_page,
                            attr)) == FC_OK)
                                anon_publish(nap);
                } else {
                        if (private && ap->an_ref > 1)
                                attr &= ~(unsigned int)HAT_WRITE;
                        fc = segvn_load(seg, va, ap->an_page, attr);
                        /* One whose first mapping failed is published here. */
                        anon_publish(ap);
                        anon_unlock(ap);
                }
        } else if (svd->svd_vp != NULL) {
                off_t off = svd->svd_offset + (off_t)ptob(idx);

                /* One not cached is read in: a major fault. */
                if ((pp = page_lookup_nowait(svd->svd_vp,
                    (uint64_t)off / PAGESIZE)) != NULL)
                        page_rele(pp);
                else
                        segvn_majflt();
                if ((error = VOP_GETPAGE(svd->svd_vp, off, &pp, kcred)) != 0) {
                        fc = error == ENOMEM ? FC_NOMEM : FC_OBJERR;
                        goto out;
                }
                if (private && rw == S_WRITE) {
                        struct anon *nap = anon_copy(pp);

                        page_rele(pp);
                        if (nap == NULL) {
                                fc = FC_NOMEM;
                                goto out;
                        }
                        *slot = nap;
                        if ((fc = segvn_load(seg, va, nap->an_page,
                            attr)) == FC_OK)
                                anon_publish(nap);
                } else {
                        /*
                         * A shared mapping is writable only once a write
                         * fault has made the page dirty, so that the file
                         * system writes it back; it unloads the page
                         * before writing it, and the next write faults
                         * again. Pages a vnode keeps are its storage.
                         */
                        if (!private && rw == S_WRITE &&
                            (svd->svd_vp->v_pc.pc_flags & PC_KEEP) == 0)
                                page_setdirty(pp);
                        else if (private || (svd->svd_vp->v_pc.pc_flags &
                            PC_KEEP) == 0)
                                attr &= ~(unsigned int)HAT_WRITE;
                        /* The mapping takes over the hold. */
                        if ((fc = segvn_load(seg, va, pp, attr)) != FC_OK)
                                page_rele(pp);
                        if (fc == SEGVN_RACED)
                                fc = FC_OK;
                        if (fc == FC_OK && rw != S_WRITE &&
                            (svd->svd_flags & SVD_LOCKED) == 0)
                                segvn_around(seg, va);
                }
        } else {
                struct anon *nap = anon_zero();

                if (nap == NULL) {
                        fc = FC_NOMEM;
                        goto out;
                }
                if (slot == NULL)
                        panic("segvn_fault: anonymous segment without a map");
                *slot = nap;
                if ((fc = segvn_load(seg, va, nap->an_page, attr)) == FC_OK)
                        anon_publish(nap);
        }
out:
        if (amp != NULL)
                mutex_unlock(&amp->am_lock);
        return fc == SEGVN_RACED ? FC_OK : fc;
}

static int
segvn_fault(struct seg *seg, vaddr_t va, enum seg_rw rw)
{
        struct segvn_data *svd = seg->s_data;
        unsigned int need = rw == S_WRITE ? PROT_WRITE :
            rw == S_EXEC ? PROT_EXEC : PROT_READ;
        int fc;

        /*
         * A debugger's write (S_OTHER): a private segment's page becomes
         * the process's own copy, as a write would make it, but keeps
         * the segment's protection (segvn_fault1 maps with svd_prot), so
         * text stays read-only to the process. A shared one would write
         * the file or another process's memory: refused.
         */
        if (rw == S_OTHER) {
                if (svd->svd_type != MAP_PRIVATE)
                        return FC_PROT;
                rw = S_WRITE;
        } else if ((svd->svd_prot & need) == 0) {
                return FC_PROT;
        }
        for (int tries = 0;; tries++) {
                fc = segvn_fault1(seg, va, rw);
                if (fc != FC_NOMEM || tries == SEGVN_RETRIES ||
                    page_wait() != 0)
                        return fc;
        }
}

/*
 * Fault in len bytes of seg from va, as the segment's access allows, so
 * that a locked segment has every page it can: EAGAIN if memory ran
 * short. A page the backing file does not have (past its end) is left
 * out, and a segment with no access has nothing faulted in. a_lock is
 * held for update.
 */
static int
segvn_populate(struct seg *seg, vaddr_t va, size_t len)
{
        struct segvn_data *svd = seg->s_data;
        enum seg_rw rw;

        if ((svd->svd_prot & PROT_READ) != 0)
                rw = S_READ;
        else if ((svd->svd_prot & PROT_EXEC) != 0)
                rw = S_EXEC;
        else if ((svd->svd_prot & PROT_WRITE) != 0)
                rw = S_WRITE;
        else
                return 0;
        for (vaddr_t end = va + len; va < end; va += PAGESIZE)
                if (segvn_fault(seg, va, rw) == FC_NOMEM)
                        return EAGAIN;
        return 0;
}

/*
 * Lock seg in memory, let it go, or say whether it is locked (so_lock).
 * Its translations are made again either way, so that each has HAT_LOCK
 * as the segment now does; locking faults every page in.
 */
static int
segvn_lock(struct seg *seg, int op)
{
        struct segvn_data *svd = seg->s_data;
        int locked = (svd->svd_flags & SVD_LOCKED) != 0;

        if (op == SEGLK_QUERY)
                return locked;
        if (op == SEGLK_OFF) {
                if (locked) {
                        svd->svd_flags &= ~(unsigned int)SVD_LOCKED;
                        segvn_unload(seg, seg->s_base, btop(seg->s_size));
                }
                return 0;
        }
        if (!locked) {
                svd->svd_flags |= SVD_LOCKED;
                segvn_unload(seg, seg->s_base, btop(seg->s_size));
        }
        return segvn_populate(seg, seg->s_base, seg->s_size);
}

/*
 * What a word at va in a shared segment is, whichever process maps it:
 * the file's vnode and the offset in it, or the shared anon map and the
 * offset in that. 0 for a private segment (or not segvn's): the word is
 * the address space's own. For address waits (kern_lwp.c), which key a
 * shared word by this so that processes sharing it meet.
 */
int
segvn_shared_key(struct seg *seg, vaddr_t va, const void **objp,
    uint64_t *offp)
{
        struct segvn_data *svd = seg->s_data;

        if (seg->s_ops != &segvn_ops || svd->svd_type != MAP_SHARED)
                return 0;
        if (svd->svd_vp != NULL) {
                *objp = svd->svd_vp;
                *offp = (uint64_t)svd->svd_offset + (va - seg->s_base);
        } else if (svd->svd_amp != NULL) {
                *objp = svd->svd_amp;
                *offp = (uint64_t)ptob(svd->svd_anon_index) +
                    (va - seg->s_base);
        } else {
                return 0;
        }
        return 1;
}

/*
 * For /proc's PIOCMAP and PIOCOPENM: seg's protection, whether it is
 * shared, and the file it maps (NULL for anonymous memory; not held)
 * with the offset of its first page. 0 if seg is not segvn's. a_lock
 * is held.
 */
int
segvn_map_info(struct seg *seg, unsigned int *protp, int *sharedp,
    struct vnode **vpp, off_t *offp)
{
        struct segvn_data *svd = seg->s_data;

        if (seg->s_ops != &segvn_ops)
                return 0;
        *protp = svd->svd_prot;
        *sharedp = svd->svd_type == MAP_SHARED;
        *vpp = svd->svd_vp;
        *offp = svd->svd_offset;
        return 1;
}

/*
 * For a core file (kern/kern_core.c): whether to dump seg. *protp gets
 * its protection (0 if it is not segvn's: device memory) and *anonp
 * whether it maps no file, so that a page with no anon is zero and need
 * not be read (segvn_core_page). Device memory and unreadable mappings
 * are not dumped.
 * A mapping of a file that is not writable now is left to the file:
 * text and read-only data (and what relocation wrote before making it
 * read-only, which a debugger reading the file does not see).
 */
int
segvn_core_info(struct seg *seg, unsigned int *protp, int *anonp)
{
        struct segvn_data *svd = seg->s_data;

        *protp = 0;
        *anonp = 0;
        if (seg->s_ops != &segvn_ops)
                return 0;
        /* Its protection is told whether or not it is dumped. */
        *protp = svd->svd_prot;
        *anonp = svd->svd_vp == NULL;
        if ((svd->svd_prot & PROT_READ) == 0)
                return 0;
        if (svd->svd_vp != NULL && (svd->svd_prot & PROT_WRITE) == 0)
                return 0;
        return 1;
}

/* Whether an anonymous segment's page at va has ever been touched. */
int
segvn_core_page(struct seg *seg, vaddr_t va)
{
        struct segvn_data *svd = seg->s_data;
        struct anon_map *amp = svd->svd_amp;
        size_t idx = svd->svd_anon_index + btop(va - seg->s_base);
        int touched;

        if (amp == NULL)
                return 1;
        mutex_lock(&amp->am_lock);
        touched = idx < amp->am_npages && amp->am_slot[idx] != NULL;
        mutex_unlock(&amp->am_lock);
        return touched;
}

/* The file a shared segment maps, for msync(); NULL if none. */
struct vnode *
segvn_shared_vnode(struct seg *seg)
{
        struct segvn_data *svd = seg->s_data;

        if (seg->s_ops != &segvn_ops || svd->svd_type != MAP_SHARED)
                return NULL;
        return svd->svd_vp;
}
