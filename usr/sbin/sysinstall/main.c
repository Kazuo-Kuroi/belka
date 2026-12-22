/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-21
 * SPDX-License-Identifier: MIT
 */

/*
 * sysinstall: the base system's filesets.
 *
 *   sysinstall -i [-r release] fileset ...     install
 *   sysinstall -d fileset ...                  delete
 *   sysinstall -u [-r release] [fileset ...]   upgrade, at the next boot
 *   sysinstall -b                              go back to what an upgrade
 *                                              replaced, at the next boot
 *   sysinstall -c                              forget a staged change
 *   sysinstall -l [-r release]                 list
 *   sysinstall -v [fileset ...]                verify
 *   sysinstall -a                              apply a staged change (init)
 *
 * With -n partition, -i, -d, -u, -l and -v act on the root there and not
 * on the running system's, and -u at once: see newroot.c. Options may
 * come before or after the filesets.
 *
 * It is static, in /sbin, so that it runs whatever state the shared
 * libraries are in. Software for /opt is not its business: see xbps.
 *
 * manifest.c has the filesets' manifests, release.c where new ones come
 * from, plan.c what is to change and its staging, apply.c the change,
 * and boot.c the boot partition, newroot.c another root.
 */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sysinstall.h"

#define LOCK            DB_DIR "/.lock"

void
note(const char *fmt, ...)
{
        va_list ap;

        va_start(ap, fmt);
        vprintf(fmt, ap);
        va_end(ap);
        putchar('\n');
        fflush(stdout);
}

static void
say_error(const char *fmt, va_list ap)
{
        fflush(stdout);
        fprintf(stderr, "sysinstall: ");
        vfprintf(stderr, fmt, ap);
        fputc('\n', stderr);
}

void
warn_(const char *fmt, ...)
{
        va_list ap;

        va_start(ap, fmt);
        say_error(fmt, ap);
        va_end(ap);
}

void
die(const char *fmt, ...)
{
        va_list ap;

        va_start(ap, fmt);
        say_error(fmt, ap);
        va_end(ap);
        exit(1);
}

static void
usage(void)
{
        fprintf(stderr,
            "usage: sysinstall -i [-r release] [-n partition] fileset ...\n"
            "       sysinstall -d [-n partition] fileset ...\n"
            "       sysinstall -u [-r release] [-n partition] [fileset ...]\n"
            "       sysinstall -b | -c | -a\n"
            "       sysinstall -l [-r release] [-n partition]\n"
            "       sysinstall -v [-n partition] [fileset ...]\n");
        exit(2);
}

/* One sysinstall at a time changes the system. */
static void
lock(void)
{
        struct flock fl;
        int fd;

        if (geteuid() != 0)
                die("must be the superuser");
        /* A new root may have none of it yet. */
        if ((mkdir("var", 0755) == -1 && errno != EEXIST) ||
            (mkdir("var/adm", 0755) == -1 && errno != EEXIST) ||
            (mkdir(DB_DIR, 0755) == -1 && errno != EEXIST))
                die("/%s: %s", DB_DIR, strerror(errno));
        if ((fd = open(LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600)) == -1)
                die("/%s: %s", LOCK, strerror(errno));
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        if (fcntl(fd, F_SETLK, &fl) == -1)
                die("another sysinstall is running");
        recover();
}

/*
 * Take name from the release into after, and what it requires that is
 * not there, or is older than the release.
 */
static void
take(struct sets *after, struct release *r, const char *name, int upgrade)
{
        struct manifest *m = release_manifest(r, name), *have;
        int i;

        have = sets_find(after, name);
        if (have == m)
                return;
        if (have != NULL && have->build > m->build)
                die("%s is of a later release (%s, %ju) than this one (%s, "
                    "%ju)", name, have->release, (uintmax_t)have->build,
                    m->release, (uintmax_t)m->build);
        if (have == NULL)
                note("%s: %s (%ju), new", name, m->release,
                    (uintmax_t)m->build);
        else if (have->build != m->build)
                note("%s: %s (%ju) to %s (%ju)", name, have->release,
                    (uintmax_t)have->build, m->release,
                    (uintmax_t)m->build);
        sets_add(after, m);
        for (i = 0; i < m->nrequires; i++) {
                have = sets_find(after, m->requires[i]);
                if (have == NULL || (upgrade && have->build < m->build))
                        take(after, r, m->requires[i], upgrade);
        }
}

static int
in_release(const struct release *r, const char *name)
{
        const char *n;
        int i;

        for (i = 0; release_name(r, i, &n); i++)
                if (strcmp(n, name) == 0)
                        return 1;
        return 0;
}

static void
change(int op, const char *source, char **names, int n)
{
        struct sets before, after;
        const struct manifest *m;
        struct release *r = NULL;
        enum kind kind;
        int i;

        lock();
        if (staged())
                die("a change is staged already: restart the system to make "
                    "it, or forget it (sysinstall -c)");
        sets_load(&before);
        after = before;
        for (i = 0; i < n; i++) {
                m = sets_find(&before, names[i]);
                if (op == 'i' && m != NULL)
                        die("%s is installed already; -u upgrades it",
                            names[i]);
                if (op != 'i' && m == NULL)
                        die("%s is not installed", names[i]);
                if (op == 'd' && m->essential)
                        die("%s is essential, and cannot be deleted",
                            names[i]);
        }
        if (op != 'd')
                r = release_open(source);
        if (op == 'd') {
                kind = K_DELETE;
                for (i = 0; i < n; i++)
                        sets_drop(&after, names[i]);
        } else if (op == 'i') {
                kind = K_INSTALL;
                for (i = 0; i < n; i++)
                        take(&after, r, names[i], 0);
        } else {
                kind = K_UPGRADE;
                if (before.n == 0)
                        die("no fileset is installed");
                for (i = 0; i < n; i++)
                        take(&after, r, names[i], 1);
                for (i = 0; n == 0 && i < before.n; i++) {
                        if (in_release(r, before.set[i]->name))
                                take(&after, r, before.set[i]->name, 1);
                        else
                                warn_("%s is not in this release, and stays "
                                    "as it is", before.set[i]->name);
                }
        }
        if (!stage(kind, &before, &after, r)) {
                note("nothing to change");
                return;
        }
        if (kind == K_UPGRADE && !other_root) {
                note("staged: it is made when the system next starts");
                return;
        }
        if (apply(0) != 1)
                exit(1);
        if (other_root)
                newroot_boot(&before, &after);
}

static void
show(const char *mark, const struct manifest *m)
{
        printf("%s %-20s %-8s %-15ju %s (%s)\n", mark, m->name, m->release,
            (uintmax_t)m->build, m->title, m->license);
}

/*
 * What is installed; with a release, also what it has: "i" installed,
 * "u" the release has a later one, "-" not installed.
 */
static void
list(const char *source)
{
        struct sets sets;
        struct release *r = NULL;
        struct manifest *m, *have;
        const char *name;
        int i;

        sets_load(&sets);
        if (source != NULL)
                r = release_open(source);
        for (i = 0; i < sets.n; i++) {
                have = sets.set[i];
                m = r != NULL && in_release(r, have->name) ?
                    release_manifest(r, have->name) : NULL;
                show(m != NULL && m->build > have->build ? "u" : "i", have);
        }
        for (i = 0; r != NULL && release_name(r, i, &name); i++)
                if (sets_find(&sets, name) == NULL)
                        show("-", release_manifest(r, name));
        if (staged())
                printf("A change is staged, to be made at the next start.\n");
}

static int
verify_all(char **names, int n)
{
        struct sets sets;
        struct manifest *m;
        int i, bad = 0;

        sets_load(&sets);
        if (sets.n == 0)
                die("no fileset is installed");
        for (i = 0; i < (n > 0 ? n : sets.n); i++) {
                m = n > 0 ? sets_find(&sets, names[i]) : sets.set[i];
                if (m == NULL)
                        die("%s is not installed", names[i]);
                bad += verify(m);
        }
        return bad != 0;
}

/*
 * As init runs it, in place of /etc/rc's shell, to make a staged change
 * before anything has started: then start again, or go on to /etc/rc if
 * there was nothing to do. An exit with an error is a single-user shell.
 */
static void
apply_at_boot(void)
{
        int done = 0;

        if (access(".", W_OK) == -1)
                warn_("the staged change is not made: /: %s", strerror(errno));
        else {
                note("sysinstall: a change is staged");
                lock();
                done = apply(1);
        }
        if (done) {
                note("sysinstall: done; starting again");
                execl("/sbin/reboot", "reboot", (char *)NULL);
                die("/sbin/reboot: %s", strerror(errno));
        }
        execl("/bin/sh", "sh", "/etc/rc", "autoboot", (char *)NULL);
        die("/bin/sh: %s", strerror(errno));
}

/* A release in a directory named from here, by its whole path. */
static const char *
whole_path(const char *source)
{
        char cwd[PATH_MAX], *path;

        if (source == NULL || source[0] == '/' || strstr(source, "://") != NULL)
                return source;
        if (getcwd(cwd, sizeof(cwd)) == NULL)
                die("getcwd: %s", strerror(errno));
        path = path_of(cwd, source);
        return path;
}

int
main(int argc, char **argv)
{
        const char *source = NULL, *dev = NULL;
        int c, op = 0, n = 0;
        char **names = xmalloc(sizeof(char *) * (size_t)argc);

        /* The options, and the filesets among them, in any order. */
        for (;;) {
                while ((c = getopt(argc, argv, "abcdiln:r:uv")) != -1) {
                        if (c == '?' || (strchr("nr", c) == NULL && op != 0))
                                usage();
                        if (c == 'r')
                                source = optarg;
                        else if (c == 'n')
                                dev = optarg;
                        else
                                op = c;
                }
                if (optind >= argc)
                        break;
                names[n++] = argv[optind++];
        }
        argc = n;
        argv = names;
        if (op == 0 || (source != NULL && strchr("ilu", op) == NULL) ||
            (dev != NULL && strchr("abc", op) != NULL) ||
            (argc == 0 && (op == 'i' || op == 'd')) ||
            (argc > 0 && strchr("abcl", op) != NULL))
                usage();
        umask(022);
        signal(SIGPIPE, SIG_IGN);
        source = whole_path(source);
        if (dev != NULL)
                newroot_open(dev);
        else if (chdir("/") == -1)
                die("/: %s", strerror(errno));
        switch (op) {
        case 'l':
                list(source);
                return 0;
        case 'v':
                return verify_all(argv, argc);
        case 'a':
                if (getppid() == 1)
                        apply_at_boot();
                lock();
                if (!staged())
                        die("nothing is staged");
                return apply(0) != 1;
        case 'b':
                lock();
                rollback();
                note("staged: it is made when the system next starts");
                return 0;
        case 'c':
                lock();
                cancel();
                return 0;
        default:
                change(op, source, argv, argc);
                return 0;
        }
}
