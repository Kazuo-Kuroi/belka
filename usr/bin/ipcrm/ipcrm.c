/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * ipcrm: remove System V message queues, shared memory segments and
 * semaphore sets, by id (-q, -m, -s) or by key (-Q, -M, -S), as POSIX
 * describes it. Each is tried in turn; the status is 1 if any failed.
 */

#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
usage(void)
{
        fprintf(stderr, "usage: ipcrm [-q msqid] [-m shmid] [-s semid] "
            "[-Q msgkey] [-M shmkey] [-S semkey] ...\n");
        exit(2);
}

/* A number as strtol reads it in any base (0x for keys), or -1 bad. */
static int
number(const char *s, long *out)
{
        char *end;

        errno = 0;
        *out = strtol(s, &end, 0);
        return *s != '\0' && *end == '\0' && errno == 0 ? 0 : -1;
}

/* Remove one; c says which kind and how it is named. 0 or -1. */
static int
remove1(int c, const char *arg)
{
        long n;
        int id = -1;

        if (number(arg, &n) != 0) {
                fprintf(stderr, "ipcrm: %s: not a number\n", arg);
                return -1;
        }
        switch (c) {
        case 'Q':
                if ((n == IPC_PRIVATE) || (id = msgget((key_t)n, 0)) < 0)
                        goto nokey;
                n = id;
                /* FALLTHROUGH */
        case 'q':
                if (msgctl((int)n, IPC_RMID, NULL) == 0)
                        return 0;
                break;
        case 'M':
                if ((n == IPC_PRIVATE) || (id = shmget((key_t)n, 0, 0)) < 0)
                        goto nokey;
                n = id;
                /* FALLTHROUGH */
        case 'm':
                if (shmctl((int)n, IPC_RMID, NULL) == 0)
                        return 0;
                break;
        case 'S':
                if ((n == IPC_PRIVATE) || (id = semget((key_t)n, 0, 0)) < 0)
                        goto nokey;
                n = id;
                /* FALLTHROUGH */
        case 's':
                if (semctl((int)n, 0, IPC_RMID) == 0)
                        return 0;
                break;
        }
        fprintf(stderr, "ipcrm: %s: %s\n", arg, strerror(errno));
        return -1;
nokey:
        fprintf(stderr, "ipcrm: key %s: %s\n", arg,
            n == IPC_PRIVATE ? "not a key" : strerror(errno));
        return -1;
}

int
main(int argc, char **argv)
{
        int c, status = 0;

        if (argc < 2)
                usage();
        while ((c = getopt(argc, argv, "q:m:s:Q:M:S:")) != -1) {
                if (c == '?')
                        usage();
                if (remove1(c, optarg) != 0)
                        status = 1;
        }
        if (optind != argc)
                usage();
        return status;
}
