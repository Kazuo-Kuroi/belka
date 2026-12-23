/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * w and uptime: how long the system has been up, how many users are
 * logged in, and the load averages; and, as w, each user's terminal,
 * login time, idle time and what they are running.
 *
 *   uptime
 *   w [-h] [user]
 *
 * The time up is CLOCK_MONOTONIC's, which counts from boot; the users
 * are utmpx's USER_PROCESS entries; the load averages getloadavg's. A
 * terminal's idle time is the time since it was last read from (its
 * access time); what is running there is the newest process that has
 * it as its controlling terminal, from /proc.
 */

#define _DEFAULT_SOURCE         /* getloadavg */

#include <sys/ioctl.h>
#include <sys/procfs.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <utmpx.h>

#define PINFO   "/proc/pinfo"

static void
usage(int uptime)
{
        fprintf(stderr, uptime ? "usage: uptime\n" : "usage: w [-h] [user]\n");
        exit(2);
}

/* "  up 3 days,  2:14," and the rest of uptime's line. */
static void
summary(time_t now)
{
        struct timespec up;
        struct utmpx *ut;
        double load[3];
        char clock[16];
        long secs, days, hours, mins;
        int users = 0, n;

        strftime(clock, sizeof(clock), "%H:%M", localtime(&now));
        printf("%6s  up", clock);
        if (clock_gettime(CLOCK_MONOTONIC, &up) == 0) {
                secs = (long)up.tv_sec;
                days = secs / 86400;
                hours = secs / 3600 % 24;
                mins = secs / 60 % 60;
                if (days > 0)
                        printf(" %ld day%s,", days, days == 1 ? "" : "s");
                if (hours > 0)
                        printf(" %2ld:%02ld,", hours, mins);
                else if (days == 0 || mins > 0)
                        printf(" %ld min%s,", mins, mins == 1 ? "" : "s");
        }
        setutxent();
        while ((ut = getutxent()) != NULL)
                if (ut->ut_type == USER_PROCESS)
                        users++;
        endutxent();
        printf(" %d user%s,", users, users == 1 ? "" : "s");
        if ((n = getloadavg(load, 3)) == 3)
                printf(" load average: %.2f, %.2f, %.2f", load[0], load[1],
                    load[2]);
        printf("\n");
}

/* An interval as w shows it: seconds, minutes:seconds, hours:minutes. */
static void
interval(char *buf, size_t size, long secs)
{
        if (secs < 60)
                snprintf(buf, size, "%lds", secs < 0 ? 0 : secs);
        else if (secs < 3600)
                snprintf(buf, size, "%ld:%02ld", secs / 60, secs % 60);
        else if (secs < 86400)
                snprintf(buf, size, "%ld:%02ldm", secs / 3600,
                    secs / 60 % 60);
        else
                snprintf(buf, size, "%lddays", secs / 86400);
}

/* What runs on the terminal dev: the newest process there, not us. */
static void
doing(dev_t dev, char *buf, size_t size)
{
        DIR *dir;
        struct dirent *de;
        int64_t newest[2] = { -1, 0 };
        pid_t me = getpid();

        snprintf(buf, size, "-");
        if ((dir = opendir(PINFO)) == NULL)
                return;
        while ((de = readdir(dir)) != NULL) {
                char path[sizeof(PINFO) + 1 + sizeof(de->d_name)];
                struct prpsinfo ps;
                int fd;

                if (de->d_name[0] < '0' || de->d_name[0] > '9')
                        continue;
                snprintf(path, sizeof(path), PINFO "/%s", de->d_name);
                if ((fd = open(path, O_RDONLY)) < 0)
                        continue;
                if (ioctl(fd, PIOCPSINFO, &ps) != 0) {
                        close(fd);
                        continue;
                }
                close(fd);
                if (ps.pr_zomb || ps.pr_ttydev != (uint64_t)dev ||
                    ps.pr_pid == me)
                        continue;
                if (ps.pr_start[0] > newest[0] || (ps.pr_start[0] ==
                    newest[0] && ps.pr_start[1] > newest[1])) {
                        newest[0] = ps.pr_start[0];
                        newest[1] = ps.pr_start[1];
                        snprintf(buf, size, "%s", ps.pr_psargs[0] != '\0' ?
                            ps.pr_psargs : ps.pr_fname);
                }
        }
        closedir(dir);
}

static void
users(time_t now, const char *who, int header)
{
        struct utmpx *ut;

        if (header)
                printf("%-8s %-8s %-16s %-7s %6s  %s\n", "USER", "TTY",
                    "FROM", "LOGIN@", "IDLE", "WHAT");
        setutxent();
        while ((ut = getutxent()) != NULL) {
                char name[sizeof(ut->ut_user) + 1];
                char line[sizeof(ut->ut_line) + 1];
                char host[sizeof(ut->ut_host) + 1];
                char tty[sizeof(line) + 8], at[16], idle[32], what[80];
                struct stat st;
                time_t login;

                if (ut->ut_type != USER_PROCESS)
                        continue;
                snprintf(name, sizeof(name), "%.*s", (int)sizeof(ut->ut_user),
                    ut->ut_user);
                snprintf(line, sizeof(line), "%.*s", (int)sizeof(ut->ut_line),
                    ut->ut_line);
                snprintf(host, sizeof(host), "%.*s", (int)sizeof(ut->ut_host),
                    ut->ut_host);
                if (who != NULL && strcmp(who, name) != 0)
                        continue;
                login = (time_t)ut->ut_tv.tv_sec;
                if (now - login < 86400)
                        strftime(at, sizeof(at), "%H:%M", localtime(&login));
                else if (now - login < 7 * 86400)
                        strftime(at, sizeof(at), "%a%H", localtime(&login));
                else
                        strftime(at, sizeof(at), "%d%b%y", localtime(&login));
                snprintf(tty, sizeof(tty), "/dev/%s", line);
                if (stat(tty, &st) == 0) {
                        interval(idle, sizeof(idle), (long)(now - st.st_atime));
                        doing(st.st_rdev, what, sizeof(what));
                } else {
                        snprintf(idle, sizeof(idle), "?");
                        snprintf(what, sizeof(what), "-");
                }
                printf("%-8s %-8s %-16s %-7s %6s  %s\n", name, line,
                    host[0] != '\0' ? host : "-", at, idle, what);
        }
        endutxent();
}

int
main(int argc, char **argv)
{
        const char *base = strrchr(argv[0], '/');
        int uptime, header = 1, c;
        time_t now = time(NULL);

        base = base != NULL ? base + 1 : argv[0];
        uptime = strcmp(base, "uptime") == 0;
        while ((c = getopt(argc, argv, uptime ? "" : "h")) != -1) {
                switch (c) {
                case 'h':
                        header = 0;
                        break;
                default:
                        usage(uptime);
                }
        }
        if (uptime) {
                if (optind != argc)
                        usage(1);
                summary(now);
                return 0;
        }
        if (argc - optind > 1)
                usage(0);
        if (header)
                summary(now);
        users(now, optind < argc ? argv[optind] : NULL, header);
        return 0;
}
