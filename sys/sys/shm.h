/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V shared memory: segments of anonymous memory that processes
 * attach (shmat) at an address of their choosing or the system's, and
 * detach (shmdt). A segment removed while attached goes with its last
 * attach. Attaches are inherited by fork and dropped by exec and exit.
 */

#ifndef _SYS_SHM_H_
#define _SYS_SHM_H_

#include <sys/ipc.h>

typedef unsigned long   shmatt_t;

struct shmid_ds {
        struct ipc_perm shm_perm;
        size_t          shm_segsz;      /* bytes */
        pid_t           shm_lpid;       /* the last to attach or detach */
        pid_t           shm_cpid;       /* the creator */
        shmatt_t        shm_nattch;     /* attaches now */
        time_t          shm_atime;      /* the last attach */
        time_t          shm_dtime;      /* the last detach */
        time_t          shm_ctime;      /* the last change by shmctl */
        int64_t         shm_pad[4];
};

#define SHM_RDONLY      0010000         /* shmat: read only */
#define SHM_RND         0020000         /* shmat: round the address down */
#define SHMLBA          4096            /* to a multiple of this */

/* shmsys's operations (System V's). */
#define SHMAT           0
#define SHMCTL          1
#define SHMDT           2
#define SHMGET          3
#define SHMIDS          4               /* Belka: the ids, for ipcs */

#endif /* !_SYS_SHM_H_ */
