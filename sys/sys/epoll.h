/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * epoll: a set of descriptors registered once and waited on many
 * times (kern/sys_epoll.c). The names, values and event layout are
 * Linux's, so that programs written for it build unchanged; the event
 * bits are poll's where poll's are the same, and EPOLLWRNORM and
 * EPOLLWRBAND are translated. EPOLL_CLOEXEC is Belka's O_CLOEXEC.
 */

#ifndef _SYS_EPOLL_H_
#define _SYS_EPOLL_H_

#include <stdint.h>

#define EPOLL_CLOEXEC   0x800000        /* O_CLOEXEC */

#define EPOLLIN         0x001
#define EPOLLPRI        0x002
#define EPOLLOUT        0x004
#define EPOLLERR        0x008
#define EPOLLHUP        0x010
#define EPOLLRDNORM     0x040
#define EPOLLRDBAND     0x080
#define EPOLLWRNORM     0x100
#define EPOLLWRBAND     0x200
#define EPOLLMSG        0x400           /* never reported */
#define EPOLLRDHUP      0x2000          /* never reported */
#define EPOLLEXCLUSIVE  (1U << 28)      /* accepted and ignored */
#define EPOLLWAKEUP     (1U << 29)      /* accepted and ignored */
#define EPOLLONESHOT    (1U << 30)
#define EPOLLET         (1U << 31)

#define EPOLL_CTL_ADD   1
#define EPOLL_CTL_DEL   2
#define EPOLL_CTL_MOD   3

typedef union epoll_data {
        void            *ptr;
        int             fd;
        uint32_t        u32;
        uint64_t        u64;
} epoll_data_t;

/* Packed, as on Linux for x86-64: 12 bytes. */
struct epoll_event {
        uint32_t        events;
        epoll_data_t    data;
} __attribute__((__packed__));

#ifdef _KERNEL

struct file;

#define EPOLL_MAXITEMS  65536   /* registrations an instance */
#define EPOLL_MAXBATCH  256     /* events one wait returns */

void epoll_init(void);
void epoll_file_close(struct file *);

#endif /* _KERNEL */

#endif /* _SYS_EPOLL_H_ */
