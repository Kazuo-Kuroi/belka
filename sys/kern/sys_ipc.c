/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * What System V's shared memory, semaphores and message queues share
 * (<sys/ipc.h>): access to an object, checked as a file's is against
 * its owner's or its creator's ids, then its group's, then everyone's;
 * and who may change or remove it (its owner, its creator, or root).
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cred.h>
#include <sys/errno.h>
#include <sys/ipc.h>
#include <sys/systm.h>
#include <sys/time.h>

void
ipc_init(void)
{
        shm_init();
        sem_init();
        msg_init();
}

/*
 * Whether cr may have the access mode asks (0400 read, 0200 write, as
 * an owner's bits) to the object: 0 or EACCES.
 */
int
ipc_access(const struct ipc_perm *perm, int mode, const struct cred *cr)
{
        mode_t m = perm->mode;

        if (CRED_ISROOT(cr))
                return 0;
        if (cr->cr_uid != perm->uid && cr->cr_uid != perm->cuid) {
                m <<= 3;
                if (!groupmember(perm->gid, cr) && !groupmember(perm->cgid, cr))
                        m <<= 3;
        }
        return ((mode_t)mode & ~m & 0600) == 0 ? 0 : EACCES;
}

/* Whether cr may change or remove the object. */
int
ipc_owner(const struct ipc_perm *perm, const struct cred *cr)
{
        return CRED_ISROOT(cr) || cr->cr_uid == perm->uid ||
            cr->cr_uid == perm->cuid;
}

/* A new object's ids and mode (the low nine bits of the flags). */
void
ipc_perm_init(struct ipc_perm *perm, key_t key, int flags,
    const struct cred *cr)
{
        perm->uid = perm->cuid = cr->cr_uid;
        perm->gid = perm->cgid = cr->cr_gid;
        perm->mode = (mode_t)flags & 0777;
        perm->key = key;
}

/* IPC_SET: the owner, its group and the mode, if cr may (EPERM). */
int
ipc_perm_set(struct ipc_perm *perm, const struct ipc_perm *want,
    const struct cred *cr)
{
        if (!ipc_owner(perm, cr))
                return EPERM;
        perm->uid = want->uid;
        perm->gid = want->gid;
        perm->mode = (perm->mode & ~(mode_t)0777) | (want->mode & 0777);
        return 0;
}

/*
 * The ids operations' answer (SHMIDS, SEMIDS, MSGIDS): as many of the n
 * ids as the caller's buffer holds (nbuf), and n.
 */
int
ipc_ids_out(const int *ids, unsigned int n, uint64_t ubuf, unsigned int nbuf,
    uint64_t un)
{
        int error = 0;

        if (ubuf != 0 && nbuf > 0)
                error = copyout(ids, (void *)(uintptr_t)ubuf,
                    (n < nbuf ? n : nbuf) * sizeof(int));
        if (error == 0)
                error = copyout(&n, (void *)(uintptr_t)un, sizeof(n));
        return error;
}

/* The time of day, in seconds, for the objects' times. */
int64_t
ipc_now(void)
{
        struct timespec ts;

        gethrestime(&ts);
        return ts.tv_sec;
}
