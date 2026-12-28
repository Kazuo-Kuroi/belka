/* SPDX-License-Identifier: MIT */
/*
 * ukt_pty_unix.c - ukt_pty.h for Unix systems.
 *
 * The ways to open a pty differ more than anything else here, so each is
 * a function of its own, built when CMake found what it needs:
 *
 *   UKT_HAVE_POSIX_OPENPT   posix_openpt()
 *   UKT_HAVE_GRANTPT        grantpt(), unlockpt(), ptsname()
 *   UKT_HAVE_OPENPTY        openpty(), from UKT_OPENPTY_HEADER
 *   UKT_HAVE_STROPTS        <stropts.h>: push the STREAMS modules
 *
 * The old BSD pairs need nothing and are always built, last.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#elif defined(__sun)
#define __EXTENSIONS__
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "ukt_pty.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if UKT_HAVE_STROPTS
#include <stropts.h>
#endif
#if UKT_HAVE_OPENPTY
#include UKT_OPENPTY_HEADER
#endif

extern char **environ;

/* As uk_spawn.c: signals reset in the child, and descriptors closed. */
#define SIG_LIMIT 65
#define FD_LIMIT  4096

struct ukt_pty {
    int         master;
    pid_t       pid;
    bool        reaped;
    const char *method;
    char        name[128];
};

/* ---- Opening ----------------------------------------------------------- */

typedef int (*open_fn)(int *master, int *slave, char *name, size_t cap);

/* On a STREAMS system a new slave may have no terminal modules yet. */
static void push_modules(int fd)
{
#if UKT_HAVE_STROPTS && defined(I_PUSH) && defined(I_FIND)
    /* I_FIND: 0 if ldterm is not pushed, -1 if fd is not a stream. */
    if (ioctl(fd, I_FIND, "ldterm") == 0) {
        ioctl(fd, I_PUSH, "ptem");
        ioctl(fd, I_PUSH, "ldterm");
        ioctl(fd, I_PUSH, "ttcompat"); /* not everywhere; harmless */
    }
#else
    (void)fd;
#endif
}

static int open_slave_named(const char *n, int *slave, char *name,
                            size_t cap)
{
    if (strlen(n) >= cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = open(n, O_RDWR | O_NOCTTY);
    if (fd < 0)
        return -1;
    push_modules(fd);
    memcpy(name, n, strlen(n) + 1);
    *slave = fd;
    return 0;
}

#if UKT_HAVE_GRANTPT
/* The SVR4/XSI way, once the master is open. */
static int unlock_and_open(int m, int *slave, char *name, size_t cap)
{
    if (grantpt(m) < 0 || unlockpt(m) < 0)
        return -1;
    const char *n = ptsname(m);
    if (!n) {
        errno = ENOENT;
        return -1;
    }
    return open_slave_named(n, slave, name, cap);
}
#endif

#if UKT_HAVE_POSIX_OPENPT && UKT_HAVE_GRANTPT
static int open_posix(int *master, int *slave, char *name, size_t cap)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0)
        return -1;
    if (unlock_and_open(m, slave, name, cap) < 0) {
        int e = errno;
        close(m);
        errno = e;
        return -1;
    }
    *master = m;
    return 0;
}
#endif

#if UKT_HAVE_GRANTPT
static int open_ptmx(int *master, int *slave, char *name, size_t cap)
{
    int m = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (m < 0)
        return -1;
    if (unlock_and_open(m, slave, name, cap) < 0) {
        int e = errno;
        close(m);
        errno = e;
        return -1;
    }
    *master = m;
    return 0;
}
#endif

#if UKT_HAVE_OPENPTY
static int open_bsd_openpty(int *master, int *slave, char *name, size_t cap)
{
    int m, s;
    /* openpty's name argument has no size: ask ttyname instead. */
    if (openpty(&m, &s, NULL, NULL, NULL) < 0)
        return -1;
    const char *n = ttyname(s);
    if (!n || strlen(n) >= cap) {
        close(m);
        close(s);
        errno = n ? ENAMETOOLONG : ENOENT;
        return -1;
    }
    memcpy(name, n, strlen(n) + 1);
    *master = m;
    *slave = s;
    return 0;
}
#endif

/* /dev/ptyXY with /dev/ttyXY: X a bank letter, Y a hex digit. */
static int open_bsd_pairs(int *master, int *slave, char *name, size_t cap)
{
    static const char banks[] = "pqrstuvwxyzPQRSTabcde";
    static const char units[] = "0123456789abcdef";
    char pty[] = "/dev/ptyXY", tty[] = "/dev/ttyXY";
    int err = ENOENT;
    for (const char *b = banks; *b; b++) {
        pty[8] = tty[8] = *b;
        for (const char *u = units; *u; u++) {
            pty[9] = tty[9] = *u;
            int m = open(pty, O_RDWR | O_NOCTTY);
            if (m < 0) {
                if (errno == ENOENT)
                    goto none; /* no such bank: none after it either */
                err = errno;
                continue;      /* in use */
            }
            if (open_slave_named(tty, slave, name, cap) == 0) {
                *master = m;
                return 0;
            }
            err = errno;
            close(m);
        }
    }
none:
    errno = err;
    return -1;
}

static const struct {
    const char *name;
    open_fn     open;
} methods[] = {
#if UKT_HAVE_POSIX_OPENPT && UKT_HAVE_GRANTPT
    { "posix_openpt", open_posix },
#endif
#if UKT_HAVE_GRANTPT
    { "ptmx", open_ptmx },
#endif
#if UKT_HAVE_OPENPTY
    { "openpty", open_bsd_openpty },
#endif
    { "bsd", open_bsd_pairs },
};
enum { NMETHODS = sizeof methods / sizeof methods[0] };

static int only_method = -1; /* ukt_pty_use_method */

int ukt_pty_methods(const char **names, int max)
{
    for (int i = 0; i < NMETHODS && i < max; i++)
        names[i] = methods[i].name;
    return NMETHODS;
}

int ukt_pty_use_method(const char *name)
{
    if (!name) {
        only_method = -1;
        return 0;
    }
    for (int i = 0; i < NMETHODS; i++)
        if (!strcmp(methods[i].name, name)) {
            only_method = i;
            return 0;
        }
    return -1;
}

static int open_pair(int *master, int *slave, char *name, size_t cap,
                     const char **method)
{
    int err = ENOENT;
    for (int i = 0; i < NMETHODS; i++) {
        if (only_method >= 0 && i != only_method)
            continue;
        if (methods[i].open(master, slave, name, cap) == 0) {
            *method = methods[i].name;
            return 0;
        }
        err = errno;
    }
    errno = err;
    return -1;
}

/* ---- Programs that would not end ----------------------------------------
 *
 * A closed pty's program normally exits on its SIGHUP at once, but one
 * may take a moment, or ignore it. They are reaped later, whenever a pty
 * is opened, closed or reaped, so they do not linger as zombies. */

#define ORPHANS_MAX 64
static pid_t orphans[ORPHANS_MAX];
static int   norphans;

static void reap_orphans(void)
{
    for (int i = 0; i < norphans;) {
        if (waitpid(orphans[i], NULL, WNOHANG) != 0)
            orphans[i] = orphans[--norphans];
        else
            i++;
    }
}

/* ---- Starting the program ------------------------------------------------ */

static void child_fail(int fd)
{
    int e = errno;
    ssize_t w = write(fd, &e, sizeof e);
    (void)w;
    _exit(127);
}

static void child(int master, int slave, const char *slave_name,
                  const char *path, char *const argv[], char *const env[],
                  const char *cwd, int report)
{
    close(master);
    if (setsid() < 0)
        child_fail(report);
    /* Make the slave the session's controlling terminal. */
#if defined(TIOCSCTTY)
    if (ioctl(slave, TIOCSCTTY, 0) < 0)
        child_fail(report);
#else
    /* System V: a session leader's first terminal opened becomes it. */
    {
        int t = open(slave_name, O_RDWR);
        if (t < 0)
            child_fail(report);
        close(t);
    }
#endif
    (void)slave_name;
    for (int fd = 0; fd < 3; fd++)
        if (slave != fd && dup2(slave, fd) < 0)
            child_fail(report);

    sigset_t none;
    sigemptyset(&none);
    if (sigprocmask(SIG_SETMASK, &none, NULL) < 0)
        child_fail(report);
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    for (int sig = 1; sig < SIG_LIMIT; sig++)
        if (sig != SIGKILL && sig != SIGSTOP)
            sigaction(sig, &dfl, NULL);

    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > FD_LIMIT)
        max = FD_LIMIT;
    for (int fd = 3; fd < max; fd++)
        if (fd != report)
            close(fd);
    if (cwd && chdir(cwd) < 0) {
        /* Start where the terminal runs instead. */
    }
    execve(path, argv, env);
    child_fail(report);
}

/* The program's path as execvp would find it (searched before fork, as
 * execvp is not async-signal-safe). malloc'd, or NULL with errno. */
static char *find_program(const char *file)
{
    if (strchr(file, '/'))
        return strdup(file);
    const char *path = getenv("PATH");
    if (!path || !*path)
        path = "/bin:/usr/bin";
    size_t fl = strlen(file);
    int err = ENOENT;
    for (const char *p = path;;) {
        const char *end = strchr(p, ':');
        size_t dl = end ? (size_t)(end - p) : strlen(p);
        char *full = malloc(dl + 1 + fl + 1);
        if (!full)
            return NULL;
        if (dl) {
            memcpy(full, p, dl);
            full[dl] = '/';
            memcpy(full + dl + 1, file, fl + 1);
        } else {
            memcpy(full, file, fl + 1); /* an empty entry: here */
        }
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            if (access(full, X_OK) == 0)
                return full;
            err = EACCES;
        }
        free(full);
        if (!end)
            break;
        p = end + 1;
    }
    errno = err;
    return NULL;
}

static bool same_name(const char *a, const char *b)
{
    while (*a && *a != '=' && *a == *b)
        a++, b++;
    return (*a == '=' || !*a) && (*b == '=' || !*b);
}

/* environ, less what env and TERM replace, then those. */
static char **make_env(const ukt_pty_spec *spec, char **term_var)
{
    size_t n = 0, extra = 0;
    while (environ && environ[n])
        n++;
    while (spec->env && spec->env[extra])
        extra++;
    char **out = malloc((n + extra + 2) * sizeof *out);
    *term_var = NULL;
    if (!out)
        return NULL;
    if (spec->term) {
        size_t tl = strlen(spec->term);
        if (!(*term_var = malloc(5 + tl + 1))) {
            free(out);
            return NULL;
        }
        memcpy(*term_var, "TERM=", 5);
        memcpy(*term_var + 5, spec->term, tl + 1);
    }
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        bool replaced = *term_var && same_name(environ[i], *term_var);
        for (size_t j = 0; j < extra && !replaced; j++)
            replaced = same_name(environ[i], spec->env[j]);
        if (!replaced)
            out[k++] = environ[i];
    }
    if (*term_var)
        out[k++] = *term_var;
    for (size_t j = 0; j < extra; j++)
        out[k++] = (char *)spec->env[j];
    out[k] = NULL;
    return out;
}

static const char *user_shell(void)
{
    const char *sh = getenv("SHELL");
    if (sh && *sh == '/')
        return sh;
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_shell && *pw->pw_shell == '/')
        return pw->pw_shell;
    return "/bin/sh";
}

static void set_size(int fd, const char *name, int cols, int rows, int pw,
                     int ph, int *err)
{
#if defined(TIOCSWINSZ)
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    ws.ws_col = (unsigned short)(cols > 0 ? cols : 80);
    ws.ws_row = (unsigned short)(rows > 0 ? rows : 24);
    ws.ws_xpixel = (unsigned short)(pw > 0 ? pw : 0);
    ws.ws_ypixel = (unsigned short)(ph > 0 ? ph : 0);
    if (ioctl(fd, TIOCSWINSZ, &ws) == 0) {
        *err = 0;
        return;
    }
    /* Some STREAMS systems take the size only on the slave (ptem). */
    if (name && *name) {
        int s = open(name, O_RDWR | O_NOCTTY);
        if (s >= 0) {
            int r = ioctl(s, TIOCSWINSZ, &ws);
            *err = r == 0 ? 0 : errno;
            close(s);
            return;
        }
    }
    *err = errno;
#else
    (void)fd, (void)name, (void)cols, (void)rows, (void)pw, (void)ph;
    *err = ENOTSUP;
#endif
}

ukt_pty *ukt_pty_spawn(const ukt_pty_spec *spec)
{
    reap_orphans();
    ukt_pty *p = calloc(1, sizeof *p);
    char *path = NULL, *argv0 = NULL, *term_var = NULL;
    char **argv = NULL, **env = NULL;
    int slave = -1, report[2] = { -1, -1 }, err = 0;
    if (!p)
        return NULL;
    p->master = -1;

    /* The program and its arguments. */
    const char *shell = NULL;
    size_t argc = 0;
    if (spec->argv && spec->argv[0]) {
        while (spec->argv[argc])
            argc++;
    } else {
        shell = user_shell();
        argc = 1;
    }
    const char *file = shell ? shell : spec->argv[0];
    if (!(argv = calloc(argc + 1, sizeof *argv)) ||
        !(path = find_program(file)))
        goto fail;
    for (size_t i = 1; i < argc; i++)
        argv[i] = (char *)spec->argv[i];
    const char *base = strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
    if (spec->login) {
        size_t bl = strlen(base);
        if (!(argv0 = malloc(bl + 2)))
            goto fail;
        argv0[0] = '-';
        memcpy(argv0 + 1, base, bl + 1);
        argv[0] = argv0;
    } else {
        argv[0] = (char *)(shell ? base : spec->argv[0]);
    }
    if (!(env = make_env(spec, &term_var)))
        goto fail;

    if (open_pair(&p->master, &slave, p->name, sizeof p->name,
                  &p->method) < 0)
        goto fail;
    int fl = fcntl(p->master, F_GETFL);
    if (fl < 0 || fcntl(p->master, F_SETFL, fl | O_NONBLOCK) < 0 ||
        fcntl(p->master, F_SETFD, FD_CLOEXEC) < 0)
        goto fail;

    /* The line discipline's settings: what Backspace sends erases, and
     * input is UTF-8 where the system knows of that. */
    struct termios t;
    if (tcgetattr(slave, &t) == 0) {
        if (spec->erase >= 0 && spec->erase < 256)
            t.c_cc[VERASE] = (cc_t)spec->erase;
#if defined(IUTF8)
        t.c_iflag |= IUTF8;
#endif
        tcsetattr(slave, TCSANOW, &t);
    }
    int serr;
    set_size(p->master, p->name, spec->cols, spec->rows, spec->px_w,
             spec->px_h, &serr);

    if (pipe(report) < 0 || fcntl(report[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(report[1], F_SETFD, FD_CLOEXEC) < 0)
        goto fail;
    pid_t pid = fork();
    if (pid < 0)
        goto fail;
    if (pid == 0)
        child(p->master, slave, p->name, path, argv, env, spec->cwd,
              report[1]);
    p->pid = pid;
    close(report[1]);
    report[1] = -1;
    close(slave);
    slave = -1;

    /* End of file: the exec worked. Else the child's errno. */
    int e = 0;
    ssize_t n;
    do
        n = read(report[0], &e, sizeof e);
    while (n < 0 && errno == EINTR);
    close(report[0]);
    report[0] = -1;
    if (n == (ssize_t)sizeof e) {
        waitpid(pid, NULL, 0);
        err = e;
        close(p->master);
        p->master = -1;
        goto out_err;
    }
    free(path);
    free(argv0);
    free(term_var);
    free(argv);
    free(env);
    return p;

fail:
    err = errno;
out_err:
    if (slave >= 0)
        close(slave);
    if (report[0] >= 0)
        close(report[0]);
    if (report[1] >= 0)
        close(report[1]);
    if (p->master >= 0)
        close(p->master);
    free(path);
    free(argv0);
    free(term_var);
    free(argv);
    free(env);
    free(p);
    errno = err ? err : EIO;
    return NULL;
}

int ukt_pty_fd(const ukt_pty *p) { return p ? p->master : -1; }
pid_t ukt_pty_pid(const ukt_pty *p) { return p ? p->pid : -1; }
const char *ukt_pty_method(const ukt_pty *p) { return p ? p->method : NULL; }
const char *ukt_pty_name(const ukt_pty *p) { return p ? p->name : NULL; }

int ukt_pty_resize(ukt_pty *p, int cols, int rows, int px_w, int px_h)
{
    int err;
    set_size(p->master, p->name, cols, rows, px_w, px_h, &err);
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
}

int ukt_pty_reap(ukt_pty *p, int *status)
{
    reap_orphans();
    if (p->reaped)
        return 1;
    int st;
    pid_t r = waitpid(p->pid, &st, WNOHANG);
    if (r < 0)
        return -1;
    if (r == 0)
        return 0;
    p->reaped = true;
    if (status)
        *status = st;
    return 1;
}

void ukt_pty_close(ukt_pty *p)
{
    if (!p)
        return;
    if (p->master >= 0)
        close(p->master);
    if (!p->reaped && waitpid(p->pid, NULL, WNOHANG) == 0) {
        /* Closing the master hangs the session up; make sure the shell
         * itself hears it, then reap it later. */
        kill(p->pid, SIGHUP);
        if (waitpid(p->pid, NULL, WNOHANG) == 0 && norphans < ORPHANS_MAX)
            orphans[norphans++] = p->pid;
    }
    free(p);
    reap_orphans();
}
