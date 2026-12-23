/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V semaphores: sets of counters, changed by semop in arrays of
 * operations that happen all at once or not at all, waiting until they
 * can. SEM_UNDO keeps what an operation did, to be undone when the
 * process exits.
 */

#ifndef _SYS_SEM_H_
#define _SYS_SEM_H_

#include <sys/ipc.h>

struct semid_ds {
        struct ipc_perm sem_perm;
        unsigned short  sem_nsems;      /* semaphores in the set */
        unsigned short  sem_pad0[3];
        time_t          sem_otime;      /* the last semop */
        time_t          sem_ctime;      /* the last change by semctl */
        int64_t         sem_pad[4];
};

struct sembuf {
        unsigned short  sem_num;        /* which semaphore */
        short           sem_op;         /* add; or wait for zero (0) */
        short           sem_flg;        /* IPC_NOWAIT, SEM_UNDO */
};

#define SEM_UNDO        0010000         /* undo it at exit */

/* semctl's commands, besides IPC_RMID, IPC_SET and IPC_STAT. */
#define GETNCNT         3               /* how many wait for it to rise */
#define GETPID          4               /* the last process to change it */
#define GETVAL          5
#define GETALL          6
#define GETZCNT         7               /* how many wait for it to be 0 */
#define SETVAL          8
#define SETALL          9

/* semsys's operations: System V's, and Belka's semtimedop. */
#define SEMCTL          0
#define SEMGET          1
#define SEMOP           2
#define SEMTIMEDOP      3
#define SEMIDS          4               /* Belka: the ids, for ipcs */

#ifdef _KERNEL
struct proc;
void sem_exit(struct proc *);
#endif

#endif /* !_SYS_SEM_H_ */
