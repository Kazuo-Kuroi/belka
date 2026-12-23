/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

#ifndef _SYS_PRIOCNTL_H_
#define _SYS_PRIOCNTL_H_

/*
 * Process scheduling control: System V's priocntl (112), and the
 * priority calls setpriority and getpriority (Belka's 282 and 283).
 * See sys/kern/kern_priocntl.c.
 *
 * Two classes are offered to processes:
 *
 *   TS  time sharing (Belka's fair-share SCHED_TS). ts_upri is the
 *       nice value turned round, NZERO - nice, from -TS_MAXUPRI to
 *       TS_MAXUPRI; ts_uprilim is the most a process not the
 *       superuser's may raise it to.
 *   RT  fixed priority, rt_pri from 0 to RT_MAXPRI, below the kernel's
 *       own threads. An infinite quantum (RT_TQINF) never shares the
 *       processor with its equals (SCHED_FIFO); any other is the
 *       system's slice (SCHED_RR). Only the superuser may put a
 *       process in RT or change its parameters there.
 *
 * SYS, the kernel's threads, is listed but cannot be entered.
 */

#include <stdint.h>

/* The id types priocntl takes, beside <sys/wait.h>'s. */
#define P_CID           4               /* a class */
#define P_UID           5               /* an effective user id */
#define P_GID           6               /* an effective group id */
#define P_MYID          (-1)            /* as id: the caller's own */

/* priocntl's commands. */
#define PC_GETCID       0               /* a class's id from its name */
#define PC_GETCLINFO    1               /* a class's name from its id */
#define PC_SETPARMS     2
#define PC_GETPARMS     3

#define PC_CLNULL       (-1)            /* no class: any */
#define PC_CLNMSZ       16
#define PC_CLINFOSZ     8
#define PC_CLPARMSZ     8

/* The class ids. */
#define PC_CID_SYS      0
#define PC_CID_TS       1
#define PC_CID_RT       2
#define PC_NCLASS       3

typedef int16_t pri_t;

typedef struct pcinfo {
        int32_t         pc_cid;
        char            pc_clname[PC_CLNMSZ];
        int32_t         pc_clinfo[PC_CLINFOSZ];
} pcinfo_t;

typedef struct pcparms {
        int32_t         pc_cid;
        int32_t         pc_clparms[PC_CLPARMSZ];
} pcparms_t;

/* TS's information and parameters, in pc_clinfo and pc_clparms. */
typedef struct tsinfo {
        pri_t           ts_maxupri;
} tsinfo_t;

typedef struct tsparms {
        pri_t           ts_uprilim;
        pri_t           ts_upri;
} tsparms_t;

#define TS_MAXUPRI      20
#define TS_NOCHANGE     (-32768)

/* RT's. */
typedef struct rtinfo {
        pri_t           rt_maxpri;
} rtinfo_t;

typedef struct rtparms {
        pri_t           rt_pri;
        uint32_t        rt_tqsecs;
        int32_t         rt_tqnsecs;
} rtparms_t;

#define RT_MAXPRI       55
#define RT_NOCHANGE     (-1)
#define RT_TQINF        (-2)            /* rt_tqnsecs: never sliced */
#define RT_TQDEF        (-3)            /* rt_tqnsecs: the system's slice */

/* setpriority and getpriority's which. */
#define PRIO_PROCESS    0
#define PRIO_PGRP       1
#define PRIO_USER       2

#ifdef _KERNEL

struct lwp;
struct proc;

void sched_lwp_sync(struct lwp *);

#endif /* _KERNEL */

#endif /* !_SYS_PRIOCNTL_H_ */
