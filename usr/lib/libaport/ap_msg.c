/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * libaport: the ports protocol's messages on the socket, for both sides. A
 * message is written whole by one sendmsg (its descriptor riding with
 * the header's first byte), and read as its header (which brings the
 * descriptor), then its body. A send that must not wait (MSG_DONTWAIT)
 * and goes only in part fails EAGAIN: the stream is then out of step,
 * and the sender is to close it.
 */

#define _DEFAULT_SOURCE

#include <sys/socket.h>
#include <sys/uio.h>

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "aport_proto.h"

int
ap_send(int s, uint32_t type, uint32_t seq, int32_t error, const void *body,
    size_t len, int fd, int flags)
{
        struct ap_hdr h = { type, (uint32_t)len, seq, error };
        struct iovec iov[2] = { { &h, sizeof(h) }, { (void *)body, len } };
        union {
                struct cmsghdr  c;
                char            b[CMSG_SPACE(sizeof(int))];
        } u;
        struct msghdr m;
        size_t total = sizeof(h) + len, done = 0;

        memset(&m, 0, sizeof(m));
        m.msg_iov = iov;
        m.msg_iovlen = len > 0 ? 2 : 1;
        if (fd >= 0) {
                memset(&u, 0, sizeof(u));
                u.c.cmsg_len = CMSG_LEN(sizeof(int));
                u.c.cmsg_level = SOL_SOCKET;
                u.c.cmsg_type = SCM_RIGHTS;
                memcpy(CMSG_DATA(&u.c), &fd, sizeof(fd));
                m.msg_control = u.b;
                m.msg_controllen = sizeof(u.b);
        }
        while (done < total) {
                ssize_t n = sendmsg(s, &m, MSG_NOSIGNAL | flags);

                if (n < 0) {
                        if (errno == EINTR)
                                continue;
                        return -1;
                }
                if ((flags & MSG_DONTWAIT) != 0 && (size_t)n < total) {
                        errno = EAGAIN;
                        return -1;
                }
                done += (size_t)n;
                /* The rest, without the descriptor, which went. */
                m.msg_control = NULL;
                m.msg_controllen = 0;
                while (n > 0 && m.msg_iovlen > 0) {
                        if ((size_t)n >= m.msg_iov[0].iov_len) {
                                n -= (ssize_t)m.msg_iov[0].iov_len;
                                m.msg_iov++;
                                m.msg_iovlen--;
                        } else {
                                m.msg_iov[0].iov_base =
                                    (char *)m.msg_iov[0].iov_base + n;
                                m.msg_iov[0].iov_len -= (size_t)n;
                                n = 0;
                        }
                }
        }
        return 0;
}

/* len bytes into p, all of them: 0, or -1 (errno 0 at the end). */
static int
read_all(int s, void *p, size_t len)
{
        while (len > 0) {
                ssize_t n = recv(s, p, len, MSG_WAITALL);

                if (n == 0) {
                        errno = 0;
                        return -1;
                }
                if (n < 0) {
                        if (errno == EINTR)
                                continue;
                        return -1;
                }
                p = (char *)p + n;
                len -= (size_t)n;
        }
        return 0;
}

int
ap_recv(int s, struct ap_hdr *h, void *buf, size_t max, int *fd)
{
        union {
                struct cmsghdr  c;
                char            b[CMSG_SPACE(sizeof(int))];
        } u;
        struct iovec iov = { h, sizeof(*h) };
        struct msghdr m;
        struct cmsghdr *c;
        ssize_t n;

        *fd = -1;
        memset(&m, 0, sizeof(m));
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = u.b;
        m.msg_controllen = sizeof(u.b);
        do
                n = recvmsg(s, &m, MSG_CMSG_CLOEXEC);
        while (n < 0 && errno == EINTR);
        if (n <= 0) {
                if (n == 0)
                        errno = 0;
                return -1;
        }
        for (c = CMSG_FIRSTHDR(&m); c != NULL; c = CMSG_NXTHDR(&m, c))
                if (c->cmsg_level == SOL_SOCKET &&
                    c->cmsg_type == SCM_RIGHTS &&
                    c->cmsg_len >= CMSG_LEN(sizeof(int)))
                        memcpy(fd, CMSG_DATA(c), sizeof(int));
        if ((size_t)n < sizeof(*h) &&
            read_all(s, (char *)h + n, sizeof(*h) - (size_t)n) != 0)
                goto fail;
        if (h->h_len > max) {
                errno = EMSGSIZE;
                goto fail;
        }
        if (read_all(s, buf, h->h_len) != 0)
                goto fail;
        return 0;
fail:
        if (*fd >= 0) {
                int e = errno;

                close(*fd);
                *fd = -1;
                errno = e;
        }
        return -1;
}
