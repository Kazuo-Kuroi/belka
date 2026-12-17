/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-14
 * SPDX-License-Identifier: MIT
 */

/*
 * /proc, as IRIX keeps it: System V Release 4.0's flat file system, a
 * file per process, asked about with ioctl(). /proc/NNNNN (the process
 * id in decimal, five digits or more, with leading zeros) belongs to the
 * process's real user, mode 0600; /proc/pinfo/NNNNN, which anyone may
 * open, answers only PIOCPSINFO, so that ps(1) need not be privileged.
 * The ioctl numbers and field names are SVR4's; the layout is Belka's,
 * 64 bits wide.
 *
 * This header is shared with user programs and uses no kernel types.
 */

#ifndef _SYS_PROCFS_H_
#define _SYS_PROCFS_H_

#include <stdint.h>

#define PIOC            ('q' << 8)
#define PIOCPSINFO      (PIOC | 30)     /* struct prpsinfo */

/*
 * Control, by the process's owner or the superuser, through a file
 * opened for writing: stop it, wait for it to stop, set it running,
 * and choose the events that stop it (signals, system call entries and
 * exits). Its address space is read and written through the file, at
 * the offset of the address.
 */
#define PIOCSTATUS      (PIOC | 1)      /* struct prstatus */
#define PIOCSTOP        (PIOC | 2)      /* stop it; then as PIOCWSTOP */
#define PIOCWSTOP       (PIOC | 3)      /* wait for a stop; prstatus */
#define PIOCRUN         (PIOC | 4)      /* struct prrun, or 0 */
#define PIOCGTRACE      (PIOC | 5)      /* uint64_t: signals that stop it */
#define PIOCSTRACE      (PIOC | 6)
#define PIOCSSIG        (PIOC | 7)      /* int: the signal to deliver, or 0 */
#define PIOCKILL        (PIOC | 8)      /* int: send a signal */
#define PIOCUNKILL      (PIOC | 9)      /* int: take a pending one back */
#define PIOCGENTRY      (PIOC | 17)     /* sysset_t: calls stopped at entry */
#define PIOCSENTRY      (PIOC | 18)
#define PIOCGEXIT       (PIOC | 19)     /* sysset_t: calls stopped at exit */
#define PIOCSEXIT       (PIOC | 20)
#define PIOCSFORK       (PIOC | 21)     /* children inherit the tracing */
#define PIOCRFORK       (PIOC | 22)
#define PIOCSRLC        (PIOC | 23)     /* run on the last close */
#define PIOCRRLC        (PIOC | 24)
#define PIOCGREG        (PIOC | 25)     /* gregset_t, of the stopped LWP */
#define PIOCSREG        (PIOC | 26)

#define PRNODEV         ((uint64_t)-1)  /* pr_ttydev: no controlling tty */
#define PRCLSZ          8
#define PRFNSZ          16
#define PRARGSZ         80

/* pr_flag */
/* pr_flags, in prstatus (PR_ISSYS in prpsinfo too) */
#define PR_STOPPED      0x0001          /* stopped */
#define PR_ISTOP        0x0002          /* stopped on an event of interest */
#define PR_DSTOP        0x0004          /* a stop has been asked for */
#define PR_FORK         0x0010          /* its children inherit the tracing */
#define PR_RLC          0x0020          /* set running on the last close */
#define PR_ISSYS        0x0100          /* a system process (process 0) */

/* pr_why */
#define PR_REQUESTED    1               /* PIOCSTOP; pr_what 0 */
#define PR_SIGNALLED    2               /* pr_what is the signal */
#define PR_SYSENTRY     3               /* pr_what is the call */
#define PR_SYSEXIT      4

/* PIOCRUN's pr_flags */
#define PRCSIG          0x0001          /* clear the current signal */
#define PRSTRACE        0x0004          /* set the traced signals */
#define PRSABORT        0x0080          /* abort the call, at its entry */
#define PRSTOP          0x0100          /* stop again, as PIOCSTOP asks */

/* A set of system calls: call n is bit n % 64 of word n / 64. */
#define PRMAXSYS        512
typedef struct {
        uint64_t        word[PRMAXSYS / 64];
} sysset_t;

#define premptyset(sp)  ((void)__builtin_memset((sp), 0, sizeof(*(sp))))
#define prfillset(sp)   ((void)__builtin_memset((sp), 0xff, sizeof(*(sp))))
#define praddset(sp, n) ((sp)->word[(unsigned)(n) / 64] |= \
                            (uint64_t)1 << ((unsigned)(n) % 64))
#define prdelset(sp, n) ((sp)->word[(unsigned)(n) / 64] &= \
                            ~((uint64_t)1 << ((unsigned)(n) % 64)))
#define prismember(sp, n) (((sp)->word[(unsigned)(n) / 64] >> \
                            ((unsigned)(n) % 64)) & 1)

#define PRSYSARGS       6
#define PRNGREG         23              /* <sys/ucontext.h>'s NGREG */

/*
 * PIOCSTATUS's answer, and PIOCSTOP's and PIOCWSTOP's. Signal sets are
 * 64-bit masks, bit n - 1 for signal n. A stop at a call's entry gives
 * its arguments; one at its exit, its results and error too.
 */
struct prstatus {
        uint32_t        pr_flags;       /* PR_* */
        int16_t         pr_why;         /* PR_REQUESTED ...; 0 if running */
        int16_t         pr_what;        /* the signal or call */
        int32_t         pr_cursig;      /* the signal to be delivered */
        int32_t         pr_nlwp;
        uint64_t        pr_sigpend;     /* pending */
        uint64_t        pr_sighold;     /* held by the stopped LWP */
        uint64_t        pr_sigtrace;    /* traced */
        int32_t         pr_pid;
        int32_t         pr_ppid;
        int32_t         pr_pgrp;
        int32_t         pr_sid;
        int32_t         pr_syscall;
        int32_t         pr_nsysarg;
        int64_t         pr_sysarg[PRSYSARGS];
        int64_t         pr_rval1;
        int64_t         pr_rval2;
        int32_t         pr_errno;       /* 0 if it succeeded */
        int32_t         pr_lwpid;       /* the LWP that stopped */
        int64_t         pr_reg[PRNGREG];        /* its registers: gregset_t */
        int64_t         pr_spare[8];
};

/* PIOCRUN's argument; 0 for none of it. */
struct prrun {
        uint64_t        pr_flags;       /* PRCSIG ... */
        uint64_t        pr_trace;       /* with PRSTRACE */
        uint64_t        pr_spare[4];
};

struct prpsinfo {
        char            pr_state;       /* numeric state, KT_* plus 1 */
        char            pr_sname;       /* O R S T Z: the letter ps shows */
        char            pr_zomb;        /* 1 if a zombie */
        char            pr_nice;        /* 0 to 39; NZERO is 20 */
        uint32_t        pr_flag;        /* PR_* */
        uint32_t        pr_uid;         /* real user and group */
        uint32_t        pr_gid;
        uint32_t        pr_euid;        /* effective (Belka's addition) */
        uint32_t        pr_egid;
        int32_t         pr_pid;
        int32_t         pr_ppid;
        int32_t         pr_pgrp;
        int32_t         pr_sid;
        uint64_t        pr_addr;        /* where the process is; 0 */
        uint64_t        pr_size;        /* its address space, in pages */
        uint64_t        pr_rssize;      /* resident, in pages; 0 for now */
        uint64_t        pr_wchan;       /* what it waits on; 0 for now */
        int64_t         pr_start[2];    /* when it began: s, ns since 1970 */
        int64_t         pr_time[2];     /* processor time, user and system */
        int64_t         pr_ctime[2];    /* of its reaped children (IRIX) */
        int32_t         pr_pri;         /* priority, higher is sooner */
        int32_t         pr_oldpri;      /* 0 */
        int32_t         pr_cpu;         /* recent processor use; 0 */
        int32_t         pr_nlwp;        /* LWPs */
        uint64_t        pr_ttydev;      /* the controlling tty, or PRNODEV */
        char            pr_clname[PRCLSZ];      /* scheduling class */
        char            pr_fname[PRFNSZ];       /* the program's base name */
        char            pr_psargs[PRARGSZ];     /* its arguments, at exec */
        uint64_t        pr_spare[8];
};

#ifdef _KERNEL
/* A process's PIOCPSINFO (fs/procfs): ENOENT if there is none. */
int pr_psinfo(int32_t, struct prpsinfo *);
#endif

#endif /* _SYS_PROCFS_H_ */
