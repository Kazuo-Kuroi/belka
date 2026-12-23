/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V interprocess communication: what shared memory (<sys/shm.h>),
 * semaphores (<sys/sem.h>) and message queues (<sys/msg.h>) share. Each
 * object is named by a key (IPC_PRIVATE: none) and found by an id, and
 * carries an owner, a creator and a mode, as a file does.
 *
 * The values are System V's. The system calls are its three, each with
 * the operation as its first argument: msgsys (49), shmsys (52) and
 * semsys (53).
 */

#ifndef _SYS_IPC_H_
#define _SYS_IPC_H_

#include <sys/types.h>

typedef int32_t         key_t;

struct ipc_perm {
        uid_t           uid;            /* owner */
        gid_t           gid;
        uid_t           cuid;           /* creator */
        gid_t           cgid;
        mode_t          mode;           /* the low nine bits: access */
        uint32_t        seq;            /* the slot's use, in the id */
        key_t           key;
        int32_t         pad[5];
};

#define IPC_PRIVATE     ((key_t)0)

/* With the get calls' flags, below the access bits. */
#define IPC_CREAT       0001000         /* create if the key has none */
#define IPC_EXCL        0002000         /* with IPC_CREAT: fail if it has */
#define IPC_NOWAIT      0004000         /* do not wait */

/* The control calls' commands. */
#define IPC_RMID        10              /* remove */
#define IPC_SET         11              /* set the owner and mode */
#define IPC_STAT        12              /* get the status */

#ifdef _KERNEL

struct cred;

/* An id: the slot, and the slot's use count above it. */
#define IPC_SLOTS       256
#define IPC_ID(seq, slot)       \
        ((int)(((unsigned int)(seq) % 0x7fffff) * IPC_SLOTS + \
        (unsigned int)(slot)))
#define IPC_SLOT(id)    ((unsigned int)(id) % IPC_SLOTS)

int ipc_access(const struct ipc_perm *, int, const struct cred *);
int ipc_owner(const struct ipc_perm *, const struct cred *);
void ipc_perm_init(struct ipc_perm *, key_t, int, const struct cred *);
int ipc_perm_set(struct ipc_perm *, const struct ipc_perm *,
    const struct cred *);
int64_t ipc_now(void);
int ipc_ids_out(const int *, unsigned int, uint64_t, unsigned int, uint64_t);

/* sys/kern/sys_shm.c, for segvn: an attach held and let go. */
void shm_attach_hold(void *);
void shm_attach_rele(void *);
void ipc_init(void);
void shm_init(void);
void sem_init(void);
void msg_init(void);

#endif /* _KERNEL */

#endif /* !_SYS_IPC_H_ */
