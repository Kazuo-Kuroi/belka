/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

#ifndef _SYS_PTIMER_H_
#define _SYS_PTIMER_H_

/*
 * POSIX timers (sys/kern/kern_ptimer.c): what the calls take. libc
 * makes them of struct sigevent; SIGEV_THREAD is libc's own thread,
 * waiting in timer_wait on a TN_WAIT timer.
 */

/* timer_create's how. */
#define TN_NONE         0               /* SIGEV_NONE */
#define TN_SIGNAL       1               /* SIGEV_SIGNAL */
#define TN_WAIT         2               /* woken in timer_wait */
#define TN_IDVALUE      0x100           /* with TN_SIGNAL: the id is the value */

/* timer_settime's flags. */
#define TIMER_ABSTIME   1

#define TIMER_MAX       32              /* a process's timers */
#define TIMER_OVERRUN_MAX 0x7fffffff    /* DELAYTIMER_MAX */

#ifdef _KERNEL

#define PTIMER_GENS     (0x7fffffff / TIMER_MAX)

struct proc;

void ptimer_exit(struct proc *);
void ptimer_free(struct proc *);

#endif /* _KERNEL */

#endif /* !_SYS_PTIMER_H_ */
