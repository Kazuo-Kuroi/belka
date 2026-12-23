/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * exec: replace the calling process's image with a program.
 *
 * ELF-64 executables for amd64 are run, statically linked or naming a
 * program interpreter (PT_INTERP, the dynamic linker). Each PT_LOAD is
 * mapped privately from the file through seg_vn, so the text is the page
 * cache's own pages; the part of a page past p_filesz is zeroed, and the
 * rest of p_memsz is demand-zero. A position-independent program
 * (ET_DYN) is loaded at VM_PIE_BASE; the interpreter, which must be
 * ET_DYN and name none itself, at VM_INTERP_BASE. It starts first, and
 * finds the program through the auxiliary vector: AT_PHDR and AT_ENTRY
 * are the program's, AT_BASE the interpreter's load address, and
 * AT_EXECFN the program's path as exec was given it (for $ORIGIN). The
 * stack is RLIMIT_STACK of demand-zero memory below USRSTACK (at least
 * EXEC_MINSTACK, at most VM_STACK_SIZE, the space set aside for it),
 * all mapped at once as UnixWare does.
 *
 * The initial stack follows the AMD64 psABI, which UnixWare's own
 * layout matches: argc, the argv pointers and a NULL, the environment
 * pointers and a NULL, then the auxiliary vector (always present: the
 * psABI requires it even for static programs), then the strings. %rsp
 * points at argc and is 16-byte aligned.
 *
 * A program file with S_ISUID or S_ISGID set runs with its owner or
 * group as the effective user or group; either way the saved ids then
 * take the effective ones (POSIX). When the effective ids then differ
 * from the real ones, AT_SECURE tells the dynamic linker to ignore the
 * environment's library paths. On a file system mounted nosuid
 * (VFS_NOSUID; for a file reached through a loopback mount, that mount's
 * flag counts) the bits are ignored.
 *
 * A file that begins with "#!" is a script: its first line names an
 * interpreter, and perhaps one argument (the rest of the line, blanks
 * within it and all). The interpreter is run instead, with its own name,
 * that argument, the script's path as exec was given it, and then the
 * caller's arguments after the first. It must not be a script itself.
 * A script's S_ISUID and S_ISGID are ignored: the interpreter opens the
 * script by name, and by then the name may be another file's.
 *
 * Errors before the new address space replaces the old one are returned
 * to the caller; after that point there is nothing to return to, and
 * the process is killed, as in UnixWare. Once the program's headers are
 * known to be good, every other LWP of the process exits.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/elf.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/mman.h>
#include <sys/pathname.h>
#include <sys/proc.h>
#include <sys/ptimer.h>
#include <sys/prtrace.h>
#include <sys/signal.h>
#include <sys/stat.h>
#include <sys/sysent.h>
#include <sys/systm.h>
#include <sys/trace.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/vnode.h>
#include <sys/wait.h>

#include <machine/intr.h>
#include <machine/md_var.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/as.h>
#include <vm/hat.h>
#include <vm/seg_vn.h>

/* Holds EXEC_ARGMAX of one-byte strings, a pointer to each, and auxv. */
#define EXEC_MINSTACK   (4 * 1024 * 1024)
#define EXEC_MAXPHDR    32
#define NAUXV           10
#define EXEC_MAXLINE    1024            /* a script's first line */

struct execargs {
        char            *ea_buf;        /* argv strings, then env strings */
        size_t          ea_len;
        int             ea_argc;
        int             ea_envc;
};

struct execargs *
execargs_alloc(void)
{
        struct execargs *ea = kmem_zalloc(sizeof(*ea), KM_SLEEP);

        ea->ea_buf = kmem_alloc(EXEC_ARGMAX, KM_SLEEP);
        return ea;
}

void
execargs_free(struct execargs *ea)
{
        kmem_free(ea->ea_buf, EXEC_ARGMAX);
        kmem_free(ea, sizeof(*ea));
}

/* Append a kernel string, to argv or (isenv) to the environment. */
int
execargs_add(struct execargs *ea, const char *s, int isenv)
{
        size_t len = strlen(s) + 1;

        if (!isenv && ea->ea_envc != 0)
                panic("execargs_add: argument after the environment");
        if (len > EXEC_ARGMAX - ea->ea_len)
                return E2BIG;
        memcpy(ea->ea_buf + ea->ea_len, s, len);
        ea->ea_len += len;
        if (isenv)
                ea->ea_envc++;
        else
                ea->ea_argc++;
        return 0;
}

/* Append a user string. */
static int
execargs_copyin(struct execargs *ea, const char *us, int isenv)
{
        size_t done;
        int error;

        if (!isenv && ea->ea_envc != 0)
                panic("execargs_copyin: argument after the environment");
        error = copyinstr(us, ea->ea_buf + ea->ea_len,
            EXEC_ARGMAX - ea->ea_len, &done);
        if (error == ENAMETOOLONG)
                return E2BIG;
        if (error != 0)
                return error;
        ea->ea_len += done;
        if (isenv)
                ea->ea_envc++;
        else
                ea->ea_argc++;
        return 0;
}

/* Copy a user vector of string pointers, up to its NULL. */
int
execargs_copyin_vec(struct execargs *ea, char *const *uvec, int isenv)
{
        for (size_t i = 0; uvec != NULL; i++) {
                const char *us;
                int error;

                if ((error = copyin(&uvec[i], &us, sizeof(us))) != 0)
                        return error;
                if (us == NULL)
                        return 0;
                if ((error = execargs_copyin(ea, us, isenv)) != 0)
                        return error;
        }
        return 0;
}

static unsigned int
elf_prot(uint32_t flags)
{
        return ((flags & PF_R) != 0 ? PROT_READ : 0) |
            ((flags & PF_W) != 0 ? PROT_WRITE : 0) |
            ((flags & PF_X) != 0 ? PROT_EXEC : 0);
}

/* Read and check the ELF header and program headers of vp. */
/*
 * Read and check an ELF file's headers. An interpreter (interp) must be
 * ET_DYN and must not name an interpreter itself.
 */
static int
elf_read_headers(struct vnode *vp, Elf64_Ehdr *eh, Elf64_Phdr *ph,
    int interp)
{
        size_t resid;
        int error;

        if ((error = vn_rdwr(UIO_READ, vp, eh, sizeof(*eh), 0, 0,
            &resid)) != 0)
                return error;
        if (resid != 0 || eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' ||
            eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F' ||
            eh->e_ident[EI_CLASS] != ELFCLASS64 ||
            eh->e_ident[EI_DATA] != ELFDATA2LSB ||
            eh->e_machine != EM_X86_64 ||
            (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) ||
            (interp && eh->e_type != ET_DYN) ||
            eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0 ||
            eh->e_phnum > EXEC_MAXPHDR || eh->e_entry >= VM_USER_MAX ||
            (eh->e_type == ET_EXEC && eh->e_entry < VM_USER_MIN))
                return ENOEXEC;
        if ((error = vn_rdwr(UIO_READ, vp, ph, (size_t)eh->e_phnum *
            sizeof(*ph), (off_t)eh->e_phoff, 0, &resid)) != 0)
                return error;
        if (resid != 0)
                return ENOEXEC;
        for (int i = 0; interp && i < eh->e_phnum; i++) {
                if (ph[i].p_type == PT_INTERP)
                        return ENOEXEC;
        }
        return 0;
}

/*
 * The program interpreter ph names, held in *vpp, or NULL in *vpp if it
 * names none; its headers go in eh and iph.
 */
static int
elf_interp(struct vnode *vp, const Elf64_Ehdr *peh, const Elf64_Phdr *ph,
    struct vnode **vpp, Elf64_Ehdr *eh, Elf64_Phdr *iph)
{
        char *path = NULL;
        size_t resid, len = 0;
        int error;

        *vpp = NULL;
        for (int i = 0; i < peh->e_phnum; i++) {
                if (ph[i].p_type != PT_INTERP)
                        continue;
                if (path != NULL || ph[i].p_filesz < 2 ||
                    ph[i].p_filesz > MAXPATHLEN) {
                        error = ENOEXEC;
                        goto out;
                }
                len = (size_t)ph[i].p_filesz;
                path = kmem_alloc(len, KM_SLEEP);
                if ((error = vn_rdwr(UIO_READ, vp, path, len,
                    (off_t)ph[i].p_offset, 0, &resid)) != 0)
                        goto out;
                if (resid != 0 || path[len - 1] != '\0' ||
                    strlen(path) != len - 1) {
                        error = ENOEXEC;
                        goto out;
                }
        }
        if (path == NULL)
                return 0;
        if ((error = lookupname(path, FOLLOW, vpp)) != 0)
                goto out;
        if ((*vpp)->v_type != VREG)
                error = EACCES;
        else if ((error = VOP_ACCESS(*vpp, VEXEC, CRED())) == 0)
                error = elf_read_headers(*vpp, eh, iph, 1);
        if (error != 0) {
                VN_RELE(*vpp);
                *vpp = NULL;
        }
out:
        if (path != NULL)
                kmem_free(path, len);
        return error;
}

/*
 * Map an ELF file's segments into the new address space, each at its
 * address plus bias (an ET_DYN file's load address, else 0). *brkp gets
 * the end of the highest segment, *phdrp the address of the program
 * headers in the image, or 0.
 */
static int
elf_map(struct as *as, struct vnode *vp, const Elf64_Ehdr *eh,
    const Elf64_Phdr *ph, vaddr_t bias, vaddr_t *brkp, vaddr_t *phdrp)
{
        struct segvn_crargs a;
        vaddr_t brk = 0;
        int error;

        *phdrp = 0;
        for (int i = 0; i < eh->e_phnum; i++) {
                const Elf64_Phdr *p = &ph[i];
                vaddr_t va = p->p_vaddr + bias, vbase, fend, mend;
                off_t off;

                if (p->p_type != PT_LOAD || p->p_memsz == 0)
                        continue;
                if (p->p_filesz > p->p_memsz ||
                    (p->p_vaddr & PAGEOFFSET) != (p->p_offset & PAGEOFFSET) ||
                    va < bias || va < VM_USER_MIN ||
                    va >= USRSTACK - VM_STACK_SIZE ||
                    p->p_memsz > USRSTACK - VM_STACK_SIZE - va)
                        return ENOEXEC;
                vbase = ptrunc(va);
                off = (off_t)(p->p_offset - (va - vbase));
                fend = va + p->p_filesz;
                mend = va + p->p_memsz;
                a.prot = elf_prot(p->p_flags);
                a.maxprot = PROT_ALL;
                a.type = MAP_PRIVATE;
                if (p->p_filesz != 0) {
                        a.vp = vn_realvp(vp);   /* the file's pages */
                        a.offset = off;
                        if ((error = as_map(as, vbase, pround(fend) - vbase,
                            segvn_create, &a)) != 0)
                                return error;
                        /* A partial last page is zeroed past filesz. */
                        if (mend > fend && (fend & PAGEOFFSET) != 0 &&
                            (a.prot & PROT_WRITE) == 0)
                                return ENOEXEC;
                }
                if (pround(mend) > pround(fend)) {
                        vaddr_t zbase = p->p_filesz != 0 ? pround(fend) :
                            vbase;

                        a.vp = NULL;
                        a.offset = 0;
                        if ((error = as_map(as, zbase, pround(mend) - zbase,
                            segvn_create, &a)) != 0)
                                return error;
                }
                if (p->p_offset <= eh->e_phoff && eh->e_phoff +
                    (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) <=
                    p->p_offset + p->p_filesz)
                        *phdrp = va + (eh->e_phoff - p->p_offset);
                if (pround(mend) > brk)
                        brk = pround(mend);
        }
        if (brk == 0)
                return ENOEXEC;
        *brkp = brk;
        return 0;
}

/*
 * The stack: RLIMIT_STACK of demand-zero memory below USRSTACK, kept
 * between EXEC_MINSTACK, which always holds the arguments, and
 * VM_STACK_SIZE.
 */
static int
exec_map_stack(struct as *as)
{
        rlim_t size = rlimit_cur(curproc, RLIMIT_STACK);
        struct segvn_crargs a;

        if (size > VM_STACK_SIZE)
                size = VM_STACK_SIZE;
        if (size < EXEC_MINSTACK)
                size = EXEC_MINSTACK;
        size &= ~(rlim_t)PAGEOFFSET;

        a.vp = NULL;
        a.offset = 0;
        a.type = MAP_PRIVATE;
        a.prot = PROT_READ | PROT_WRITE;
        a.maxprot = PROT_ALL;
        return as_map(as, USRSTACK - (vaddr_t)size, (size_t)size,
            segvn_create, &a);
}

/* Zero the parts of partial last pages past p_filesz, in the new image. */
static int
elf_zero_tails(const Elf64_Ehdr *eh, const Elf64_Phdr *ph, vaddr_t bias)
{
        static const char zeros[PAGESIZE];

        for (int i = 0; i < eh->e_phnum; i++) {
                const Elf64_Phdr *p = &ph[i];
                vaddr_t fend = p->p_vaddr + bias + p->p_filesz;
                int error;

                if (p->p_type != PT_LOAD || p->p_filesz == 0 ||
                    p->p_memsz <= p->p_filesz || (fend & PAGEOFFSET) == 0)
                        continue;
                if ((error = copyout(zeros, (void *)(uintptr_t)fend,
                    pround(fend) - fend)) != 0)
                        return error;
        }
        return 0;
}

/*
 * Make ea's arguments those of a script's interpreter: interp, then arg
 * unless it is NULL, then path, for the first argument there was.
 */
static int
execargs_script(struct execargs *ea, const char *interp, const char *arg,
    const char *path)
{
        size_t ilen = strlen(interp) + 1;
        size_t alen = arg != NULL ? strlen(arg) + 1 : 0;
        size_t plen = strlen(path) + 1;
        size_t new = ilen + alen + plen;
        size_t old = ea->ea_argc > 0 ? strlen(ea->ea_buf) + 1 : 0;

        if (new > EXEC_ARGMAX - (ea->ea_len - old))
                return E2BIG;
        memmove(ea->ea_buf + new, ea->ea_buf + old, ea->ea_len - old);
        memcpy(ea->ea_buf, interp, ilen);
        if (arg != NULL)
                memcpy(ea->ea_buf + ilen, arg, alen);
        memcpy(ea->ea_buf + ilen + alen, path, plen);
        ea->ea_len += new - old;
        ea->ea_argc += (arg != NULL ? 3 : 2) - (ea->ea_argc > 0 ? 1 : 0);
        return 0;
}

/*
 * If vp, the file at path, is a script, put its interpreter's path in
 * line (EXEC_MAXLINE bytes) and change ea for it. If it is not, line is
 * left an empty string.
 */
static int
exec_script(struct vnode *vp, const char *path, struct execargs *ea,
    char *line)
{
        char *c, *end, *interp, *arg = NULL;
        size_t resid;
        int error;

        if ((error = vn_rdwr(UIO_READ, vp, line, EXEC_MAXLINE, 0, 0,
            &resid)) != 0)
                return error;
        end = line + (EXEC_MAXLINE - resid);
        if (end - line < 2 || line[0] != '#' || line[1] != '!') {
                line[0] = '\0';
                return 0;
        }
        for (c = line + 2; c < end && *c != '\n'; c++) {
                if (*c == '\0')
                        return ENOEXEC;
        }
        if (c == line + EXEC_MAXLINE)
                return ENOEXEC;         /* too long, or never ends */
        while (c > line + 2 && (c[-1] == ' ' || c[-1] == '\t'))
                c--;
        *c = '\0';
        for (c = line + 2; *c == ' ' || *c == '\t'; c++)
                ;
        if (*c == '\0')
                return ENOEXEC;
        interp = c;
        while (*c != '\0' && *c != ' ' && *c != '\t')
                c++;
        if (*c != '\0') {
                *c++ = '\0';
                while (*c == ' ' || *c == '\t')
                        c++;
                arg = c;
        }
        if ((error = execargs_script(ea, interp, arg, path)) != 0)
                return error;
        memmove(line, interp, strlen(interp) + 1);
        return 0;
}

/* The regular file at path, which the caller may execute, held in *vpp. */
static int
exec_open(const char *path, struct vnode **vpp)
{
        int error;

        if ((error = lookupname(path, FOLLOW, vpp)) != 0)
                return error;
        error = (*vpp)->v_type != VREG ? EACCES :
            VOP_ACCESS(*vpp, VEXEC, CRED());
        if (error != 0)
                VN_RELE(*vpp);
        return error;
}

/*
 * Lay out and copy the initial stack, with path (the program's, as exec
 * was given it) for AT_EXECFN. Returns the user %rsp, or 0.
 */
static uint64_t
exec_stack(const struct execargs *ea, const char *path,
    const Elf64_Ehdr *eh, vaddr_t phdr, vaddr_t entry, vaddr_t base, int secure)
{
        size_t nptr = 1 + (size_t)ea->ea_argc + 1 + (size_t)ea->ea_envc + 1;
        size_t vecsize = nptr * 8 + NAUXV * sizeof(Elf64_auxv_t);
        vaddr_t strbase = (USRSTACK - ea->ea_len) & ~(vaddr_t)15;
        size_t pathlen = strlen(path) + 1;
        vaddr_t fnbase = strbase - pathlen;
        vaddr_t sp = (fnbase - vecsize) & ~(vaddr_t)15;
        uint64_t *vec = kmem_zalloc(vecsize, KM_SLEEP);
        Elf64_auxv_t *aux;
        size_t n = 0, off = 0;
        int error;

        vec[n++] = (uint64_t)ea->ea_argc;
        for (int i = 0; i < ea->ea_argc + ea->ea_envc; i++) {
                if (i == ea->ea_argc)
                        vec[n++] = 0;
                vec[n++] = strbase + off;
                off += strlen(ea->ea_buf + off) + 1;
        }
        if (ea->ea_envc == 0 && ea->ea_argc >= 0)
                vec[n++] = 0;
        vec[n++] = 0;
        aux = (Elf64_auxv_t *)(void *)&vec[n];
        aux[0].a_type = AT_PHDR;
        aux[0].a_val = phdr;
        aux[1].a_type = AT_PHENT;
        aux[1].a_val = sizeof(Elf64_Phdr);
        aux[2].a_type = AT_PHNUM;
        aux[2].a_val = eh->e_phnum;
        aux[3].a_type = AT_PAGESZ;
        aux[3].a_val = PAGESIZE;
        aux[4].a_type = AT_ENTRY;
        aux[4].a_val = entry;
        aux[5].a_type = AT_BASE;
        aux[5].a_val = base;
        aux[6].a_type = AT_FLAGS;
        aux[6].a_val = 0;
        aux[7].a_type = AT_EXECFN;
        aux[7].a_val = fnbase;
        aux[8].a_type = AT_SECURE;
        aux[8].a_val = (uint64_t)secure;
        aux[9].a_type = AT_NULL;
        aux[9].a_val = 0;

        error = copyout(ea->ea_buf, (void *)(uintptr_t)strbase, ea->ea_len);
        if (error == 0)
                error = copyout(path, (void *)(uintptr_t)fnbase, pathlen);
        if (error == 0)
                error = copyout(vec, (void *)(uintptr_t)sp, vecsize);
        kmem_free(vec, vecsize);
        return error == 0 ? sp : 0;
}

/*
 * Give p, now running a program whose file has the attributes va, the
 * ids it runs with (see the top of this file). Returns whether the new
 * image is to be told AT_SECURE. Only p's one LWP is left.
 */
static int
exec_setid(struct proc *p, const struct vattr *va)
{
        struct cred *cr, *ncr;
        int secure;

        mutex_lock(&p->p_lock);
        cr = p->p_cred;
        ncr = crdup(cr);
        if ((va->va_mode & S_ISUID) != 0)
                ncr->cr_uid = va->va_uid;
        if ((va->va_mode & S_ISGID) != 0)
                ncr->cr_gid = va->va_gid;
        ncr->cr_suid = ncr->cr_uid;
        ncr->cr_sgid = ncr->cr_gid;
        secure = ncr->cr_uid != ncr->cr_ruid || ncr->cr_gid != ncr->cr_rgid;
        if (ncr->cr_uid != cr->cr_uid || ncr->cr_gid != cr->cr_gid ||
            ncr->cr_suid != cr->cr_suid || ncr->cr_sgid != cr->cr_sgid)
                cred_setproc(p, ncr);
        else
                crfree(ncr);
        mutex_unlock(&p->p_lock);
        cred_refresh(curlwp);
        /*
         * A tracer who is not the superuser cannot follow it into another
         * identity: the tracing is let go, and its files see it gone.
         */
        if (secure && PRTRACE(p) != NULL &&
            (PRTRACE(p)->pt_flags & PT_UNPRIV) != 0)
                prtrace_detach(p);
        return secure;
}

/*
 * Run the program at path (a kernel string) in the calling process,
 * with the arguments in ea, which is freed. Returns an error only if the
 * old image is intact; on success the LWP's registers are those of the
 * new program.
 */
int
exec_common(const char *path, struct execargs *ea)
{
        struct lwp *l = curlwp;
        struct proc *p = l->l_proc;
        Elf64_Ehdr eh, ieh;
        Elf64_Phdr *ph = kmem_alloc(2 * EXEC_MAXPHDR * sizeof(*ph), KM_SLEEP);
        Elf64_Phdr *iph = ph + EXEC_MAXPHDR;
        struct vnode *vp, *ivp = NULL;
        struct as *nas, *oas;
        vaddr_t brk, phdr, ibrk, iphdr, bias, ibias = 0, entry;
        struct vattr va;
        uint64_t sp;
        const char *base = path, *file = path;
        char *line = kmem_alloc(EXEC_MAXLINE, KM_SLEEP);
        int error, s;
        int secure;

        if ((error = exec_open(path, &vp)) != 0)
                goto fail;
        if ((error = exec_script(vp, path, ea, line)) != 0)
                goto fail_vp;
        if (line[0] != '\0') {
                /* From here on the interpreter is the program. */
                VN_RELE(vp);
                file = line;
                if ((error = exec_open(file, &vp)) != 0)
                        goto fail;
        }
        if ((error = elf_read_headers(vp, &eh, ph, 0)) != 0 ||
            (error = elf_interp(vp, &eh, ph, &ivp, &ieh, iph)) != 0)
                goto fail_vp;
        va.va_mask = AT_ALL;
        if ((error = VOP_GETATTR(vp, &va, CRED())) != 0)
                goto fail_vp;
        if ((vp->v_vfsp->vfs_flag & VFS_NOSUID) != 0)
                va.va_mode &= ~(S_ISUID | S_ISGID);
        bias = eh.e_type == ET_DYN ? VM_PIE_BASE : 0;
        entry = eh.e_entry + bias;
        if (ivp != NULL)
                ibias = VM_INTERP_BASE;
        /*
         * The new image gets the calling LWP only: the others exit now.
         * If another LWP is already ending the process, so do we.
         */
        if (proc_single(0) != 0) {
                VN_RELE(vp);
                if (ivp != NULL)
                        VN_RELE(ivp);
                kmem_free(ph, 2 * EXEC_MAXPHDR * sizeof(*ph));
                kmem_free(line, EXEC_MAXLINE);
                execargs_free(ea);
                lwp_exit();
        }
        nas = as_alloc();
        if ((error = elf_map(nas, vp, &eh, ph, bias, &brk, &phdr)) != 0 ||
            (ivp != NULL && (error = elf_map(nas, ivp, &ieh, iph, ibias,
            &ibrk, &iphdr)) != 0) ||
            (error = exec_map_stack(nas)) != 0) {
                as_free(nas);
                goto fail_vp;
        }

        nas->a_brkbase = brk;
        sproc_notify_exit(p);
        sproc_unblock_on_exec(p);
        sproc_detach(p, 0);
        /* The point of no return: switch to the new image. */
        mutex_lock(&proctree_lock);     /* for others reading p_as */
        s = splhi();
        oas = p->p_as;
        p->p_as = nas;
        hat_activate(nas->a_hat);
        splx(s);
        mutex_unlock(&proctree_lock);
        if (oas != NULL) {
                sproc_drop_stack(p, oas);
                as_free(oas);
        }
        VN_RELE(vp);            /* the mappings hold it */
        if (ivp != NULL)
                VN_RELE(ivp);

        secure = exec_setid(p, &va);
        if (elf_zero_tails(&eh, ph, bias) != 0 ||
            (ivp != NULL && elf_zero_tails(&ieh, iph, ibias) != 0) ||
            (sp = exec_stack(ea, file, &eh, phdr, entry, ibias,
            secure)) == 0) {
                kmem_free(ph, 2 * EXEC_MAXPHDR * sizeof(*ph));
                kmem_free(line, EXEC_MAXLINE);
                execargs_free(ea);
                proc_exit(CLD_KILLED, SIGKILL);
        }
        mutex_lock(&p->p_lock);
        for (const char *c = path; *c != '\0'; c++) {
                if (*c == '/')
                        base = c + 1;
        }
        memset(p->p_comm, 0, PSCOMSIZ);
        for (size_t i = 0; i + 1 < PSCOMSIZ && base[i] != '\0'; i++)
                p->p_comm[i] = base[i];
        if (tr_active)
                tr_exec(p);
        /* The arguments, joined by spaces, as /proc shows them. */
        memset(p->p_psargs, 0, PSARGSZ);
        {
                size_t n = 0;
                const char *a = ea->ea_buf;

                for (int i = 0; i < ea->ea_argc && n + 1 < PSARGSZ; i++) {
                        if (i > 0)
                                p->p_psargs[n++] = ' ';
                        for (; *a != '\0' && n + 1 < PSARGSZ; a++)
                                p->p_psargs[n++] = *a;
                        a += strlen(a) + 1;
                }
        }
        mutex_unlock(&p->p_lock);
        fd_close_exec(p);
        sig_exec(p);
        ptimer_exit(p);
        md_setregs(l, ivp != NULL ? ieh.e_entry + ibias : entry, sp);
        kmem_free(ph, 2 * EXEC_MAXPHDR * sizeof(*ph));
        kmem_free(line, EXEC_MAXLINE);
        execargs_free(ea);
        return 0;

fail_vp:
        VN_RELE(vp);
        if (ivp != NULL)
                VN_RELE(ivp);
fail:
        kmem_free(ph, 2 * EXEC_MAXPHDR * sizeof(*ph));
        kmem_free(line, EXEC_MAXLINE);
        execargs_free(ea);
        return error;
}

/* execve(path, argv, envp) and exec(path, argv). */
static int
exec_syscall(const char *upath, char *const *uargv, char *const *uenvp)
{
        char *path = kmem_alloc(MAXPATHLEN, KM_SLEEP);
        struct execargs *ea = execargs_alloc();
        int error;

        if ((error = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0 ||
            (error = execargs_copyin_vec(ea, uargv, 0)) != 0 ||
            (error = execargs_copyin_vec(ea, uenvp, 1)) != 0) {
                execargs_free(ea);
                kmem_free(path, MAXPATHLEN);
                return error;
        }
        error = exec_common(path, ea);
        kmem_free(path, MAXPATHLEN);
        return error != 0 ? error : EJUSTRETURN;
}

int
sys_execve(const uint64_t *args, uint64_t *rv __unused)
{
        return exec_syscall((const char *)(uintptr_t)args[0],
            (char *const *)(uintptr_t)args[1],
            (char *const *)(uintptr_t)args[2]);
}

int
sys_exec(const uint64_t *args, uint64_t *rv __unused)
{
        return exec_syscall((const char *)(uintptr_t)args[0],
            (char *const *)(uintptr_t)args[1], NULL);
}
