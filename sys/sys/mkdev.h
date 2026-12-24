/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-14
 * SPDX-License-Identifier: MIT
 */

/*
 * Device numbers, with System V's names: the major number in the high
 * 32 bits of a dev_t, the minor in the low 32. The majors are Belka's.
 */

#ifndef _SYS_MKDEV_H_
#define _SYS_MKDEV_H_

#include <stdint.h>

#include <sys/types.h>

#define makedev(maj, min)       (((dev_t)(maj) << 32) | (uint32_t)(min))
#define major(dev)              ((uint32_t)((dev) >> 32))
#define minor(dev)              ((uint32_t)(dev))

#define DEV_CONS_MAJOR          1       /* the console */
#define DEV_MEM_MAJOR           2       /* null (0), zero (1) */
#define DEV_TTY_MAJOR           3       /* /dev/tty */
#define DEV_PTM_MAJOR           4       /* pseudo-terminal masters */
#define DEV_PTS_MAJOR           5       /* and slaves; minor: the index */
#define DEV_BLK_MAJOR           6       /* disks; minor: the blkdev index */
#define DEV_STRLOOP_MAJOR       7       /* STREAMS loopback clone */
#define DEV_STRMUX_MAJOR        8       /* STREAMS multiplexor clone (tests) */
#define DEV_VIONET_MAJOR        9       /* virtio-net DLPI; unit in the minor */
#define DEV_IP_MAJOR            10      /* IPv4 (/dev/ip) clone */
#define DEV_UDP_MAJOR           11      /* UDP (/dev/udp) clone */
#define DEV_TCP_MAJOR           12      /* TCP (/dev/tcp) clone */
#define DEV_E1000G_MAJOR        13      /* Intel e1000 DLPI; unit in the minor */
#define DEV_RTL8139_MAJOR       14      /* Realtek RTL8139 DLPI */
#define DEV_LOG_MAJOR           15      /* the STREAMS log driver (/dev/log) */
#define DEV_CONSLOG_MAJOR       16      /* and its console side (/dev/conslog) */
#define DEV_PCI_MAJOR           17      /* PCI handles; minor: the function */
#define DEV_UE_MAJOR            18      /* user Ethernet DLPI (/dev/ue<N>) */
#define DEV_UETHER_MAJOR        19      /* their drivers' side (/dev/uether<N>) */
#define DEV_UDP6_MAJOR          21      /* IPv6 UDP (/dev/udp6) clone */
#define DEV_TCP6_MAJOR          22      /* IPv6 TCP (/dev/tcp6) clone */
#define DEV_IP6_MAJOR           20      /* IPv6 (/dev/ip6) clone */
#define DEV_INPUT_MAJOR         23      /* /dev/input/eventN; minor: N */
#define DEV_AUDIO_MAJOR         24      /* /dev/audio/N; minor: N */
#define DEV_TTYDEV_MAJOR        25      /* drivers' terminals; minor: unit */
#define DEV_RGE_MAJOR           26      /* Realtek RTL8168 DLPI; unit in the minor */
#define DEV_UECM_MAJOR          27      /* USB CDC-ECM DLPI; unit in the minor */

#endif /* _SYS_MKDEV_H_ */
