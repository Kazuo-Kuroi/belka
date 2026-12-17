/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-16
 * SPDX-License-Identifier: MIT
 */

/*
 * ukdm: Ukiyoe's display manager.
 *
 *      ukdm [-f] [-c config] [-i device ...]
 *
 * It starts the display driver (skld -S, on a socket only root may
 * use), connects to it, and shows a greeter (greet.c) on the keyboards
 * and mice it grabs (input.c). A login checked against /etc/passwd and
 * /etc/shadow starts the user's session: their ~/.session if it is
 * executable, else the configuration's session command (sh -c), as
 * them, in their home, in a session of its own, its output in
 * ~/.session-errors. ukdm's connection to the driver is handed to it
 * as descriptor 3, named by DSP_FD (libdisplay's dsp_open(NULL) takes
 * it), with the greeter's buffers freed and the input let go; so the
 * session's display server is the driver's one client, and no other
 * process can take the display.
 *
 * When the session's first process ends, the rest of its process group
 * is ended (SIGTERM, then SIGKILL), ukdm connects again, and the
 * greeter shows. If the driver ends, ukdm ends the session and starts
 * the driver again, no sooner than five seconds after the last start.
 *
 * SIGTERM, SIGINT or SIGHUP end the session and the driver, and ukdm.
 * Without -f it goes into the background and writes /var/run/ukdm.pid.
 * Logins, failed and not, go to syslog (LOG_AUTH), and with -f to
 * standard error as well; the driver's output goes to the log file the
 * configuration names.
 *
 * -i reads the named devices (FIFOs of evdev records) instead of
 * /dev/input, for the tests (usr/tests/dmtest.c).
 */

#define _DEFAULT_SOURCE

#include <sys/stat.h>
#include <sys/wait.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "ukdm.h"

#define CONFIG          "/etc/ukdm.conf"
#define PIDFILE         "/var/run/ukdm.pid"
#define SESSION_FD      3
#define NO_SESSION      126             /* the session's exit: none */

char *crypt(const char *, const char *);       /* libcompat's */

static struct {
        char    driver[256];
        char    socket[108];
        char    session[256];
        char    path[256];
        char    log[256];
} conf = {
        "/usr/sbin/skld -S", DSP_SOCKET, "",
        "/usr/bin:/bin:/usr/local/bin", "/var/log/ukdm.log",
};

static const char *prog = "ukdm";
static int foreground;
static volatile sig_atomic_t stopping;
static pid_t driver = -1;
static time_t driver_started;

static void
say(int pri, const char *fmt, ...)
{
        va_list ap;

        va_start(ap, fmt);
        vsyslog(pri, fmt, ap);
        va_end(ap);
        if (foreground) {
                va_start(ap, fmt);
                fprintf(stderr, "%s: ", prog);
                vfprintf(stderr, fmt, ap);
                fputc('\n', stderr);
                va_end(ap);
        }
}

static void
on_signal(int sig)
{
        (void)sig;
        stopping = 1;
}

static void
usage(void)
{
        fprintf(stderr, "usage: %s [-f] [-c config] [-i device ...]\n",
            prog);
        exit(2);
}

/* config: key = value lines, # comments. 0, or -1 (said). */
static int
read_config(const char *path, int must)
{
        static const struct {
                const char      *key;
                char            *val;
                size_t          size;
        } keys[] = {
                { "driver", conf.driver, sizeof(conf.driver) },
                { "socket", conf.socket, sizeof(conf.socket) },
                { "session", conf.session, sizeof(conf.session) },
                { "path", conf.path, sizeof(conf.path) },
                { "log", conf.log, sizeof(conf.log) },
        };
        char line[512];
        FILE *f = fopen(path, "r");
        int lineno = 0, bad = 0;

        if (f == NULL) {
                if (!must && errno == ENOENT)
                        return 0;
                fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
                return -1;
        }
        while (fgets(line, sizeof(line), f) != NULL) {
                char *k = line, *v, *e;
                size_t i;

                lineno++;
                line[strcspn(line, "\n#")] = '\0';
                while (isspace((unsigned char)*k))
                        k++;
                if (*k == '\0')
                        continue;
                if ((v = strchr(k, '=')) == NULL) {
                        fprintf(stderr, "%s: %s:%d: no '='\n", prog, path,
                            lineno);
                        bad = 1;
                        continue;
                }
                for (e = v; e > k && isspace((unsigned char)e[-1]); e--)
                        ;
                *e = '\0';
                for (v++; isspace((unsigned char)*v); v++)
                        ;
                for (e = v + strlen(v); e > v &&
                    isspace((unsigned char)e[-1]); e--)
                        ;
                *e = '\0';
                for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
                        if (strcmp(k, keys[i].key) == 0)
                                break;
                if (i == sizeof(keys) / sizeof(keys[0]) ||
                    strlen(v) >= keys[i].size) {
                        fprintf(stderr, "%s: %s:%d: %s %s\n", prog, path,
                            lineno, i == sizeof(keys) / sizeof(keys[0]) ?
                            "no such setting" : "too long:", k);
                        bad = 1;
                        continue;
                }
                strcpy(keys[i].val, v);
        }
        fclose(f);
        if (conf.driver[0] == '\0' || conf.socket[0] == '\0') {
                fprintf(stderr, "%s: %s: no driver or socket\n", prog, path);
                bad = 1;
        }
        return bad ? -1 : 0;
}

/* --- The driver. --- */

static void
start_driver(void)
{
        char cmd[sizeof(conf.driver)], *argv[34];
        int argc = 0, fd;
        time_t now = time(NULL);

        if (driver_started != 0 && now - driver_started < 5)
                sleep((unsigned int)(5 - (now - driver_started)));
        driver_started = time(NULL);
        strcpy(cmd, conf.driver);
        for (char *t = strtok(cmd, " \t"); t != NULL && argc < 31;
            t = strtok(NULL, " \t"))
                argv[argc++] = t;
        argv[argc++] = "-p";
        argv[argc++] = conf.socket;
        argv[argc] = NULL;
        if ((driver = fork()) < 0) {
                say(LOG_ERR, "the driver: %s", strerror(errno));
                return;
        }
        if (driver > 0)
                return;
        if (!foreground && (fd = open(conf.log, O_WRONLY | O_CREAT |
            O_APPEND, 0640)) >= 0) {
                dup2(fd, 1);
                dup2(fd, 2);
                if (fd > 2)
                        close(fd);
        }
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        execv(argv[0], argv);
        fprintf(stderr, "%s: %s: %s\n", prog, argv[0], strerror(errno));
        _exit(127);
}

static void
stop_driver(void)
{
        int st;

        if (driver <= 0)
                return;
        kill(driver, SIGTERM);
        for (int i = 0; i < 100; i++) {
                if (waitpid(driver, &st, WNOHANG) == driver) {
                        driver = -1;
                        return;
                }
                usleep(50000);
        }
        kill(driver, SIGKILL);
        (void)waitpid(driver, &st, 0);
        driver = -1;
}

/* Whether the driver has ended (and was reaped). */
static int
driver_gone(void)
{
        int st;

        if (driver > 0 && waitpid(driver, &st, WNOHANG) == driver) {
                say(LOG_ERR, "the driver ended (%s %d)", WIFEXITED(st) ?
                    "status" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) :
                    WTERMSIG(st));
                driver = -1;
        }
        return driver <= 0;
}

/* Connected to the driver, starting it if need be; NULL if stopping. */
static struct dsp *
connect_driver(void)
{
        for (;;) {
                if (stopping)
                        return NULL;
                if (driver_gone())
                        start_driver();
                for (int i = 0; i < 100 && !stopping; i++) {
                        struct dsp *d = dsp_open(conf.socket);

                        if (d != NULL)
                                return d;
                        if (driver_gone())
                                break;
                        usleep(100000);
                }
                /* Not answering, or held: started again. */
                if (!driver_gone()) {
                        say(LOG_ERR, "the driver does not answer; "
                            "starting it again");
                        stop_driver();
                }
        }
}

/* --- Logins. --- */

struct user {
        uid_t   uid;
        gid_t   gid;
        char    name[UKDM_LOGINMAX + 1];
        char    home[256];
        char    shell[256];
};

/* The login checked: 0 and *u, or a reason for the greeter. */
static const char *
check_login(const char *name, const char *pass, struct user *u)
{
        static const char dummy[] = "$sha1$24680$ukdmdumy$"
            "AAAAAAAAAAAAAAAAAAAAAAAAAAAA";
        struct passwd *pw = getpwnam(name);
        struct spwd *sp = pw != NULL ? getspnam(name) : NULL;
        const char *hash = sp != NULL ? sp->sp_pwdp :
            pw != NULL ? pw->pw_passwd : dummy;
        const char *got;
        long today = (long)(time(NULL) / 86400);
        int ok;

        if (hash[0] == '\0')                    /* no password */
                ok = pass[0] == '\0';
        else
                ok = (got = crypt(pass, hash)) != NULL &&
                    strcmp(got, hash) == 0 && hash[0] != '*' &&
                    hash[0] != '!' && hash != dummy;
        if (!ok || pw == NULL)
                return "Login incorrect";
        if (sp != NULL && sp->sp_expire > 0 && today >= sp->sp_expire)
                return "The account has expired";
        if (sp != NULL && (sp->sp_lstchg == 0 || (sp->sp_max > 0 &&
            sp->sp_lstchg > 0 && today > sp->sp_lstchg + sp->sp_max)))
                return "Change the password on a terminal first";
        u->uid = pw->pw_uid;
        u->gid = pw->pw_gid;
        snprintf(u->name, sizeof(u->name), "%s", pw->pw_name);
        snprintf(u->home, sizeof(u->home), "%s", pw->pw_dir);
        snprintf(u->shell, sizeof(u->shell), "%s", pw->pw_shell[0] != '\0' ?
            pw->pw_shell : "/bin/sh");
        return NULL;
}

/* --- Sessions. --- */

/* In the session's child: never returns. */
static void
run_session(const struct user *u, int dfd)
{
        char home[300], user[64], logname[64], shell[300], path[300],
            fdenv[32], file[300];
        char *env[] = { home, user, logname, shell, path, fdenv, NULL };
        int fd;

        setsid();
        if (dfd != SESSION_FD) {
                if (dup2(dfd, SESSION_FD) < 0)
                        _exit(1);
                close(dfd);
        } else {
                (void)fcntl(SESSION_FD, F_SETFD, 0);
        }
        if ((fd = open("/dev/null", O_RDWR)) >= 0) {
                dup2(fd, 0);
                dup2(fd, 1);
                dup2(fd, 2);
                if (fd > 2)
                        close(fd);
        }
        for (int i = SESSION_FD + 1; i < 64; i++)
                close(i);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        if (initgroups(u->name, u->gid) != 0 || setgid(u->gid) != 0 ||
            setuid(u->uid) != 0 || (u->uid != 0 && setuid(0) == 0))
                _exit(1);
        if (chdir(u->home) != 0)
                (void)chdir("/");
        snprintf(file, sizeof(file), "%s/.session-errors", u->home);
        if ((fd = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
            0600)) >= 0) {
                dup2(fd, 1);
                dup2(fd, 2);
                close(fd);
        }
        snprintf(home, sizeof(home), "HOME=%s", u->home);
        snprintf(user, sizeof(user), "USER=%s", u->name);
        snprintf(logname, sizeof(logname), "LOGNAME=%s", u->name);
        snprintf(shell, sizeof(shell), "SHELL=%s", u->shell);
        snprintf(path, sizeof(path), "PATH=%s", conf.path);
        snprintf(fdenv, sizeof(fdenv), "%s=%d", DSP_FD_ENV, SESSION_FD);
        snprintf(file, sizeof(file), "%s/.session", u->home);
        if (access(file, X_OK) == 0) {
                execle(file, ".session", (char *)NULL, env);
                /* The kernel runs ELF only: a script goes to the shell. */
                if (errno == ENOEXEC)
                        execle("/bin/sh", "sh", file, (char *)NULL, env);
                fprintf(stderr, "%s: %s: %s\n", prog, file, strerror(errno));
        } else if (conf.session[0] != '\0') {
                execle("/bin/sh", "sh", "-c", conf.session, (char *)NULL,
                    env);
                fprintf(stderr, "%s: /bin/sh: %s\n", prog, strerror(errno));
        } else {
                fprintf(stderr, "%s: no session: make ~/.session, or set "
                    "the session in %s\n", prog, CONFIG);
        }
        _exit(NO_SESSION);
}

static void
end_group(pid_t pg)
{
        if (kill(-pg, SIGTERM) != 0)
                return;
        for (int i = 0; i < 20; i++) {
                usleep(50000);
                if (kill(-pg, 0) != 0)
                        return;
        }
        (void)kill(-pg, SIGKILL);
}

/*
 * The session of u, the display connection handed to it: 0 when it
 * has ended, NO_SESSION if it had none to run.
 */
static int
session(const struct user *u, struct dsp *d)
{
        pid_t pid;
        int st = 0;

        if ((pid = fork()) < 0) {
                say(LOG_ERR, "a session: %s", strerror(errno));
                dsp_close(d);
                return -1;
        }
        if (pid == 0)
                run_session(u, dsp_fd(d));
        dsp_close(d);                   /* the session's now */
        say(LOG_INFO, "session for %s started", u->name);
        for (;;) {
                pid_t w = waitpid(-1, &st, 0);

                if (w == pid)
                        break;
                if (w == driver) {
                        say(LOG_ERR, "the driver ended in %s's session",
                            u->name);
                        driver = -1;
                        end_group(pid);
                        (void)waitpid(pid, &st, 0);
                        break;
                }
                if (w < 0 && errno == EINTR && stopping) {
                        end_group(pid);
                        (void)waitpid(pid, &st, 0);
                        break;
                }
                if (w < 0 && errno != EINTR)
                        break;
        }
        end_group(pid);
        say(LOG_INFO, "session for %s ended (%s %d)", u->name,
            WIFEXITED(st) ? "status" : "signal", WIFEXITED(st) ?
            WEXITSTATUS(st) : WTERMSIG(st));
        return WIFEXITED(st) && WEXITSTATUS(st) == NO_SESSION ? NO_SESSION :
            0;
}

/* --- The greeter's loop. --- */

/*
 * The greeter on d until a login is checked (1, *u), or the connection
 * is lost (0), or ukdm is to stop (-1). d is closed unless 1.
 */
static int
greet(struct dsp *d, struct input *in, const char *note, struct user *u)
{
        struct greeter g;
        char host[64] = "Belka";
        time_t scanned = 0;

        (void)gethostname(host, sizeof(host) - 1);
        if (greet_open(&g, d, host) != 0) {
                say(LOG_ERR, "the greeter: %s", strerror(errno));
                dsp_close(d);
                sleep(1);
                return 0;
        }
        if (note != NULL)
                greet_message(&g, note);
        for (;;) {
                struct pollfd p[INPUT_MAX + 1];
                struct key keys[64];
                int n;

                if (stopping) {
                        greet_close(&g);
                        dsp_close(d);
                        return -1;
                }
                if (time(NULL) - scanned >= 2) {
                        input_scan(in);
                        scanned = time(NULL);
                }
                if (greet_draw(&g) != 0 || driver_gone())
                        break;
                p[0].fd = dsp_fd(d);
                p[0].events = POLLIN;
                for (int i = 0; i < in->n; i++) {
                        p[i + 1].fd = in->fd[i];
                        p[i + 1].events = POLLIN;
                }
                n = in->n;
                if (poll(p, (nfds_t)n + 1, 1000) < 0) {
                        if (errno == EINTR)
                                continue;
                        break;
                }
                if (p[0].revents != 0 && greet_events(&g) != 0)
                        break;
                /* From the last, as a device gone moves the last down. */
                for (int i = n - 1; i >= 0; i--) {
                        int nk;

                        if (p[i + 1].revents == 0)
                                continue;
                        nk = input_read(in, i, keys, 64);
                        for (int k = 0; k < nk; k++) {
                                const char *why;

                                if (!greet_key(&g, &keys[k]))
                                        continue;
                                why = check_login(g.login, g.pass, u);
                                if (why == NULL) {
                                        say(LOG_NOTICE, "login: %s", u->name);
                                        greet_close(&g);
                                        return 1;
                                }
                                say(LOG_NOTICE, "login failed: %s (%s)",
                                    g.login, why);
                                greet_clear(&g, 0);
                                greet_message(&g, why);
                                sleep(1);
                                break;
                        }
                }
                greet_pointer(&g, in->dx, in->dy, in->click);
                in->dx = in->dy = in->click = 0;
        }
        say(LOG_ERR, "the connection to the driver was lost");
        g.d = NULL;
        dsp_close(d);
        return 0;
}

int
main(int argc, char **argv)
{
        const char *config = CONFIG, *only[INPUT_MAX + 1] = { NULL };
        const char *note = NULL;
        struct sigaction sa;
        struct input in;
        int c, nonly = 0, given = 0;
        FILE *pf;

        while ((c = getopt(argc, argv, "c:fi:")) != -1) {
                switch (c) {
                case 'c':
                        config = optarg;
                        given = 1;
                        break;
                case 'f':
                        foreground = 1;
                        break;
                case 'i':
                        if (nonly == INPUT_MAX)
                                usage();
                        only[nonly++] = optarg;
                        break;
                default:
                        usage();
                }
        }
        if (optind != argc)
                usage();
        if (getuid() != 0) {
                fprintf(stderr, "%s: only root may run it\n", prog);
                return 1;
        }
        if (read_config(config, given) != 0)
                return 1;
        openlog(prog, LOG_PID, LOG_AUTH);
        if (!foreground) {
                pid_t pid = fork();
                int fd;

                if (pid < 0) {
                        perror(prog);
                        return 1;
                }
                if (pid > 0)
                        return 0;
                setsid();
                if ((fd = open("/dev/null", O_RDWR)) >= 0) {
                        dup2(fd, 0);
                        dup2(fd, 1);
                        dup2(fd, 2);
                        if (fd > 2)
                                close(fd);
                }
                if ((pf = fopen(PIDFILE, "w")) != NULL) {
                        fprintf(pf, "%d\n", (int)getpid());
                        fclose(pf);
                }
        }
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGHUP, &sa, NULL);
        signal(SIGPIPE, SIG_IGN);
        input_init(&in, nonly > 0 ? only : NULL);
        say(LOG_INFO, "starting %s", conf.driver);
        while (!stopping) {
                struct user u;
                struct dsp *d = connect_driver();
                int r;

                if (d == NULL)
                        break;
                r = greet(d, &in, note, &u);
                note = NULL;
                if (r < 0)
                        break;
                if (r == 0)
                        continue;
                input_release(&in);
                if (session(&u, d) == NO_SESSION)
                        note = "No session to start";
                memset(&u, 0, sizeof(u));
        }
        input_release(&in);
        stop_driver();
        if (!foreground)
                (void)unlink(PIDFILE);
        say(LOG_INFO, "stopped");
        return 0;
}
