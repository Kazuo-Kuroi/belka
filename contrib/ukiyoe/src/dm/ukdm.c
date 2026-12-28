/* SPDX-License-Identifier: MIT */
/*
 * ukdm.c - ukdm, Ukiyo-e's display manager.
 *
 *   ukdm [-f] [-c config] [-i device ...]
 *   ukdm [-c config] -n
 *   ukdm [-c config] -p
 *
 * It connects to the display (on Belka, starting its driver, skld; on
 * Linux, opening the GPU on its own VT) and shows a greeter (ukdm_greet.c)
 * on the keyboards and mice it grabs (ukdm_input.c). A login, checked by
 * auth_check (/etc/shadow, or PAM), starts the user's session: their
 * ~/.session if it is executable, else the configuration's session command
 * (sh -c, by default "exec ukiyoe"), as them, in their home, in a session
 * of its own, its output in ~/.session-errors, with XDG_RUNTIME_DIR. The
 * display is handed over as the platform does it: on Belka ukdm's driver
 * connection becomes descriptor 3 (DSP_FD); on Linux ukdm lets the GPU go,
 * and the session's server takes it (through logind when PAM opened a
 * session for it).
 *
 * When the session's first process ends, the rest of its process group
 * is ended (SIGTERM, then SIGKILL), ukdm connects again, and the greeter
 * shows. If the display's driver ends, ukdm ends the session and starts
 * it again.
 *
 * SIGTERM, SIGINT or SIGHUP end the session and ukdm. Without -f it goes
 * into the background and writes its pid file. Logins, failed and not, go
 * to syslog (LOG_AUTH), and with -f to standard error as well.
 *
 * -i reads the named devices (FIFOs of evdev records) instead of
 * /dev/input, for tests. -n checks the configuration and -p shows the
 * display ukdm would use; neither needs root.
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
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "ukdm.h"

/* Set by the build: ${sysconfdir}/ukdm.conf and ${localstatedir}/run. */
#ifndef UKDM_CONFIG
#define UKDM_CONFIG     "/etc/ukdm.conf"
#endif
#ifndef UKDM_PIDFILE
#define UKDM_PIDFILE    "/var/run/ukdm.pid"
#endif
#define NO_SESSION      126             /* the session's exit: none */
#define ENV_MAX         64

static struct {
    char    session[256];
    char    path[256];
    char    runtime[200];
} conf = {
    "exec ukiyoe", "/usr/bin:/bin:/usr/local/bin", "",
};

const char *prog = "ukdm";
int foreground;
volatile sig_atomic_t stopping;

void say(int pri, const char *fmt, ...)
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

static void on_signal(int sig)
{
    (void)sig;
    stopping = 1;
}

/* SIGALRM wakes the session's wait, to hand over devices that came. */
static void on_alarm(int sig)
{
    (void)sig;
}

/* --- The input devices, where ukdm hands them over (Belka). --- */

static struct devices devs;
static int hand;                    /* devs is used */

/* The devices root's again, and every open of them revoked, before the
 * greeter opens them: nothing left from a session reads the login. */
static void take_devices(void)
{
    static int warned;

    if (!hand)
        return;
    if (devs_take(&devs) < 0)
        say(LOG_ERR, "%s: %s", devs.dir, strerror(errno));
    if (devs_revoke(&devs) < 0 && !warned) {
        say(LOG_WARNING, "%s: cannot revoke the devices' opens (%s); "
            "programs left from a session may keep reading them",
            devs.dir, strerror(errno));
        warned = 1;
    }
}

static void give_devices(const struct user *u)
{
    if (hand && devs_give(&devs, u->uid, u->gid) < 0)
        say(LOG_ERR, "%s: %s", devs.dir, strerror(errno));
}

static void usage(void)
{
    fprintf(stderr, "usage: %s [-f] [-c config] [-i device ...]\n"
            "       %s [-c config] -n\n"
            "       %s [-c config] -p\n", prog, prog, prog);
    exit(2);
}

/* config: key = value lines, # comments. 0, or -1 (said). */
static int read_config(const char *path, int must)
{
    static const struct {
        const char      *key;
        char            *val;
        size_t          size;
    } keys[] = {
        { "session", conf.session, sizeof(conf.session) },
        { "path", conf.path, sizeof(conf.path) },
        { "runtime", conf.runtime, sizeof(conf.runtime) },
    };
    char line[1024];
    FILE *f = fopen(path, "r");
    int lineno = 0, bad = 0;

    if (f == NULL) {
        if (!must && errno == ENOENT)
            return plat_check(path);
        fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char *k = line, *v, *e;
        size_t i, nk = sizeof(keys) / sizeof(keys[0]);
        int r = 0;

        lineno++;
        if (strchr(line, '\n') == NULL && !feof(f)) {
            int c;

            fprintf(stderr, "%s: %s:%d: line too long\n", prog, path,
                    lineno);
            while ((c = getc(f)) != EOF && c != '\n')
                ;
            bad = 1;
            continue;
        }
        line[strcspn(line, "\n")] = '\0';
        while (isspace((unsigned char)*k))
            k++;
        if (*k == '\0' || *k == '#')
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
        /* A comment after the value starts at a blank and a '#'. */
        for (e = v; *e != '\0'; e++)
            if (*e == '#' && e > v && isspace((unsigned char)e[-1])) {
                *e = '\0';
                break;
            }
        for (e = v + strlen(v); e > v &&
             isspace((unsigned char)e[-1]); e--)
            ;
        *e = '\0';
        for (i = 0; i < nk; i++)
            if (strcmp(k, keys[i].key) == 0)
                break;
        if (i < nk) {
            if (strlen(v) >= keys[i].size) {
                r = -1;
            } else {
                strcpy(keys[i].val, v);
                r = 1;
            }
        } else {
            r = plat_setting(k, v);
        }
        if (r <= 0) {
            fprintf(stderr, "%s: %s:%d: %s %s\n", prog, path, lineno,
                    r == 0 ? "no such setting" : "bad value for", k);
            bad = 1;
        }
    }
    fclose(f);
    if (plat_check(path) != 0)
        bad = 1;
    return bad ? -1 : 0;
}

/* --- Sessions. --- */

static char *sess_env[ENV_MAX];
static int sess_n;

static void add_env(char **env, int *n, const char *name, const char *val)
{
    size_t len = strlen(name) + strlen(val) + 2;
    char *s;

    if (*n >= ENV_MAX - 1 || (s = malloc(len)) == NULL)
        return;
    snprintf(s, len, "%s=%s", name, val);
    /* A later setting replaces an earlier one of the same name. */
    for (int i = 0; i < *n; i++)
        if (strncmp(env[i], s, strlen(name) + 1) == 0) {
            env[i] = s;
            return;
        }
    env[(*n)++] = s;
    env[*n] = NULL;
}

static void add_sess_env(const char *name, const char *val)
{
    add_env(sess_env, &sess_n, name, val);
}

static const char *get_env(char *const *env, int n, const char *name)
{
    size_t l = strlen(name);

    for (int i = 0; i < n; i++)
        if (strncmp(env[i], name, l) == 0 && env[i][l] == '=')
            return env[i] + l + 1;
    return NULL;
}

/*
 * The user's runtime folder, conf.runtime/UID, made if need be: owned by
 * them, 0700, not a link. Its path in out, or "" if it could not be.
 */
static void runtime_dir(const struct user *u, char *out, size_t size)
{
    struct stat st;

    out[0] = '\0';
    if (conf.runtime[0] == '\0')
        return;
    if (mkdir(conf.runtime, 0755) != 0 && errno != EEXIST)
        return;
    snprintf(out, size, "%s/%u", conf.runtime, (unsigned)u->uid);
    if (mkdir(out, 0700) == 0) {
        if (chown(out, u->uid, u->gid) != 0) {
            (void)rmdir(out);
            out[0] = '\0';
        }
        return;
    }
    if (errno != EEXIST || lstat(out, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != u->uid || chmod(out, 0700) != 0)
        out[0] = '\0';
}

/* In the session's child: never returns. */
static void run_session(const struct user *u, struct dsp *d)
{
    char **env = sess_env, file[300], rt[260];
    int fd, worker, keep;
    long maxfd;
    pid_t pid;

    setsid();
    /* Before the display is moved to its descriptor, which may be the
     * one syslog's socket had: closelog() would close it. */
    closelog();
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGALRM, SIG_DFL);
    add_env(env, &sess_n, "HOME", u->home);
    add_env(env, &sess_n, "USER", u->name);
    add_env(env, &sess_n, "LOGNAME", u->name);
    add_env(env, &sess_n, "SHELL", u->shell);
    add_env(env, &sess_n, "PATH", conf.path);
    keep = plat_session(d, add_sess_env);   /* the display handed on */
    if ((fd = open("/dev/null", O_RDWR)) >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
    }
    /* Nothing else of ukdm's stays open (Belka's display is 3). */
    maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 65536)
        maxfd = 65536;
    for (int i = keep; i < maxfd; i++)
        close(i);
    if (initgroups(u->name, u->gid) != 0 || setgid(u->gid) != 0)
        _exit(1);
    if ((worker = auth_open(u, add_sess_env)) < 0)
        _exit(1);
    if (get_env(env, sess_n, "XDG_RUNTIME_DIR") == NULL) {
        runtime_dir(u, rt, sizeof(rt));
        if (rt[0] != '\0')
            add_env(env, &sess_n, "XDG_RUNTIME_DIR", rt);
    }
    /*
     * With a session opened (PAM), this process stays, as root, to close
     * it once the user's program ends; the program runs in a child.
     */
    if (worker && (pid = fork()) != 0) {
        int st = 0;

        if (pid < 0) {
            auth_close();
            _exit(1);
        }
        signal(SIGTERM, SIG_IGN);       /* ukdm ends the program, then us */
        signal(SIGINT, SIG_IGN);
        signal(SIGHUP, SIG_IGN);
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
            ;
        auth_close();
        _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
    }
    if (setuid(u->uid) != 0 || (u->uid != 0 && setuid(0) == 0))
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
    snprintf(file, sizeof(file), "%s/.session", u->home);
    if (access(file, X_OK) == 0) {
        execve(file, (char *[]){ ".session", NULL }, env);
        /* Belka's kernel runs ELF only: a script goes to the shell. */
        if (errno == ENOEXEC)
            execve("/bin/sh", (char *[]){ "sh", file, NULL }, env);
        fprintf(stderr, "%s: %s: %s\n", prog, file, strerror(errno));
    } else if (conf.session[0] != '\0') {
        execve("/bin/sh", (char *[]){ "sh", "-c", conf.session, NULL },
               env);
        fprintf(stderr, "%s: /bin/sh: %s\n", prog, strerror(errno));
    } else {
        fprintf(stderr, "%s: no session: make ~/.session, or set "
                "the session in %s\n", prog, UKDM_CONFIG);
    }
    _exit(NO_SESSION);
}

static void end_group(pid_t pg)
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
static int session(const struct user *u, struct dsp *d)
{
    pid_t pid;
    int st = 0;

    give_devices(u);                /* before its server opens them */
    if ((pid = fork()) < 0) {
        say(LOG_ERR, "a session: %s", strerror(errno));
        dsp_close(d);
        auth_forget();
        return -1;
    }
    if (pid == 0)
        run_session(u, d);
    auth_forget();                  /* the session's process has it */
    dsp_close(d);                   /* the session's now */
    say(LOG_INFO, "session for %s started", u->name);
    for (;;) {
        pid_t w;

        if (hand)
            alarm(2);               /* devices plugged in meanwhile */
        w = waitpid(-1, &st, 0);
        if (w == pid)
            break;
        if (w < 0 && errno == EINTR && !stopping) {
            give_devices(u);
            continue;
        }
        if (w > 0 && plat_reaped(w, st)) {
            say(LOG_ERR, "the display's driver ended in %s's session",
                u->name);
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
    alarm(0);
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
static int greet(struct dsp *d, struct input *in, const char *note,
                 struct user *u)
{
    struct greeter g;
    char host[64];
    time_t scanned = 0;

    if (gethostname(host, sizeof(host) - 1) != 0 || host[0] == '\0')
        snprintf(host, sizeof(host), "%s", plat_hostname());
    host[sizeof(host) - 1] = '\0';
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
        if (greet_draw(&g) != 0 || plat_lost())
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
                why = auth_check(g.login, g.pass, u);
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
    say(LOG_ERR, "the connection to the display was lost");
    memset(g.pass, 0, sizeof(g.pass));
    g.d = NULL;
    dsp_close(d);
    return 0;
}

int main(int argc, char **argv)
{
    const char *config = UKDM_CONFIG, *only[INPUT_MAX + 1] = { NULL };
    const char *note = NULL;
    struct sigaction sa;
    struct input in;
    int c, nonly = 0, given = 0, check = 0, probe = 0;

    while ((c = getopt(argc, argv, "c:fi:np")) != -1) {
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
        case 'n':
            check = 1;
            break;
        case 'p':
            probe = 1;
            break;
        default:
            usage();
        }
    }
    if (optind != argc || (check && probe) || ((check || probe) && nonly))
        usage();
    snprintf(conf.runtime, sizeof(conf.runtime), "%s", plat_runtime());
    if (read_config(config, given) != 0)
        return 1;
    if (probe)
        return plat_probe();
    if (check) {
        printf("%s: ok\n", config);
        return 0;
    }
    if (getuid() != 0) {
        fprintf(stderr, "%s: only root may run it\n", prog);
        return 1;
    }
    openlog(prog, LOG_PID, LOG_AUTH);
    umask(022);
    if (!foreground) {
        pid_t pid = fork();
        int fd;
        FILE *pf;

        if (pid < 0) {
            perror(prog);
            return 1;
        }
        if (pid > 0)
            return 0;
        setsid();
        (void)chdir("/");
        if ((fd = open("/dev/null", O_RDWR)) >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        if ((pf = fopen(UKDM_PIDFILE, "w")) != NULL) {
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
    sa.sa_handler = on_alarm;       /* no SA_RESTART: waitpid wakes */
    sigaction(SIGALRM, &sa, NULL);
    input_init(&in, nonly > 0 ? only : NULL);
    /* With -i, the devices named are a test's: none handed over. */
    if (nonly == 0 && (devs.dir = plat_devices()) != NULL)
        hand = 1;
    say(LOG_INFO, "starting");
    take_devices();
    while (!stopping) {
        struct user u;
        struct dsp *d = plat_connect();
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
        take_devices();
        memset(&u, 0, sizeof(u));
    }
    input_release(&in);
    plat_stop();
    if (!foreground)
        (void)unlink(UKDM_PIDFILE);
    say(LOG_INFO, "stopped");
    return 0;
}
