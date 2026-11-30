/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * waittest: a child ended by SIGTERM, reaped the way a shell reaps it
 * (waitpid(-1, WNOHANG | WUNTRACED | WCONTINUED) from a SIGCHLD
 * handler): its status must say so. Prints the raw status and
 * "waittest: ok", or what was wrong.
 */

#define _XOPEN_SOURCE 700

#include <sys/wait.h>

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t got, reaped;
static volatile int rstatus;
static volatile pid_t rpid;

static void
on_chld(int sig)
{
        int st;
        pid_t pid;

        (void)sig;
        got++;
        while ((pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED)) >
            0) {
                rpid = pid;
                rstatus = st;
                reaped++;
        }
}

int
main(void)
{
        struct sigaction sa;
        pid_t pid;

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_chld;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGCHLD, &sa, NULL);
        if ((pid = fork()) == 0) {
                execl("/bin/sleep", "sleep", "30", (char *)NULL);
                _exit(127);
        }
        sleep(1);
        kill(pid, SIGTERM);
        for (int i = 0; i < 50 && reaped == 0; i++) {
                struct timespec ts = { 0, 100000000 };

                nanosleep(&ts, NULL);
        }
        printf("waittest: SIGCHLD %d, reaped %d, pid %d (child %d), "
            "status %#x\n", (int)got, (int)reaped, (int)rpid, (int)pid,
            (unsigned int)rstatus);
        if (reaped == 0 || rpid != pid || !WIFSIGNALED(rstatus) ||
            WTERMSIG(rstatus) != SIGTERM) {
                printf("waittest: not reported as killed by SIGTERM\n");
                return 1;
        }
        printf("waittest: ok\n");
        return 0;
}
