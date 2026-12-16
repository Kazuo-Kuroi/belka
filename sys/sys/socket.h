/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-17
 * SPDX-License-Identifier: MIT
 */

#ifndef _SYS_SOCKET_H_
#define _SYS_SOCKET_H_

#define AF_UNSPEC       0
#define AF_UNIX         1
#define AF_INET         2
#define AF_INET6        10
#define SOCK_STREAM     1
#define SOCK_DGRAM      2
#define SOCK_RAW        3
#define SOCK_NONBLOCK   04000
#define SOCK_CLOEXEC    02000000
#define MSG_OOB         0x0001
#define MSG_PEEK        0x0002
#define MSG_CTRUNC      0x0008          /* rights lost: no room or fds */
#define MSG_TRUNC       0x0020
#define MSG_DONTWAIT    0x0040
#define MSG_WAITALL     0x0100
#define MSG_NOSIGNAL    0x4000
#define MSG_CMSG_CLOEXEC 0x40000000     /* received descriptors close-on-exec */
#define SHUT_RD         0
#define SHUT_WR         1
#define SHUT_RDWR       2

/* Options, at level SOL_SOCKET (numbered as Linux numbers them). */
#define SOL_SOCKET      1
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_BROADCAST    6
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_LINGER       13
#define SO_PEERCRED     17      /* struct ucred: a local socket's peer */
#define SO_ACCEPTCONN   30

#include <stdint.h>

struct sockaddr_un {
        uint16_t        sun_family;
        char            sun_path[108];
};

struct linger {
        int             l_onoff;
        int             l_linger;       /* seconds */
};

/* SO_PEERCRED's answer: who the peer was when it connected or listened. */
struct ucred {
        int32_t         pid;
        uint32_t        uid;            /* effective */
        uint32_t        gid;
};

/*
 * sendmsg() and recvmsg(): laid out as the C library's <sys/socket.h>
 * has them (mlibc's Linux ABI), padding explicit. Ancillary data is a
 * run of cmsghdrs, each padded to 8 bytes, its data after the 16-byte
 * header; SCM_RIGHTS at SOL_SOCKET carries descriptors (ints).
 */
struct msghdr {
        void            *msg_name;
        uint32_t        msg_namelen;
        int32_t         msg_pad0;
        void            *msg_iov;       /* struct iovec [msg_iovlen] */
        int32_t         msg_iovlen;
        int32_t         msg_pad1;
        void            *msg_control;
        uint32_t        msg_controllen;
        int32_t         msg_pad2;
        int32_t         msg_flags;
        int32_t         msg_pad3;
};

struct cmsghdr {
        uint32_t        cmsg_len;       /* the header's and data's bytes */
        int32_t         cmsg_pad;
        int32_t         cmsg_level;
        int32_t         cmsg_type;
};

#define SCM_RIGHTS              1
#define CMSG_HDRLEN             16
#define CMSG_ALIGN8(n)          (((n) + 7) & ~(size_t)7)

#ifdef _KERNEL
#include <sys/types.h>

struct cred;
struct vnode;

struct sockowner {
        pid_t           so_id;
        uint64_t        so_identity;
        struct cred     *so_cred;
};

int sock_fcntl(struct vnode *, int, int, uint64_t *);
int sockaddr_out(const void *, uint32_t, uint64_t, uint64_t);
int sockopt_out(const void *, uint32_t, uint64_t, uint64_t);
void sock_init(void);
void sock_gc(void);
int sockowner_set(struct sockowner *, pid_t, struct cred *);
void sockowner_signal(const struct sockowner *);

/* Sockets over TPI providers (kern/sock_tpi.c). */
struct file;
int tpisock_is(const struct vnode *);
int tpisock_socket(int, int, int, int, struct file **);
int tpisock_bind(struct vnode *, uint64_t, uint64_t);
int tpisock_connect(struct file *, uint64_t, uint64_t);
int tpisock_sendto(struct file *, const uint64_t *, uint64_t *);
int tpisock_recvfrom(struct file *, const uint64_t *, uint64_t *);
int tpisock_name(struct vnode *, int, uint64_t, uint64_t);
int tpisock_listen(struct vnode *, int);
int tpisock_accept(struct file *, const uint64_t *, uint64_t *);
int tpisock_shutdown(struct vnode *, int);
int tpisock_setsockopt(struct vnode *, int, int, uint64_t, uint64_t);
int tpisock_getsockopt(struct vnode *, int, int, uint64_t, uint64_t);
#endif

#endif /* _SYS_SOCKET_H_ */
