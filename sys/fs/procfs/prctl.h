/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/* /proc control (prctl.c), for procfs.c. */

#ifndef _FS_PROCFS_PRCTL_H_
#define _FS_PROCFS_PRCTL_H_

#include <sys/types.h>

struct cred;
struct prtrace;
struct uio;

int prctl_open(pid_t, int, struct cred *, struct prtrace **);
void prctl_close(pid_t, struct prtrace *);
void prctl_rele(struct prtrace *);
int prctl_ioctl(pid_t, struct prtrace *, unsigned long, uint64_t, int64_t *);
int prctl_rw(pid_t, struct prtrace *, struct uio *);

#endif /* _FS_PROCFS_PRCTL_H_ */
