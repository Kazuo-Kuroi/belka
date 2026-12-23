/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * System V IPC: shared memory, semaphores and message queues, with
 * forked children for the waits, inheritance and permissions. Prints
 * "ipctest: N failures".
 *
 * "ipctest make" instead leaves one of each behind, with the keys 0x1c1,
 * 0x1c2 and 0x1c3, for utiltest's ipcs and ipcrm checks.
 */

#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("ipctest: %d: %s\n", __LINE__, #e);      \
                        failures++;                                     \
                }                                                       \
        } while (0)

static void
pause_ms(long ms)
{
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

        nanosleep(&ts, NULL);
}

/* A child's exit status, or -1 if it did not exit. */
static int
reap(pid_t pid)
{
        int st;

        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
                return -1;
        return WEXITSTATUS(st);
}

static unsigned long
nattch(int id)
{
        struct shmid_ds ds;

        return shmctl(id, IPC_STAT, &ds) == 0 ? ds.shm_nattch : 99;
}

static void
test_shm(void)
{
        struct shmid_ds ds;
        int id, id2, key = 0x6b1;
        char *p, *q;
        pid_t pid;

        id = shmget(IPC_PRIVATE, 10000, IPC_CREAT | 0600);
        CHECK(id >= 0);
        CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_segsz == 10000 &&
            ds.shm_nattch == 0 && ds.shm_cpid == getpid() &&
            ds.shm_perm.uid == getuid() && (ds.shm_perm.mode & 0777) == 0600);

        /* Attached, written, and shared with a child through fork. */
        p = shmat(id, NULL, 0);
        CHECK(p != (char *)-1);
        if (p == (char *)-1)
                return;
        CHECK(p[0] == 0 && p[9999] == 0);
        strcpy(p, "parent");
        CHECK(nattch(id) == 1);
        if ((pid = fork()) == 0) {
                int ok = nattch(id) == 2 && strcmp(p, "parent") == 0;

                strcpy(p + 100, "child");
                _exit(ok ? 0 : 1);
        }
        CHECK(reap(pid) == 0);
        CHECK(strcmp(p + 100, "child") == 0);
        CHECK(nattch(id) == 1);

        /* A second attach of the same pages, read only. */
        q = shmat(id, NULL, SHM_RDONLY);
        CHECK(q != (char *)-1 && q != p && strcmp(q, "parent") == 0);
        CHECK(nattch(id) == 2);
        if ((pid = fork()) == 0) {
                signal(SIGSEGV, SIG_DFL);
                q[0] = 'x';             /* read only: SIGSEGV */
                _exit(0);
        }
        {
                int st;

                CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
                    WTERMSIG(st) == SIGSEGV);
        }
        CHECK(shmdt(q) == 0 && nattch(id) == 1);
        CHECK(shmdt(q) < 0 && errno == EINVAL);

        /* A piece unmapped by munmap still counts until all of it goes. */
        CHECK(munmap(p + 4096, 4096) == 0 && nattch(id) == 2);
        CHECK(shmdt(p) == 0 && nattch(id) == 0);

        /* At an address of the caller's, rounded down with SHM_RND. */
        q = shmat(id, p + 5, SHM_RND);
        CHECK(q == p);
        CHECK(shmat(id, p + 5, 0) == (void *)-1 && errno == EINVAL);
        CHECK(shmdt(q) == 0);

        /* Keys: one segment per key; larger than it is, refused. */
        id2 = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0644);
        CHECK(id2 >= 0 && id2 != id);
        CHECK(shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0644) < 0 &&
            errno == EEXIST);
        CHECK(shmget(key, 0, 0) == id2);
        CHECK(shmget(key, 8192, 0) < 0 && errno == EINVAL);
        CHECK(shmget(0x6b2, 4096, 0) < 0 && errno == ENOENT);

        /* Not the owner: closed to it at 0600, open at 0644 for reading. */
        if ((pid = fork()) == 0) {
                int ok = setuid(100) == 0 &&
                    shmat(id, NULL, 0) == (void *)-1 && errno == EACCES &&
                    shmat(id2, NULL, 0) == (void *)-1 && errno == EACCES &&
                    shmat(id2, NULL, SHM_RDONLY) != (void *)-1 &&
                    shmctl(id2, IPC_RMID, NULL) < 0 && errno == EPERM;

                _exit(ok ? 0 : 1);
        }
        CHECK(reap(pid) == 0);

        /* IPC_SET: the mode. */
        CHECK(shmctl(id2, IPC_STAT, &ds) == 0);
        ds.shm_perm.mode = 0640;
        CHECK(shmctl(id2, IPC_SET, &ds) == 0);
        CHECK(shmctl(id2, IPC_STAT, &ds) == 0 &&
            (ds.shm_perm.mode & 0777) == 0640);

        /* Removed while attached: its key free at once, its pages kept. */
        p = shmat(id2, NULL, 0);
        CHECK(p != (char *)-1);
        strcpy(p, "kept");
        CHECK(shmctl(id2, IPC_RMID, NULL) == 0);
        CHECK(shmget(key, 0, 0) < 0 && errno == ENOENT);
        CHECK(shmat(id2, NULL, 0) == (void *)-1 && errno == EINVAL);
        CHECK(strcmp(p, "kept") == 0);
        CHECK(shmdt(p) == 0);
        CHECK(shmctl(id2, IPC_STAT, &ds) < 0 && errno == EINVAL);

        CHECK(shmctl(id, IPC_RMID, NULL) == 0);
        CHECK(shmget(IPC_PRIVATE, 0, IPC_CREAT | 0600) < 0 && errno == EINVAL);
}

static void
nothing(int sig)
{
        (void)sig;
}

static int
semval(int id, int n)
{
        return semctl(id, n, GETVAL);
}

static void
test_sem(void)
{
        struct sembuf op[2];
        struct semid_ds ds;
        struct timespec ts;
        unsigned short all[3];
        int id;
        pid_t pid;

        id = semget(IPC_PRIVATE, 3, IPC_CREAT | 0600);
        CHECK(id >= 0);
        CHECK(semctl(id, 0, IPC_STAT, &ds) == 0 && ds.sem_nsems == 3 &&
            ds.sem_otime == 0);
        CHECK(semval(id, 0) == 0 && semval(id, 2) == 0);
        CHECK(semctl(id, 0, SETVAL, 2) == 0 && semval(id, 0) == 2);
        CHECK(semctl(id, 3, GETVAL) < 0 && errno == EINVAL);
        CHECK(semctl(id, 0, SETVAL, 40000) < 0 && errno == ERANGE);

        /* All or nothing: the second cannot, so the first is not done. */
        op[0] = (struct sembuf){ 0, -1, IPC_NOWAIT };
        op[1] = (struct sembuf){ 1, -1, IPC_NOWAIT };
        CHECK(semop(id, op, 2) < 0 && errno == EAGAIN);
        CHECK(semval(id, 0) == 2);
        CHECK(semop(id, op, 1) == 0 && semval(id, 0) == 1);
        CHECK(semctl(id, 0, GETPID) == getpid());
        CHECK(semctl(id, 0, IPC_STAT, &ds) == 0 && ds.sem_otime != 0);
        op[0] = (struct sembuf){ 4, 1, 0 };
        CHECK(semop(id, op, 1) < 0 && errno == EFBIG);
        op[0] = (struct sembuf){ 0, 32767, 0 };
        CHECK(semop(id, op, 1) < 0 && errno == ERANGE);

        /* A child waits for semaphore 1 to rise; we raise it. */
        if ((pid = fork()) == 0) {
                struct sembuf w = { 1, -1, 0 };

                _exit(semop(id, &w, 1) == 0 ? 0 : 1);
        }
        for (int i = 0; i < 100 && semctl(id, 1, GETNCNT) != 1; i++)
                pause_ms(10);
        CHECK(semctl(id, 1, GETNCNT) == 1);
        op[0] = (struct sembuf){ 1, 1, 0 };
        CHECK(semop(id, op, 1) == 0);
        CHECK(reap(pid) == 0);
        CHECK(semval(id, 1) == 0 && semctl(id, 1, GETNCNT) == 0);

        /* Waiting for zero. */
        if ((pid = fork()) == 0) {
                struct sembuf w = { 0, 0, 0 };

                _exit(semop(id, &w, 1) == 0 ? 0 : 1);
        }
        for (int i = 0; i < 100 && semctl(id, 0, GETZCNT) != 1; i++)
                pause_ms(10);
        CHECK(semctl(id, 0, GETZCNT) == 1);
        op[0] = (struct sembuf){ 0, -1, 0 };
        CHECK(semop(id, op, 1) == 0);
        CHECK(reap(pid) == 0);

        /* SEM_UNDO: what a child did is undone when it exits. */
        if ((pid = fork()) == 0) {
                struct sembuf u[2] = { { 2, 5, SEM_UNDO }, { 2, -2, SEM_UNDO } };

                _exit(semop(id, u, 2) == 0 && semval(id, 2) == 3 ? 0 : 1);
        }
        CHECK(reap(pid) == 0);
        CHECK(semval(id, 2) == 0);

        /* SETALL and GETALL. */
        all[0] = 7;
        all[1] = 8;
        all[2] = 9;
        CHECK(semctl(id, 0, SETALL, all) == 0);
        memset(all, 0, sizeof(all));
        CHECK(semctl(id, 0, GETALL, all) == 0 && all[0] == 7 && all[1] == 8 &&
            all[2] == 9);

        /* semtimedop: the time runs out. */
        op[0] = (struct sembuf){ 0, -100, 0 };
        ts.tv_sec = 0;
        ts.tv_nsec = 50000000;
        CHECK(semtimedop(id, op, 1, &ts) < 0 && errno == EAGAIN);
        CHECK(semval(id, 0) == 7);

        /* A signal ends a wait with EINTR. */
        if ((pid = fork()) == 0) {
                struct sembuf w = { 0, -100, 0 };

                struct sigaction sa;

                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = nothing;
                sigaction(SIGUSR1, &sa, NULL);
                _exit(semop(id, &w, 1) < 0 && errno == EINTR ? 0 : 1);
        }
        for (int i = 0; i < 100 && semctl(id, 0, GETNCNT) != 1; i++)
                pause_ms(10);
        kill(pid, SIGUSR1);
        CHECK(reap(pid) == 0);

        /* Removed under a waiter: EIDRM. */
        if ((pid = fork()) == 0) {
                struct sembuf w = { 0, -100, 0 };

                _exit(semop(id, &w, 1) < 0 && errno == EIDRM ? 0 : 1);
        }
        for (int i = 0; i < 100 && semctl(id, 0, GETNCNT) != 1; i++)
                pause_ms(10);
        CHECK(semctl(id, 0, IPC_RMID) == 0);
        CHECK(reap(pid) == 0);
        CHECK(semval(id, 0) < 0 && errno == EINVAL);
}

struct testmsg {
        long    mtype;
        char    mtext[32];
};

static int
send(int id, long type, const char *text, int flags)
{
        struct testmsg m;

        m.mtype = type;
        strcpy(m.mtext, text);
        return msgsnd(id, &m, strlen(text) + 1, flags);
}

static void
test_msg(void)
{
        struct msqid_ds ds;
        struct testmsg m;
        int id;
        pid_t pid;

        id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
        CHECK(id >= 0);
        CHECK(send(id, 3, "three", 0) == 0);
        CHECK(send(id, 1, "one", 0) == 0);
        CHECK(send(id, 2, "two", 0) == 0);
        CHECK(send(id, 0, "zero", 0) < 0 && errno == EINVAL);
        CHECK(msgctl(id, IPC_STAT, &ds) == 0 && ds.msg_qnum == 3 &&
            ds.msg_cbytes == 14 && ds.msg_lspid == getpid());

        /* By type: that one; the lowest up to 2; then the oldest. */
        CHECK(msgrcv(id, &m, sizeof(m.mtext), 2, 0) == 4 && m.mtype == 2 &&
            strcmp(m.mtext, "two") == 0);
        CHECK(msgrcv(id, &m, sizeof(m.mtext), -2, 0) == 4 && m.mtype == 1);
        CHECK(msgrcv(id, &m, 2, 0, IPC_NOWAIT) < 0 && errno == E2BIG);
        CHECK(msgrcv(id, &m, 2, 0, MSG_NOERROR) == 2 && m.mtype == 3 &&
            memcmp(m.mtext, "th", 2) == 0);
        CHECK(msgrcv(id, &m, sizeof(m.mtext), 0, IPC_NOWAIT) < 0 &&
            errno == ENOMSG);

        /* A receiver waits; a child sends. */
        if ((pid = fork()) == 0) {
                pause_ms(50);
                _exit(send(id, 9, "late", 0) == 0 ? 0 : 1);
        }
        CHECK(msgrcv(id, &m, sizeof(m.mtext), 9, 0) == 5 &&
            strcmp(m.mtext, "late") == 0);
        CHECK(reap(pid) == 0);

        /* A full queue: IPC_NOWAIT says so; a waiting sender gets room. */
        CHECK(msgctl(id, IPC_STAT, &ds) == 0);
        ds.msg_qbytes = 10;
        CHECK(msgctl(id, IPC_SET, &ds) == 0);
        CHECK(send(id, 1, "123456789", 0) == 0);
        CHECK(send(id, 1, "x", IPC_NOWAIT) < 0 && errno == EAGAIN);
        if ((pid = fork()) == 0)
                _exit(send(id, 1, "x", 0) == 0 ? 0 : 1);
        pause_ms(50);
        CHECK(msgrcv(id, &m, sizeof(m.mtext), 0, 0) == 10);
        CHECK(reap(pid) == 0);
        CHECK(msgrcv(id, &m, sizeof(m.mtext), 0, IPC_NOWAIT) == 2);

        /* Not root: no raising qbytes past the limit. */
        if ((pid = fork()) == 0) {
                struct msqid_ds d;
                int ok;

                ok = msgctl(id, IPC_STAT, &d) == 0;
                d.msg_perm.uid = 100;
                ok = ok && msgctl(id, IPC_SET, &d) == 0 && setuid(100) == 0;
                d.msg_qbytes = 1 << 20;
                ok = ok && msgctl(id, IPC_SET, &d) < 0 && errno == EPERM;
                _exit(ok ? 0 : 1);
        }
        CHECK(reap(pid) == 0);

        /* Removed under a waiting receiver: EIDRM. */
        if ((pid = fork()) == 0)
                _exit(msgrcv(id, &m, sizeof(m.mtext), 0, 0) < 0 &&
                    errno == EIDRM ? 0 : 1);
        pause_ms(50);
        CHECK(msgctl(id, IPC_RMID, NULL) == 0);
        CHECK(reap(pid) == 0);
        CHECK(send(id, 1, "gone", 0) < 0 && errno == EINVAL);
}

/* One of each with known keys, for ipcs and ipcrm in utiltest. */
static int
make(void)
{
        if (shmget(0x1c1, 8192, IPC_CREAT | 0640) < 0 ||
            semget(0x1c2, 4, IPC_CREAT | 0600) < 0 ||
            msgget(0x1c3, IPC_CREAT | 0644) < 0) {
                perror("ipctest");
                return 1;
        }
        return 0;
}

int
main(int argc, char **argv)
{
        if (argc == 2 && strcmp(argv[1], "make") == 0)
                return make();
        setvbuf(stdout, NULL, _IONBF, 0);
        test_shm();
        test_sem();
        test_msg();
        printf("ipctest: %d failures\n", failures);
        return failures;
}
