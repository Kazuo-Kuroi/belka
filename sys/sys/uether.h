/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-30
 * SPDX-License-Identifier: MIT
 */

/*
 * User Ethernet interfaces (net/uether.c): an Ethernet interface whose
 * driver is a user process, as a user-mode driver for a network device
 * serves the system (usr/sbin/uvnetd).
 *
 * /dev/ue<N> (N from 0 to UETHER_UNITS - 1) is the interface's DLPI
 * device, as for any Ethernet driver: netcfg attaches it as "ue<N>". It
 * appears when its driver's side is first opened, and goes at that
 * side's close unless a stream (a plumbed IP among them) still has it.
 * /dev/uether<N> is its driver's side, opened by one process at a time
 * (the superuser): UETHER_SETADDR gives the interface its station
 * address; each write() is one frame the interface received (header
 * and data, no frame check sequence), and each read() one frame it is
 * to send, waiting for one; poll() reports POLLIN when there are
 * frames to send, and POLLPRI when the interface's state has changed:
 * UETHER_GETSTATE says what it is now (UETHER_PROMISC: the stack wants
 * every frame, and the driver is to make its device take them;
 * UETHER_ALLMULTI every group frame; else the groups in us_multi). With
 * no process holding it, the interface's frames are dropped.
 *
 * This header is shared with user programs and uses no kernel types.
 */

#ifndef _SYS_UETHER_H_
#define _SYS_UETHER_H_

#include <stdint.h>

#define UETHER_UNITS    4
#define UETHER_QUEUE    64              /* frames waiting to be read */

struct uether_addr {
        uint8_t         ua_addr[6];
        uint8_t         ua_pad[2];
};

#define UETHERIOC       ('U' << 8)
#define UETHER_SETADDR  (UETHERIOC | 1) /* struct uether_addr */
#define UETHER_GETSTATE (UETHERIOC | 2) /* struct uether_state */

#define UETHER_MAXMULTI 64              /* groups told the driver, at most */

struct uether_state {
        uint32_t        us_flags;       /* UETHER_* */
        uint32_t        us_nmulti;      /* groups in us_multi */
        uint8_t         us_multi[UETHER_MAXMULTI][6];
};
#define UETHER_PROMISC  0x01            /* the stack wants every frame */
#define UETHER_ALLMULTI 0x02            /* every group frame */

#ifdef _KERNEL

#include <sys/types.h>

struct uio;
struct cred;
struct pollhead;

void uether_init(void);
int uether_open(unsigned int, int, struct cred *);
void uether_close(unsigned int);
int uether_read(unsigned int, struct uio *);
int uether_write(unsigned int, struct uio *);
int uether_ioctl(unsigned int, unsigned long, uint64_t);
int uether_poll(unsigned int, short, short *, struct pollhead **);

#endif /* _KERNEL */

#endif /* _SYS_UETHER_H_ */
