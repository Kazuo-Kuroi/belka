/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#define _POSIX_C_SOURCE 200112L
#define _XOPEN_SOURCE 600

#include <errno.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void
fail(const char *operation)
{
        fprintf(stderr, "time: %s: %s\n", operation, strerror(errno));
        exit(125);
}

int
main(int argc, char **argv)
{
        struct timespec start, end;
        struct rusage usage;
        struct sigaction ignore = { .sa_handler = SIG_IGN };
        sigset_t interrupt, saved;
        int first = 1, status;
        pid_t child, waited;
        double elapsed, user, system;

        (void)setlocale(LC_ALL, "");
        while (first < argc && strcmp(argv[first], "-p") == 0)
                first++;
        if (first < argc && strcmp(argv[first], "--") == 0)
                first++;
        else if (first < argc && argv[first][0] == '-')
                first = argc;
        if (first >= argc) {
                fputs("usage: time [-p] utility [argument ...]\n", stderr);
                return 125;
        }

        /*
         * Leave terminal interrupts for the utility. Block them across
         * fork so the parent can set its dispositions before unblocking.
         */
        sigemptyset(&interrupt);
        sigaddset(&interrupt, SIGINT);
        sigaddset(&interrupt, SIGQUIT);
        sigemptyset(&ignore.sa_mask);
        if (sigprocmask(SIG_BLOCK, &interrupt, &saved) < 0)
                fail("sigprocmask");
        if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
                fail("clock_gettime");
        child = fork();
        if (child < 0)
                fail("fork");
        if (child == 0) {
                if (sigprocmask(SIG_SETMASK, &saved, NULL) < 0)
                        fail("sigprocmask");
                execvp(argv[first], argv + first);
                status = errno == ENOENT ? 127 : 126;
                fprintf(stderr, "time: %s: %s\n", argv[first], strerror(errno));
                _exit(status);
        }
        if (sigaction(SIGINT, &ignore, NULL) < 0 ||
            sigaction(SIGQUIT, &ignore, NULL) < 0 ||
            sigprocmask(SIG_SETMASK, &saved, NULL) < 0)
                fail("setting signal dispositions");
        do {
                waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0)
                fail("waitpid");
        if (clock_gettime(CLOCK_MONOTONIC, &end) < 0)
                fail("clock_gettime");
        if (getrusage(RUSAGE_CHILDREN, &usage) < 0)
                fail("getrusage");

        elapsed = (double)(end.tv_sec - start.tv_sec) +
            (double)(end.tv_nsec - start.tv_nsec) / 1000000000;
        user = usage.ru_utime.tv_sec + (double)usage.ru_utime.tv_usec / 1000000;
        system = usage.ru_stime.tv_sec + (double)usage.ru_stime.tv_usec / 1000000;
        if (fprintf(stderr, "real %.6f\nuser %.6f\nsys %.6f\n",
            elapsed, user, system) < 0 || fflush(stderr) == EOF)
                return 125;
        return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
