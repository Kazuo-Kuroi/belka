/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The core file test, built against mlibc: a child with two LWPs dies
 * of SIGSEGV and leaves a core, which is read back here: the ELF header
 * and segments, the notes (the process, each LWP's status, registers
 * and floating-point state), and markers the child left in its data,
 * heap, stack and an anonymous mapping, whose untouched pages read as
 * zero. Then the cases with no core: RLIMIT_CORE 0, a set-id process, a
 * "core" that is a symbolic link (not followed) or another user's file,
 * and a signal that does not dump; and a small RLIMIT_CORE, which leaves
 * mappings out but a well-formed file.
 *
 * Runs in a directory of its own, which it removes. Exits with the
 * number of failed checks.
 */

#define _GNU_SOURCE

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../sys/sys/core.h"
#include "../../sys/sys/procfs.h"

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("coretest: %d: %s (errno %d)\n",         \
                            __LINE__, #expr, errno);                    \
                        failures++;                                     \
                }                                                       \
        } while (0)

#define DIR             "coretest.d"
#define BIGSIZE         (64 * 1024 * 1024)
#define MAXPH           512

static char gmark[64] = "global-marker";

/* What the child tells the parent before it dies. */
struct where {
        uintptr_t       w_global, w_heap, w_stack, w_anon, w_fault;
};

struct core {
        int             fd;
        off_t           size;
        Elf64_Ehdr      eh;
        Elf64_Phdr      ph[MAXPH];
        unsigned char   *notes;
        size_t          notesz;
};

static int
core_open(const char *path, struct core *c)
{
        struct stat st;

        memset(c, 0, sizeof(*c));
        if ((c->fd = open(path, O_RDONLY)) < 0 || fstat(c->fd, &st) != 0)
                return -1;
        c->size = st.st_size;
        if (pread(c->fd, &c->eh, sizeof(c->eh), 0) != sizeof(c->eh) ||
            memcmp(c->eh.e_ident, ELFMAG, SELFMAG) != 0 ||
            c->eh.e_phnum == 0 || c->eh.e_phnum > MAXPH ||
            pread(c->fd, c->ph, c->eh.e_phnum * sizeof(Elf64_Phdr),
            (off_t)c->eh.e_phoff) != (ssize_t)(c->eh.e_phnum *
            sizeof(Elf64_Phdr)))
                return -1;
        if (c->ph[0].p_type != PT_NOTE || c->ph[0].p_filesz > 1024 * 1024)
                return -1;
        c->notesz = c->ph[0].p_filesz;
        c->notes = malloc(c->notesz);
        if (pread(c->fd, c->notes, c->notesz, (off_t)c->ph[0].p_offset) !=
            (ssize_t)c->notesz)
                return -1;
        return 0;
}

static void
core_close(struct core *c)
{
        free(c->notes);
        if (c->fd >= 0)
                close(c->fd);
}

/* The index-th note of type (0 the first), and its length; or NULL. */
static const void *
core_note(const struct core *c, uint32_t type, int index, size_t *lenp)
{
        size_t off = 0;

        while (off + sizeof(Elf64_Nhdr) <= c->notesz) {
                const Elf64_Nhdr *nh = (const void *)(c->notes + off);
                const char *name = (const char *)(nh + 1);
                const unsigned char *desc = (const unsigned char *)name +
                    ((nh->n_namesz + 3) & ~3u);

                if (nh->n_type == type && nh->n_namesz == sizeof(CORE_NOTE_NAME) &&
                    memcmp(name, CORE_NOTE_NAME, sizeof(CORE_NOTE_NAME)) == 0 &&
                    index-- == 0) {
                        *lenp = nh->n_descsz;
                        return desc;
                }
                off = (size_t)(desc - c->notes) + ((nh->n_descsz + 3) & ~3u);
        }
        return NULL;
}

/* How many notes of type. */
static int
core_count(const struct core *c, uint32_t type)
{
        size_t len;
        int n = 0;

        while (core_note(c, type, n, &len) != NULL)
                n++;
        return n;
}

/*
 * Read len bytes at va from the core's memory: 0, 1 if the mapping is
 * not in the file, -1 if no mapping has them.
 */
static int
core_read(const struct core *c, uint64_t va, void *buf, size_t len)
{
        for (int i = 1; i < c->eh.e_phnum; i++) {
                const Elf64_Phdr *p = &c->ph[i];

                if (p->p_type != PT_LOAD || va < p->p_vaddr ||
                    va + len > p->p_vaddr + p->p_memsz)
                        continue;
                if (p->p_filesz == 0)
                        return 1;
                off_t off = (off_t)(p->p_offset + (va - p->p_vaddr));

                memset(buf, 0, len);
                if (off < c->size)
                        (void)pread(c->fd, buf, len, off);
                return 0;
        }
        return -1;
}

static volatile int helper_up;

static void *
helper(void *arg)
{
        (void)arg;
        __atomic_store_n(&helper_up, 1, __ATOMIC_RELEASE);
        for (;;)
                pause();
        return NULL;
}

/* The child: marks its memory, tells the parent where, and dies. */
static void __attribute__((noreturn))
victim(int fd, int threads)
{
        char smark[64] = "stack-marker";
        char *heap = malloc(64);
        char *big = mmap(NULL, BIGSIZE, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANON, -1, 0);
        struct where w;
        pthread_t t;

        if (heap == NULL || big == MAP_FAILED)
                _exit(90);
        strcpy(heap, "heap-marker");
        strcpy(big + 5 * 4096, "anon-marker");
        if (threads) {
                if (pthread_create(&t, NULL, helper, NULL) != 0)
                        _exit(91);
                while (!__atomic_load_n(&helper_up, __ATOMIC_ACQUIRE))
                        sched_yield();
        }
        w.w_global = (uintptr_t)gmark;
        w.w_heap = (uintptr_t)heap;
        w.w_stack = (uintptr_t)smark;
        w.w_anon = (uintptr_t)big;
        w.w_fault = 16;
        if (write(fd, &w, sizeof(w)) != sizeof(w))
                _exit(92);
        close(fd);
        *(volatile char *)w.w_fault = *(volatile char *)smark;
        _exit(93);
}

/*
 * Run a victim, its RLIMIT_CORE limit (RLIM_INFINITY for none), set-id
 * if asked, killed by sig (0: SIGSEGV of its own); its status, and
 * where it marked its memory.
 */
static int
die(rlim_t limit, int setid, int sig, int threads, struct where *w)
{
        int p[2], status = -1;
        pid_t pid;

        memset(w, 0, sizeof(*w));
        if (pipe(p) != 0)
                return -1;
        fflush(stdout);
        if ((pid = fork()) == 0) {
                struct rlimit rl = { limit, RLIM_INFINITY };

                close(p[0]);
                if (setrlimit(RLIMIT_CORE, &rl) != 0)
                        _exit(94);
                if (setid && seteuid(1) != 0)
                        _exit(95);
                if (sig != 0) {
                        struct where none = { 0 };

                        (void)write(p[1], &none, sizeof(none));
                        kill(getpid(), sig);
                        for (;;)
                                pause();
                }
                victim(p[1], threads);
        }
        close(p[1]);
        if (read(p[0], w, sizeof(*w)) != sizeof(*w))
                memset(w, 0, sizeof(*w));
        close(p[0]);
        while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
                continue;
        return status;
}

static int
dumped(int status, int sig)
{
        return WIFSIGNALED(status) && WTERMSIG(status) == sig &&
            WCOREDUMP(status);
}

static int
killed(int status, int sig)
{
        return WIFSIGNALED(status) && WTERMSIG(status) == sig &&
            !WCOREDUMP(status);
}

static int
exists(const char *path)
{
        struct stat st;

        return lstat(path, &st) == 0;
}

/* pstack's report on the core, into buf (NUL-terminated); its length. */
static size_t
pstack(char *buf, size_t size)
{
        static const char *const where[] = { "/p/bin", "/usr/bin" };
        size_t n = 0;
        ssize_t r;
        int p[2];
        pid_t pid;

        if (pipe(p) != 0)
                return 0;
        fflush(stdout);
        if ((pid = fork()) == 0) {
                char cmd[64], self[64];

                dup2(p[1], 1);
                close(p[0]);
                for (int i = 0; i < 2; i++) {
                        snprintf(cmd, sizeof(cmd), "%s/pstack", where[i]);
                        snprintf(self, sizeof(self), "%s/coretest", where[i]);
                        if (access(self, R_OK) != 0)
                                snprintf(self, sizeof(self), "/p/bin/coretest");
                        execl(cmd, "pstack", "core", self, (char *)NULL);
                }
                _exit(127);
        }
        close(p[1]);
        while (n + 1 < size && (r = read(p[0], buf + n, size - n - 1)) > 0)
                n += (size_t)r;
        buf[n] = '\0';
        close(p[0]);
        while (waitpid(pid, NULL, 0) == -1 && errno == EINTR)
                continue;
        return n;
}

static int
count(const char *s, const char *what)
{
        int n = 0;

        while ((s = strstr(s, what)) != NULL) {
                n++;
                s++;
        }
        return n;
}

static void
test_core(void)
{
        char buf[64];
        struct where w;
        struct core c;
        size_t len;
        int status, loads = 0;

        unlink("core");
        status = die(RLIM_INFINITY, 0, 0, 1, &w);
        CHECK(dumped(status, SIGSEGV));
        CHECK(core_open("core", &c) == 0);
        if (c.notes == NULL) {
                core_close(&c);
                return;
        }
        CHECK(c.eh.e_type == ET_CORE && c.eh.e_machine == EM_X86_64 &&
            c.eh.e_ident[EI_CLASS] == ELFCLASS64);
        for (int i = 1; i < c.eh.e_phnum; i++) {
                CHECK(c.ph[i].p_type == PT_LOAD);
                CHECK(c.ph[i].p_filesz == 0 ||
                    c.ph[i].p_filesz == c.ph[i].p_memsz);
                CHECK(c.ph[i].p_filesz == 0 ||
                    c.ph[i].p_offset % 4096 == 0);
                if (i > 1)
                        CHECK(c.ph[i].p_vaddr >= c.ph[i - 1].p_vaddr +
                            c.ph[i - 1].p_memsz);
                if (c.ph[i].p_filesz != 0) {
                        loads++;
                        CHECK(c.ph[i].p_offset + c.ph[i].p_filesz <=
                            (uint64_t)c.size);
                }
        }
        CHECK(loads > 0);

        /* The process, and both LWPs: the faulting one first. */
        const struct prpsinfo *ps = core_note(&c, NT_PRPSINFO, 0, &len);

        CHECK(ps != NULL && len == sizeof(*ps));
        if (ps != NULL)
                CHECK(strcmp(ps->pr_fname, "coretest") == 0 &&
                    ps->pr_ppid == getpid());
        CHECK(core_count(&c, NT_PRSTATUS) == 2);
        CHECK(core_count(&c, NT_PRFPREG) == 2);
        const struct prstatus *st = core_note(&c, NT_PRSTATUS, 0, &len);

        CHECK(st != NULL && len == sizeof(*st));
        if (st != NULL) {
                CHECK(st->pr_cursig == SIGSEGV && st->pr_nlwp == 2);
                CHECK(ps == NULL || st->pr_pid == ps->pr_pid);
                /* The faulting store: %rip is in victim's text. */
                CHECK(st->pr_reg[REG_RIP] >= (int64_t)(uintptr_t)victim &&
                    st->pr_reg[REG_RIP] < (int64_t)(uintptr_t)victim + 4096);
                /* Its stack pointer is near the marker on its stack. */
                CHECK((uint64_t)st->pr_reg[REG_RSP] <= w.w_stack &&
                    w.w_stack - (uint64_t)st->pr_reg[REG_RSP] < 65536);
        }
        const struct prstatus *st2 = core_note(&c, NT_PRSTATUS, 1, &len);

        CHECK(st2 != NULL && st2->pr_cursig == 0 && st != NULL &&
            st2->pr_lwpid != st->pr_lwpid);
        const unsigned char *fx = core_note(&c, NT_PRFPREG, 0, &len);
        uint32_t mxcsr = 0;

        CHECK(fx != NULL && len == CORE_FPREGSZ);
        if (fx != NULL)
                memcpy(&mxcsr, fx + 24, 4);
        CHECK((mxcsr & 0x1f80) == 0x1f80);      /* exceptions masked */

        /* The markers, where the child put them. */
        CHECK(core_read(&c, w.w_global, buf, 14) == 0 &&
            memcmp(buf, "global-marker", 14) == 0);
        CHECK(core_read(&c, w.w_heap, buf, 12) == 0 &&
            memcmp(buf, "heap-marker", 12) == 0);
        CHECK(core_read(&c, w.w_stack, buf, 13) == 0 &&
            memcmp(buf, "stack-marker", 13) == 0);
        CHECK(core_read(&c, w.w_anon + 5 * 4096, buf, 12) == 0 &&
            memcmp(buf, "anon-marker", 12) == 0);
        memset(buf, 1, sizeof(buf));
        CHECK(core_read(&c, w.w_anon + 9 * 4096, buf, 64) == 0 &&
            buf[0] == 0 && buf[63] == 0);
        /* Text is the program file's, not the core's. */
        CHECK(core_read(&c, (uintptr_t)victim, buf, 16) == 1);
        /* Untouched anonymous memory takes no room. */
        struct stat sb;

        CHECK(fstat(c.fd, &sb) == 0 && (uint64_t)sb.st_blocks * 512 <
            BIGSIZE / 4);
        core_close(&c);

        /* pstack names the signal, both LWPs, and where it faulted. */
        static char out[16384];

        pstack(out, sizeof(out));
        CHECK(strstr(out, "signal 11, SIGSEGV") != NULL);
        CHECK(count(out, "lwp# ") == 2);
        CHECK(strstr(out, " victim+0x") != NULL);
        CHECK(strstr(out, " die+0x") != NULL);  /* victim's caller */
        CHECK(strstr(out, "+0x0\n") == NULL);   /* no function pointers */
        if (failures != 0)
                printf("%s", out);

        /* An existing core of ours is replaced. */
        status = die(RLIM_INFINITY, 0, 0, 0, &w);
        CHECK(dumped(status, SIGSEGV));
        CHECK(core_open("core", &c) == 0 && core_count(&c, NT_PRSTATUS) == 1);
        core_close(&c);

        /* abort() dumps too. */
        unlink("core");
        status = die(RLIM_INFINITY, 0, SIGABRT, 0, &w);
        CHECK(dumped(status, SIGABRT));
        CHECK(core_open("core", &c) == 0);
        st = core_note(&c, NT_PRSTATUS, 0, &len);
        CHECK(st != NULL && st->pr_cursig == SIGABRT);
        core_close(&c);
        unlink("core");
}

static void
test_no_core(void)
{
        struct where w;
        struct stat st;
        struct core c;
        int status, fd;

        unlink("core");
        status = die(0, 0, 0, 0, &w);
        CHECK(killed(status, SIGSEGV));
        CHECK(!exists("core"));

        /* A signal whose default is not to dump. */
        status = die(RLIM_INFINITY, 0, SIGTERM, 0, &w);
        CHECK(killed(status, SIGTERM));
        CHECK(!exists("core"));

        /* Set-id. */
        if (geteuid() == 0) {
                status = die(RLIM_INFINITY, 1, 0, 0, &w);
                CHECK(killed(status, SIGSEGV));
                CHECK(!exists("core"));
        }

        /* A symbolic link is not followed. */
        fd = open("target", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        CHECK(fd >= 0 && write(fd, "keep", 4) == 4);
        close(fd);
        CHECK(symlink("target", "core") == 0);
        status = die(RLIM_INFINITY, 0, 0, 0, &w);
        CHECK(killed(status, SIGSEGV));
        CHECK(stat("target", &st) == 0 && st.st_size == 4);
        unlink("core");

        /* Nor is a file with another link, or another user's. */
        CHECK(link("target", "core") == 0);
        status = die(RLIM_INFINITY, 0, 0, 0, &w);
        CHECK(killed(status, SIGSEGV));
        CHECK(stat("target", &st) == 0 && st.st_size == 4);
        unlink("core");
        unlink("target");
        if (geteuid() == 0) {
                fd = open("core", O_WRONLY | O_CREAT | O_TRUNC, 0666);
                CHECK(fd >= 0 && fchown(fd, 1, 1) == 0 &&
                    write(fd, "theirs", 6) == 6);
                close(fd);
                status = die(RLIM_INFINITY, 0, 0, 0, &w);
                CHECK(killed(status, SIGSEGV));
                CHECK(stat("core", &st) == 0 && st.st_size == 6);
                unlink("core");
        }

        /* A small limit: mappings left out, the file still well formed. */
        status = die(16384, 0, 0, 0, &w);
        CHECK(dumped(status, SIGSEGV));
        CHECK(stat("core", &st) == 0 && st.st_size <= 16384);
        CHECK(core_open("core", &c) == 0 && core_count(&c, NT_PRSTATUS) == 1);
        char buf[16];

        CHECK(core_read(&c, w.w_anon + 5 * 4096, buf, 12) == 1);
        core_close(&c);
        unlink("core");

        /* Too small for even the notes: no core. */
        status = die(512, 0, 0, 0, &w);
        CHECK(killed(status, SIGSEGV));
        CHECK(!exists("core"));
}

int
main(void)
{
        setvbuf(stdout, NULL, _IONBF, 0);
        alarm(120);
        if (mkdir(DIR, 0700) != 0 && errno != EEXIST) {
                printf("coretest: cannot make %s\n", DIR);
                return 1;
        }
        if (chdir(DIR) != 0)
                return 1;
        test_core();
        test_no_core();
        CHECK(chdir("..") == 0 && rmdir(DIR) == 0);
        printf("coretest: %d failures\n", failures);
        return failures;
}
