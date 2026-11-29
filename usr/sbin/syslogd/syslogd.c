/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * syslogd [-d] [-f config]: the system's message logger, as System V
 * has it, over the STREAMS log driver. It opens /dev/log, registers as
 * the console logger (I_CONSLOG), and reads each message with getmsg:
 * a log_ctl, whose priority (facility and level) and time it takes,
 * and the text. Each is written, as "Mon dd hh:mm:ss host text", to
 * every action of each line of /etc/syslog.conf whose selector takes
 * it:
 *
 *   selector[;selector...]   action
 *
 * A selector is facility[,facility...].level: * for every facility,
 * and a level that takes it and everything graver, * for every level,
 * or none to take the facility out of the line. An action is a file
 * (a /path, appended to; /dev/console among them), a list of users
 * (name[,name...]) whose terminals are written to if they are logged
 * in, or * for every logged-in user. The kernel's own messages come
 * as facility kern, with "kernel: " before them.
 *
 * A message the same as the last for a file is counted rather than
 * written, and "last message repeated N times" is written before the
 * next one. SIGHUP rereads the configuration and reopens the files;
 * SIGTERM ends it. -d stays in the foreground and says what it does.
 */

#define _XOPEN_SOURCE 600

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/strlog.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stropts.h>
#include <time.h>
#include <unistd.h>
#include <utmpx.h>

#define LOG_DEV         "/dev/log"
#define CONF_PATH       "/etc/syslog.conf"
#define PID_PATH        "/var/run/syslogd.pid"

#define NFAC            24              /* facilities: pri >> 3 */
#define NLEVEL          8
#define LEVEL_NONE      (-1)
#define LINE_MAX_       1024
#define NUSERS          8

enum { A_FILE, A_USERS, A_WALL };

struct action {
        struct action   *a_next;
        int             a_type;
        signed char     a_level[NFAC];  /* the least grave taken, or none */
        char            *a_path;        /* A_FILE */
        int             a_fd;
        int             a_tty;          /* the file is a terminal */
        char            *a_users[NUSERS];       /* A_USERS */
        int             a_nusers;
        char            a_last[LINE_MAX_];      /* for "repeated" */
        int             a_repeats;
        time_t          a_lasttime;
};

static const char *const facnames[] = {
        "kern", "user", "mail", "daemon", "auth", "syslog", "lpr", "news",
        "uucp", "cron", "authpriv", "ftp", NULL, NULL, NULL, NULL,
        "local0", "local1", "local2", "local3", "local4", "local5",
        "local6", "local7",
};
static const char *const levelnames[NLEVEL] = {
        "emerg", "alert", "crit", "err", "warning", "notice", "info", "debug",
};

static const char *prog = "syslogd";
static const char *conf_path = CONF_PATH;
static int debug;
static struct action *actions;
static char host[256];
static volatile sig_atomic_t got_hup, got_term;

static void
dprint(const char *fmt, ...)
{
        va_list ap;

        if (!debug)
                return;
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
}

static void
die(const char *what)
{
        fprintf(stderr, "%s: %s: %s\n", prog, what, strerror(errno));
        exit(1);
}

static int
lookup(const char *name, const char *const *names, int n)
{
        for (int i = 0; i < n; i++)
                if (names[i] != NULL && strcmp(names[i], name) == 0)
                        return i;
        return -1;
}

static char *
xstrdup(const char *s)
{
        char *d = strdup(s);

        if (d == NULL)
                die("memory");
        return d;
}

/* One selector (facilities.level) into a; 0, or -1 if it is wrong. */
static int
parse_selector(struct action *a, char *sel)
{
        char *dot = strrchr(sel, '.'), *fac, *next;
        int level;

        if (dot == NULL)
                return -1;
        *dot = '\0';
        if (strcmp(dot + 1, "*") == 0)
                level = NLEVEL - 1;
        else if (strcmp(dot + 1, "none") == 0)
                level = LEVEL_NONE;
        else if ((level = lookup(dot + 1, levelnames, NLEVEL)) < 0)
                return -1;
        for (fac = sel; fac != NULL; fac = next) {
                int f;

                if ((next = strchr(fac, ',')) != NULL)
                        *next++ = '\0';
                if (strcmp(fac, "*") == 0) {
                        /* Later selectors on the line override it. */
                        for (f = 0; f < NFAC; f++)
                                a->a_level[f] = (signed char)level;
                        continue;
                }
                if ((f = lookup(fac, facnames, NFAC)) < 0)
                        return -1;
                a->a_level[f] = (signed char)level;
        }
        return 0;
}

static void
open_action(struct action *a)
{
        if (a->a_type != A_FILE)
                return;
        a->a_fd = open(a->a_path, O_WRONLY | O_APPEND | O_CREAT | O_NOCTTY,
            0644);
        if (a->a_fd < 0) {
                fprintf(stderr, "%s: %s: %s\n", prog, a->a_path,
                    strerror(errno));
                return;
        }
        (void)fcntl(a->a_fd, F_SETFD, FD_CLOEXEC);
        a->a_tty = isatty(a->a_fd);
}

/* A line of the configuration; NULL for a comment or a blank line. */
static struct action *
parse_line(char *line, int lineno)
{
        char *p = line, *sels, *act, *sel, *next;
        struct action *a;

        while (isspace((unsigned char)*p))
                p++;
        if (*p == '\0' || *p == '#')
                return NULL;
        sels = p;
        while (*p != '\0' && !isspace((unsigned char)*p))
                p++;
        if (*p == '\0') {
                fprintf(stderr, "%s: %s:%d: no action\n", prog, conf_path,
                    lineno);
                return NULL;
        }
        *p++ = '\0';
        while (isspace((unsigned char)*p))
                p++;
        act = p;
        for (p = act + strlen(act); p > act && isspace((unsigned char)p[-1]);)
                *--p = '\0';

        if ((a = calloc(1, sizeof(*a))) == NULL)
                die("memory");
        a->a_fd = -1;
        for (int f = 0; f < NFAC; f++)
                a->a_level[f] = LEVEL_NONE;
        for (sel = sels; sel != NULL; sel = next) {
                if ((next = strchr(sel, ';')) != NULL)
                        *next++ = '\0';
                if (*sel != '\0' && parse_selector(a, sel) != 0) {
                        fprintf(stderr, "%s: %s:%d: a selector it does not "
                            "know\n", prog, conf_path, lineno);
                        free(a);
                        return NULL;
                }
        }
        if (act[0] == '/') {
                a->a_type = A_FILE;
                a->a_path = xstrdup(act);
        } else if (strcmp(act, "*") == 0) {
                a->a_type = A_WALL;
        } else if (act[0] == '@') {
                fprintf(stderr, "%s: %s:%d: no remote logging; line left "
                    "out\n", prog, conf_path, lineno);
                free(a);
                return NULL;
        } else {
                a->a_type = A_USERS;
                for (char *u = strtok(act, ","); u != NULL &&
                    a->a_nusers < NUSERS; u = strtok(NULL, ","))
                        a->a_users[a->a_nusers++] = xstrdup(u);
        }
        return a;
}

static void
free_actions(void)
{
        while (actions != NULL) {
                struct action *a = actions;

                actions = a->a_next;
                if (a->a_fd >= 0)
                        close(a->a_fd);
                free(a->a_path);
                for (int i = 0; i < a->a_nusers; i++)
                        free(a->a_users[i]);
                free(a);
        }
}

static void
read_conf(void)
{
        char line[LINE_MAX_];
        struct action **tail = &actions;
        FILE *fp;
        int lineno = 0;

        free_actions();
        if ((fp = fopen(conf_path, "r")) == NULL) {
                /* None: the console takes errors, as a last resort. */
                char deflt[] = "*.err;kern.none /dev/console";

                fprintf(stderr, "%s: %s: %s\n", prog, conf_path,
                    strerror(errno));
                *tail = parse_line(deflt, 0);
        } else {
                while (fgets(line, sizeof(line), fp) != NULL) {
                        struct action *a;

                        lineno++;
                        line[strcspn(line, "\n")] = '\0';
                        if ((a = parse_line(line, lineno)) != NULL) {
                                *tail = a;
                                tail = &a->a_next;
                        }
                }
                fclose(fp);
        }
        for (struct action *a = actions; a != NULL; a = a->a_next) {
                open_action(a);
                dprint("action %s, levels", a->a_type == A_FILE ? a->a_path :
                    a->a_type == A_WALL ? "*" : a->a_users[0]);
                for (int f = 0; f < NFAC; f++)
                        dprint(" %d", a->a_level[f]);
                dprint("\n");
        }
}

/* Write what to the terminal of each user a takes (all, for *). */
static void
write_users(const struct action *a, const char *msg, size_t len)
{
        struct utmpx *ut;

        setutxent();
        while ((ut = getutxent()) != NULL) {
                char tty[sizeof(ut->ut_line) + 8];
                char user[sizeof(ut->ut_user) + 1];
                int fd, take = a->a_type == A_WALL;

                if (ut->ut_type != USER_PROCESS || ut->ut_line[0] == '\0')
                        continue;
                memcpy(user, ut->ut_user, sizeof(ut->ut_user));
                user[sizeof(ut->ut_user)] = '\0';
                for (int i = 0; !take && i < a->a_nusers; i++)
                        take = strcmp(a->a_users[i], user) == 0;
                if (!take)
                        continue;
                snprintf(tty, sizeof(tty), "/dev/%.*s",
                    (int)sizeof(ut->ut_line), ut->ut_line);
                /* Not waiting for a terminal that is stopped. */
                if ((fd = open(tty, O_WRONLY | O_NOCTTY | O_NONBLOCK)) < 0)
                        continue;
                (void)write(fd, "\r\n", 2);
                (void)write(fd, msg, len);
                (void)write(fd, "\r\n", 2);
                close(fd);
        }
        endutxent();
}

static void
write_file(struct action *a, const char *line, size_t len)
{
        if (a->a_fd < 0)
                return;
        if (a->a_tty) {
                (void)write(a->a_fd, line, len);
                (void)write(a->a_fd, "\r\n", 2);
        } else {
                char buf[LINE_MAX_ + 2];

                if (len > LINE_MAX_)
                        len = LINE_MAX_;
                memcpy(buf, line, len);
                buf[len] = '\n';
                (void)write(a->a_fd, buf, len + 1);
        }
}

/* The repeats a file has been holding back, said. */
static void
flush_repeats(struct action *a, const char *stamp)
{
        char buf[128];
        int n;

        if (a->a_repeats == 0)
                return;
        n = snprintf(buf, sizeof(buf), "%s %s last message repeated %d "
            "time%s", stamp, host, a->a_repeats, a->a_repeats > 1 ? "s" : "");
        a->a_repeats = 0;
        if (n > 0)
                write_file(a, buf, (size_t)n);
}

static void
log_message(int pri, time_t when, const char *text)
{
        int fac = (pri >> 3) & 0x7f, level = pri & 7;
        char stamp[32], line[LINE_MAX_];
        struct tm tm;
        int n;

        if (fac >= NFAC)
                fac = 1;                /* user */
        localtime_r(&when, &tm);
        strftime(stamp, sizeof(stamp), "%b %e %H:%M:%S", &tm);
        n = snprintf(line, sizeof(line), "%s %s %s%s", stamp, host,
            fac == 0 ? "kernel: " : "", text);
        if (n < 0)
                return;
        if ((size_t)n >= sizeof(line))
                n = sizeof(line) - 1;
        dprint("pri %d (%s.%s): %s\n", pri, facnames[fac] != NULL ?
            facnames[fac] : "?", levelnames[level], line);
        for (struct action *a = actions; a != NULL; a = a->a_next) {
                if (a->a_level[fac] == LEVEL_NONE || level > a->a_level[fac])
                        continue;
                if (a->a_type != A_FILE) {
                        write_users(a, line, (size_t)n);
                        continue;
                }
                /* The text after the stamp: the same message again? */
                if (strcmp(a->a_last, line + strlen(stamp)) == 0 &&
                    when - a->a_lasttime < 600) {
                        a->a_repeats++;
                        continue;
                }
                flush_repeats(a, stamp);
                snprintf(a->a_last, sizeof(a->a_last), "%s",
                    line + strlen(stamp));
                a->a_lasttime = when;
                write_file(a, line, (size_t)n);
        }
}

static void
on_hup(int sig)
{
        (void)sig;
        got_hup = 1;
}

static void
on_term(int sig)
{
        (void)sig;
        got_term = 1;
}

static void
write_pid(void)
{
        FILE *fp = fopen(PID_PATH, "w");

        if (fp != NULL) {
                fprintf(fp, "%ld\n", (long)getpid());
                fclose(fp);
        }
}

int
main(int argc, char **argv)
{
        struct strioctl sio = { I_CONSLOG, 0, 0, NULL };
        struct sigaction sa;
        struct log_ctl lc;
        char text[LOGMSGSZ + 1];
        struct strbuf ctl = { sizeof(lc), 0, (char *)&lc };
        struct strbuf data = { LOGMSGSZ, 0, text };
        int c, fd;

        while ((c = getopt(argc, argv, "df:")) != -1) {
                switch (c) {
                case 'd':
                        debug = 1;
                        break;
                case 'f':
                        conf_path = optarg;
                        break;
                default:
                        fprintf(stderr, "usage: %s [-d] [-f config]\n", prog);
                        return 2;
                }
        }
        if (gethostname(host, sizeof(host)) != 0)
                strcpy(host, "localhost");
        host[strcspn(host, ".")] = '\0';

        if ((fd = open(LOG_DEV, O_RDWR)) < 0)
                die(LOG_DEV);
        if (ioctl(fd, I_STR, &sio) < 0)
                die("I_CONSLOG (is another syslogd running?)");
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_hup;
        sigaction(SIGHUP, &sa, NULL);
        sa.sa_handler = on_term;
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        sa.sa_handler = SIG_IGN;
        sigaction(SIGPIPE, &sa, NULL);

        read_conf();
        if (!debug) {
                pid_t pid = fork();
                int null;

                if (pid < 0)
                        die("fork");
                if (pid > 0)
                        _exit(0);
                (void)setsid();
                if ((null = open("/dev/null", O_RDWR)) >= 0) {
                        dup2(null, 0);
                        dup2(null, 1);
                        dup2(null, 2);
                        if (null > 2)
                                close(null);
                }
                (void)chdir("/");
        }
        write_pid();

        while (!got_term) {
                int flags = 0;

                if (got_hup) {
                        got_hup = 0;
                        dprint("rereading %s\n", conf_path);
                        read_conf();
                }
                ctl.len = data.len = 0;
                if (getmsg(fd, &ctl, &data, &flags) < 0) {
                        if (errno == EINTR)
                                continue;
                        die("getmsg");
                }
                if (ctl.len < (int)sizeof(lc))
                        continue;
                text[data.len > 0 ? data.len : 0] = '\0';
                text[strcspn(text, "\n")] = '\0';
                log_message(lc.pri, (time_t)lc.ttime, text);
        }
        free_actions();
        unlink(PID_PATH);
        return 0;
}
