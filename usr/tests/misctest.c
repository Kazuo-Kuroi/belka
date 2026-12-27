/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * The small POSIX pieces: getcwd from the kernel (under a directory
 * another user can search but not read, under chroot, outside the
 * root, removed, and too long for the buffer); O_DSYNC and O_RSYNC as
 * flags of their own; posix_fadvise; posix_fallocate on a new and a
 * sparse file and its errors; mincore on touched and untouched pages;
 * aio_cancel of queued, running and finished requests, with a signal;
 * lio_listio waiting, not waiting with a signal, and with a bad entry;
 * file faults clustered (a mapped file walked in far fewer faults than
 * pages, counted by getrusage, with its data right) and the pages mapped
 * around a fault still copied by a private write and written through
 * by a shared one; shared writable mappings of an ext2 file (a store
 * into a hole gets a block, a store past the end of the file never
 * reaches it, and stores after a write-back, also into locked pages,
 * are written by the next). Files go in /var/tmp. Run as the superuser;
 * prints "misctest: N failures".
 */

#define _DEFAULT_SOURCE

#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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
                        printf("misctest: %d: %s (errno %d)\n",         \
                            __LINE__, #e, errno);                       \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* In a child: report and count, then exit with the count. */
static int child_failures;

#define OK(e)                                                           \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("misctest: child %d: %s (errno %d)\n",   \
                            __LINE__, #e, errno);                       \
                        child_failures++;                               \
                }                                                       \
        } while (0)

static volatile sig_atomic_t usr1, usr2;

static void
on_usr1(int sig)
{
        (void)sig;
        usr1++;
}

static void
on_usr2(int sig)
{
        (void)sig;
        usr2++;
}

static void
nap(long ms)
{
        struct timespec ts;

        ts.tv_sec = ms / 1000;
        ts.tv_nsec = (ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
}

/* Run fn in a child and count its failures here. */
static void
in_child(void (*fn)(void))
{
        pid_t pid;
        int status;

        fflush(stdout);
        if ((pid = fork()) == 0) {
                child_failures = 0;
                fn();
                fflush(stdout);
                _exit(child_failures > 100 ? 100 : child_failures);
        }
        CHECK(pid > 0);
        if (pid <= 0)
                return;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status));
        if (WIFEXITED(status))
                failures += WEXITSTATUS(status);
}

/* --- getcwd --- */

/* Whether path cannot be opened to read, as for the user here. */
static int
opendir_fails(const char *path)
{
        int fd = open(path, O_RDONLY | O_DIRECTORY);

        if (fd >= 0) {
                close(fd);
                return 0;
        }
        return errno == EACCES;
}

static void
cwd_user(void)
{
        char buf[PATH_MAX];

        OK(setuid(1401) == 0);
        OK(chdir("/var/tmp/misct/a/b") == 0);
        /* a can be searched but not read: walking ".." would fail. */
        OK(opendir_fails("/var/tmp/misct/a"));
        OK(getcwd(buf, sizeof(buf)) != NULL &&
            strcmp(buf, "/var/tmp/misct/a/b") == 0);
}

static void
cwd_chroot(void)
{
        char buf[PATH_MAX];

        OK(chroot("/var/tmp/misct") == 0);
        /* The current directory is still outside the new root. */
        errno = 0;
        OK(getcwd(buf, sizeof(buf)) == NULL && errno == ENOENT);
        OK(chdir("/a/b") == 0);
        OK(getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/a/b") == 0);
        OK(chdir("/") == 0);
        OK(getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/") == 0);
}

static void
cwd_removed(void)
{
        char buf[PATH_MAX];

        OK(mkdir("/var/tmp/misct/gone", 0755) == 0);
        OK(chdir("/var/tmp/misct/gone") == 0);
        OK(rmdir("/var/tmp/misct/gone") == 0);
        errno = 0;
        OK(getcwd(buf, sizeof(buf)) == NULL && errno == ENOENT);
}

static void
test_getcwd(void)
{
        char buf[PATH_MAX], small[8];

        (void)system("rm -rf /var/tmp/misct");
        CHECK(mkdir("/var/tmp/misct", 0755) == 0);
        CHECK(mkdir("/var/tmp/misct/a", 0755) == 0);
        CHECK(mkdir("/var/tmp/misct/a/b", 0755) == 0);
        CHECK(chmod("/var/tmp/misct/a", 0711) == 0);

        CHECK(chdir("/") == 0);
        CHECK(getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/") == 0);
        CHECK(chdir("/var/tmp/misct/a/b") == 0);
        CHECK(getcwd(buf, sizeof(buf)) != NULL &&
            strcmp(buf, "/var/tmp/misct/a/b") == 0);
        /* /tmp is tmpfs, mounted on the root: across a mount point. */
        CHECK(mkdir("/tmp/misct", 0755) == 0 || errno == EEXIST);
        CHECK(chdir("/tmp/misct") == 0);
        CHECK(getcwd(buf, sizeof(buf)) != NULL &&
            strcmp(buf, "/tmp/misct") == 0);
        CHECK(chdir("/var/tmp/misct/a/b") == 0);
        errno = 0;
        CHECK(getcwd(small, sizeof(small)) == NULL && errno == ERANGE);
        errno = 0;
        CHECK(getcwd(buf, 0) == NULL && errno == EINVAL);
        CHECK(chdir("/") == 0);
        CHECK(rmdir("/tmp/misct") == 0);

        in_child(cwd_user);
        in_child(cwd_chroot);
        in_child(cwd_removed);
}

/* --- O_DSYNC, O_RSYNC --- */

static void
test_sync_flags(void)
{
        int fd, fl;

        CHECK(O_DSYNC != O_SYNC && O_RSYNC != O_SYNC && O_DSYNC != O_RSYNC);
        fd = open("/var/tmp/misct/sync", O_RDWR | O_CREAT | O_TRUNC |
            O_DSYNC | O_RSYNC, 0644);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        fl = fcntl(fd, F_GETFL);
        CHECK(fl >= 0 && (fl & O_DSYNC) != 0 && (fl & O_RSYNC) != 0 &&
            (fl & O_SYNC) == 0);
        CHECK(write(fd, "data", 4) == 4);
        CHECK(fcntl(fd, F_SETFL, fl & ~(O_DSYNC | O_RSYNC)) == 0);
        fl = fcntl(fd, F_GETFL);
        CHECK(fl >= 0 && (fl & (O_DSYNC | O_RSYNC)) == 0);
        CHECK(fcntl(fd, F_SETFL, fl | O_SYNC) == 0);
        fl = fcntl(fd, F_GETFL);
        CHECK(fl >= 0 && (fl & O_SYNC) != 0 && (fl & O_DSYNC) == 0);
        close(fd);
}

/* --- posix_fadvise, posix_fallocate --- */

static void
test_fadvise(void)
{
        int fd, p[2], a;

        fd = open("/var/tmp/misct/sync", O_RDONLY);
        CHECK(fd >= 0);
        for (a = POSIX_FADV_NORMAL; a <= POSIX_FADV_NOREUSE; a++)
                CHECK(posix_fadvise(fd, 0, 0, a) == 0);
        CHECK(posix_fadvise(fd, 0, 0, 99) == EINVAL);
        CHECK(posix_fadvise(fd, 0, -1, POSIX_FADV_NORMAL) == EINVAL);
        close(fd);
        CHECK(posix_fadvise(fd, 0, 0, POSIX_FADV_NORMAL) == EBADF);
        CHECK(pipe(p) == 0);
        CHECK(posix_fadvise(p[0], 0, 0, POSIX_FADV_NORMAL) == ESPIPE);
        close(p[0]);
        close(p[1]);
}

static int
all_zero(int fd, off_t off, size_t len)
{
        char buf[4096];

        while (len > 0) {
                size_t n = len < sizeof(buf) ? len : sizeof(buf);
                size_t i;

                if (pread(fd, buf, n, off) != (ssize_t)n)
                        return 0;
                for (i = 0; i < n; i++)
                        if (buf[i] != 0)
                                return 0;
                len -= n;
                off += (off_t)n;
        }
        return 1;
}

static void
test_fallocate(void)
{
        struct stat st;
        char c = 0;
        int fd, p[2];

        fd = open("/var/tmp/misct/alloc", O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(posix_fallocate(fd, 0, 100000) == 0);
        CHECK(fstat(fd, &st) == 0 && st.st_size == 100000 &&
            st.st_blocks * 512 >= 100000);
        CHECK(all_zero(fd, 0, 100000));
        /* Within the file: the size stays. */
        CHECK(posix_fallocate(fd, 4096, 8192) == 0);
        CHECK(fstat(fd, &st) == 0 && st.st_size == 100000);
        close(fd);

        /* A sparse file with data in the middle. */
        fd = open("/var/tmp/misct/sparse", O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(ftruncate(fd, 1048576) == 0);
        CHECK(pwrite(fd, "middle", 6, 500000) == 6);
        CHECK(fstat(fd, &st) == 0 && st.st_blocks * 512 < 1048576);
        CHECK(posix_fallocate(fd, 0, 1048576) == 0);
        CHECK(fstat(fd, &st) == 0 && st.st_size == 1048576 &&
            st.st_blocks * 512 >= 1048576);
        CHECK(pread(fd, &c, 1, 500000) == 1 && c == 'm');
        CHECK(all_zero(fd, 0, 500000));
        /* Past the end, from an offset: the file grows to the end. */
        CHECK(posix_fallocate(fd, 2000000, 1000) == 0);
        CHECK(fstat(fd, &st) == 0 && st.st_size == 2001000);
        CHECK(posix_fallocate(fd, 0, 0) == EINVAL);
        CHECK(posix_fallocate(fd, -1, 10) == EINVAL);
        CHECK(posix_fallocate(fd, 0, -10) == EINVAL);
        close(fd);

        fd = open("/var/tmp/misct/sparse", O_RDONLY);
        CHECK(posix_fallocate(fd, 0, 10) == EBADF);
        close(fd);
        CHECK(pipe(p) == 0);
        CHECK(posix_fallocate(p[1], 0, 10) == ESPIPE);
        close(p[0]);
        close(p[1]);
        fd = open("/dev/null", O_WRONLY);
        CHECK(fd >= 0 && posix_fallocate(fd, 0, 10) == ENODEV);
        close(fd);
}

/* --- mincore --- */

static void
test_mincore(void)
{
        long pg = sysconf(_SC_PAGESIZE);
        unsigned char vec[4];
        char *m;

        m = mmap(NULL, 4 * (size_t)pg, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANON, -1, 0);
        CHECK(m != MAP_FAILED);
        if (m == MAP_FAILED)
                return;
        m[0] = 1;
        m[2 * pg] = 1;
        memset(vec, 0xff, sizeof(vec));
        CHECK(mincore(m, 4 * (size_t)pg, vec) == 0);
        CHECK((vec[0] & 1) == 1 && (vec[1] & 1) == 0 &&
            (vec[2] & 1) == 1 && (vec[3] & 1) == 0);
        /* A part page counts whole. */
        memset(vec, 0xff, sizeof(vec));
        CHECK(mincore(m + 2 * pg, (size_t)pg + 1, vec) == 0);
        CHECK((vec[0] & 1) == 1 && (vec[1] & 1) == 0 && vec[2] == 0xff);
        CHECK(mincore(m, 0, vec) == 0);
        errno = 0;
        CHECK(mincore(m + 1, (size_t)pg, vec) == -1 && errno == EINVAL);
        CHECK(munmap(m + 3 * pg, (size_t)pg) == 0);
        errno = 0;
        CHECK(mincore(m, 4 * (size_t)pg, vec) == -1 && errno == ENOMEM);
        errno = 0;
        CHECK(mincore(m, (size_t)pg, (unsigned char *)8) == -1 &&
            errno == EFAULT);
        munmap(m, 3 * (size_t)pg);
}

/* --- aio_cancel, lio_listio --- */

static int
wait_done(struct aiocb *cb)
{
        int i;

        for (i = 0; i < 3000; i++) {      /* 30 s */
                if (aio_error(cb) != EINPROGRESS)
                        return 1;
                nap(10);
        }
        return 0;
}

/*
 * The worker takes requests one at a time, so a long first request
 * keeps the next ones queued: a 32 MB write through O_DSYNC, which waits
 * for the disk. If it is done before the cancellations are checked, the
 * checks that needed it running say so and count nothing.
 */
#define BIG     (32 * 1024 * 1024)

static void
test_cancel(void)
{
        struct aiocb blocker, a, b, c;
        char buf[3][16];
        char *big;
        int bfd, fd, r_a, r_rest, r_run, r_runall, r_done, early;

        big = malloc(BIG);
        CHECK(big != NULL);
        if (big == NULL)
                return;
        memset(big, 'z', BIG);
        bfd = open("/var/tmp/misct/big", O_WRONLY | O_CREAT | O_TRUNC |
            O_DSYNC, 0644);
        fd = open("/var/tmp/misct/sync", O_RDONLY);
        CHECK(bfd >= 0 && fd >= 0);

        memset(&blocker, 0, sizeof(blocker));
        blocker.aio_fildes = bfd;
        blocker.aio_buf = big;
        blocker.aio_nbytes = BIG;
        /* A zeroed sigevent asks for signal 0; say none. */
        blocker.aio_sigevent.sigev_notify = SIGEV_NONE;
        CHECK(aio_write(&blocker) == 0);
        nap(20);        /* the worker has it */

        memset(&a, 0, sizeof(a));
        a.aio_fildes = fd;
        a.aio_buf = buf[0];
        a.aio_nbytes = 4;
        a.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
        a.aio_sigevent.sigev_signo = SIGUSR1;
        b = a;
        b.aio_buf = buf[1];
        b.aio_sigevent.sigev_notify = SIGEV_NONE;
        c = b;
        c.aio_buf = buf[2];
        usr1 = 0;
        CHECK(aio_read(&a) == 0);
        CHECK(aio_read(&b) == 0);
        CHECK(aio_read(&c) == 0);

        r_a = aio_cancel(fd, &a);               /* one, by control block */
        r_rest = aio_cancel(fd, NULL);          /* the rest for fd */
        r_done = aio_cancel(fd, NULL);          /* nothing left */
        r_run = aio_cancel(bfd, &blocker);      /* running */
        r_runall = aio_cancel(bfd, NULL);
        early = aio_error(&blocker) != EINPROGRESS;
        if (early) {
                printf("misctest: the 32 MB write was done too soon; "
                    "cancellation of queued requests not checked\n");
                CHECK(wait_done(&a) && wait_done(&b) && wait_done(&c));
                (void)aio_return(&a);
                (void)aio_return(&b);
                (void)aio_return(&c);
        } else {
                CHECK(r_a == AIO_CANCELED);
                CHECK(aio_error(&a) == ECANCELED && aio_return(&a) == -1);
                CHECK(r_rest == AIO_CANCELED);
                CHECK(aio_error(&b) == ECANCELED && aio_error(&c) == ECANCELED);
                CHECK(aio_return(&b) == -1 && aio_return(&c) == -1);
                CHECK(r_done == AIO_ALLDONE);
                CHECK(r_run == AIO_NOTCANCELED);
                CHECK(r_runall == AIO_NOTCANCELED);
                nap(50);
                CHECK(usr1 == 1);       /* a's signal, sent as cancelled */
        }
        CHECK(wait_done(&blocker));
        CHECK(aio_error(&blocker) == 0 && aio_return(&blocker) == BIG);
        CHECK(aio_cancel(bfd, &blocker) == AIO_ALLDONE);
        /* A control block for another descriptor. */
        errno = 0;
        CHECK(aio_cancel(fd, &blocker) == -1 && errno == EINVAL);
        close(fd);
        errno = 0;
        CHECK(aio_cancel(fd, NULL) == -1 && errno == EBADF);
        close(bfd);
        unlink("/var/tmp/misct/big");
        free(big);
}

static void
test_listio(void)
{
        struct aiocb w, r[3], nop, bad, *list[6];
        struct sigevent sev;
        char out[3][8], in[3][8];
        int fd, i;

        fd = open("/var/tmp/misct/lio", O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        if (fd < 0)
                return;

        /* A write, waited for. */
        memset(&w, 0, sizeof(w));
        w.aio_fildes = fd;
        w.aio_buf = "abcdefghijklmnopqrstuvwx";
        w.aio_nbytes = 24;
        w.aio_lio_opcode = LIO_WRITE;
        w.aio_sigevent.sigev_notify = SIGEV_NONE;
        list[0] = &w;
        CHECK(lio_listio(LIO_WAIT, list, 1, NULL) == 0);
        CHECK(aio_error(&w) == 0 && aio_return(&w) == 24);

        /* Three reads, a no-op and an empty entry, waited for. */
        for (i = 0; i < 3; i++) {
                memset(&r[i], 0, sizeof(r[i]));
                r[i].aio_fildes = fd;
                r[i].aio_offset = 8 * i;
                r[i].aio_buf = in[i];
                r[i].aio_nbytes = 8;
                r[i].aio_lio_opcode = LIO_READ;
                r[i].aio_sigevent.sigev_notify = SIGEV_NONE;
                list[i] = &r[i];
        }
        memset(&nop, 0, sizeof(nop));
        nop.aio_lio_opcode = LIO_NOP;
        list[3] = &nop;
        list[4] = NULL;
        CHECK(lio_listio(LIO_WAIT, list, 5, NULL) == 0);
        for (i = 0; i < 3; i++) {
                CHECK(aio_error(&r[i]) == 0 && aio_return(&r[i]) == 8);
                memcpy(out[i], &"abcdefghijklmnopqrstuvwx"[8 * i], 8);
                CHECK(memcmp(in[i], out[i], 8) == 0);
        }

        /* Not waited for: a signal when the last is done. */
        memset(in, 0, sizeof(in));
        memset(&sev, 0, sizeof(sev));
        sev.sigev_notify = SIGEV_SIGNAL;
        sev.sigev_signo = SIGUSR2;
        usr2 = 0;
        CHECK(lio_listio(LIO_NOWAIT, list, 3, &sev) == 0);
        for (i = 0; i < 300 && usr2 == 0; i++)
                nap(10);
        CHECK(usr2 == 1);
        for (i = 0; i < 3; i++) {
                CHECK(wait_done(&r[i]));
                CHECK(aio_error(&r[i]) == 0 && aio_return(&r[i]) == 8);
                CHECK(memcmp(in[i], out[i], 8) == 0);
        }

        /* A bad entry: EIO for the call, EINVAL for the entry. */
        bad = r[0];
        bad.aio_lio_opcode = 77;
        list[0] = &r[1];
        list[1] = &bad;
        errno = 0;
        CHECK(lio_listio(LIO_WAIT, list, 2, NULL) == -1 && errno == EIO);
        CHECK(aio_error(&r[1]) == 0 && aio_return(&r[1]) == 8);
        CHECK(aio_error(&bad) == EINVAL && aio_return(&bad) == -1);

        errno = 0;
        CHECK(lio_listio(42, list, 1, NULL) == -1 && errno == EINVAL);
        errno = 0;
        CHECK(lio_listio(LIO_WAIT, list, -1, NULL) == -1 && errno == EINVAL);
        errno = 0;
        CHECK(lio_listio(LIO_WAIT, list, 1000, NULL) == -1 && errno == EINVAL);
        CHECK(lio_listio(LIO_WAIT, list, 0, NULL) == 0);
        close(fd);
}

/*
 * A 256-page file, read once so its pages are cached, mapped and walked
 * a page at a time: far fewer faults than pages, none reading anything,
 * and every page's data right. Then writes to pages that a fault mapped
 * around another: a private mapping's copy leaves the file alone, and a
 * shared mapping's write reaches the file.
 */
#define FA_PAGES        256

static void
test_fault_around(void)
{
        const char *path = "/var/tmp/misct/fa";
        long pg = sysconf(_SC_PAGESIZE);
        size_t len = (size_t)FA_PAGES * (size_t)pg;
        unsigned char *buf = malloc(len), *m;
        struct rusage r0, r1;
        long faults, bad = 0;
        int fd;

        (void)mkdir("/var/tmp/misct", 0755);
        CHECK(buf != NULL);
        if (buf == NULL)
                return;
        for (size_t i = 0; i < len; i++)
                buf[i] = (unsigned char)(i * 7 + i / 4096);
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0 && write(fd, buf, len) == (ssize_t)len);
        CHECK(pread(fd, buf, len, 0) == (ssize_t)len);

        m = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
        CHECK(m != MAP_FAILED);
        if (m == MAP_FAILED)
                goto out;
        getrusage(RUSAGE_SELF, &r0);
        for (size_t i = 0; i < len; i += (size_t)pg)
                bad += m[i] != buf[i];
        getrusage(RUSAGE_SELF, &r1);
        faults = (r1.ru_minflt - r0.ru_minflt) + (r1.ru_majflt - r0.ru_majflt);
        CHECK(bad == 0 && memcmp(m, buf, len) == 0);
        CHECK(faults >= 1 && faults <= FA_PAGES / 8);
        CHECK(r1.ru_majflt == r0.ru_majflt);
        printf("misctest: %d cached pages mapped in %ld faults\n", FA_PAGES,
            faults);
        munmap(m, len);

        /* Private: page 5 mapped around page 4's fault, then written. */
        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        CHECK(m != MAP_FAILED);
        if (m != MAP_FAILED) {
                unsigned char c = 0;

                CHECK(m[4 * pg] == buf[4 * pg]);
                m[5 * pg] = (unsigned char)(buf[5 * pg] + 1);
                CHECK(m[5 * pg] == (unsigned char)(buf[5 * pg] + 1));
                CHECK(pread(fd, &c, 1, 5 * pg) == 1 && c == buf[5 * pg]);
                munmap(m, len);
        }
        /* Shared: the same, written through to the file. */
        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(m != MAP_FAILED);
        if (m != MAP_FAILED) {
                unsigned char c = 0;

                CHECK(m[8 * pg] == buf[8 * pg]);
                m[9 * pg] = 0xa5;
                CHECK(msync(m, len, MS_SYNC) == 0);
                CHECK(pread(fd, &c, 1, 9 * pg) == 1 && c == 0xa5);
                CHECK(m[10 * pg] == buf[10 * pg]);
                munmap(m, len);
        }
out:
        close(fd);
        free(buf);
}

/*
 * A sparse ext2 file of MW_PAGES pages and MW_TAIL bytes, mapped shared
 * and writable: stores into a written page, a hole and the last page
 * past the end, then msync; the hole gets a block, the bytes past the
 * end never become the file's even once it grows over them. Stores
 * after the msync, into a plain and a locked page, reach the file at
 * the next one.
 */
#define MW_PAGES        10
#define MW_TAIL         100

static void
test_mapwrite(void)
{
        const char *path = "/var/tmp/misct/mw";
        long pg = sysconf(_SC_PAGESIZE);
        off_t size = (off_t)MW_PAGES * pg + MW_TAIL;
        size_t len = (size_t)(MW_PAGES + 1) * (size_t)pg;
        unsigned char c = 0, *m, page[8192];
        struct stat st0, st1;
        int fd;

        (void)mkdir("/var/tmp/misct", 0755);
        memset(page, 0x11, sizeof(page));
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0 && pwrite(fd, page, (size_t)pg, 0) == pg);
        CHECK(ftruncate(fd, size) == 0 && fsync(fd) == 0);
        CHECK(fstat(fd, &st0) == 0);
        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(m != MAP_FAILED);
        if (m == MAP_FAILED)
                goto out;
        CHECK(m[3 * pg] == 0 && m[size - 1] == 0);
        m[1] = 0x22;
        memset(m + 3 * pg, 0x33, (size_t)pg);
        m[size - 1] = 0x44;
        m[size] = 0x55;                 /* past the end */
        m[len - 1] = 0x66;
        CHECK(msync(m, len, MS_SYNC) == 0);
        CHECK(fstat(fd, &st1) == 0 && st1.st_blocks > st0.st_blocks);
        CHECK(st1.st_size == size);
        CHECK(pread(fd, &c, 1, 1) == 1 && c == 0x22);
        CHECK(pread(fd, page, (size_t)pg, 3 * pg) == pg &&
            page[0] == 0x33 && page[pg - 1] == 0x33);
        CHECK(pread(fd, &c, 1, size - 1) == 1 && c == 0x44);
        CHECK(pread(fd, &c, 1, size) == 0);

        /* After a write-back: a plain page, and a locked one. */
        m[2] = 0x77;
        CHECK(msync(m, len, MS_SYNC) == 0);
        CHECK(pread(fd, &c, 1, 2) == 1 && c == 0x77);
        CHECK(mlock(m + 5 * pg, (size_t)pg) == 0);
        m[5 * pg] = 0x88;
        CHECK(msync(m, len, MS_SYNC) == 0);
        m[5 * pg + 1] = 0x99;
        CHECK(msync(m, len, MS_SYNC) == 0);
        CHECK(pread(fd, page, 2, 5 * pg) == 2 &&
            page[0] == 0x88 && page[1] == 0x99);
        CHECK(munlock(m + 5 * pg, (size_t)pg) == 0);
        munmap(m, len);

        /* Growing over the tail shows zeroes, not the mapping's bytes. */
        CHECK(ftruncate(fd, size + 2 * pg) == 0);
        CHECK(pread(fd, page, 2, size) == 2 && page[0] == 0 && page[1] == 0);
        CHECK(pread(fd, &c, 1, (off_t)len - 1) == 1 && c == 0);
out:
        close(fd);
        (void)unlink(path);
}

int
main(void)
{
        struct sigaction sa;

        setvbuf(stdout, NULL, _IONBF, 0);
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_usr1;
        sigaction(SIGUSR1, &sa, NULL);
        sa.sa_handler = on_usr2;
        sigaction(SIGUSR2, &sa, NULL);

        test_getcwd();
        test_sync_flags();
        test_fadvise();
        test_fallocate();
        test_mincore();
        test_cancel();
        test_listio();
        test_fault_around();
        test_mapwrite();
        (void)system("rm -rf /var/tmp/misct");
        printf("misctest: %d failures\n", failures);
        return failures != 0;
}
