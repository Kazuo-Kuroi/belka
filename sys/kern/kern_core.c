/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * Core files: what a process killed by a core-dumping signal leaves in
 * its current directory, for a debugger (<sys/core.h> has the layout).
 *
 * The LWP taking the signal parks the others (lwp_rendezvous, as forkall
 * does), so every LWP's registers stand still while they are written,
 * and the address space cannot change. Then:
 * - the file, "core", is opened by vn_open_core: made with mode 0600 and
 *   the process's credentials, or an existing regular file of the
 *   process's effective user with one link, emptied; a symbolic link is
 *   never followed;
 * - the notes: the process's /proc information, each LWP's status and
 *   registers, and its floating-point state;
 * - each mapping segvn says is worth it (segvn_core_info), a page at a
 *   time, read through the process's own address space (copyin). An
 *   anonymous mapping's untouched pages are skipped and stay holes; a
 *   page that cannot be read is written as zeros.
 * RLIMIT_CORE bounds the file: a mapping that would pass it is left out
 * whole (its p_filesz 0), so the file is always well formed; if the
 * headers and notes alone do not fit, there is no core.
 *
 * A process running set-id (its real, effective and saved ids differ)
 * leaves no core, since its memory may hold what its user may not see.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/core.h>
#include <sys/cred.h>
#include <sys/elf.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/procfs.h>
#include <sys/resource.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/md_var.h>

#include <vm/as.h>
#include <vm/seg.h>
#include <vm/seg_vn.h>

#define CORE_NAMESZ     sizeof(CORE_NOTE_NAME)          /* with its NUL */
#define ROUND4(n)       (((n) + 3) & ~(size_t)3)
#define NOTESZ(desc)    (sizeof(Elf64_Nhdr) + ROUND4(CORE_NAMESZ) + \
                            ROUND4(desc))

struct coreseg {
        vaddr_t         cs_base;
        size_t          cs_size;
        unsigned int    cs_prot;
        int             cs_anon;        /* untouched pages are holes */
        int             cs_dump;        /* contents in the file */
        uint64_t        cs_off;
};

/* Append a note at *pp. */
static void
core_note(unsigned char **pp, uint32_t type, const void *desc, size_t len)
{
        Elf64_Nhdr nh = { CORE_NAMESZ, (uint32_t)len, type };
        unsigned char *p = *pp;

        memcpy(p, &nh, sizeof(nh));
        p += sizeof(nh);
        memset(p, 0, ROUND4(CORE_NAMESZ));
        memcpy(p, CORE_NOTE_NAME, CORE_NAMESZ);
        p += ROUND4(CORE_NAMESZ);
        memset(p, 0, ROUND4(len));
        memcpy(p, desc, len);
        *pp = p + ROUND4(len);
}

/* One LWP's status note and floating-point note. */
static void
core_lwp_notes(unsigned char **pp, struct proc *p, struct lwp *l, int sig)
{
        unsigned char fx[CORE_FPREGSZ];
        struct prstatus st;
        int s;

        memset(&st, 0, sizeof(st));
        st.pr_pid = p->p_pid;
        st.pr_ppid = p->p_parent != NULL ? p->p_parent->p_pid : 0;
        st.pr_pgrp = p->p_pgid;
        st.pr_sid = p->p_sid;
        st.pr_lwpid = (int32_t)l->l_lwpid;
        st.pr_cursig = l == curlwp ? sig : 0;
        s = spin_lock(&p->p_siglock);
        st.pr_nlwp = p->p_nlwp;
        st.pr_sigpend = p->p_sigpend | l->l_sigpend;
        st.pr_sighold = l->l_sigmask;
        spin_unlock(&p->p_siglock, s);
        md_core_lwp(l, st.pr_reg, fx);
        core_note(pp, NT_PRSTATUS, &st, sizeof(st));
        core_note(pp, NT_PRFPREG, fx, sizeof(fx));
}

/*
 * The mappings, into a new array of *maxp entries (kmem, freed by the
 * caller), *np of them used. Only this LWP runs, so the layout holds
 * still between the count and the copy; the copy stops at the count all
 * the same.
 */
static struct coreseg *
core_segs(struct as *as, unsigned int *np, unsigned int *maxp)
{
        struct coreseg *cs;
        unsigned int n = 0, max;
        struct seg *seg;

        mraccess(&as->a_lock);
        max = as->a_nsegs;
        mrunlock(&as->a_lock);
        if (max == 0)
                max = 1;
        *maxp = max;
        cs = kmem_zalloc(max * sizeof(*cs), KM_SLEEP);
        mraccess(&as->a_lock);
        for (seg = as->a_segs; seg != NULL && n < max; seg = seg->s_next) {
                cs[n].cs_base = seg->s_base;
                cs[n].cs_size = seg->s_size;
                cs[n].cs_dump = segvn_core_info(seg, &cs[n].cs_prot,
                    &cs[n].cs_anon);
                n++;
        }
        mrunlock(&as->a_lock);
        *np = n;
        return cs;
}

/* Whether the anonymous page at va was ever touched. */
static int
core_touched(struct as *as, vaddr_t va)
{
        struct seg *seg;
        int touched = 0;

        mraccess(&as->a_lock);
        if ((seg = as_findseg(as, va)) != NULL)
                touched = segvn_core_page(seg, va);
        mrunlock(&as->a_lock);
        return touched;
}

/* Write a mapping's pages at its offset. */
static int
core_write_seg(struct vnode *vp, struct as *as, const struct coreseg *cs,
    unsigned char *page)
{
        int error;

        for (size_t done = 0; done < cs->cs_size; done += PAGESIZE) {
                vaddr_t va = cs->cs_base + done;

                if (cs->cs_anon && !core_touched(as, va))
                        continue;
                if (copyin((const void *)va, page, PAGESIZE) != 0)
                        memset(page, 0, PAGESIZE);
                if ((error = vn_rdwr(UIO_WRITE, vp, page, PAGESIZE,
                    (off_t)(cs->cs_off + done), 0, NULL)) != 0)
                        return error;
        }
        return 0;
}

static int
core_write(struct proc *p, int sig, uint64_t limit)
{
        struct prpsinfo *ps = kmem_zalloc(sizeof(*ps), KM_SLEEP);
        unsigned char *hdr = NULL, *page = NULL, *q;
        struct as *as = p->p_as;
        struct coreseg *cs;
        struct vnode *vp;
        struct vattr va;
        unsigned int nseg, maxseg, nlwp = 0;
        size_t notesz, hdrsz;
        uint64_t off;
        Elf64_Ehdr *eh;
        Elf64_Phdr *ph;
        int error;

        cs = core_segs(as, &nseg, &maxseg);
        for (struct lwp *l = p->p_lwps; l != NULL; l = l->l_next)
                nlwp++;
        notesz = NOTESZ(sizeof(struct prpsinfo)) +
            nlwp * (NOTESZ(sizeof(struct prstatus)) + NOTESZ(CORE_FPREGSZ));
        hdrsz = sizeof(Elf64_Ehdr) + (1 + nseg) * sizeof(Elf64_Phdr) + notesz;
        if (hdrsz > limit) {
                error = EFBIG;
                goto out;
        }
        off = (hdrsz + PAGESIZE - 1) & ~(uint64_t)(PAGESIZE - 1);
        for (unsigned int i = 0; i < nseg; i++) {
                if (!cs[i].cs_dump)
                        continue;
                if (off + cs[i].cs_size > limit) {
                        cs[i].cs_dump = 0;      /* past RLIMIT_CORE */
                        continue;
                }
                cs[i].cs_off = off;
                off += cs[i].cs_size;
        }

        hdr = kmem_zalloc(hdrsz, KM_SLEEP);
        eh = (Elf64_Ehdr *)hdr;
        memcpy(eh->e_ident, "\177ELF", 4);
        eh->e_ident[EI_CLASS] = ELFCLASS64;
        eh->e_ident[EI_DATA] = ELFDATA2LSB;
        eh->e_ident[EI_VERSION] = EV_CURRENT;
        eh->e_type = ET_CORE;
        eh->e_machine = EM_X86_64;
        eh->e_version = EV_CURRENT;
        eh->e_phoff = sizeof(Elf64_Ehdr);
        eh->e_ehsize = sizeof(Elf64_Ehdr);
        eh->e_phentsize = sizeof(Elf64_Phdr);
        eh->e_phnum = (uint16_t)(1 + nseg);
        ph = (Elf64_Phdr *)(hdr + sizeof(Elf64_Ehdr));
        ph[0].p_type = PT_NOTE;
        ph[0].p_offset = hdrsz - notesz;
        ph[0].p_filesz = notesz;
        ph[0].p_align = 4;
        for (unsigned int i = 0; i < nseg; i++) {
                Elf64_Phdr *s = &ph[1 + i];

                s->p_type = PT_LOAD;
                s->p_flags = ((cs[i].cs_prot & PROT_READ) != 0 ? PF_R : 0) |
                    ((cs[i].cs_prot & PROT_WRITE) != 0 ? PF_W : 0) |
                    ((cs[i].cs_prot & PROT_EXEC) != 0 ? PF_X : 0);
                s->p_offset = cs[i].cs_dump ? cs[i].cs_off : 0;
                s->p_vaddr = cs[i].cs_base;
                s->p_filesz = cs[i].cs_dump ? cs[i].cs_size : 0;
                s->p_memsz = cs[i].cs_size;
                s->p_align = PAGESIZE;
        }

        /* The notes: the process, then each LWP, this one first. */
        q = hdr + hdrsz - notesz;
        if (pr_psinfo(p->p_pid, ps) != 0)
                memset(ps, 0, sizeof(*ps));
        core_note(&q, NT_PRPSINFO, ps, sizeof(*ps));
        core_lwp_notes(&q, p, curlwp, sig);
        for (struct lwp *l = p->p_lwps; l != NULL; l = l->l_next)
                if (l != curlwp)
                        core_lwp_notes(&q, p, l, sig);

        if ((error = vn_open_core("core", 0600, &vp)) != 0)
                goto out;
        error = vn_rdwr(UIO_WRITE, vp, hdr, hdrsz, 0, 0, NULL);
        page = kmem_alloc(PAGESIZE, KM_SLEEP);
        for (unsigned int i = 0; i < nseg && error == 0; i++)
                if (cs[i].cs_dump)
                        error = core_write_seg(vp, as, &cs[i], page);
        if (error == 0) {
                /* Holes at the end still count. */
                memset(&va, 0, sizeof(va));
                va.va_mask = AT_SIZE;
                va.va_size = off;
                error = VOP_SETATTR(vp, &va, CRED());
        }
        (void)vn_close(vp, FWRITE);
out:
        if (page != NULL)
                kmem_free(page, PAGESIZE);
        if (hdr != NULL)
                kmem_free(hdr, hdrsz);
        kmem_free(cs, maxseg * sizeof(*cs));
        kmem_free(ps, sizeof(*ps));
        return error;
}

/*
 * The calling LWP's process is to die of sig: leave a core file if it
 * may. Returns 0 if one was written, so the process ends CLD_DUMPED.
 */
int
core_dump(int sig)
{
        struct proc *p = curproc;
        struct cred *cr = CRED();
        uint64_t limit = p->p_rlimit[RLIMIT_CORE].rlim_cur;
        int error;

        if (limit == 0 || p->p_as == NULL)
                return EFBIG;
        if (cr->cr_uid != cr->cr_ruid || cr->cr_uid != cr->cr_suid ||
            cr->cr_gid != cr->cr_rgid || cr->cr_gid != cr->cr_sgid)
                return EPERM;
        /* Another LWP is ending the process or forking it: no core. */
        if ((error = lwp_rendezvous()) != 0)
                return error;
        error = core_write(p, sig, limit);
        lwp_rendezvous_done();
        return error;
}
