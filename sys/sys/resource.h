/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-12
 * SPDX-License-Identifier: MIT
 */

/*
 * Resource limits: getrlimit (129) and setrlimit (128), with System V's
 * resource numbers. Limits are 64-bit; RLIM_INFINITY is all ones, as
 * the C library has it.
 */

#ifndef _SYS_RESOURCE_H_
#define _SYS_RESOURCE_H_

#include <stdint.h>

#define RLIMIT_CPU      0       /* processor time, seconds */
#define RLIMIT_FSIZE    1       /* largest file written, bytes */
#define RLIMIT_DATA     2       /* data segment (the break), bytes */
#define RLIMIT_STACK    3       /* stack, bytes, taken at exec */
#define RLIMIT_CORE     4       /* core file, bytes */
#define RLIMIT_NOFILE   5       /* open files */
#define RLIMIT_VMEM     6       /* mapped address space, bytes */
#define RLIMIT_AS       RLIMIT_VMEM
#define RLIMIT_NPROC    7       /* processes of the real user id */
#define RLIMIT_MEMLOCK  8       /* memory locked (mlock), bytes */
#define RLIM_NLIMITS    9

typedef uint64_t        rlim_t;

#define RLIM_INFINITY   (~(rlim_t)0)

struct rlimit {
        rlim_t          rlim_cur;       /* the soft limit, enforced */
        rlim_t          rlim_max;       /* the hard limit, the soft one's ceiling */
};

/* getrusage(who, struct rusage *): whose use. */
#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)       /* the children reaped */

/*
 * Resource use, laid out as the C library's struct rusage (the times
 * are struct timevals). Only the times are kept so far, and all
 * processor time counts as user time.
 */
struct rusage_time {
        int64_t         tv_sec;
        int64_t         tv_usec;
};

struct rusage {
        struct rusage_time ru_utime;    /* user time */
        struct rusage_time ru_stime;    /* system time */
        long            ru_maxrss;
        long            ru_ixrss;
        long            ru_idrss;
        long            ru_isrss;
        long            ru_minflt;
        long            ru_majflt;
        long            ru_nswap;
        long            ru_inblock;
        long            ru_oublock;
        long            ru_msgsnd;
        long            ru_msgrcv;
        long            ru_nsignals;
        long            ru_nvcsw;
        long            ru_nivcsw;
};

#ifdef _KERNEL

struct proc;

void rlimit_init(struct proc *);
rlim_t rlimit_cur(struct proc *, int);
void rlimit_cpu_check(void);
void uid_nproc_move(uint32_t, uint32_t);
int nproc_check(struct proc *);

/* No uid, to uid_nproc_move: a process made or freed. */
#define UID_NONE        ((uint32_t)-1)
/* The default limit on a user's processes, the superuser exempt. */
#define NPROC_DEFAULT   4096
/* The default limit on locked memory, the superuser exempt: 64 KB. */
#define MEMLOCK_DEFAULT (64 * 1024)

#endif /* _KERNEL */

#endif /* _SYS_RESOURCE_H_ */
