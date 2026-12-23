/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * ntpdate: set the time of day from NTP servers, once (an SNTP client,
 * RFC 4330 and RFC 5905).
 *
 *      ntpdate [-bBdqsu] [-p samples] [-t timeout] server...
 *
 * Each server's addresses are asked samples times (4 by default, at
 * most 8), waiting up to timeout seconds (1 by default) for each
 * answer. An answer counts if it is a server's (mode 4), synchronized
 * (leap indicator not 3), not a kiss-o'-death (stratum 0) or past 15,
 * and carries back the random cookie the request sent as its transmit
 * time (so neither an old answer nor a forged one is taken, and the
 * request says nothing of this clock). Of all the answers, the one with
 * the least round-trip delay gives the offset. Unless -q (only show
 * what was found), the clock is then corrected by it: slewed with
 * adjtime if the offset is under half a second, so it never jumps or
 * runs backwards, else stepped with clock_settime, which sets the
 * real-time clock too. -b always steps, -B always slews (a slew runs
 * at 500 parts per million, about 2000 seconds for each second off).
 * -u is accepted, as the unprivileged source port it asks for is used
 * anyway. -d shows each answer, -s logs the result with syslog rather
 * than printing it.
 *
 * Exits 0 if the time was set (or, with -q, if a server answered), 1
 * if no server would do, 2 on a usage error.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <arpa/inet.h>

#define NTP_PORT        "123"
#define NTP_LEN         48
#define JAN_1970        2208988800LL    /* 1900 to 1970, in seconds */
#define NSEC            1000000000LL
#define MAXADDRS        4               /* a server's addresses asked */

struct answer {
        char            server[NI_MAXHOST];
        int             stratum;
        int64_t         offset;         /* nanoseconds */
        int64_t         delay;
};

static int debug, query_only, use_syslog;

static void
report(int pri, const char *fmt, ...)
{
        char msg[512], when[32];
        va_list ap;
        time_t now;
        struct tm tm;

        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        if (use_syslog) {
                syslog(pri, "%s", msg);
                return;
        }
        now = time(NULL);
        if (localtime_r(&now, &tm) == NULL ||
            strftime(when, sizeof(when), "%e %b %H:%M:%S", &tm) == 0)
                when[0] = '\0';
        printf("%s ntpdate[%ld]: %s\n", when, (long)getpid(), msg);
}

static int64_t
now_ns(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        return (int64_t)ts.tv_sec * NSEC + ts.tv_nsec;
}

/* An NTP timestamp (seconds since 1900, 32.32), in the era nearest ns. */
static int64_t
ts_get(const unsigned char *p, int64_t near)
{
        uint32_t sec = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
            (uint32_t)p[2] << 8 | p[3];
        uint32_t frac = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 |
            (uint32_t)p[6] << 8 | p[7];
        int64_t s = (int64_t)sec - JAN_1970;
        int64_t nears = near / NSEC;

        /* Eras are 2^32 seconds: the one putting it within 68 years. */
        while (s < nears - 2147483648LL)
                s += 4294967296LL;
        while (s >= nears + 2147483648LL)
                s -= 4294967296LL;
        return s * NSEC + (int64_t)(((uint64_t)frac * NSEC) >> 32);
}

static void
cookie(unsigned char *p)
{
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        ssize_t n = fd >= 0 ? read(fd, p, 8) : -1;

        if (fd >= 0)
                close(fd);
        if (n != 8) {
                /* No randomness: the time, mixed, is the best there is. */
                uint64_t v = (uint64_t)now_ns() * 0x9e3779b97f4a7c15ULL ^
                    (uint64_t)getpid();

                for (int i = 0; i < 8; i++)
                        p[i] = (unsigned char)(v >> (i * 8));
        }
}

/*
 * One request to the address, and its answer: 1 if one came and would
 * do, 0 if not.
 */
static int
ask(const struct addrinfo *ai, const char *name, int timeout,
    struct answer *a)
{
        unsigned char req[NTP_LEN], rep[NTP_LEN + 64];
        struct sockaddr_storage from;
        socklen_t fromlen;
        int64_t t1, t2, t3, t4, deadline;
        int fd, ok = 0;

        if ((fd = socket(ai->ai_family, SOCK_DGRAM, 0)) < 0) {
                if (debug)
                        printf("%s: socket: %s\n", name, strerror(errno));
                return 0;
        }
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
                if (debug)
                        printf("%s: connect: %s\n", name, strerror(errno));
                close(fd);
                return 0;
        }
        memset(req, 0, sizeof(req));
        req[0] = 0 << 6 | 4 << 3 | 3;   /* no leap warning, v4, client */
        cookie(req + 40);
        t1 = now_ns();
        if (send(fd, req, sizeof(req), 0) != (ssize_t)sizeof(req)) {
                if (debug)
                        printf("%s: send: %s\n", name, strerror(errno));
                close(fd);
                return 0;
        }
        deadline = t1 + (int64_t)timeout * NSEC;
        for (;;) {
                struct pollfd pfd = { fd, POLLIN, 0 };
                int64_t left = deadline - now_ns();
                ssize_t n;
                int r;

                if (left <= 0)
                        break;
                r = poll(&pfd, 1, (int)((left + 999999) / 1000000));
                if (r < 0 && errno == EINTR)
                        continue;
                if (r <= 0) {
                        if (debug)
                                printf("%s: %s\n", name, r == 0 ?
                                    "no answer" : strerror(errno));
                        break;
                }
                fromlen = sizeof(from);
                n = recvfrom(fd, rep, sizeof(rep), 0,
                    (struct sockaddr *)&from, &fromlen);
                t4 = now_ns();
                if (n < 0) {
                        if (errno == EINTR)
                                continue;
                        if (debug)
                                printf("%s: %s\n", name, strerror(errno));
                        break;          /* refused: nobody there */
                }
                if (n < NTP_LEN || (rep[0] & 7) != 4 ||
                    (rep[0] >> 3 & 7) < 1 || (rep[0] >> 3 & 7) > 4 ||
                    memcmp(rep + 24, req + 40, 8) != 0) {
                        if (debug)
                                printf("%s: an answer not to this request\n",
                                    name);
                        continue;
                }
                if ((rep[0] >> 6) == 3 || rep[1] == 0 || rep[1] > 15) {
                        if (debug)
                                printf("%s: %s\n", name, rep[1] == 0 ?
                                    "kiss-o'-death" : "not synchronized");
                        break;
                }
                t2 = ts_get(rep + 32, t1);
                t3 = ts_get(rep + 40, t1);
                if (t3 == 0) {
                        if (debug)
                                printf("%s: no transmit time\n", name);
                        break;
                }
                a->stratum = rep[1];
                a->offset = ((t2 - t1) + (t3 - t4)) / 2;
                a->delay = (t4 - t1) - (t3 - t2);
                if (a->delay < 0)
                        a->delay = 0;
                snprintf(a->server, sizeof(a->server), "%s", name);
                ok = 1;
                break;
        }
        close(fd);
        return ok;
}

/* Seconds and their fraction, as [+-]s.ffffff. */
static void
secs(char *buf, size_t size, int64_t ns, int sign)
{
        uint64_t u = ns < 0 ? (uint64_t)-ns : (uint64_t)ns;

        snprintf(buf, size, "%s%llu.%06llu", ns < 0 ? "-" : sign ? "+" : "",
            (unsigned long long)(u / NSEC),
            (unsigned long long)(u % NSEC / 1000));
}

static void
usage(void)
{
        fprintf(stderr, "usage: ntpdate [-bBdqsu] [-p samples] "
            "[-t timeout] server...\n");
        exit(2);
}

int
main(int argc, char **argv)
{
        struct answer best, a;
        int samples = 4, timeout = 1, have = 0, c, how = 0;
        char off[32], dly[32];

        while ((c = getopt(argc, argv, "bBdp:qst:u")) != -1) {
                switch (c) {
                case 'b':
                case 'B':
                        how = c;
                        break;
                case 'u':
                        break;
                case 'd':
                        debug = 1;
                        break;
                case 'p':
                        samples = atoi(optarg);
                        if (samples < 1 || samples > 8)
                                usage();
                        break;
                case 'q':
                        query_only = 1;
                        break;
                case 's':
                        use_syslog = 1;
                        break;
                case 't':
                        timeout = atoi(optarg);
                        if (timeout < 1 || timeout > 60)
                                usage();
                        break;
                default:
                        usage();
                }
        }
        if (optind == argc)
                usage();
        if (use_syslog)
                openlog("ntpdate", LOG_PID, LOG_DAEMON);

        memset(&best, 0, sizeof(best));
        for (int i = optind; i < argc; i++) {
                struct addrinfo hints, *res, *ai;
                int n = 0, e;

                memset(&hints, 0, sizeof(hints));
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_DGRAM;
                if ((e = getaddrinfo(argv[i], NTP_PORT, &hints, &res)) != 0) {
                        report(LOG_ERR, "can't find host %s: %s", argv[i],
                            gai_strerror(e));
                        continue;
                }
                for (ai = res; ai != NULL && n < MAXADDRS;
                    ai = ai->ai_next, n++) {
                        char name[NI_MAXHOST];
                        struct answer mine = { "", 0, 0, 0 };
                        int got = 0;

                        if (getnameinfo(ai->ai_addr, ai->ai_addrlen, name,
                            sizeof(name), NULL, 0, NI_NUMERICHOST) != 0)
                                snprintf(name, sizeof(name), "%s", argv[i]);
                        for (int s = 0; s < samples; s++) {
                                if (!ask(ai, name, timeout, &a))
                                        continue;
                                if (got++ == 0 || a.delay < mine.delay)
                                        mine = a;
                                if (debug) {
                                        secs(off, sizeof(off), a.offset, 1);
                                        secs(dly, sizeof(dly), a.delay, 0);
                                        printf("%s: stratum %d, offset %s, "
                                            "delay %s\n", name, a.stratum,
                                            off, dly);
                                }
                                if (!have || a.delay < best.delay) {
                                        best = a;
                                        have = 1;
                                }
                        }
                        if (query_only && got > 0) {
                                secs(off, sizeof(off), mine.offset, 1);
                                secs(dly, sizeof(dly), mine.delay, 0);
                                printf("server %s, stratum %d, offset %s, "
                                    "delay %s\n", name, mine.stratum, off,
                                    dly);
                        }
                }
                freeaddrinfo(res);
        }
        if (!have) {
                report(LOG_ERR, "no server suitable for synchronization "
                    "found");
                return 1;
        }
        secs(off, sizeof(off), best.offset, 1);
        if (query_only) {
                report(LOG_INFO, "query time server %s offset %s sec",
                    best.server, off);
                return 0;
        }
        if (how == 'B' || (how == 0 && best.offset > -(int64_t)NSEC / 2 &&
            best.offset < (int64_t)NSEC / 2)) {
                int64_t us = best.offset / 1000;
                struct timeval tv;

                tv.tv_sec = (time_t)(us / 1000000);
                tv.tv_usec = (suseconds_t)(us % 1000000);
                if (adjtime(&tv, NULL) != 0) {
                        report(LOG_ERR, "can't adjust the time: %s",
                            strerror(errno));
                        return 1;
                }
                report(LOG_NOTICE, "adjust time server %s offset %s sec",
                    best.server, off);
                return 0;
        }
        {
                int64_t t = now_ns() + best.offset;
                struct timespec ts;

                ts.tv_sec = (time_t)(t / NSEC);
                ts.tv_nsec = (long)(t % NSEC);
                if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
                        report(LOG_ERR, "can't set the time: %s",
                            strerror(errno));
                        return 1;
                }
        }
        report(LOG_NOTICE, "step time server %s offset %s sec", best.server,
            off);
        return 0;
}
