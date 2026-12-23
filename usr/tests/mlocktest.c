/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * waitid, fdatasync and memory locking. waitid: an exit, a kill, a stop
 * and a continue, WNOWAIT, WNOHANG, by group and for any, and its
 * errors. fdatasync on a file and a bad descriptor. mlock and mlockall
 * as the superuser: ranges, unaligned addresses, errors, new mappings
 * under MCL_FUTURE, mprotect of a locked range, and a locked shared
 * mapping of a file still written back by msync, again after a second
 * write (in $MLOCKTEST_DIR, /var/tmp by default, or /tmp where that file
 * system does not write shared mappings back). As another user, RLIMIT_MEMLOCK (64 KB): the limit reached,
 * freed by munlock, refused at 0, mlockall and MCL_FUTURE held to it;
 * and a child of fork not inheriting its parent's locks. Run as the
 * superuser; prints "mlocktest: N failures".
 */

#define _DEFAULT_SOURCE

#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("mlocktest: %d: %s (errno %d)\n",        \
                            __LINE__, #e, errno);                       \
                        failures++;                                     \
                }                                                       \
        } while (0)

#define OK(e)                                                           \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("mlocktest: child %d: %s (errno %d)\n",  \
                            __LINE__, #e, errno);                       \
                        _exit(1);                                       \
                }                                                       \
        } while (0)

#define KB      1024

static void
pause_ms(long ms)
{
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

        while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
                continue;
}

static pid_t
child_exiting(int status)
{
        pid_t pid = fork();

        if (pid == 0)
                _exit(status);
        return pid;
}

static void
test_waitid(void)
{
        siginfo_t si;
        pid_t a, b;

        /* An exit. */
        a = child_exiting(7);
        memset(&si, 0xff, sizeof(si));
        CHECK(waitid(P_PID, a, &si, WEXITED) == 0);
        CHECK(si.si_signo == SIGCHLD && si.si_code == CLD_EXITED &&
            si.si_pid == a && si.si_status == 7);
        CHECK(waitid(P_PID, a, &si, WEXITED) == -1 && errno == ECHILD);

        /* WNOWAIT leaves it to be waited for again. */
        a = child_exiting(3);
        pause_ms(50);
        CHECK(waitid(P_PID, a, &si, WEXITED | WNOWAIT) == 0 &&
            si.si_pid == a && si.si_status == 3);
        CHECK(waitid(P_ALL, 0, &si, WEXITED) == 0 && si.si_pid == a &&
            si.si_status == 3);

        /* WNOHANG with nothing to report: 0, si_pid 0. */
        if ((a = fork()) == 0) {
                for (;;)
                        pause();
        }
        memset(&si, 0xff, sizeof(si));
        CHECK(waitid(P_PID, a, &si, WEXITED | WNOHANG) == 0 &&
            si.si_pid == 0 && si.si_signo == 0);

        /* A stop, a continue, and a kill. */
        CHECK(kill(a, SIGSTOP) == 0);
        CHECK(waitid(P_PID, a, &si, WSTOPPED) == 0 &&
            si.si_code == CLD_STOPPED && si.si_status == SIGSTOP &&
            si.si_pid == a);
        CHECK(kill(a, SIGCONT) == 0);
        CHECK(waitid(P_PID, a, &si, WCONTINUED) == 0 &&
            si.si_code == CLD_CONTINUED && si.si_pid == a);
        CHECK(kill(a, SIGTERM) == 0);
        CHECK(waitid(P_PID, a, &si, WEXITED) == 0 &&
            si.si_code == CLD_KILLED && si.si_status == SIGTERM);

        /* By process group. */
        if ((a = fork()) == 0) {
                setpgid(0, 0);
                pause_ms(50);
                _exit(4);
        }
        setpgid(a, a);
        if ((b = fork()) == 0) {
                setpgid(0, a);
                pause_ms(80);
                _exit(5);
        }
        setpgid(b, a);
        CHECK(waitid(P_PGID, a, &si, WEXITED) == 0 &&
            (si.si_pid == a || si.si_pid == b));
        CHECK(waitid(P_PGID, a, &si, WEXITED) == 0 &&
            (si.si_pid == a || si.si_pid == b));
        CHECK(waitid(P_PGID, a, &si, WEXITED) == -1 && errno == ECHILD);

        /* Errors. */
        CHECK(waitid(P_ALL, 0, &si, WEXITED) == -1 && errno == ECHILD);
        CHECK(waitid(P_ALL, 0, &si, 0) == -1 && errno == EINVAL);
        CHECK(waitid(P_ALL, 0, &si, WEXITED | 0x1000) == -1 &&
            errno == EINVAL);
        CHECK(waitid(P_SID, 0, &si, WEXITED) == -1 && errno == EINVAL);
}

static void
test_fdatasync(void)
{
        char path[] = "/tmp/mlocktest.XXXXXX";
        int fd;

        CHECK((fd = mkstemp(path)) >= 0);
        CHECK(write(fd, "data\n", 5) == 5);
        CHECK(fdatasync(fd) == 0);
        CHECK(fsync(fd) == 0);
        close(fd);
        unlink(path);
        CHECK(fdatasync(-1) == -1 && errno == EBADF);
}

/*
 * A locked shared mapping of a file in dir is still written back: 0, or
 * -1 if dir's file system does not write shared mappings back.
 */
static int
test_locked_file(const char *dir)
{
        char path[256], buf[16];
        char *p;
        int fd;

        snprintf(path, sizeof(path), "%s/mlocktest.XXXXXX", dir);
        if ((fd = mkstemp(path)) < 0) {
                CHECK(fd >= 0);
                return 0;
        }
        CHECK(ftruncate(fd, 16 * KB) == 0);
        p = mmap(NULL, 16 * KB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED && errno == EACCES) {
                close(fd);
                unlink(path);
                return -1;
        }
        CHECK(p != MAP_FAILED);
        if (p != MAP_FAILED) {
                CHECK(mlock(p, 16 * KB) == 0);
                memcpy(p + 4 * KB, "first", 6);
                CHECK(msync(p, 16 * KB, MS_SYNC) == 0);
                CHECK(pread(fd, buf, 6, 4 * KB) == 6 &&
                    strcmp(buf, "first") == 0);
                memcpy(p + 4 * KB, "again", 6);
                CHECK(msync(p, 16 * KB, MS_SYNC) == 0);
                CHECK(pread(fd, buf, 6, 4 * KB) == 6 &&
                    strcmp(buf, "again") == 0);
                CHECK(munlock(p, 16 * KB) == 0);
                CHECK(munmap(p, 16 * KB) == 0);
        }
        close(fd);
        unlink(path);
        printf("mlocktest: a locked mapping written back in %s\n", dir);
        return 0;
}

static void
test_root(void)
{
        long page = sysconf(_SC_PAGESIZE);
        struct rlimit rl;
        char *p, *q;

        CHECK(getrlimit(RLIMIT_MEMLOCK, &rl) == 0 &&
            rl.rlim_cur == 64 * KB && rl.rlim_max == 64 * KB);

        /* A range, more than the limit: the superuser is exempt. */
        p = mmap(NULL, 1024 * KB, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANON, -1, 0);
        CHECK(p != MAP_FAILED);
        CHECK(mlock(p, 1024 * KB) == 0);
        for (int i = 0; i < 1024; i++)
                p[i * KB] = (char)i;
        CHECK(p[1000 * KB] == (char)1000);
        /* Locked again, and unaligned: whole pages. */
        CHECK(mlock(p + 10, 3 * page) == 0);
        CHECK(munlock(p + 10, 3 * page) == 0);
        CHECK(mlock(p, 0) == 0);
        /* A locked range's protection changed and back. */
        CHECK(mprotect(p, 64 * KB, PROT_READ) == 0);
        CHECK(p[5 * KB] == 5);
        CHECK(mprotect(p, 64 * KB, PROT_NONE) == 0);
        CHECK(mprotect(p, 64 * KB, PROT_READ | PROT_WRITE) == 0);
        CHECK(p[6 * KB] == 6);
        p[6 * KB] = 66;
        CHECK(munlock(p, 1024 * KB) == 0);
        CHECK(p[6 * KB] == 66);
        CHECK(munmap(p, 1024 * KB) == 0);

        /* Not mapped throughout. */
        CHECK(mlock(p, 1024 * KB) == -1 && errno == ENOMEM);

        /* The whole address space, and what is mapped later. */
        CHECK(mlockall(MCL_CURRENT | MCL_FUTURE) == 0);
        q = mmap(NULL, 512 * KB, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANON, -1, 0);
        CHECK(q != MAP_FAILED);
        if (q != MAP_FAILED) {
                memset(q, 7, 512 * KB);
                CHECK(munmap(q, 512 * KB) == 0);
        }
        p = malloc(300 * KB);
        CHECK(p != NULL);
        free(p);
        CHECK(munlockall() == 0);
        CHECK(mlockall(0) == -1 && errno == EINVAL);
        CHECK(mlockall(8) == -1 && errno == EINVAL);
        CHECK(memcntl(NULL, 0, 99, NULL, 0, 0) == -1 && errno == EINVAL);

        {
                const char *dir = getenv("MLOCKTEST_DIR");

                if (test_locked_file(dir != NULL ? dir : "/var/tmp") != 0)
                        CHECK(test_locked_file("/tmp") == 0);
        }
}

static void
test_user(void)
{
        pid_t a;
        int st;

        if ((a = fork()) == 0) {
                struct rlimit rl;
                char *p, *q, *r;
                pid_t k;

                OK(setuid(1401) == 0);
                p = mmap(NULL, 256 * KB, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
                OK(p != MAP_FAILED);
                q = p + 64 * KB;
                r = p + 128 * KB;

                /* The limit reached, then freed. */
                OK(mlock(p, 64 * KB) == 0);
                OK(mlock(q, 4 * KB) == -1 && errno == ENOMEM);
                OK(mlock(p, 64 * KB) == 0);     /* locked already */
                OK(munlock(p, 64 * KB) == 0);
                OK(mlock(q, 4 * KB) == 0);
                OK(mlock(r, 128 * KB) == -1 && errno == ENOMEM);
                OK(munlock(q, 4 * KB) == 0);

                /* A child of fork does not inherit the locks. */
                OK(mlock(p, 64 * KB) == 0);
                if ((k = fork()) == 0)
                        _exit(mlock(q, 64 * KB) == 0 ? 0 : 1);
                OK(waitpid(k, &st, 0) == k && WIFEXITED(st) &&
                    WEXITSTATUS(st) == 0);
                OK(munlock(p, 64 * KB) == 0);

                /* mlockall: the address space is more than 64 KB. */
                OK(mlockall(MCL_CURRENT) == -1 && errno == ENOMEM);
                /* MCL_FUTURE alone: new mappings held to the limit. */
                OK(mlockall(MCL_FUTURE) == 0);
                OK(mmap(NULL, 128 * KB, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED &&
                    errno == EAGAIN);
                r = mmap(NULL, 16 * KB, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
                OK(r != MAP_FAILED);
                OK(munlockall() == 0);
                r = mmap(NULL, 128 * KB, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
                OK(r != MAP_FAILED);

                /* A limit of 0: not permitted at all. */
                rl.rlim_cur = 0;
                rl.rlim_max = 64 * KB;
                OK(setrlimit(RLIMIT_MEMLOCK, &rl) == 0);
                OK(mlock(p, 4 * KB) == -1 && errno == EPERM);
                OK(mlockall(MCL_CURRENT) == -1 && errno == EPERM);
                /* Raising the hard limit is the superuser's. */
                rl.rlim_cur = rl.rlim_max = 128 * KB;
                OK(setrlimit(RLIMIT_MEMLOCK, &rl) == -1 && errno == EPERM);
                _exit(0);
        }
        CHECK(waitpid(a, &st, 0) == a && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
}

int
main(void)
{
        setvbuf(stdout, NULL, _IONBF, 0);
        test_waitid();
        test_fdatasync();
        test_root();
        test_user();
        printf("mlocktest: %d failures\n", failures);
        return failures;
}
