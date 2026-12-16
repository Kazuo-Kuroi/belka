/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * shmtest: shared memory as a display server and its clients use it.
 * POSIX shared memory objects (shm_open, files of the tmpfs on
 * /dev/shm) shared by name between a parent and child; one unlinked at
 * once and passed over a local socket (SCM_RIGHTS), the receiver's
 * writes seen through the sender's mapping; a mapped object grown, its
 * new pages mapped too, and shrinking it refused (ETXTBSY) while it is
 * mapped; msync; and MAP_SHARED | MAP_ANON memory across fork. It
 * prints only "shmtest: N failures".
 */

#define _DEFAULT_SOURCE

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PG      4096

static int failures;

#define CHECK(c) do {                                                   \
                if (!(c)) {                                             \
                        fprintf(stderr, "shmtest: %d: %s\n", __LINE__,  \
                            #c);                                        \
                        failures++;                                     \
                }                                                       \
        } while (0)

static int
child_status(pid_t pid)
{
        int status = -1;

        if (pid <= 0 || waitpid(pid, &status, 0) != pid ||
            !WIFEXITED(status))
                return -1;
        return WEXITSTATUS(status);
}

/* A named object: the child opens it by name and writes into it. */
static void
test_named(void)
{
        char name[64];
        unsigned int *p;
        pid_t pid;
        int fd;

        snprintf(name, sizeof(name), "/shmtest-%d", (int)getpid());
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(ftruncate(fd, 2 * PG) == 0);
        p = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(p != MAP_FAILED);
        if (p == MAP_FAILED)
                goto out;
        p[0] = 0x1234;
        if ((pid = fork()) == 0) {
                int cfd = shm_open(name, O_RDWR, 0);
                unsigned int *q;

                if (cfd < 0)
                        _exit(1);
                q = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED,
                    cfd, 0);
                if (q == MAP_FAILED || q[0] != 0x1234)
                        _exit(2);
                q[PG / sizeof(*q)] = 0x5678;    /* the second page */
                _exit(0);
        }
        CHECK(child_status(pid) == 0);
        CHECK(p[PG / sizeof(*p)] == 0x5678);
        CHECK(msync(p, 2 * PG, MS_SYNC) == 0);
        CHECK(msync(p, 2 * PG, MS_ASYNC | MS_INVALIDATE) == 0);
        CHECK(msync(p, PG, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL);
        CHECK(munmap(p, 2 * PG) == 0);
        CHECK(msync(p, PG, MS_SYNC) == -1 && errno == ENOMEM);
out:
        close(fd);
        CHECK(shm_unlink(name) == 0);
        CHECK(shm_open(name, O_RDWR, 0) == -1 && errno == ENOENT);
}

/* Send fd with a byte over s. */
static int
send_fd(int s, int fd)
{
        union {
                struct cmsghdr  h;
                char            b[CMSG_SPACE(sizeof(int))];
        } u;
        struct iovec iov = { "f", 1 };
        struct msghdr m;

        memset(&m, 0, sizeof(m));
        memset(&u, 0, sizeof(u));
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = u.b;
        m.msg_controllen = sizeof(u.b);
        u.h.cmsg_len = CMSG_LEN(sizeof(int));
        u.h.cmsg_level = SOL_SOCKET;
        u.h.cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(&u.h), &fd, sizeof(fd));
        return sendmsg(s, &m, 0) == 1 ? 0 : -1;
}

/* A descriptor received over s, or -1. */
static int
recv_fd(int s)
{
        union {
                struct cmsghdr  h;
                char            b[CMSG_SPACE(sizeof(int))];
        } u;
        char c;
        struct iovec iov = { &c, 1 };
        struct msghdr m;
        struct cmsghdr *h;
        int fd = -1;

        memset(&m, 0, sizeof(m));
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = u.b;
        m.msg_controllen = sizeof(u.b);
        if (recvmsg(s, &m, 0) != 1)
                return -1;
        h = CMSG_FIRSTHDR(&m);
        if (h != NULL && h->cmsg_level == SOL_SOCKET &&
            h->cmsg_type == SCM_RIGHTS)
                memcpy(&fd, CMSG_DATA(h), sizeof(fd));
        return fd;
}

/*
 * An unnamed buffer, as a client makes one for its window: created,
 * unlinked at once, sized, passed to the server, which maps it and
 * draws into it; then grown while mapped, and the server maps more.
 */
static void
test_passed(void)
{
        char name[64];
        unsigned int *p;
        int sv[2], fd;
        pid_t pid;

        snprintf(name, sizeof(name), "/shmtest-pass-%d", (int)getpid());
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(shm_unlink(name) == 0);
        CHECK(ftruncate(fd, PG) == 0);
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(p != MAP_FAILED);
        if (p == MAP_FAILED)
                return;
        if ((pid = fork()) == 0) {
                unsigned int *q;
                char c;
                int rfd;

                close(sv[0]);
                if ((rfd = recv_fd(sv[1])) < 0)
                        _exit(1);
                q = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED, rfd,
                    0);
                if (q == MAP_FAILED)
                        _exit(2);
                for (unsigned int i = 0; i < PG / sizeof(*q); i++)
                        q[i] = 0xff000000u | i;         /* "pixels" */
                if (write(sv[1], "d", 1) != 1 || read(sv[1], &c, 1) != 1)
                        _exit(3);
                /* Grown to three pages: map them all. */
                q = mmap(NULL, 3 * PG, PROT_READ | PROT_WRITE, MAP_SHARED,
                    rfd, 0);
                if (q == MAP_FAILED)
                        _exit(4);
                q[2 * PG / sizeof(*q)] = 0xabcd;
                _exit(0);
        }
        close(sv[1]);
        CHECK(send_fd(sv[0], fd) == 0);
        {
                char c = 0;

                CHECK(read(sv[0], &c, 1) == 1 && c == 'd');
        }
        CHECK(p[0] == 0xff000000u && p[PG / sizeof(*p) - 1] ==
            (0xff000000u | (PG / sizeof(*p) - 1)));
        /* Grown while mapped; shrinking it is refused while mapped. */
        CHECK(ftruncate(fd, 3 * PG) == 0);
        CHECK(ftruncate(fd, PG / 2) == -1 && errno == ETXTBSY);
        CHECK(write(sv[0], "g", 1) == 1);
        CHECK(child_status(pid) == 0);
        {
                unsigned int *all = mmap(NULL, 3 * PG, PROT_READ, MAP_SHARED,
                    fd, 0);

                CHECK(all != MAP_FAILED && all[2 * PG / sizeof(*all)] ==
                    0xabcd && all[0] == 0xff000000u);
                if (all != MAP_FAILED)
                        munmap(all, 3 * PG);
        }
        CHECK(munmap(p, PG) == 0);
        CHECK(ftruncate(fd, 0) == 0);           /* unmapped: shrinks */
        close(sv[0]);
        close(fd);
}

/* MAP_SHARED | MAP_ANON: the child's writes are the parent's. */
static void
test_anon(void)
{
        volatile unsigned int *p = mmap(NULL, PG, PROT_READ | PROT_WRITE,
            MAP_SHARED | MAP_ANON, -1, 0);
        pid_t pid;

        CHECK(p != MAP_FAILED);
        if (p == MAP_FAILED)
                return;
        p[1] = 7;
        if ((pid = fork()) == 0) {
                p[0] = p[1] + 35;
                _exit(0);
        }
        CHECK(child_status(pid) == 0);
        CHECK(p[0] == 42);
        CHECK(munmap((void *)p, PG) == 0);
}

int
main(void)
{
        test_named();
        test_passed();
        test_anon();
        printf("shmtest: %d failures\n", failures);
        return failures != 0;
}
