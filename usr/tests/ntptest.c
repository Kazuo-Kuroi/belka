/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The clock-setting test, built against mlibc and run as the superuser:
 * clock_settime's errors (another clock, a bad fraction, a time before
 * 1970, a user who is not the superuser) and a step forward and back to
 * the nanosecond; then, with an IP stream linked under UDP as udptest
 * does (and unlinked after), ntpdate (/p/bin/ntpdate) against an SNTP server
 * of the test's own on 127.0.0.1, port 123, whose clock is ahead or
 * behind: asked only (-q), then stepping the clock, which is put back
 * after; across NTP's era of 2036; and refusing a kiss-o'-death, an
 * unsynchronized server, an answer without the request's cookie, a
 * server that does not answer, and none at all. adjtime: its errors,
 * a slew at 500 parts per million against CLOCK_MONOTONIC, what is
 * left given back, cancelled by a zero delta and by a step; ntpdate
 * slewing an offset under half a second, -B slewing and -b stepping.
 *
 * Exits with the number of failed checks.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <string.h>
#include <stropts.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <arpa/inet.h>

#define NSEC            1000000000LL
#define JAN_1970        2208988800LL

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("ntptest: %d: %s (errno %d)\n", __LINE__, \
                            #expr, errno);                              \
                        failures++;                                     \
                }                                                       \
        } while (0)

enum { GOOD, KOD, UNSYNC, NOCOOKIE, SILENT };

static int64_t
now_ns(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        return (int64_t)ts.tv_sec * NSEC + ts.tv_nsec;
}

static int
set_ns(int64_t ns)
{
        struct timespec ts;

        ts.tv_sec = (time_t)(ns / NSEC);
        ts.tv_nsec = (long)(ns % NSEC);
        return clock_settime(CLOCK_REALTIME, &ts);
}

static void
ts_put(unsigned char *p, int64_t ns)
{
        uint64_t sec = (uint64_t)(ns / NSEC + JAN_1970);
        uint64_t frac = ((uint64_t)(ns % NSEC) << 32) / NSEC;

        for (int i = 0; i < 4; i++) {
                p[i] = (unsigned char)(sec >> (24 - 8 * i));
                p[4 + i] = (unsigned char)(frac >> (24 - 8 * i));
        }
}

/*
 * A server on 127.0.0.1:123, its clock skew ahead, answering as mode
 * says until it is killed (or has heard nothing for ten seconds).
 */
static pid_t
server(int mode, int64_t skew)
{
        struct sockaddr_in sin;
        pid_t pid;
        int fd, one = 1;

        if ((fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
                return -1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons(123);
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
                close(fd);
                return -1;
        }
        if ((pid = fork()) != 0) {
                close(fd);
                return pid;
        }
        for (;;) {
                unsigned char req[128], rep[48];
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                struct pollfd pfd = { fd, POLLIN, 0 };
                ssize_t n;

                if (poll(&pfd, 1, 10000) <= 0)
                        _exit(0);
                n = recvfrom(fd, req, sizeof(req), 0,
                    (struct sockaddr *)&from, &fl);
                if (n < 48 || mode == SILENT)
                        continue;
                memset(rep, 0, sizeof(rep));
                rep[0] = (mode == UNSYNC ? 3 : 0) << 6 | 4 << 3 | 4;
                rep[1] = mode == KOD ? 0 : 2;
                if (mode == KOD)
                        memcpy(rep + 12, "RATE", 4);
                memcpy(rep + 24, req + 40, 8);
                if (mode == NOCOOKIE)
                        rep[24] ^= 0x55;
                ts_put(rep + 32, now_ns() + skew);
                ts_put(rep + 40, now_ns() + skew);
                (void)sendto(fd, rep, sizeof(rep), 0,
                    (struct sockaddr *)&from, fl);
        }
}

static void
stop(pid_t pid)
{
        int st;

        if (pid > 0) {
                kill(pid, SIGKILL);
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
                        continue;
        }
}

/* ntpdate with argv; its output into out; its exit status, or -1. */
static int
ntpdate(char *const argv[], char *out, size_t size)
{
        int p[2], st;
        size_t got = 0;
        ssize_t n;
        pid_t pid;

        if (pipe(p) != 0)
                return -1;
        if ((pid = fork()) == 0) {
                dup2(p[1], 1);
                close(p[0]);
                close(p[1]);
                execv("/p/bin/ntpdate", argv);
                _exit(127);
        }
        close(p[1]);
        while (got + 1 < size &&
            (n = read(p[0], out + got, size - 1 - got)) != 0) {
                if (n < 0) {
                        if (errno == EINTR)
                                continue;
                        break;
                }
                got += (size_t)n;
        }
        out[got] = '\0';
        close(p[0]);
        while (waitpid(pid, &st, 0) < 0)
                if (errno != EINTR)
                        return -1;
        return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void
test_settime(void)
{
        struct timespec ts;
        int64_t t0, t1;
        pid_t pid;
        int st;

        clock_gettime(CLOCK_REALTIME, &ts);
        errno = 0;
        CHECK(clock_settime(CLOCK_MONOTONIC, &ts) == -1 && errno == EINVAL);
        ts.tv_nsec = NSEC;
        CHECK(clock_settime(CLOCK_REALTIME, &ts) == -1 && errno == EINVAL);
        ts.tv_nsec = -1;
        CHECK(clock_settime(CLOCK_REALTIME, &ts) == -1 && errno == EINVAL);
        ts.tv_sec = -1;
        ts.tv_nsec = 0;
        CHECK(clock_settime(CLOCK_REALTIME, &ts) == -1 && errno == EINVAL);
        if ((pid = fork()) == 0) {
                clock_gettime(CLOCK_REALTIME, &ts);
                if (setuid(100) != 0)
                        _exit(2);
                _exit(clock_settime(CLOCK_REALTIME, &ts) == -1 &&
                    errno == EPERM ? 0 : 1);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /* A step of 1000.25 seconds, read back; then back again. */
        t0 = now_ns();
        CHECK(set_ns(t0 + 1000 * NSEC + NSEC / 4) == 0);
        t1 = now_ns();
        CHECK(t1 - t0 >= 1000 * NSEC + NSEC / 4 &&
            t1 - t0 < 1000 * NSEC + NSEC / 4 + NSEC / 2);
        CHECK(set_ns(now_ns() - 1000 * NSEC - NSEC / 4) == 0);
        t1 = now_ns();
        CHECK(t1 - t0 >= 0 && t1 - t0 < NSEC / 2);
}

static int64_t
mono_ns(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (int64_t)ts.tv_sec * NSEC + ts.tv_nsec;
}

/* What adjtime has left to slew, in microseconds. */
static int64_t
left_us(void)
{
        struct timeval old;

        if (adjtime(NULL, &old) != 0)
                return INT64_MIN;
        return (int64_t)old.tv_sec * 1000000 + old.tv_usec;
}

static void
test_adjtime(void)
{
        struct timeval tv, old;
        int64_t d0, d1, gain;
        pid_t pid;
        int st;

        CHECK(left_us() == 0);
        tv.tv_sec = 0;
        tv.tv_usec = 1000000;
        CHECK(adjtime(&tv, NULL) == -1 && errno == EINVAL);
        tv.tv_sec = 86401;
        tv.tv_usec = 0;
        CHECK(adjtime(&tv, NULL) == -1 && errno == EINVAL);
        if ((pid = fork()) == 0) {
                tv.tv_sec = 1;
                tv.tv_usec = 0;
                _exit(setuid(1301) == 0 && adjtime(&tv, NULL) == -1 &&
                    errno == EPERM && adjtime(NULL, &old) == 0 ? 0 : 1);
        }
        CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /* Forward 0.1 s: about 0.5 ms gained in a second, the rest left. */
        tv.tv_sec = 0;
        tv.tv_usec = 100000;
        d0 = now_ns() - mono_ns();
        CHECK(adjtime(&tv, &old) == 0 && old.tv_sec == 0 &&
            old.tv_usec == 0);
        sleep(1);
        d1 = now_ns() - mono_ns();
        gain = d1 - d0;
        CHECK(gain > 300000 && gain < 800000);
        if (gain <= 300000 || gain >= 800000)
                printf("ntptest: slewed %lld ns in a second\n",
                    (long long)gain);
        CHECK(left_us() > 99000 && left_us() < 99800);
        /* A zero delta ends it, giving back what was left. */
        tv.tv_sec = tv.tv_usec = 0;
        CHECK(adjtime(&tv, &old) == 0 && old.tv_sec == 0 &&
            old.tv_usec > 99000);
        CHECK(left_us() == 0);
        d0 = now_ns() - mono_ns();
        sleep(1);
        d1 = now_ns() - mono_ns();
        CHECK(d1 - d0 > -50000 && d1 - d0 < 50000);
        /* Back too, and a step ends it. */
        tv.tv_sec = -2;
        tv.tv_usec = -500000;
        CHECK(adjtime(&tv, NULL) == 0);
        CHECK(left_us() < -2490000 && left_us() >= -2500000);
        d0 = now_ns() - mono_ns();
        sleep(1);
        d1 = now_ns() - mono_ns();
        CHECK(d1 - d0 < -300000 && d1 - d0 > -800000);
        CHECK(set_ns(now_ns()) == 0);
        CHECK(left_us() == 0);
}

static void
test_ntpdate(void)
{
        char out[2048];
        char *query[] = { "ntpdate", "-q", "-p", "2", "127.0.0.1", NULL };
        char *step[] = { "ntpdate", "-p", "2", "127.0.0.1", NULL };
        char *once[] = { "ntpdate", "-p", "1", "-t", "1", "127.0.0.1",
                NULL };
        char *bare[] = { "ntpdate", NULL };
        int64_t t0, t1, era;
        pid_t pid;

        /* Asked only: the offset shown, the clock as it was. */
        pid = server(GOOD, 1000 * NSEC);
        CHECK(pid > 0);
        t0 = now_ns();
        CHECK(ntpdate(query, out, sizeof(out)) == 0);
        t1 = now_ns();
        CHECK(strstr(out, "server 127.0.0.1, stratum 2, offset +1000.0") !=
            NULL || strstr(out, "offset +999.9") != NULL);
        CHECK(t1 - t0 >= 0 && t1 - t0 < 5 * NSEC);
        if (failures)
                printf("ntptest: ntpdate -q said:\n%s", out);

        /* Stepped forward, then put back. */
        t0 = now_ns();
        CHECK(ntpdate(step, out, sizeof(out)) == 0);
        t1 = now_ns();
        CHECK(strstr(out, "step time server 127.0.0.1 offset +") != NULL);
        CHECK(t1 - t0 > 999 * NSEC && t1 - t0 < 1005 * NSEC);
        CHECK(set_ns(now_ns() - 1000 * NSEC) == 0);
        stop(pid);

        /* And backward. */
        pid = server(GOOD, -1000 * NSEC);
        t0 = now_ns();
        CHECK(ntpdate(step, out, sizeof(out)) == 0);
        t1 = now_ns();
        CHECK(strstr(out, "offset -") != NULL);
        CHECK(t0 - t1 > 995 * NSEC && t0 - t1 < 1001 * NSEC);
        CHECK(set_ns(now_ns() + 1000 * NSEC) == 0);
        stop(pid);

        /* A server in 2040, NTP's second era: the offset still right. */
        era = (int64_t)2208988800LL * NSEC;     /* 2040-01-01 */
        pid = server(GOOD, era - now_ns());
        CHECK(ntpdate(query, out, sizeof(out)) == 0);
        {
                const char *p = strstr(out, "offset +");
                long long want = (long long)((era - now_ns()) / NSEC);
                long long got = p != NULL ? strtoll(p + 8, NULL, 10) : 0;

                CHECK(p != NULL && got >= want - 2 && got <= want + 2);
                if (p == NULL || got < want - 2 || got > want + 2)
                        printf("ntptest: 2040, %lld s ahead, read as: %s",
                            want, out);
        }
        stop(pid);

        /* Under half a second off: slewed, not stepped; -b steps it. */
        {
                char *slew[] = { "ntpdate", "-p", "2", "127.0.0.1", NULL };
                char *slewb[] = { "ntpdate", "-B", "-p", "2", "127.0.0.1",
                        NULL };
                char *stepb[] = { "ntpdate", "-b", "-p", "2", "127.0.0.1",
                        NULL };
                struct timeval zero = { 0, 0 };
                int64_t l;

                pid = server(GOOD, 200 * (NSEC / 1000));
                t0 = now_ns();
                CHECK(ntpdate(slew, out, sizeof(out)) == 0);
                t1 = now_ns();
                CHECK(strstr(out, "adjust time server 127.0.0.1 offset +0.") !=
                    NULL);
                CHECK(t1 - t0 >= 0 && t1 - t0 < 5 * NSEC);
                l = left_us();
                CHECK(l > 150000 && l <= 200500);
                CHECK(adjtime(&zero, NULL) == 0);
                t0 = now_ns();
                CHECK(ntpdate(stepb, out, sizeof(out)) == 0);
                t1 = now_ns();
                CHECK(strstr(out, "step time server") != NULL);
                CHECK(t1 - t0 > 150 * (NSEC / 1000) && t1 - t0 < 5 * NSEC);
                CHECK(set_ns(now_ns() - 200 * (NSEC / 1000)) == 0);
                stop(pid);

                /* -B slews even a large offset. */
                pid = server(GOOD, 30 * NSEC);
                CHECK(ntpdate(slewb, out, sizeof(out)) == 0);
                CHECK(strstr(out, "adjust time server") != NULL);
                l = left_us();
                CHECK(l > 29000000 && l <= 30005000);
                CHECK(adjtime(&zero, NULL) == 0);
                stop(pid);
                if (failures)
                        printf("ntptest: ntpdate said:\n%s", out);
        }

        /* Servers that will not do, and none at all. */
        pid = server(KOD, 0);
        CHECK(ntpdate(once, out, sizeof(out)) == 1);
        stop(pid);
        pid = server(UNSYNC, 0);
        CHECK(ntpdate(once, out, sizeof(out)) == 1);
        stop(pid);
        pid = server(NOCOOKIE, 1000 * NSEC);
        t0 = now_ns();
        CHECK(ntpdate(once, out, sizeof(out)) == 1);
        t1 = now_ns();
        CHECK(t1 - t0 >= NSEC / 2 && t1 - t0 < 5 * NSEC);
        stop(pid);
        pid = server(SILENT, 0);
        CHECK(ntpdate(once, out, sizeof(out)) == 1);
        stop(pid);
        CHECK(ntpdate(once, out, sizeof(out)) == 1);
        CHECK(strstr(out, "no server suitable") != NULL);
        CHECK(ntpdate(bare, out, sizeof(out)) == 2);
}

int
main(void)
{
        int ctl, ipfd;

        test_settime();
        test_adjtime();
        ctl = open("/dev/udp", O_RDWR);
        ipfd = open("/dev/ip", O_RDWR);
        CHECK(ctl >= 0 && ipfd >= 0 && ioctl(ctl, I_PLINK, ipfd) > 0);
        if (ipfd >= 0)
                close(ipfd);
        test_ntpdate();
        CHECK(ctl >= 0 && ioctl(ctl, I_PUNLINK, MUXID_ALL) == 0);
        if (ctl >= 0)
                close(ctl);
        printf("ntptest: %d failures\n", failures);
        return failures;
}
