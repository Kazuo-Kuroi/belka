/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * The time zone test, built against mlibc: localtime_r, mktime, gmtime_r
 * and timegm, and tzset's tzname, timezone and daylight, in zones from
 * TZif files (the build's, in /p/tz: DST that is negative, of half an
 * hour, of two hours; a skipped day; rules to 2087; times past the last
 * transition, from the footer) and from POSIX TZ strings (southern, DST
 * all year, the default rules), around transitions and far from them.
 * The expected lines (tztest-expect.h) are another C library's answers
 * for the same files: on a host,
 *
 *      cc -std=c99 -o tztest usr/tests/tztest.c
 *      ./tztest -p build/tz-test > usr/tests/tztest-expect.h
 *
 * Then, here only: TZ unset, empty, not a zone, or leaving the zone
 * directory is UTC; a TZ with ':' and an absolute path; DST all year
 * (RFC 8536's "0/0,J365/25", which the other library ends for the last
 * hours of each year); a zone file
 * replaced is read again by tzset; strftime's %Z and %z; ctime_r.
 *
 * Exits with the number of failed checks.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tztest-expect.h"

static int failures;
static int printing;
static int nline;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("tztest: %d: %s\n", __LINE__, #expr);    \
                        failures++;                                     \
                }                                                       \
        } while (0)

static const char *const zones[] = {
        "America_New_York", "America_Sao_Paulo", "Europe_Dublin",
        "Europe_London", "Australia_Lord_Howe", "Pacific_Apia",
        "Asia_Kolkata", "Africa_Casablanca", "Antarctica_Troll",
        "America_St_Johns", "Pacific_Chatham", "Etc_UTC",
        "EST5EDT,M3.2.0,M11.1.0", "<+0330>-3:30",
        "NZST-12NZDT,M9.5.0,M4.1.0/3",
        "IST-1GMT0,M10.5.0,M3.5.0/1", "EST5EDT", "UTC0",
};

static const long long times[] = {
        -3000000000LL,          /* 1874: local mean time */
        -2208988800LL,          /* 1900-01-01 */
        -1, 0,
        1293840000LL,           /* 2011-01-01 */
        1325160000LL,           /* 2011-12-29 12:00, Samoa's skipped day */
        1710053999LL, 1710054000LL,     /* the US's spring 2024 */
        1730613599LL, 1730613600LL,     /* the US's fall 2024 */
        1743901200LL,           /* 2025-04-06, the south's fall */
        1759000000LL,           /* 2025-09-27 */
        2147483647LL, 2147483648LL,     /* 2038 */
        4102444800LL,           /* 2100-01-01: the footer */
        32503680000LL,          /* 3000-01-01 */
        LLONG_MAX,              /* no year fits */
};

struct mkcase {
        const char      *tz;
        int             y, mo, d, h, mi, s, isdst;
};

static const struct mkcase mkcases[] = {
        /* The gap, then the overlap, each way; DST asked for, or not. */
        { "America_New_York", 2024, 3, 10, 2, 30, 0, -1 },
        { "America_New_York", 2024, 3, 10, 2, 30, 0, 0 },
        { "America_New_York", 2024, 3, 10, 2, 30, 0, 1 },
        { "America_New_York", 2024, 11, 3, 1, 30, 0, -1 },
        { "America_New_York", 2024, 11, 3, 1, 30, 0, 0 },
        { "America_New_York", 2024, 11, 3, 1, 30, 0, 1 },
        { "America_New_York", 2024, 7, 1, 12, 0, 0, 0 },
        { "America_New_York", 2024, 1, 15, 12, 0, 0, 1 },
        { "America_New_York", 2024, 7, 1, 12, 0, 0, -1 },
        /* Out of range: 2024-13-45 25:61:61 is 2025-02-15 02:02:01. */
        { "America_New_York", 2024, 13, 45, 25, 61, 61, -1 },
        { "America_New_York", 1969, 12, 31, 23, 59, 59, -1 },
        { "America_New_York", 2100, 6, 1, 12, 0, 0, -1 },
        { "America_New_York", 1800, 1, 1, 0, 0, 0, -1 },
        { "Europe_Dublin", 2024, 3, 31, 1, 30, 0, -1 },
        { "Europe_Dublin", 2024, 10, 27, 1, 30, 0, -1 },
        { "Europe_Dublin", 2024, 7, 1, 12, 0, 0, -1 },
        { "Australia_Lord_Howe", 2024, 4, 7, 1, 45, 0, 0 },
        { "Australia_Lord_Howe", 2024, 4, 7, 1, 45, 0, 1 },
        { "Australia_Lord_Howe", 2024, 10, 6, 2, 15, 0, -1 },
        { "Pacific_Apia", 2011, 12, 31, 12, 0, 0, -1 },
        { "Pacific_Apia", 2011, 12, 29, 12, 0, 0, -1 },
        { "Pacific_Chatham", 2024, 9, 29, 3, 0, 0, -1 },
        { "Africa_Casablanca", 2030, 1, 15, 12, 0, 0, -1 },
        { "Antarctica_Troll", 2024, 7, 1, 12, 0, 0, -1 },
        { "NZST-12NZDT,M9.5.0,M4.1.0/3", 2024, 4, 7, 2, 30, 0, 0 },
        { "NZST-12NZDT,M9.5.0,M4.1.0/3", 2024, 4, 7, 2, 30, 0, 1 },
        { "NZST-12NZDT,M9.5.0,M4.1.0/3", 2024, 9, 29, 2, 30, 0, -1 },
        { "EST5EDT4,0/0,J365/25", 2024, 6, 1, 12, 0, 0, -1 },
        { "Asia_Kolkata", 2024, 6, 1, 12, 0, 0, 1 },
};

/* One line: printed as C, or checked against the expected one. */
static void
line(const char *s)
{
        if (printing) {
                printf("        \"%s\",\n", s);
        } else if (nline >= (int)(sizeof(expect) / sizeof(expect[0])) ||
            expect[nline] == NULL) {
                printf("tztest: no expected line for \"%s\"\n", s);
                failures++;
        } else if (strcmp(expect[nline], s) != 0) {
                printf("tztest: got      \"%s\"\n"
                    "tztest: expected \"%s\"\n", s, expect[nline]);
                failures++;
        }
        nline++;
}

static void
fmt(char *buf, size_t size, const struct tm *tm)
{
        char s[96];

        if (strftime(s, sizeof(s), "%Y-%m-%d %H:%M:%S %Z %z", tm) == 0)
                snprintf(s, sizeof(s), "(strftime failed)");
        snprintf(buf, size, "%s dst=%d yday=%d wday=%d gmtoff=%ld", s,
            tm->tm_isdst, tm->tm_yday, tm->tm_wday, (long)tm->tm_gmtoff);
}

static void
settz(const char *tz)
{
        if (tz == NULL)
                unsetenv("TZ");
        else
                setenv("TZ", tz, 1);
        tzset();
}

static void
oracle_lines(void)
{
        char buf[256], out[192];
        struct tm tm;

        for (size_t z = 0; z < sizeof(zones) / sizeof(zones[0]); z++) {
                settz(zones[z]);
                snprintf(buf, sizeof(buf), "TZ=%s tzname=%s,%s timezone=%ld "
                    "daylight=%d", zones[z], tzname[0], tzname[1],
                    (long)timezone, daylight);
                line(buf);
                for (size_t i = 0; i < sizeof(times) / sizeof(times[0]);
                    i++) {
                        time_t t = (time_t)times[i];

                        errno = 0;
                        if (localtime_r(&t, &tm) == NULL)
                                snprintf(out, sizeof(out), "NULL%s",
                                    errno == EOVERFLOW ? " EOVERFLOW" : "");
                        else
                                fmt(out, sizeof(out), &tm);
                        snprintf(buf, sizeof(buf), "TZ=%s %lld: %s",
                            zones[z], times[i], out);
                        line(buf);
                }
        }
        for (size_t i = 0; i < sizeof(mkcases) / sizeof(mkcases[0]); i++) {
                const struct mkcase *c = &mkcases[i];
                time_t t;

                settz(c->tz);
                memset(&tm, 0, sizeof(tm));
                tm.tm_year = c->y - 1900;
                tm.tm_mon = c->mo - 1;
                tm.tm_mday = c->d;
                tm.tm_hour = c->h;
                tm.tm_min = c->mi;
                tm.tm_sec = c->s;
                tm.tm_isdst = c->isdst;
                t = mktime(&tm);
                fmt(out, sizeof(out), &tm);
                snprintf(buf, sizeof(buf), "TZ=%s mktime %04d-%02d-%02d "
                    "%02d:%02d:%02d isdst=%d: %lld %s", c->tz, c->y, c->mo,
                    c->d, c->h, c->mi, c->s, c->isdst, (long long)t, out);
                line(buf);
        }
        for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
                time_t t = (time_t)times[i];

                errno = 0;
                if (gmtime_r(&t, &tm) == NULL)
                        snprintf(out, sizeof(out), "NULL%s",
                            errno == EOVERFLOW ? " EOVERFLOW" : "");
                else
                        snprintf(out, sizeof(out), "%04d-%02d-%02d "
                            "%02d:%02d:%02d dst=%d yday=%d wday=%d",
                            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                            tm.tm_hour, tm.tm_min, tm.tm_sec, tm.tm_isdst,
                            tm.tm_yday, tm.tm_wday);
                snprintf(buf, sizeof(buf), "gmtime %lld: %s", times[i], out);
                line(buf);
        }
}

/* --- Belka's own: what the oracle's system may do otherwise. --- */

static long
utoff_of(time_t t)
{
        struct tm tm;

        if (localtime_r(&t, &tm) == NULL)
                return -999999;
        return tm.tm_gmtoff;
}

static int
copy(const char *from, const char *to)
{
        char buf[4096];
        FILE *in = fopen(from, "rb"), *out;
        size_t n;
        int ok = 1;

        if (in == NULL)
                return 0;
        if ((out = fopen(to, "wb")) == NULL) {
                fclose(in);
                return 0;
        }
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
                ok &= fwrite(buf, 1, n, out) == n;
        fclose(in);
        return fclose(out) == 0 && ok;
}

static void
own_checks(void)
{
        const time_t summer = 1719835200;       /* 2024-07-01 12:00 UT */
        char buf[64];
        struct tm tm;
        time_t t;

        /* Unset with no /etc/localtime, empty, unknown, escaping: UTC. */
        if (access("/etc/localtime", F_OK) != 0) {
                settz(NULL);
                CHECK(utoff_of(summer) == 0 && strcmp(tzname[0], "UTC") == 0);
        }
        settz("");
        CHECK(utoff_of(summer) == 0 && strcmp(tzname[0], "UTC") == 0);
        settz("Not/A_Zone");
        CHECK(utoff_of(summer) == 0 && strcmp(tzname[0], "UTC") == 0);
        settz("../tz/America_New_York");
        CHECK(utoff_of(summer) == 0);
        settz("America_New_York/../America_New_York");
        CHECK(utoff_of(summer) == 0);
        /* With ':', and by absolute path. */
        settz(":America_New_York");
        CHECK(utoff_of(summer) == -4 * 3600);
        settz("/p/tz/Asia_Kolkata");
        CHECK(utoff_of(summer) == 19800 && timezone == -19800);
        /* DST all year, through New Year's Eve and Day. */
        settz("EST5EDT4,0/0,J365/25");
        CHECK(utoff_of(summer) == -4 * 3600 &&
            utoff_of(1293840000) == -4 * 3600 &&
            utoff_of(1293840000 + 5 * 3600) == -4 * 3600 &&
            utoff_of(1293840000 - 5 * 3600) == -4 * 3600 &&
            strcmp(tzname[1], "EDT") == 0 && daylight == 1);
        /* TZ changed under localtime_r without tzset: seen. */
        setenv("TZ", "America_New_York", 1);
        CHECK(utoff_of(summer) == -4 * 3600);
        setenv("TZ", "Asia_Kolkata", 1);
        CHECK(utoff_of(summer) == 19800);

        /* A zone file replaced: tzset reads it again. */
        if (copy("/p/tz/America_New_York", "/tztest.zone")) {
                settz("/tztest.zone");
                CHECK(utoff_of(summer) == -4 * 3600 &&
                    strcmp(tzname[1], "EDT") == 0);
                CHECK(copy("/p/tz/Asia_Kolkata", "/tztest.new") &&
                    rename("/tztest.new", "/tztest.zone") == 0);
                tzset();
                CHECK(utoff_of(summer) == 19800 &&
                    strcmp(tzname[0], "IST") == 0);
                unlink("/tztest.zone");
        } else {
                CHECK(!"copy to /tztest.zone");
        }

        /* strftime's %Z and %z, and ctime_r. */
        settz("America_St_Johns");
        CHECK(localtime_r(&summer, &tm) != NULL &&
            strftime(buf, sizeof(buf), "%H:%M %Z %z", &tm) > 0 &&
            strcmp(buf, "09:30 NDT -0230") == 0);
        settz("America_New_York");
        t = 0;
        CHECK(ctime_r(&t, buf) != NULL &&
            strcmp(buf, "Wed Dec 31 19:00:00 1969\n") == 0);
        /* timegm: 2024-02-30 is March 1st, day 60 of a leap year. */
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = 124;
        tm.tm_mon = 1;
        tm.tm_mday = 30;
        CHECK(timegm(&tm) == 1709251200 && tm.tm_mon == 2 &&
            tm.tm_mday == 1 && tm.tm_yday == 60 && tm.tm_wday == 5);
        /* Every hour of 2024 in New York: local time and back. */
        for (t = 1704067200; t < 1735689600; t += 3600) {
                struct tm a, b;
                time_t back;

                if (localtime_r(&t, &a) == NULL) {
                        CHECK(!"localtime_r");
                        break;
                }
                b = a;
                if ((back = mktime(&b)) != t) {
                        printf("tztest: %lld round trip: %lld\n",
                            (long long)t, (long long)back);
                        failures++;
                        break;
                }
        }
}

int
main(int argc, char **argv)
{
        if (argc == 3 && strcmp(argv[1], "-p") == 0) {
                printing = 1;
                setenv("TZDIR", argv[2], 1);
                printf("/* Generated by tztest -p: see tztest.c. */\n"
                    "static const char *const expect[] = {\n");
                oracle_lines();
                printf("        NULL\n};\n");
                return 0;
        }
        setenv("TZDIR", "/p/tz", 1);
        oracle_lines();
        own_checks();
        printf("tztest: %d failures\n", failures);
        return failures;
}
