/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * Several processes replace, open, close and remove the same few names in
 * a directory, so that a file's last reference and its last name go at the
 * same moment on different processors. The kernel must live through it.
 *
 *      tmpfsrace DIRECTORY [SECONDS]
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define NPROC   8
#define NNAMES  2

static int
worker(int id, time_t end)
{
        char own[32], name[32];
        unsigned int n = 0;
        int fd;

        snprintf(own, sizeof(own), "own%d", id);
        while ((++n & 255) != 0 || time(NULL) < end) {
                snprintf(name, sizeof(name), "name%u", n % NNAMES);
                switch ((n + (unsigned int)id) % 4) {
                case 0:
                        if ((fd = open(own, O_RDWR | O_CREAT, 0644)) < 0)
                                return 1;
                        if (write(fd, "x", 1) != 1)
                                return 2;
                        close(fd);
                        if (rename(own, name) != 0)
                                return 3;
                        break;
                case 1:
                        if (unlink(name) != 0 && errno != ENOENT)
                                return 4;
                        break;
                default:
                        if ((fd = open(name, O_RDONLY)) >= 0)
                                close(fd);
                        else if (errno != ENOENT)
                                return 5;
                }
        }
        unlink(own);
        return 0;
}

int
main(int argc, char **argv)
{
        time_t end = time(NULL) + (argc > 2 ? atoi(argv[2]) : 3);
        char name[32];
        int status, bad = 0;

        if (argc < 2 || chdir(argv[1]) != 0) {
                fprintf(stderr, "usage: tmpfsrace directory [seconds]\n");
                return 2;
        }
        for (int i = 0; i < NPROC; i++) {
                pid_t pid = fork();

                if (pid < 0)
                        return 2;
                if (pid == 0)
                        _exit(worker(i, end));
        }
        while (wait(&status) > 0) {
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                        printf("tmpfsrace: status %#x\n", status);
                        bad = 1;
                }
        }
        for (int i = 0; i < NNAMES; i++) {
                snprintf(name, sizeof(name), "name%d", i);
                unlink(name);
        }
        return bad;
}
