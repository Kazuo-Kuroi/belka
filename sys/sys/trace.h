/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * Process activity tracing (kern/kern_trace.c): the trace device,
 * /dev/trace, and Belka's trace format, which par(1) reads and writes.
 *
 * A collector opens /dev/trace, starts a session (TRIOC_START: the
 * classes of event, a limit on the data copied for each argument, and
 * whether it covers the whole system), adds the processes it traces
 * (TRIOC_TARGET; those created by an inheriting target are targets
 * too), and reads records. One session at a time; it ends at the last
 * close. The whole system needs the superuser; a process, the
 * superuser or its owner while it runs as itself.
 *
 * Every record begins with a tr_rec: its type, its whole length (a
 * multiple of 8), the CPU it happened on, and the time, in nanoseconds
 * of one clock for all CPUs. Each CPU's records come in order. Each read
 * ends with a TR_PROGRESS record for each CPU: nothing earlier on that
 * CPU is still to come. A TR_LOST record counts records a full buffer
 * dropped on its CPU.
 *
 * A saved trace is a tr_filehdr, then the records as they were read.
 * This header is shared with user programs and uses no kernel types.
 */

#ifndef _SYS_TRACE_H_
#define _SYS_TRACE_H_

#include <stdint.h>

#define TR_MAGIC        "BELKATRC"
#define TR_VERSION      1
#define TR_BYTEORDER    0x01020304u     /* as the writer stored it */

struct tr_filehdr {
        char            th_magic[8];    /* TR_MAGIC, no NUL */
        uint32_t        th_version;
        uint32_t        th_byteorder;
        uint32_t        th_hdrlen;      /* sizeof(struct tr_filehdr) */
        uint32_t        th_classes;     /* TRC_*, as captured */
        uint64_t        th_clock_hz;    /* 1000000000: nanoseconds */
        uint32_t        th_ncpus;
        uint32_t        th_features;    /* 0 */
        char            th_abi[16];     /* "belka-amd64" */
        uint64_t        th_spare[4];
};

/* Classes (TRIOC_START, th_classes). */
#define TRC_SYSCALL     0x01            /* calls, with their data */
#define TRC_SIGNAL      0x02
#define TRC_SCHED       0x04            /* runnable, switches, idle */
#define TRC_PROC        0x08            /* fork, exec, exit: always */
#define TRC_DISK        0x10
#define TRC_ALL         0x1f

/* The device's ioctls. */
#define TRIOC           ('T' << 8)
#define TRIOC_START     (TRIOC | 1)     /* struct tr_start */
#define TRIOC_TARGET    (TRIOC | 2)     /* struct tr_target */
#define TRIOC_UNTARGET  (TRIOC | 3)     /* int: the pid */
#define TRIOC_STOP      (TRIOC | 4)

struct tr_start {
        uint32_t        ts_classes;     /* TRC_* */
        uint32_t        ts_flags;       /* TRS_* */
        uint32_t        ts_datalimit;   /* bytes copied per argument */
        uint32_t        ts_pad;
};
#define TRS_ALL         0x01            /* every process but the reader */
#define TR_DATAMAX      1024
#define TR_READMIN      (64 * 1024)     /* a read must have room for this */

struct tr_target {
        int32_t         tt_pid;
        uint32_t        tt_flags;       /* TRT_* */
};
#define TRT_INHERIT     0x01            /* its children are targets */

/* Records. */
struct tr_rec {
        uint16_t        tr_type;        /* TR_* */
        uint16_t        tr_len;         /* all of it, a multiple of 8 */
        uint16_t        tr_cpu;
        uint16_t        tr_flags;       /* 0 */
        uint64_t        tr_time;        /* ns */
};

#define TR_CONFIG       1               /* tr_config: the session's */
#define TR_PROGRESS     2               /* no payload */
#define TR_LOST         3               /* tr_lost */
#define TR_SYSENTER     10              /* tr_sys, then tr_data */
#define TR_SYSEXIT      11
#define TR_SIGSEND      20              /* tr_sig */
#define TR_SIGDELIVER   21
#define TR_RUNNABLE     30              /* tr_sched */
#define TR_SWITCHIN     31
#define TR_SWITCHOUT    32
#define TR_IDLE         33              /* no payload */
#define TR_FORK         40              /* tr_proc */
#define TR_EXEC         41
#define TR_EXIT         42
#define TR_NAME         43              /* a target named at the start */
#define TR_DISKSTART    50              /* tr_disk */
#define TR_DISKDONE     51

struct tr_config {
        uint32_t        tc_ncpus;
        uint32_t        tc_classes;
        uint64_t        tc_clock_hz;
        uint32_t        tc_datalimit;
        uint32_t        tc_flags;       /* TRS_* */
};

struct tr_lost {
        uint64_t        tl_count;
};

/* A thread: tid is the kernel's, never reused; pid and LWP id are its process's. */
struct tr_who {
        uint64_t        tw_tid;
        int32_t         tw_pid;
        int32_t         tw_lwpid;
};

struct tr_sys {
        struct tr_who   ts_who;
        uint32_t        ts_code;        /* <sys/syscall.h>'s number */
        int32_t         ts_error;       /* at exit: 0, or the errno */
        uint16_t        ts_nargs;       /* 6 */
        uint16_t        ts_ndata;       /* tr_data that follow */
        uint32_t        ts_restart;     /* at exit: to be restarted */
        int64_t         ts_arg[6];
        int64_t         ts_rval[2];     /* at exit */
};

/* The data an argument points to, copied in (at entry) or out (exit). */
struct tr_data {
        uint8_t         td_argno;
        uint8_t         td_dir;         /* TRD_IN, TRD_OUT */
        uint16_t        td_len;         /* bytes that follow */
        uint32_t        td_total;       /* before the limit cut them */
};                                      /* then td_len bytes, padded to 8 */
#define TRD_IN          1
#define TRD_OUT         2
#define TRD_STRING      4               /* a NUL-terminated string */

struct tr_sig {
        struct tr_who   tg_who;         /* the sender, or the receiver */
        int32_t         tg_sig;
        int32_t         tg_pid;         /* send: to; deliver: 0 */
        uint64_t        tg_handler;     /* deliver: 0 for the default */
};

struct tr_sched {
        struct tr_who   tq_who;
        int16_t         tq_pri;         /* higher runs sooner */
        int16_t         tq_reason;      /* switch-out: TRW_* */
        int16_t         tq_cpu;         /* runnable: the CPU it goes to */
        int16_t         tq_pad;
};
#define TRW_UNKNOWN     0
#define TRW_SLEEP       1
#define TRW_PREEMPT     2
#define TRW_YIELD       3
#define TRW_EXIT        4

struct tr_proc {
        struct tr_who   tp_who;         /* fork: the parent */
        struct tr_who   tp_child;       /* fork: the child */
        int32_t         tp_status;      /* exit: the wait status */
        int32_t         tp_pad;
        char            tp_name[16];    /* exec, name: the program */
};

struct tr_disk {
        struct tr_who   tk_who;
        char            tk_dev[16];     /* the blkdev's name */
        uint32_t        tk_flags;       /* TRK_* */
        uint32_t        tk_pad;
        uint64_t        tk_bytes;
        uint64_t        tk_sector;
};
#define TRK_WRITE       0x01
#define TRK_FLUSH       0x02

#ifdef _KERNEL
struct proc;
struct kthread;
struct blkdev;

extern volatile int tr_active;

void trace_init(void);
void tr_sysenter(unsigned int, const uint64_t *);
void tr_sysexit(unsigned int, int, const uint64_t *, const uint64_t *);
void tr_sigsend(struct proc *, int);
void tr_sigdeliver(int, uint64_t);
void tr_runnable(struct kthread *, unsigned int);
void tr_switch(struct kthread *, struct kthread *, int);
void tr_fork(struct proc *, struct proc *);
void tr_exec(struct proc *);
void tr_exit(struct proc *, int);
void tr_disk(int, const struct blkdev *, uint64_t, uint64_t, int);

/* /dev/trace's operations (fs/devfs). */
struct uio;
struct cred;
int trace_dev_read(struct uio *);
int trace_dev_ioctl(unsigned long, uint64_t, struct cred *);
void trace_dev_close(void);
#endif

#endif /* _SYS_TRACE_H_ */
