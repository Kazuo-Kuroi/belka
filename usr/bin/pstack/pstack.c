/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * pstack core [program]: what a core file (<sys/core.h>) says of the
 * process that left it: its command, the signal that ended it, and for
 * each LWP its registers and its stack, innermost call first.
 *
 * A stack is followed through its frame pointers (%rbp) while they make
 * sense: each frame above the last, within the stack. Code built
 * without them (-O2 drops them on x86-64) leaves the chain short; then
 * the words on the stack that point into code are shown instead,
 * marked '?', which may include stale ones (but not the start of a
 * known function: that is a pointer to it, never a return address).
 *
 * Addresses are named from the program's symbols if it is given and is
 * not position-independent (whose load address the core does not say),
 * as symbol+offset; others are shown bare. A process id is not taken:
 * only core files are read.
 */

#define _GNU_SOURCE

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "../../../sys/sys/core.h"
#include "../../../sys/sys/procfs.h"

#define MAXPH           4096
#define MAXFRAMES       64
#define SCANWORDS       1024

static const char *prog = "pstack";

struct core {
        int             fd;
        Elf64_Ehdr      eh;
        Elf64_Phdr      *ph;
        unsigned char   *notes;
        size_t          notesz;
};

struct sym {
        uint64_t        addr;
        uint64_t        size;
        char            *name;
};

static struct sym *syms;
static size_t nsyms;

static void
die(const char *what, const char *why)
{
        fprintf(stderr, "%s: %s: %s\n", prog, what, why);
        exit(1);
}

static void
core_open(const char *path, struct core *c)
{
        size_t phsz;

        if ((c->fd = open(path, O_RDONLY)) < 0)
                die(path, strerror(errno));
        if (pread(c->fd, &c->eh, sizeof(c->eh), 0) != sizeof(c->eh) ||
            memcmp(c->eh.e_ident, ELFMAG, SELFMAG) != 0 ||
            c->eh.e_ident[EI_CLASS] != ELFCLASS64 || c->eh.e_type != ET_CORE)
                die(path, "not a core file");
        if (c->eh.e_machine != EM_X86_64 || c->eh.e_phnum == 0 ||
            c->eh.e_phnum > MAXPH ||
            c->eh.e_phentsize != sizeof(Elf64_Phdr))
                die(path, "not a Belka core file");
        phsz = c->eh.e_phnum * sizeof(Elf64_Phdr);
        if ((c->ph = malloc(phsz)) == NULL ||
            pread(c->fd, c->ph, phsz, (off_t)c->eh.e_phoff) != (ssize_t)phsz)
                die(path, "cannot read its segments");
        if (c->ph[0].p_type != PT_NOTE || c->ph[0].p_filesz > 16 << 20)
                die(path, "no notes");
        c->notesz = c->ph[0].p_filesz;
        if ((c->notes = malloc(c->notesz)) == NULL ||
            pread(c->fd, c->notes, c->notesz, (off_t)c->ph[0].p_offset) !=
            (ssize_t)c->notesz)
                die(path, "cannot read its notes");
}

/* The index-th Belka note of type, and its length; or NULL. */
static const void *
core_note(const struct core *c, uint32_t type, int index, size_t *lenp)
{
        size_t off = 0;

        while (off + sizeof(Elf64_Nhdr) <= c->notesz) {
                const Elf64_Nhdr *nh = (const void *)(c->notes + off);
                size_t name = off + sizeof(*nh);
                size_t desc = name + ((nh->n_namesz + 3) & ~(size_t)3);
                size_t next = desc + ((nh->n_descsz + 3) & ~(size_t)3);

                if (next > c->notesz || next <= off)
                        break;
                if (nh->n_type == type &&
                    nh->n_namesz == sizeof(CORE_NOTE_NAME) &&
                    memcmp(c->notes + name, CORE_NOTE_NAME,
                    sizeof(CORE_NOTE_NAME)) == 0 && index-- == 0) {
                        *lenp = nh->n_descsz;
                        return c->notes + desc;
                }
                off = next;
        }
        return NULL;
}

/* The segment holding va, or NULL. */
static const Elf64_Phdr *
core_seg(const struct core *c, uint64_t va)
{
        for (int i = 1; i < c->eh.e_phnum; i++) {
                const Elf64_Phdr *p = &c->ph[i];

                if (p->p_type == PT_LOAD && va >= p->p_vaddr &&
                    va - p->p_vaddr < p->p_memsz)
                        return p;
        }
        return NULL;
}

/* A word of the process's memory, if the core has it. */
static int
core_word(const struct core *c, uint64_t va, uint64_t *w)
{
        const Elf64_Phdr *p = core_seg(c, va);

        if (p == NULL || p->p_filesz == 0 || va - p->p_vaddr + 8 > p->p_memsz)
                return -1;
        *w = 0;
        (void)pread(c->fd, w, 8, (off_t)(p->p_offset + (va - p->p_vaddr)));
        return 0;
}

/* Whether va is in an executable mapping. */
static int
is_code(const struct core *c, uint64_t va)
{
        const Elf64_Phdr *p = core_seg(c, va);

        return p != NULL && (p->p_flags & PF_X) != 0;
}

static int
sym_cmp(const void *a, const void *b)
{
        const struct sym *x = a, *y = b;

        return x->addr < y->addr ? -1 : x->addr > y->addr;
}

/* The program's function symbols, if it is one we can place. */
static void
load_syms(const char *path)
{
        Elf64_Ehdr eh;
        Elf64_Shdr *sh;
        size_t shsz;
        int fd;

        if ((fd = open(path, O_RDONLY)) < 0)
                die(path, strerror(errno));
        if (pread(fd, &eh, sizeof(eh), 0) != sizeof(eh) ||
            memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
            eh.e_ident[EI_CLASS] != ELFCLASS64 ||
            eh.e_shentsize != sizeof(Elf64_Shdr) || eh.e_shnum == 0)
                die(path, "not a 64-bit ELF program");
        if (eh.e_type != ET_EXEC) {
                fprintf(stderr, "%s: %s: position-independent; "
                    "addresses are not named\n", prog, path);
                close(fd);
                return;
        }
        shsz = eh.e_shnum * sizeof(Elf64_Shdr);
        if ((sh = malloc(shsz)) == NULL ||
            pread(fd, sh, shsz, (off_t)eh.e_shoff) != (ssize_t)shsz)
                die(path, "cannot read its sections");
        /* .symtab if it has one, else .dynsym. */
        for (int pass = 0; pass < 2 && nsyms == 0; pass++) {
                uint32_t want = pass == 0 ? SHT_SYMTAB : SHT_DYNSYM;

                for (int i = 0; i < eh.e_shnum; i++) {
                        Elf64_Shdr *s = &sh[i], *str;
                        Elf64_Sym *tab;
                        char *strs;
                        size_t n;

                        if (s->sh_type != want || s->sh_link >= eh.e_shnum ||
                            s->sh_entsize != sizeof(Elf64_Sym))
                                continue;
                        str = &sh[s->sh_link];
                        n = s->sh_size / sizeof(Elf64_Sym);
                        tab = malloc(s->sh_size);
                        strs = malloc(str->sh_size + 1);
                        syms = realloc(syms, (nsyms + n) * sizeof(*syms));
                        if (tab == NULL || strs == NULL || syms == NULL)
                                die(path, "out of memory");
                        if (pread(fd, tab, s->sh_size, (off_t)s->sh_offset) !=
                            (ssize_t)s->sh_size || pread(fd, strs,
                            str->sh_size, (off_t)str->sh_offset) !=
                            (ssize_t)str->sh_size)
                                die(path, "cannot read its symbols");
                        strs[str->sh_size] = '\0';
                        for (size_t j = 0; j < n; j++) {
                                if (ELF64_ST_TYPE(tab[j].st_info) != STT_FUNC ||
                                    tab[j].st_value == 0 ||
                                    tab[j].st_name >= str->sh_size)
                                        continue;
                                syms[nsyms].addr = tab[j].st_value;
                                syms[nsyms].size = tab[j].st_size;
                                syms[nsyms].name = strdup(strs + tab[j].st_name);
                                nsyms++;
                        }
                        free(tab);
                        free(strs);
                }
        }
        qsort(syms, nsyms, sizeof(*syms), sym_cmp);
        free(sh);
        close(fd);
}

/* Whether a function starts at va: a pointer to it, not a return address. */
static int
sym_start(uint64_t va)
{
        size_t lo = 0, hi = nsyms;

        while (lo < hi) {
                size_t mid = (lo + hi) / 2;

                if (syms[mid].addr < va)
                        lo = mid + 1;
                else
                        hi = mid;
        }
        return lo < nsyms && syms[lo].addr == va;
}

/* Print va, named if a symbol holds it. */
static void
print_addr(uint64_t va)
{
        size_t lo = 0, hi = nsyms;

        printf("%016llx", (unsigned long long)va);
        while (lo < hi) {
                size_t mid = (lo + hi) / 2;

                if (syms[mid].addr <= va)
                        lo = mid + 1;
                else
                        hi = mid;
        }
        if (lo > 0) {
                const struct sym *s = &syms[lo - 1];

                if (va - s->addr < (s->size != 0 ? s->size : 1)) {
                        printf(" %s+0x%llx", s->name,
                            (unsigned long long)(va - s->addr));
                        return;
                }
        }
}

static const char *const signame[] = {
        [1] = "SIGHUP", [2] = "SIGINT", [3] = "SIGQUIT", [4] = "SIGILL",
        [5] = "SIGTRAP", [6] = "SIGABRT", [7] = "SIGEMT", [8] = "SIGFPE",
        [9] = "SIGKILL", [10] = "SIGBUS", [11] = "SIGSEGV", [12] = "SIGSYS",
        [13] = "SIGPIPE", [14] = "SIGALRM", [15] = "SIGTERM",
        [30] = "SIGXCPU", [31] = "SIGXFSZ",
};

static void
print_regs(const int64_t *r)
{
        static const struct {
                const char *name;
                int reg;
        } regs[] = {
                { "rax", REG_RAX }, { "rbx", REG_RBX }, { "rcx", REG_RCX },
                { "rdx", REG_RDX }, { "rsi", REG_RSI }, { "rdi", REG_RDI },
                { "rbp", REG_RBP }, { "rsp", REG_RSP }, { "r8", REG_R8 },
                { "r9", REG_R9 }, { "r10", REG_R10 }, { "r11", REG_R11 },
                { "r12", REG_R12 }, { "r13", REG_R13 }, { "r14", REG_R14 },
                { "r15", REG_R15 }, { "rip", REG_RIP }, { "rfl", REG_RFL },
        };

        for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
                printf("  %4s %016llx%s", regs[i].name,
                    (unsigned long long)r[regs[i].reg],
                    i % 3 == 2 ? "\n" : "");
}

static const char *
sig_name(int sig)
{
        if (sig > 0 && (size_t)sig < sizeof(signame) / sizeof(signame[0]) &&
            signame[sig] != NULL)
                return signame[sig];
        return NULL;
}

/* The calls on an LWP's stack, innermost first. */
static void
print_stack(const struct core *c, const int64_t *r)
{
        uint64_t rip = (uint64_t)r[REG_RIP], rsp = (uint64_t)r[REG_RSP];
        uint64_t fp = (uint64_t)r[REG_RBP], ret, next;
        const Elf64_Phdr *stack = core_seg(c, rsp);
        int frames = 0;

        printf("  ");
        print_addr(rip);
        printf("\n");
        /* The frame pointer chain, while it stays on the stack and climbs. */
        while (frames < MAXFRAMES && stack != NULL && fp >= rsp &&
            core_seg(c, fp) == stack && core_word(c, fp, &next) == 0 &&
            core_word(c, fp + 8, &ret) == 0 && is_code(c, ret)) {
                printf("  ");
                print_addr(ret);
                printf("\n");
                frames++;
                if (next <= fp)
                        break;
                fp = next;
        }
        if (frames >= 2 || stack == NULL)
                return;
        /* Too short: the words on the stack that point into code. */
        for (int i = 0; i < SCANWORDS; i++) {
                uint64_t va = rsp + 8 * (uint64_t)i, w;

                if (core_seg(c, va) != stack || core_word(c, va, &w) != 0)
                        break;
                if (is_code(c, w) && !sym_start(w)) {
                        printf("? ");
                        print_addr(w);
                        printf("\n");
                }
        }
}

int
main(int argc, char **argv)
{
        const struct prpsinfo *ps;
        const struct prstatus *st;
        struct core c;
        size_t len;

        if (argc < 2 || argc > 3) {
                fprintf(stderr, "usage: %s core [program]\n", prog);
                return 2;
        }
        core_open(argv[1], &c);
        if (argc == 3)
                load_syms(argv[2]);
        if ((ps = core_note(&c, NT_PRPSINFO, 0, &len)) != NULL &&
            len >= sizeof(*ps))
                printf("core '%s' of %d:\t%.*s\n", argv[1], (int)ps->pr_pid,
                    (int)sizeof(ps->pr_psargs), ps->pr_psargs);
        for (int i = 0; (st = core_note(&c, NT_PRSTATUS, i, &len)) != NULL;
            i++) {
                if (len < sizeof(*st))
                        break;
                if (i == 0 && st->pr_cursig > 0) {
                        const char *name = sig_name(st->pr_cursig);

                        printf("signal %d%s%s\n", st->pr_cursig,
                            name != NULL ? ", " : "",
                            name != NULL ? name : "");
                }
                printf("-----------------  lwp# %d  -----------------\n",
                    (int)st->pr_lwpid);
                print_regs(st->pr_reg);
                print_stack(&c, st->pr_reg);
        }
        return 0;
}
