/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * dmesg: what the kernel has printed since it started, as far as its
 * message buffer holds (the last 64 KB), from /dev/msgbuf. Before the
 * console came up, too: a machine with no serial port keeps its boot
 * messages here when they have scrolled off the screen.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MSGBUF  "/dev/msgbuf"

int
main(int argc, char **argv)
{
        char buf[8192];
        ssize_t n;
        int fd;

        (void)argv;
        if (argc != 1) {
                fprintf(stderr, "usage: dmesg\n");
                return 2;
        }
        if ((fd = open(MSGBUF, O_RDONLY)) < 0) {
                fprintf(stderr, "dmesg: %s: %s\n", MSGBUF, strerror(errno));
                return 1;
        }
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
                for (ssize_t off = 0; off < n;) {
                        ssize_t w = write(STDOUT_FILENO, buf + off,
                            (size_t)(n - off));

                        if (w < 0) {
                                if (errno == EINTR)
                                        continue;
                                fprintf(stderr, "dmesg: %s\n",
                                    strerror(errno));
                                return 1;
                        }
                        off += w;
                }
        }
        if (n < 0) {
                fprintf(stderr, "dmesg: %s: %s\n", MSGBUF, strerror(errno));
                return 1;
        }
        return 0;
}
