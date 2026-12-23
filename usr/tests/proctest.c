/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * proctest: /proc control, on a forked child of this program (the same
 * addresses): a requested stop and its status and registers; the
 * child's memory read and written through its file; a stop at a call's
 * entry, then one at its exit with the result; a call aborted at its
 * entry; a traced signal the tracer clears; a second exclusive opener
 * refused; and the child let go on the last close. Then what a debugger
 * needs, on a second child: a breakpoint written into its text (the
 * parent's text untouched), the fault stop it makes, a single step, a
 * step over a system call, its floating-point state, its mappings and
 * the file one maps, and its LWPs, one chosen. Prints "proctest: N
 * failures" and exits with N.
 */

#define _XOPEN_SOURCE 700

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../sys/sys/procfs.h"

#define SYS_GETPID      20
#define REG_RIP         17              /* <sys/ucontext.h>'s */
#define REG_RSP         20
#define MXCSR_OFF       24              /* in the FXSAVE layout */

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("proctest: %d: %s\n", __LINE__, #e);     \
                        failures++;                                     \
                }                                                       \
        } while (0)

static char marker[32] = "belka-proctest";
static volatile int got_usr1;
static volatile long result;
static volatile int result_errno;

static void
on_usr1(int sig)
{
        (void)sig;
        got_usr1 = 1;
}

/* The child: steps when its pipe says, reporting through the parent. */
static void
child(int rfd, int wfd)
{
        char c;

        signal(SIGUSR1, on_usr1);
        for (;;) {
                if (read(rfd, &c, 1) != 1)
                        _exit(0);
                switch (c) {
                case 'p':               /* a getpid, to be stopped at */
                        errno = 0;
                        result = (long)getpid();
                        result_errno = errno;
                        break;
                case 'm':               /* the marker, as now */
                        break;
                case 'q':
                        _exit(marker[0] == 'B' ? 7 : 1);
                }
                c = got_usr1 ? 'U' : marker[0];
                (void)write(wfd, &c, 1);
        }
}

/* Where the breakpoint goes: text, so writing it copies the page. */
static __attribute__((noinline)) int
bp_target(int x)
{
        return x * 3 + 1;
}

static int dvar = 5;                    /* data: writable, not text */

static void *
sleeper(void *arg)
{
        (void)arg;
        for (;;)
                pause();
        return NULL;
}

/* The second child: a call to break in, MXCSR, getpid, a thread. */
static void
dchild(int rfd, int wfd)
{
        int (*volatile fn)(int) = bp_target;
        unsigned int csr;
        pthread_t t;
        char c;

        for (;;) {
                if (read(rfd, &c, 1) != 1)
                        _exit(0);
                switch (c) {
                case 'b':
                        c = (char)fn(13);
                        break;
                case 'x':
                        __asm__ volatile("stmxcsr %0" : "=m"(csr));
                        c = (char)('0' + ((csr >> 13) & 3));
                        break;
                case 'p':
                        c = getpid() > 0 ? 'P' : 'E';
                        break;
                case 't':
                        c = pthread_create(&t, NULL, sleeper, NULL) == 0 ?
                            'T' : 'E';
                        break;
                }
                (void)write(wfd, &c, 1);
        }
}

static int
step(int tochild, int fromchild, char c)
{
        char r = 0;

        if (write(tochild, &c, 1) != 1 || read(fromchild, &r, 1) != 1)
                return -1;
        return r;
}

/* Run a stopped child with flags (PRCFAULT ...), and the next stop. */
static int
run_to_stop(int fd, uint64_t flags, struct prstatus *st)
{
        struct prrun run;

        memset(&run, 0, sizeof(run));
        run.pr_flags = flags;
        if (ioctl(fd, PIOCRUN, &run) != 0)
                return -1;
        return ioctl(fd, PIOCWSTOP, st);
}

/* Wait until every LWP of the stopped child is parked. */
static int
all_parked(int fd, struct prlwp *pl, int n)
{
        struct timespec ts = { 0, 10000000 };

        for (int tries = 0; tries < 200; tries++) {
                int i;

                if (ioctl(fd, PIOCGLWP, pl) != 0)
                        return 0;
                for (i = 0; i < n; i++)
                        if ((pl[i].pr_flags & PR_STOPPED) == 0)
                                break;
                if (i == n)
                        return 1;
                nanosleep(&ts, NULL);
        }
        return 0;
}

static void
debug_tests(void)
{
        int down[2], up[2], fd, mfd, n, status, found;
        unsigned char orig, b, fp[1024];
        struct prstatus st;
        struct prmap *map;
        struct prlwp pl[4];
        fltset_t flt, got;
        sysset_t set;
        int64_t regs[PRNGREG];
        uint64_t va, entry_rip;
        uint32_t csr;
        char path[32], buf[8];
        int32_t id;
        pid_t pid;
        int local = 0;

        if (pipe(down) != 0 || pipe(up) != 0)
                return;
        if ((pid = fork()) == 0) {
                close(down[1]);
                close(up[0]);
                dchild(down[0], up[1]);
        }
        close(down[0]);
        close(up[1]);
        snprintf(path, sizeof(path), "/proc/%05d", (int)pid);
        fd = open(path, O_RDWR | O_EXCL);
        CHECK(fd >= 0);
        if (fd < 0) {
                kill(pid, SIGKILL);
                return;
        }
        premptyset(&flt);
        praddset(&flt, FLTBPT);
        praddset(&flt, FLTTRACE);
        CHECK(ioctl(fd, PIOCSFAULT, &flt) == 0);
        CHECK(ioctl(fd, PIOCGFAULT, &got) == 0 &&
            memcmp(&got, &flt, sizeof(flt)) == 0);
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);

        /* Its mappings: text, data and the stack, and a last empty one. */
        CHECK(ioctl(fd, PIOCNMAP, &n) == 0 && n > 2);
        map = calloc((size_t)n + 1, sizeof(*map));
        if (map != NULL && ioctl(fd, PIOCMAP, map) == 0) {
                found = 0;
                for (int i = 0; i < n && map[i].pr_size != 0; i++) {
                        uint64_t lo = map[i].pr_vaddr;
                        uint64_t hi = lo + map[i].pr_size;
                        uint32_t f = map[i].pr_mflags;

                        if ((uintptr_t)bp_target >= lo &&
                            (uintptr_t)bp_target < hi && (f & MA_EXEC) &&
                            !(f & MA_WRITE) && !(f & MA_ANON))
                                found |= 1;
                        if ((uintptr_t)&dvar >= lo && (uintptr_t)&dvar < hi &&
                            (f & MA_WRITE) && !(f & MA_EXEC))
                                found |= 2;
                        if ((uintptr_t)&local >= lo && (uintptr_t)&local < hi &&
                            (f & MA_STACK))
                                found |= 4;
                }
                CHECK(found == 7);
                CHECK(map[n].pr_size == 0 && map[n].pr_vaddr == 0);
        } else {
                CHECK(map != NULL && 0);
        }
        free(map);

        /* The file mapped at its text: this program. Nothing at the stack. */
        va = (uintptr_t)bp_target;
        mfd = ioctl(fd, PIOCOPENM, &va);
        CHECK(mfd >= 0);
        if (mfd >= 0) {
                CHECK(read(mfd, buf, 4) == 4 && memcmp(buf, "\177ELF", 4) == 0);
                close(mfd);
        }
        va = (uintptr_t)&local;
        CHECK(ioctl(fd, PIOCOPENM, &va) < 0 && errno == EINVAL);

        /* A breakpoint in its text; ours is untouched. */
        CHECK(pread(fd, &orig, 1, (off_t)(uintptr_t)bp_target) == 1);
        b = 0xcc;
        CHECK(pwrite(fd, &b, 1, (off_t)(uintptr_t)bp_target) == 1);
        CHECK(pread(fd, &b, 1, (off_t)(uintptr_t)bp_target) == 1 && b == 0xcc);
        memcpy(&b, (const void *)(uintptr_t)bp_target, 1);
        CHECK(b == orig);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(write(down[1], "b", 1) == 1);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0);
        CHECK(st.pr_why == PR_FAULTED && st.pr_what == FLTBPT &&
            st.pr_curflt == FLTBPT);
        CHECK((uint64_t)st.pr_reg[REG_RIP] == (uintptr_t)bp_target + 1);

        /* Taken out, and back to it: one step, then on. */
        CHECK(pwrite(fd, &orig, 1, (off_t)(uintptr_t)bp_target) == 1);
        {
                struct prrun run;

                memset(&run, 0, sizeof(run));
                run.pr_flags = PRCFAULT | PRSVADDR | PRSTEP;
                run.pr_vaddr = (uintptr_t)bp_target;
                CHECK(ioctl(fd, PIOCRUN, &run) == 0);
                CHECK(ioctl(fd, PIOCWSTOP, &st) == 0);
        }
        CHECK(st.pr_why == PR_FAULTED && st.pr_what == FLTTRACE);
        CHECK((uint64_t)st.pr_reg[REG_RIP] > (uintptr_t)bp_target &&
            (uint64_t)st.pr_reg[REG_RIP] < (uintptr_t)bp_target + 16);
        memset(&st, 0, sizeof(st));
        {
                struct prrun run;

                memset(&run, 0, sizeof(run));
                run.pr_flags = PRCFAULT;
                CHECK(ioctl(fd, PIOCRUN, &run) == 0);
        }
        CHECK(read(up[0], buf, 1) == 1 && buf[0] == 40);

        /* Its floating-point state: rounding toward zero, from here. */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        CHECK(ioctl(fd, PIOCGFPREG, fp) == 0);
        memcpy(&csr, fp + MXCSR_OFF, sizeof(csr));
        CHECK((csr & 0x6000) == 0);
        csr |= 0x6000;
        memcpy(fp + MXCSR_OFF, &csr, sizeof(csr));
        CHECK(ioctl(fd, PIOCSFPREG, fp) == 0);
        memset(fp, 0, sizeof(fp));
        CHECK(ioctl(fd, PIOCGFPREG, fp) == 0);
        memcpy(&csr, fp + MXCSR_OFF, sizeof(csr));
        CHECK((csr & 0x6000) == 0x6000);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(step(down[1], up[0], 'x') == '3');

        /* A step over the syscall instruction ends where it returns. */
        premptyset(&set);
        praddset(&set, SYS_GETPID);
        CHECK(ioctl(fd, PIOCSENTRY, &set) == 0);
        CHECK(write(down[1], "p", 1) == 1);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0 && st.pr_why == PR_SYSENTRY);
        entry_rip = (uint64_t)st.pr_reg[REG_RIP];
        premptyset(&set);
        CHECK(ioctl(fd, PIOCSENTRY, &set) == 0);
        CHECK(run_to_stop(fd, PRSTEP, &st) == 0);
        CHECK(st.pr_why == PR_FAULTED && st.pr_what == FLTTRACE &&
            (uint64_t)st.pr_reg[REG_RIP] == entry_rip);
        {
                struct prrun run;

                memset(&run, 0, sizeof(run));
                run.pr_flags = PRCFAULT;
                CHECK(ioctl(fd, PIOCRUN, &run) == 0);
        }
        CHECK(read(up[0], buf, 1) == 1 && buf[0] == 'P');

        /* One LWP; a choice of one it lacks is refused. */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        CHECK(ioctl(fd, PIOCNLWP, &n) == 0 && n == 1);
        memset(pl, 0xff, sizeof(pl));
        CHECK(ioctl(fd, PIOCGLWP, pl) == 0 && pl[0].pr_lwpid == st.pr_lwpid &&
            (pl[0].pr_flags & PR_STOPPED) != 0 && pl[1].pr_lwpid == 0);
        id = 99999;
        CHECK(ioctl(fd, PIOCSLWP, &id) < 0 && errno == ESRCH);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);

        /* Two: the other one chosen, parked, with its own stack. */
        CHECK(step(down[1], up[0], 't') == 'T');
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        CHECK(ioctl(fd, PIOCNLWP, &n) == 0 && n == 2);
        CHECK(n == 2 && all_parked(fd, pl, 2));
        id = pl[0].pr_lwpid == st.pr_lwpid ? pl[1].pr_lwpid : pl[0].pr_lwpid;
        CHECK(id != 0 && id != st.pr_lwpid);
        CHECK(ioctl(fd, PIOCSLWP, &id) == 0);
        CHECK(ioctl(fd, PIOCGREG, regs) == 0 &&
            regs[REG_RSP] != st.pr_reg[REG_RSP]);
        CHECK(ioctl(fd, PIOCGFPREG, fp) == 0);
        id = 0;
        CHECK(ioctl(fd, PIOCSLWP, &id) == 0);
        CHECK(ioctl(fd, PIOCGREG, regs) == 0 &&
            regs[REG_RSP] == st.pr_reg[REG_RSP]);

        /*
         * A step runs its LWP alone: the sleeper, stepping, stays in
         * pause(), and the other stays parked until a requested stop.
         */
        id = pl[0].pr_lwpid == st.pr_lwpid ? pl[1].pr_lwpid : pl[0].pr_lwpid;
        CHECK(ioctl(fd, PIOCSLWP, &id) == 0);
        {
                struct prrun run;
                struct timespec ts = { 0, 50000000 };

                memset(&run, 0, sizeof(run));
                run.pr_flags = PRSTEP;
                CHECK(ioctl(fd, PIOCRUN, &run) == 0);
                nanosleep(&ts, NULL);
                CHECK(ioctl(fd, PIOCGLWP, pl) == 0);
                found = 0;
                for (int i = 0; i < 2; i++)
                        if (pl[i].pr_lwpid != id &&
                            (pl[i].pr_flags & PR_STOPPED) != 0)
                                found = 1;
                CHECK(found);
                /* Interrupted, the step ends at the call's return. */
                CHECK(ioctl(fd, PIOCSTOP, &st) == 0 &&
                    (st.pr_why == PR_REQUESTED ||
                    (st.pr_why == PR_FAULTED && st.pr_what == FLTTRACE)));
        }

        kill(pid, SIGKILL);
        close(fd);
        CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
        close(down[1]);
        close(up[0]);
}

int
main(void)
{
        int down[2], up[2], fd, fd2, status, sig;
        struct prstatus st;
        struct prrun run;
        sysset_t set;
        int64_t regs[PRNGREG];
        char path[32], buf[32];
        uint64_t mask;
        pid_t pid;

        if (pipe(down) != 0 || pipe(up) != 0)
                return 1;
        if ((pid = fork()) == 0) {
                close(down[1]);
                close(up[0]);
                child(down[0], up[1]);
        }
        close(down[0]);
        close(up[1]);
        snprintf(path, sizeof(path), "/proc/%05d", (int)pid);
        fd = open(path, O_RDWR | O_EXCL);
        CHECK(fd >= 0);
        if (fd < 0) {
                kill(pid, SIGKILL);
                printf("proctest: %d failures\n", failures);
                return failures;
        }
        CHECK(open(path, O_RDWR) < 0 && errno == EBUSY);    /* excluded */
        CHECK(ioctl(fd, PIOCSRLC, 0) == 0);

        /* A requested stop: it is blocked in read, which the stop ends. */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        CHECK((st.pr_flags & PR_STOPPED) != 0 && st.pr_why == PR_REQUESTED);
        CHECK(st.pr_pid == pid && st.pr_ppid == getpid());
        CHECK(ioctl(fd, PIOCGREG, regs) == 0 && regs[17] != 0); /* RIP */
        CHECK(ioctl(fd, PIOCSTATUS, &st) == 0 &&
            (st.pr_flags & PR_STOPPED) != 0);

        /* Its memory: read, then written. */
        CHECK(pread(fd, buf, sizeof(marker), (off_t)(uintptr_t)marker) ==
            (ssize_t)sizeof(marker) && strcmp(buf, "belka-proctest") == 0);
        CHECK(pwrite(fd, "B", 1, (off_t)(uintptr_t)marker) == 1);
        CHECK(pread(fd, buf, 1, 0) < 0);                /* nothing at 0 */
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(ioctl(fd, PIOCRUN, 0) < 0 && errno == EBUSY);    /* running */
        CHECK(step(down[1], up[0], 'm') == 'B');

        /* A stop at getpid's entry, then at its exit with its result. */
        premptyset(&set);
        praddset(&set, SYS_GETPID);
        CHECK(ioctl(fd, PIOCSENTRY, &set) == 0);
        CHECK(ioctl(fd, PIOCSEXIT, &set) == 0);
        CHECK(write(down[1], "p", 1) == 1);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0);
        CHECK(st.pr_why == PR_SYSENTRY && st.pr_what == SYS_GETPID);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0);
        CHECK(st.pr_why == PR_SYSEXIT && st.pr_what == SYS_GETPID &&
            st.pr_rval1 == pid && st.pr_errno == 0);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        CHECK(read(up[0], buf, 1) == 1);

        /* Aborted at its entry: the call fails with EINTR. */
        premptyset(&set);
        CHECK(ioctl(fd, PIOCSEXIT, &set) == 0);
        CHECK(write(down[1], "p", 1) == 1);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0 && st.pr_why == PR_SYSENTRY);
        memset(&run, 0, sizeof(run));
        run.pr_flags = PRSABORT;
        CHECK(ioctl(fd, PIOCRUN, &run) == 0);
        CHECK(read(up[0], buf, 1) == 1);
        CHECK(ioctl(fd, PIOCSENTRY, &set) == 0);        /* none now */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        CHECK(pread(fd, buf, sizeof(long), (off_t)(uintptr_t)&result) ==
            (ssize_t)sizeof(long) && *(long *)buf == -1);

        /* A traced signal, cleared: the handler never runs. */
        mask = (uint64_t)1 << (SIGUSR1 - 1);
        CHECK(ioctl(fd, PIOCSTRACE, &mask) == 0);
        CHECK(ioctl(fd, PIOCRUN, 0) == 0);
        sig = SIGUSR1;
        CHECK(ioctl(fd, PIOCKILL, &sig) == 0);
        CHECK(ioctl(fd, PIOCWSTOP, &st) == 0 &&
            st.pr_why == PR_SIGNALLED && st.pr_what == SIGUSR1 &&
            st.pr_cursig == SIGUSR1);
        memset(&run, 0, sizeof(run));
        run.pr_flags = PRCSIG;
        CHECK(ioctl(fd, PIOCRUN, &run) == 0);
        CHECK(step(down[1], up[0], 'm') == 'B');        /* not 'U' */

        /* Let go on the last close: it runs on, and ends as asked. */
        CHECK(ioctl(fd, PIOCSTOP, &st) == 0);
        close(fd);
        fd2 = open(path, O_RDONLY);
        CHECK(fd2 >= 0 && ioctl(fd2, PIOCSTATUS, &st) == 0 &&
            (st.pr_flags & PR_STOPPED) == 0 && st.pr_sigtrace == 0);
        CHECK(ioctl(fd2, PIOCSTOP, &st) < 0 && errno == EBADF);
        if (fd2 >= 0)
                close(fd2);
        CHECK(write(down[1], "q", 1) == 1);
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
            WEXITSTATUS(status) == 7);
        CHECK(open(path, O_RDONLY) < 0 && errno == ENOENT);

        debug_tests();
        printf("proctest: %d failures\n", failures);
        return failures;
}
