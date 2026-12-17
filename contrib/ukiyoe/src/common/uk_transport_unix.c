/* SPDX-License-Identifier: MIT */
/*
 * uk_transport_unix.c - Unix domain socket transport.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE /* SO_PEERCRED, struct ucred, MSG_CMSG_CLOEXEC */
#endif

#include "uk_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

static int set_flags(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        return -1;
#if defined(SO_NOSIGPIPE)
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    return 0;
}

/* Without $XDG_RUNTIME_DIR (systems with no logind, such as Belka and
 * most BSDs), sockets go in a folder of the user's own under /tmp. */
static void fallback_dir(char *out, size_t cap)
{
    snprintf(out, cap, "/tmp/ukiyoe-%lu", (unsigned long)getuid());
}

/* The fallback folder is only trusted if it is a real folder (not a
 * link), owned by the user and closed to everyone else; the server makes
 * it if it is missing. Another user could otherwise make it first and
 * catch the connections. */
static int check_dir(const char *path, int create)
{
    char dir[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char fb[64];
    const char *slash = strrchr(path, '/');
    size_t n = slash ? (size_t)(slash - path) : 0;
    if (getenv("XDG_RUNTIME_DIR") && *getenv("XDG_RUNTIME_DIR"))
        return 0;
    fallback_dir(fb, sizeof fb);
    if (n >= sizeof dir)
        return 0;
    memcpy(dir, path, n);
    dir[n] = '\0';
    if (strcmp(dir, fb))
        return 0; /* a path the caller chose */
    if (create && mkdir(dir, 0700) < 0 && errno != EEXIST)
        return -1;
    struct stat st;
    if (lstat(dir, &st) < 0)
        return -1;
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 077)) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

int uk_transport_path(const char *name, char *out, size_t cap)
{
    int n;
    if (!name || !*name)
        name = getenv("UKIYOE_DISPLAY");
    if (!name || !*name)
        name = UK_DEFAULT_DISPLAY;
    if (strchr(name, '/')) {
        n = snprintf(out, cap, "%s", name);
    } else {
        const char *dir = getenv("XDG_RUNTIME_DIR");
        char fb[64];
        if (!dir || !*dir) {
            fallback_dir(fb, sizeof fb);
            dir = fb;
        }
        n = snprintf(out, cap, "%s/%s", dir, name);
    }
    if (n < 0 || (size_t)n >= cap ||
        (size_t)n >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;
    return 0;
}

static int make_addr(const char *path, struct sockaddr_un *sa)
{
    memset(sa, 0, sizeof *sa);
    sa->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa->sun_path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(sa->sun_path, path);
    return 0;
}

int uk_transport_listen(const char *path, int *lock_fd)
{
    char lock_path[sizeof(((struct sockaddr_un *)0)->sun_path) + 8];
    struct sockaddr_un sa;
    int lfd = -1, fd = -1;

    *lock_fd = -1;
    if (make_addr(path, &sa) < 0)
        return -1;
    snprintf(lock_path, sizeof lock_path, "%s.lock", path);
    if (check_dir(path, 1) < 0)
        return -1;

    lfd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lfd < 0)
        return -1;
    if (flock(lfd, LOCK_EX | LOCK_NB) < 0) {
        int e = errno;
        close(lfd);
        errno = (e == EWOULDBLOCK) ? EADDRINUSE : e;
        return -1;
    }
    /* We hold the lock, so any existing socket is stale. */
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode))
        unlink(path);

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || set_flags(fd) < 0)
        goto fail;
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0)
        goto fail;
    chmod(path, 0700);
    if (listen(fd, 64) < 0)
        goto fail;
    *lock_fd = lfd;
    return fd;

fail:
    {
        int e = errno;
        if (fd >= 0)
            close(fd);
        close(lfd);
        errno = e;
    }
    return -1;
}

int uk_transport_accept(int listen_fd)
{
    int fd = accept(listen_fd, NULL, NULL);
    if (fd < 0)
        return -1;
    if (set_flags(fd) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int uk_transport_connect(const char *path)
{
    struct sockaddr_un sa;
    if (make_addr(path, &sa) < 0 || check_dir(path, 0) < 0)
        return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    /* Connect while blocking (local, immediate), then go non-blocking. */
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        set_flags(fd) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

ssize_t uk_transport_send(int fd, const void *buf, size_t len,
                          const int *fds, unsigned nfds)
{
    struct iovec iov = { (void *)buf, len };
    struct msghdr mh;
    union {
        char           buf[CMSG_SPACE(sizeof(int) * 16)];
        struct cmsghdr align;
    } ctl;

    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (nfds) {
        if (nfds > 16) {
            errno = EINVAL;
            return -1;
        }
        memset(&ctl, 0, sizeof ctl);
        mh.msg_control = ctl.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * nfds);
    }
    ssize_t n;
    do
        n = sendmsg(fd, &mh, MSG_NOSIGNAL);
    while (n < 0 && errno == EINTR);
    return n;
}

ssize_t uk_transport_recv(int fd, void *buf, size_t cap, int *fds,
                          unsigned *nfds, unsigned maxfds)
{
    struct iovec iov = { buf, cap };
    struct msghdr mh;
    union {
        char           buf[CMSG_SPACE(sizeof(int) * 16)];
        struct cmsghdr align;
    } ctl;
    ssize_t n;
    int too_many = 0;

    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl.buf;
    mh.msg_controllen = sizeof ctl.buf;
    *nfds = 0;
    do
        n = recvmsg(fd, &mh, MSG_CMSG_CLOEXEC);
    while (n < 0 && errno == EINTR);
    if (n < 0)
        return -1;

    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm;
         cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
            continue;
        size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const unsigned char *data = CMSG_DATA(cm);
        for (size_t i = 0; i < cnt; i++) {
            int rfd;
            memcpy(&rfd, data + i * sizeof(int), sizeof rfd);
            if (*nfds < maxfds) {
                if (!MSG_CMSG_CLOEXEC)
                    fcntl(rfd, F_SETFD, FD_CLOEXEC);
                fds[(*nfds)++] = rfd;
            } else {
                close(rfd);
                too_many = 1;
            }
        }
    }
    if (too_many || (mh.msg_flags & MSG_CTRUNC)) {
        for (unsigned i = 0; i < *nfds; i++)
            close(fds[i]);
        *nfds = 0;
        errno = EPROTO;
        return -1;
    }
    return n;
}

int uk_transport_peer_uid(int fd, uid_t *uid)
{
#if defined(SO_PEERCRED) && (defined(__linux__) || defined(__belka__))
    struct ucred cr;
    socklen_t len = sizeof cr;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0)
        return -1;
    *uid = cr.uid;
    return 0;
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__) || defined(__APPLE__)
    gid_t gid;
    return getpeereid(fd, uid, &gid);
#else
    (void)fd;
    (void)uid;
    return -1;
#endif
}
