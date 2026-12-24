/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-24
 * SPDX-License-Identifier: MIT
 */

/*
 * A USB serial port both ways: QEMU's FTDI device (usb-serial) on a pipe
 * character device, as the self-test boot has it. The port, raw at 115200
 * baud, says "send" on the console, at which the test runner writes
 * "belka-ucom-in" to the pipe's input (see the Makefile's test target),
 * which must come in; the port answers "belka-ucom-out", which the
 * runner keeps from the pipe's output for the Makefile to find.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int failures;

#define CHECK(expr) do {                                                \
        if (!(expr)) {                                                  \
                printf("ucomtest: %d: %s (errno %d)\n", __LINE__, #expr, \
                    errno);                                             \
                failures++;                                             \
        }                                                               \
} while (0)

int
main(void)
{
        static const char out[] = "belka-ucom-out";
        static const char want[] = "belka-ucom-in";
        char got[64];
        size_t have = 0;
        struct termios t;
        int fd, tries;

        if ((fd = open("/dev/ttyU0", O_RDWR | O_NOCTTY)) < 0) {
                printf("ucomtest: /dev/ttyU0: errno %d\n", errno);
                printf("ucomtest: 1 failures\n");
                return 1;
        }
        CHECK(tcgetattr(fd, &t) == 0);
        t.c_iflag = 0;
        t.c_oflag = 0;
        t.c_lflag = 0;
        t.c_cflag = CS8 | CREAD | CLOCAL;
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;
        CHECK(cfsetispeed(&t, B115200) == 0 && cfsetospeed(&t, B115200) == 0);
        CHECK(tcsetattr(fd, TCSAFLUSH, &t) == 0);
        CHECK(tcgetattr(fd, &t) == 0 && cfgetospeed(&t) == B115200);
        printf("ucomtest: send\n");
        fflush(stdout);
        for (tries = 0; tries < 100 && have < sizeof(want) - 1; tries++) {
                struct pollfd p = { fd, POLLIN, 0 };
                ssize_t n;

                if (poll(&p, 1, 100) <= 0)
                        continue;
                n = read(fd, got + have, sizeof(got) - 1 - have);
                if (n > 0)
                        have += (size_t)n;
        }
        got[have] = '\0';
        CHECK(have == sizeof(want) - 1 && memcmp(got, want, have) == 0);
        if (have != sizeof(want) - 1)
                printf("ucomtest: got %zu bytes: \"%s\"\n", have, got);
        CHECK(write(fd, out, sizeof(out) - 1) == (ssize_t)(sizeof(out) - 1));
        CHECK(tcdrain(fd) == 0);
        sleep(1);                       /* for the runner to read it */
        CHECK(close(fd) == 0);
        printf("ucomtest: %d failures\n", failures);
        return failures != 0;
}
