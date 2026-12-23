/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * ipcs: report the System V message queues, shared memory segments and
 * semaphore sets there are, as POSIX describes it. The ids come from
 * Belka's msgids, shmids and semids, and each object's status from its
 * IPC_STAT; one the caller may not read is left out.
 *
 *   -q -m -s     message queues, shared memory, semaphores (default all)
 *   -a           all of -b -c -o -p -t
 *   -b           the sizes: QBYTES, SEGSZ, NSEMS
 *   -c           the creator: CREATOR, CGROUP
 *   -o           the use: CBYTES and QNUM, NATTCH
 *   -p           the processes: LSPID and LRPID, CPID and LPID
 *   -t           the times
 */

#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>

#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NIDS    1024

static int bflag, cflag, oflag, pflag, tflag;

static void
usage(void)
{
        fprintf(stderr, "usage: ipcs [-abcmopqst]\n");
        exit(2);
}

static const char *
user(uid_t uid)
{
        static char buf[16];
        struct passwd *pw = getpwuid(uid);

        if (pw != NULL)
                return pw->pw_name;
        snprintf(buf, sizeof(buf), "%u", (unsigned int)uid);
        return buf;
}

static const char *
group(gid_t gid)
{
        static char buf[16];
        struct group *gr = getgrgid(gid);

        if (gr != NULL)
                return gr->gr_name;
        snprintf(buf, sizeof(buf), "%u", (unsigned int)gid);
        return buf;
}

/*
 * The mode column: two characters of state, then each class's read and
 * write (or alter, a, for semaphores) permission.
 */
static void
mode(char *buf, char s1, char s2, mode_t m, char w)
{
        buf[0] = s1;
        buf[1] = s2;
        for (int i = 0; i < 3; i++) {
                mode_t c = m >> (6 - 3 * i);

                buf[2 + 3 * i] = (c & 04) != 0 ? 'r' : '-';
                buf[3 + 3 * i] = (c & 02) != 0 ? w : '-';
                buf[4 + 3 * i] = '-';
        }
        buf[11] = '\0';
}

static void
when(time_t t)
{
        char buf[16];

        if (t == 0) {
                printf(" %8s", "no-entry");
                return;
        }
        strftime(buf, sizeof(buf), "%H:%M:%S", localtime(&t));
        printf(" %8s", buf);
}

/* The columns every kind has, and the creator's with -c. */
static void
common(char type, int id, const struct ipc_perm *perm, const char *m)
{
        printf("%c %10d 0x%08x %s %8s", type, id, (unsigned int)perm->key, m,
            user(perm->uid));
        printf(" %8s", group(perm->gid));
        if (cflag) {
                printf(" %8s", user(perm->cuid));
                printf(" %8s", group(perm->cgid));
        }
}

static void
header(const char *what, const char *more)
{
        printf("%s:\n", what);
        printf("T %10s %10s %-11s %8s %8s", "ID", "KEY", "MODE", "OWNER",
            "GROUP");
        if (cflag)
                printf(" %8s %8s", "CREATOR", "CGROUP");
        printf("%s\n", more);
}

/* The ids of one kind, or -1 with errno; *np gets how many. */
static int
ids(int (*fn)(int *, unsigned int, unsigned int *), int *buf, unsigned int *np)
{
        if (fn(buf, NIDS, np) != 0)
                return -1;
        if (*np > NIDS)
                *np = NIDS;
        return 0;
}

static void
queues(void)
{
        int buf[NIDS];
        unsigned int n;
        char more[128] = "";

        if (oflag)
                strcat(more, "     CBYTES       QNUM");
        if (bflag)
                strcat(more, "     QBYTES");
        if (pflag)
                strcat(more, "  LSPID  LRPID");
        if (tflag)
                strcat(more, "    STIME    RTIME    CTIME");
        if (ids(msgids, buf, &n) != 0) {
                printf("Message Queue facility not in system.\n\n");
                return;
        }
        header("Message Queues", more);
        for (unsigned int i = 0; i < n; i++) {
                struct msqid_ds ds;
                char m[12];

                if (msgctl(buf[i], IPC_STAT, &ds) != 0)
                        continue;
                mode(m, '-', '-', ds.msg_perm.mode, 'w');
                common('q', buf[i], &ds.msg_perm, m);
                if (oflag)
                        printf(" %10lu %10lu", (unsigned long)ds.msg_cbytes,
                            (unsigned long)ds.msg_qnum);
                if (bflag)
                        printf(" %10lu", (unsigned long)ds.msg_qbytes);
                if (pflag)
                        printf(" %6d %6d", (int)ds.msg_lspid,
                            (int)ds.msg_lrpid);
                if (tflag) {
                        when(ds.msg_stime);
                        when(ds.msg_rtime);
                        when(ds.msg_ctime);
                }
                printf("\n");
        }
        printf("\n");
}

static void
segments(void)
{
        int buf[NIDS];
        unsigned int n;
        char more[128] = "";

        if (oflag)
                strcat(more, "     NATTCH");
        if (bflag)
                strcat(more, "      SEGSZ");
        if (pflag)
                strcat(more, "   CPID   LPID");
        if (tflag)
                strcat(more, "    ATIME    DTIME    CTIME");
        if (ids(shmids, buf, &n) != 0) {
                printf("Shared Memory facility not in system.\n\n");
                return;
        }
        header("Shared Memory", more);
        for (unsigned int i = 0; i < n; i++) {
                struct shmid_ds ds;
                char m[12];

                if (shmctl(buf[i], IPC_STAT, &ds) != 0)
                        continue;
                mode(m, '-', '-', ds.shm_perm.mode, 'w');
                common('m', buf[i], &ds.shm_perm, m);
                if (oflag)
                        printf(" %10lu", (unsigned long)ds.shm_nattch);
                if (bflag)
                        printf(" %10lu", (unsigned long)ds.shm_segsz);
                if (pflag)
                        printf(" %6d %6d", (int)ds.shm_cpid, (int)ds.shm_lpid);
                if (tflag) {
                        when(ds.shm_atime);
                        when(ds.shm_dtime);
                        when(ds.shm_ctime);
                }
                printf("\n");
        }
        printf("\n");
}

static void
sets(void)
{
        int buf[NIDS];
        unsigned int n;
        char more[128] = "";

        if (bflag)
                strcat(more, "      NSEMS");
        if (tflag)
                strcat(more, "    OTIME    CTIME");
        if (ids(semids, buf, &n) != 0) {
                printf("Semaphore facility not in system.\n\n");
                return;
        }
        header("Semaphores", more);
        for (unsigned int i = 0; i < n; i++) {
                struct semid_ds ds;
                char m[12];

                if (semctl(buf[i], 0, IPC_STAT, &ds) != 0)
                        continue;
                mode(m, '-', '-', ds.sem_perm.mode, 'a');
                common('s', buf[i], &ds.sem_perm, m);
                if (bflag)
                        printf(" %10u", (unsigned int)ds.sem_nsems);
                if (tflag) {
                        when(ds.sem_otime);
                        when(ds.sem_ctime);
                }
                printf("\n");
        }
        printf("\n");
}

int
main(int argc, char **argv)
{
        int qflag = 0, mflag = 0, sflag = 0, c;
        char host[64], date[64];
        time_t now = time(NULL);

        while ((c = getopt(argc, argv, "abcmopqst")) != -1) {
                switch (c) {
                case 'a':
                        bflag = cflag = oflag = pflag = tflag = 1;
                        break;
                case 'b':
                        bflag = 1;
                        break;
                case 'c':
                        cflag = 1;
                        break;
                case 'm':
                        mflag = 1;
                        break;
                case 'o':
                        oflag = 1;
                        break;
                case 'p':
                        pflag = 1;
                        break;
                case 'q':
                        qflag = 1;
                        break;
                case 's':
                        sflag = 1;
                        break;
                case 't':
                        tflag = 1;
                        break;
                default:
                        usage();
                }
        }
        if (optind != argc)
                usage();
        if (!qflag && !mflag && !sflag)
                qflag = mflag = sflag = 1;
        if (gethostname(host, sizeof(host)) != 0)
                strcpy(host, "localhost");
        host[sizeof(host) - 1] = '\0';
        strftime(date, sizeof(date), "%a %b %e %H:%M:%S %Z %Y",
            localtime(&now));
        printf("IPC status from %s as of %s\n", host, date);
        if (qflag)
                queues();
        if (mflag)
                segments();
        if (sflag)
                sets();
        return 0;
}
