/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * Priorities and limits: setpriority and getpriority on processes,
 * groups and users with their permissions; priocntl and the POSIX
 * sched_* functions over it, the RT class entered, inherited and left;
 * the load average under load; and RLIMIT_NPROC. Run as the superuser;
 * prints "priotest: N failures".
 */

#define _DEFAULT_SOURCE         /* getloadavg */

#include <sys/ioctl.h>
#include <sys/priocntl.h>
#include <sys/procfs.h>
#include <sys/resource.h>
#include <sys/rtpriocntl.h>
#include <sys/tspriocntl.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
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
                        printf("priotest: %d: %s\n", __LINE__, #e);     \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* In a child: exit 0 if e holds, else the line. */
#define OK(e)                                                           \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("priotest: child %d: %s\n", __LINE__, #e); \
                        _exit(1);                                       \
                }                                                       \
        } while (0)

static void
pause_ms(long ms)
{
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

        while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
                continue;
}

static int
reap(pid_t pid)
{
        int st;

        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
                return -1;
        return WEXITSTATUS(st);
}

static void
nothing(int sig)
{
        (void)sig;
}

/*
 * A child that waits to be killed, as user uid if not -1; SIGUSR1 wakes
 * it, to take up a change of class on its way back to user mode.
 */
static pid_t
sleeper(uid_t uid, int newgroup)
{
        pid_t pid = fork();

        if (pid == 0) {
                struct sigaction sa;

                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = nothing;
                sigaction(SIGUSR1, &sa, NULL);
                if (newgroup)
                        setpgid(0, 0);
                if (uid != (uid_t)-1 && setuid(uid) != 0)
                        _exit(9);
                for (;;)
                        pause();
        }
        if (newgroup)
                setpgid(pid, pid);
        pause_ms(20);
        return pid;
}

static void
kill_reap(pid_t pid)
{
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
}

/* A process's scheduling class name, as /proc shows it. */
static void
clname(pid_t pid, char *buf, size_t size)
{
        char path[64];
        struct prpsinfo ps;
        int fd;

        snprintf(buf, size, "?");
        snprintf(path, sizeof(path), "/proc/pinfo/%05d", (int)pid);
        if ((fd = open(path, O_RDONLY)) < 0)
                return;
        if (ioctl(fd, PIOCPSINFO, &ps) == 0)
                snprintf(buf, size, "%s", ps.pr_clname);
        close(fd);
}

static void
test_priority(void)
{
        pid_t a, b, c;
        int st;

        errno = 0;
        CHECK(getpriority(PRIO_PROCESS, 0) == 0 && errno == 0);

        /* Another process's, by the superuser. */
        a = sleeper((uid_t)-1, 0);
        CHECK(setpriority(PRIO_PROCESS, a, 10) == 0);
        CHECK(getpriority(PRIO_PROCESS, a) == 10);
        CHECK(setpriority(PRIO_PROCESS, a, -5) == 0);
        CHECK(getpriority(PRIO_PROCESS, a) == -5);
        CHECK(setpriority(PRIO_PROCESS, a, 100) == 0);
        CHECK(getpriority(PRIO_PROCESS, a) == 19);
        kill_reap(a);
        CHECK(setpriority(PRIO_PROCESS, a, 1) < 0 && errno == ESRCH);
        errno = 0;
        CHECK(getpriority(PRIO_PROCESS, a) == -1 && errno == ESRCH);
        CHECK(setpriority(99, 0, 1) < 0 && errno == EINVAL);

        /* A group: all of it; getpriority the least. */
        a = sleeper((uid_t)-1, 1);
        if ((b = fork()) == 0) {
                setpgid(0, a);
                for (;;)
                        pause();
        }
        setpgid(b, a);
        pause_ms(20);
        CHECK(setpriority(PRIO_PGRP, a, 6) == 0);
        CHECK(getpriority(PRIO_PROCESS, a) == 6 &&
            getpriority(PRIO_PROCESS, b) == 6);
        CHECK(setpriority(PRIO_PROCESS, b, 3) == 0);
        CHECK(getpriority(PRIO_PGRP, a) == 3);
        kill_reap(a);
        kill_reap(b);

        /* A user: every process of it. */
        a = sleeper(1201, 0);
        b = sleeper(1201, 0);
        CHECK(setpriority(PRIO_USER, 1201, 7) == 0);
        CHECK(getpriority(PRIO_PROCESS, a) == 7 &&
            getpriority(PRIO_PROCESS, b) == 7);
        CHECK(getpriority(PRIO_USER, 1201) == 7);

        /*
         * Not the superuser: its own may be made less favoured, not more;
         * another user's not at all.
         */
        kill_reap(a);
        c = sleeper((uid_t)-1, 0);
        if ((a = fork()) == 0) {
                OK(setuid(1201) == 0);
                OK(setpriority(PRIO_PROCESS, b, 9) == 0);
                OK(getpriority(PRIO_PROCESS, b) == 9);
                OK(setpriority(PRIO_PROCESS, b, 2) < 0 && errno == EACCES);
                OK(setpriority(PRIO_PROCESS, 0, 4) == 0);
                OK(nice(0) == 4);
                OK(setpriority(PRIO_PROCESS, c, 9) < 0 && errno == EPERM);
                _exit(0);
        }
        CHECK(waitpid(a, &st, 0) == a && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
        CHECK(getpriority(PRIO_PROCESS, c) == 0);
        kill_reap(b);
        kill_reap(c);
        pause_ms(20);
        CHECK(setpriority(PRIO_PROCESS, 0, 0) == 0);
}

static void *
spin_thread(void *arg)
{
        (void)arg;
        return (void *)(long)sched_getscheduler(0);
}

static void
test_priocntl(void)
{
        pcinfo_t pi;
        pcparms_t pc;
        rtparms_t rp;
        tsparms_t tp;
        struct sched_param sp;
        char cls[16];
        pid_t a;

        /* The classes. */
        memset(&pi, 0, sizeof(pi));
        strcpy(pi.pc_clname, "TS");
        CHECK(priocntl(P_PID, 0, PC_GETCID, &pi) == 3 && pi.pc_cid == 1);
        strcpy(pi.pc_clname, "RT");
        CHECK(priocntl(P_PID, 0, PC_GETCID, &pi) == 3 && pi.pc_cid == 2);
        {
                rtinfo_t ri;

                memcpy(&ri, pi.pc_clinfo, sizeof(ri));
                CHECK(ri.rt_maxpri == 55);
        }
        strcpy(pi.pc_clname, "XX");
        CHECK(priocntl(P_PID, 0, PC_GETCID, &pi) < 0 && errno == EINVAL);
        pi.pc_cid = 0;
        CHECK(priocntl(P_PID, 0, PC_GETCLINFO, &pi) == 3 &&
            strcmp(pi.pc_clname, "SYS") == 0);
        pi.pc_cid = 7;
        CHECK(priocntl(P_PID, 0, PC_GETCLINFO, &pi) < 0 && errno == EINVAL);

        /* Our own: TS, upri 0. */
        pc.pc_cid = PC_CLNULL;
        CHECK(priocntl(P_PID, P_MYID, PC_GETPARMS, &pc) == getpid() &&
            pc.pc_cid == 1);
        memcpy(&tp, pc.pc_clparms, sizeof(tp));
        CHECK(tp.ts_upri == 0);
        CHECK(sched_getscheduler(0) == SCHED_OTHER);
        CHECK(sched_get_priority_max(SCHED_FIFO) == 55 &&
            sched_get_priority_min(SCHED_RR) == 0 &&
            sched_get_priority_max(SCHED_OTHER) == 0);

        /* TS upri is the nice value turned round. */
        a = sleeper((uid_t)-1, 0);
        pc.pc_cid = 1;
        tp.ts_uprilim = TS_NOCHANGE;
        tp.ts_upri = -8;
        memcpy(pc.pc_clparms, &tp, sizeof(tp));
        CHECK(priocntl(P_PID, a, PC_SETPARMS, &pc) == 0);
        CHECK(getpriority(PRIO_PROCESS, a) == 8);
        tp.ts_upri = 30;
        memcpy(pc.pc_clparms, &tp, sizeof(tp));
        CHECK(priocntl(P_PID, a, PC_SETPARMS, &pc) < 0 && errno == EINVAL);

        /* Into RT, by another process: shown, and taken up on waking. */
        memset(&pc, 0, sizeof(pc));
        pc.pc_cid = 2;
        rp.rt_pri = 12;
        rp.rt_tqsecs = 0;
        rp.rt_tqnsecs = RT_TQDEF;
        memcpy(pc.pc_clparms, &rp, sizeof(rp));
        CHECK(priocntl(P_PID, a, PC_SETPARMS, &pc) == 0);
        CHECK(sched_getscheduler(a) == SCHED_RR);
        CHECK(sched_getparam(a, &sp) == 0 && sp.sched_priority == 12);
        kill(a, SIGUSR1);
        pause_ms(20);
        clname(a, cls, sizeof(cls));
        CHECK(strcmp(cls, "RR") == 0);
        kill_reap(a);

        /* Our own child, in RT FIFO: inherited by fork, and by threads. */
        if ((a = fork()) == 0) {
                pthread_t t;
                void *r;
                pid_t g;
                int st;

                sp.sched_priority = 20;
                OK(sched_setscheduler(0, SCHED_FIFO, &sp) == 0);
                OK(sched_getscheduler(0) == SCHED_FIFO);
                clname(getpid(), cls, sizeof(cls));
                OK(strcmp(cls, "FIFO") == 0);
                OK(pthread_create(&t, NULL, spin_thread, NULL) == 0);
                OK(pthread_join(t, &r) == 0 && (long)r == SCHED_FIFO);
                if ((g = fork()) == 0) {
                        struct sched_param gp;

                        clname(getpid(), cls, sizeof(cls));
                        _exit(sched_getscheduler(0) == SCHED_FIFO &&
                            sched_getparam(0, &gp) == 0 &&
                            gp.sched_priority == 20 &&
                            strcmp(cls, "FIFO") == 0 ? 0 : 1);
                }
                OK(waitpid(g, &st, 0) == g && WIFEXITED(st) &&
                    WEXITSTATUS(st) == 0);
                /* A new priority, then back to TS. */
                sp.sched_priority = 30;
                OK(sched_setparam(0, &sp) == 0);
                OK(sched_getparam(0, &sp) == 0 && sp.sched_priority == 30);
                OK(sched_getscheduler(0) == SCHED_FIFO);
                sp.sched_priority = 0;
                OK(sched_setscheduler(0, SCHED_OTHER, &sp) == 0);
                clname(getpid(), cls, sizeof(cls));
                OK(strcmp(cls, "TS") == 0);
                OK(getpriority(PRIO_PROCESS, 0) == 0);
                sp.sched_priority = 56;
                OK(sched_setscheduler(0, SCHED_RR, &sp) < 0 &&
                    errno == EINVAL);
                _exit(0);
        }
        CHECK(reap(a) == 0);

        /* Not the superuser: no RT, no raising the TS limit. */
        if ((a = fork()) == 0) {
                OK(setuid(1202) == 0);
                sp.sched_priority = 1;
                OK(sched_setscheduler(0, SCHED_RR, &sp) < 0 &&
                    errno == EPERM);
                pc.pc_cid = 1;
                tp.ts_uprilim = 5;
                tp.ts_upri = TS_NOCHANGE;
                memcpy(pc.pc_clparms, &tp, sizeof(tp));
                OK(priocntl(P_PID, P_MYID, PC_SETPARMS, &pc) < 0 &&
                    errno == EPERM);
                tp.ts_uprilim = -5;
                memcpy(pc.pc_clparms, &tp, sizeof(tp));
                OK(priocntl(P_PID, P_MYID, PC_SETPARMS, &pc) == 0);
                OK(getpriority(PRIO_PROCESS, 0) == 5);
                _exit(0);
        }
        CHECK(reap(a) == 0);

        /* By class: GETPARMS finds a process in it. */
        pc.pc_cid = PC_CLNULL;
        CHECK(priocntl(P_CID, 1, PC_GETPARMS, &pc) > 0 && pc.pc_cid == 1);
}

static void
test_loadavg(void)
{
        double load[3];
        pid_t spin[3];

        CHECK(getloadavg(load, 3) == 3 && load[0] >= 0 && load[1] >= 0 &&
            load[2] >= 0);
        CHECK(getloadavg(load, 1) == 1);
        for (int i = 0; i < 3; i++)
                if ((spin[i] = fork()) == 0)
                        for (;;)
                                continue;
        pause_ms(11000);
        CHECK(getloadavg(load, 3) == 3 && load[0] > 0.3 &&
            load[0] > load[2]);
        for (int i = 0; i < 3; i++)
                kill_reap(spin[i]);
}

static void
test_nproc(void)
{
        struct rlimit rl;
        pid_t a;

        CHECK(getrlimit(RLIMIT_NPROC, &rl) == 0 && rl.rlim_cur == 4096 &&
            rl.rlim_max == 4096);
        if ((a = fork()) == 0) {
                pid_t kids[4];
                int n = 0;

                rl.rlim_cur = rl.rlim_max = 3;
                OK(setrlimit(RLIMIT_NPROC, &rl) == 0);
                OK(setuid(1203) == 0);
                /* Itself and two more; the third fails. */
                while (n < 4) {
                        pid_t k = fork();

                        if (k == 0) {
                                for (;;)
                                        pause();
                        }
                        if (k < 0)
                                break;
                        kids[n++] = k;
                }
                OK(n == 2 && errno == EAGAIN);
                /* A zombie still counts; reaped, it does not. */
                kill(kids[0], SIGKILL);
                pause_ms(50);
                OK(fork() < 0 && errno == EAGAIN);
                OK(waitpid(kids[0], NULL, 0) == kids[0]);
                kids[0] = fork();
                if (kids[0] == 0)
                        _exit(0);
                OK(kids[0] > 0);
                waitpid(kids[0], NULL, 0);
                kill(kids[1], SIGKILL);
                waitpid(kids[1], NULL, 0);
                /* Raising the limit past its hard one: refused. */
                rl.rlim_cur = rl.rlim_max = 10;
                OK(setrlimit(RLIMIT_NPROC, &rl) < 0 && errno == EPERM);
                _exit(0);
        }
        CHECK(reap(a) == 0);
}

int
main(void)
{
        setvbuf(stdout, NULL, _IONBF, 0);
        test_priority();
        test_priocntl();
        test_nproc();
        test_loadavg();
        printf("priotest: %d failures\n", failures);
        return failures;
}
