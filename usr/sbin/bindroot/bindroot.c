/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-19
 * SPDX-License-Identifier: MIT
 */

/*
 * bindroot [-b src:dst] [-r src:dst] [-d dir] root command [argument ...]
 * bindroot -u root
 *
 * Run command as the caller, with root (a directory the caller can
 * read) as its root directory and the other directories shown inside
 * it by loopback mounts (lofs): -b read-write, -r read-only, in the
 * order given, each src at the directory dst names inside root, which
 * must exist. -d gives the directory to start in (/). The exit status
 * is the command's (128 and the signal if one ended it), or 125 if
 * bindroot fails, 126 if the command cannot run, 127 if it is not
 * found. xbps-src's builds run in it (common/chroot-style/belka.sh).
 *
 * mount(2) and chroot(2) are the superuser's, so bindroot is installed
 * set-user-ID root, run by the group build only (mode 4750). It gives
 * nothing beyond what the caller has:
 *
 * - Every directory shown is opened with the caller's permissions and
 *   mounted by its descriptor (struct lofs_mount_data), so the caller
 *   shows only what it could read, and a path changed after the check
 *   changes nothing.
 * - root is never mounted on in place. It is shown at a directory of
 *   bindroot's own, /var/run/bindroot/UID.PID, and bindroot chroots
 *   into that view before it mounts the others, so their mount points
 *   are looked up inside it: a symbolic link there cannot lead out.
 *   Removing root (rm -rf) never walks into a mount.
 * - Every mount is nosuid. Without that, a set-user-ID program shown
 *   from the host (su), or linked into root, would read the caller's
 *   own /etc/passwd as root's.
 * - The command runs as the caller, real and saved ids too, with none
 *   of bindroot's descriptors. bindroot itself runs on as root (so the
 *   caller cannot trace or signal it), waits, passes on SIGHUP and
 *   SIGTERM, and unmounts everything afterwards. A mount still busy
 *   (a process left running inside) is left and reported; bindroot -u
 *   root removes the caller's views of root that no bindroot is using.
 */

#define _DEFAULT_SOURCE

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VIEWS           "/var/run/bindroot"
#define MNTTAB          "/etc/mnttab"
#define MAXBINDS        32
#define MAXMOUNTS       256

struct bind {
        char    *src;           /* as given, then its real path */
        char    *dst;           /* inside root */
        int     fd;
        int     rdonly;
};

static struct bind binds[MAXBINDS];
static int nbinds;
static uid_t ruid;
static gid_t rgid;
static volatile sig_atomic_t child;

static void
usage(void)
{
        fprintf(stderr, "usage: bindroot [-b src:dst] [-r src:dst] [-d dir] "
            "root command [argument ...]\n"
            "       bindroot -u root\n");
        exit(125);
}

static void
fail(const char *what, const char *name)
{
        if (name != NULL)
                fprintf(stderr, "bindroot: %s: %s: %s\n", what, name,
                    strerror(errno));
        else
                fprintf(stderr, "bindroot: %s: %s\n", what, strerror(errno));
}

/* As the caller (1), or as root again (0), for what we open and check. */
static void
become(int caller)
{
        if (caller) {
                if (setegid(rgid) != 0 || seteuid(ruid) != 0) {
                        fail("cannot take the caller's ids", NULL);
                        exit(125);
                }
        } else if (seteuid(0) != 0 || setegid(0) != 0) {
                fail("cannot return to root", NULL);
                exit(125);
        }
}

/* An absolute path inside root, without "." or ".." or a trailing /. */
static int
good_dst(const char *d)
{
        const char *c = d;

        if (d[0] != '/' || d[1] == '\0')
                return 0;
        while (*c == '/') {
                const char *e = c + 1;

                while (*e != '/' && *e != '\0')
                        e++;
                if (e == c + 1 || (e == c + 2 && c[1] == '.') ||
                    (e == c + 3 && c[1] == '.' && c[2] == '.'))
                        return 0;
                c = e;
        }
        return 1;
}

static void
add_bind(char *arg, int rdonly)
{
        char *colon = strchr(arg, ':');

        if (colon == NULL || colon == arg || !good_dst(colon + 1)) {
                fprintf(stderr, "bindroot: %s: want src:dst, dst absolute "
                    "with no . or ..\n", arg);
                exit(125);
        }
        if (nbinds == MAXBINDS) {
                fprintf(stderr, "bindroot: more than %d binds\n", MAXBINDS);
                exit(125);
        }
        *colon = '\0';
        binds[nbinds].src = arg;
        binds[nbinds].dst = colon + 1;
        binds[nbinds].rdonly = rdonly;
        binds[nbinds].fd = -1;
        nbinds++;
}

/* Open dir as the caller, and find its real path for the mount table. */
static int
open_dir(const char *dir, char **real)
{
        int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

        if (fd < 0) {
                fail("cannot open", dir);
                return -1;
        }
        if ((*real = realpath(dir, NULL)) == NULL) {
                fail("cannot resolve", dir);
                close(fd);
                return -1;
        }
        return fd;
}

static int
lofs(const char *spec, const char *at, int fd, int rdonly)
{
        struct lofs_mount_data ld;

        ld.lmd_version = LOFS_MOUNT_VERSION;
        ld.lmd_fd = fd;
        return mount(spec, at, MS_DATA | MS_NOSUID | (rdonly ? MS_RDONLY : 0),
            "lofs", (const char *)&ld, (int)sizeof(ld));
}

/*
 * Unmount, retrying a while if busy: a process the command left behind
 * may still be exiting. 0, or -1 with errno.
 */
static int
unmount(const char *path)
{
        for (int tries = 0; ; tries++) {
                if (umount(path) == 0)
                        return 0;
                if (errno != EBUSY || tries == 10)
                        return -1;
                sleep(1);
        }
}

static void
pass_on(int sig)
{
        if (child > 0)
                kill(child, sig);
}

static int
run(char *root, char *dir, char **argv)
{
        struct sigaction sa, oint, oquit, ohup, oterm;
        char view[64], *rootreal;
        int rootfd, sysrootfd, status = 0, error = 0, mounted = 0;
        struct stat st;
        pid_t pid;

        /* What the caller may open, opened as the caller. */
        become(1);
        if ((rootfd = open_dir(root, &rootreal)) < 0)
                return 125;
        for (int i = 0; i < nbinds; i++) {
                char *real;

                if ((binds[i].fd = open_dir(binds[i].src, &real)) < 0)
                        return 125;
                binds[i].src = real;
        }
        become(0);
        if (setgid(0) != 0 || setuid(0) != 0) {
                fail("cannot become root", NULL);
                return 125;
        }

        if ((sysrootfd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
                fail("cannot open", "/");
                return 125;
        }
        if (mkdir(VIEWS, 0700) != 0 && errno != EEXIST) {
                fail("cannot make", VIEWS);
                return 125;
        }
        if (lstat(VIEWS, &st) != 0 || !S_ISDIR(st.st_mode) ||
            st.st_uid != 0 || (st.st_mode & 022) != 0) {
                fprintf(stderr, "bindroot: %s: not a directory of root's "
                    "alone\n", VIEWS);
                return 125;
        }
        snprintf(view, sizeof(view), "%s/%u.%ld", VIEWS, (unsigned)ruid,
            (long)getpid());
        if (mkdir(view, 0700) != 0) {
                fail("cannot make", view);
                return 125;
        }
        if (lofs(rootreal, view, rootfd, 0) != 0) {
                fail("cannot show", rootreal);
                rmdir(view);
                return 125;
        }
        close(rootfd);
        if (chdir(view) != 0 || chroot(".") != 0) {
                fail("cannot enter", view);
                error = 1;
                goto out;
        }
        for (; mounted < nbinds; mounted++) {
                struct bind *b = &binds[mounted];

                if (lofs(b->src, b->dst, b->fd, b->rdonly) != 0) {
                        fprintf(stderr, "bindroot: cannot show %s at %s: %s\n",
                            b->src, b->dst, strerror(errno));
                        error = 1;
                        goto out;
                }
                close(b->fd);
                b->fd = -1;
        }

        memset(&sa, 0, sizeof(sa));
        sigemptyset(&sa.sa_mask);
        sa.sa_handler = SIG_IGN;
        sigaction(SIGINT, &sa, &oint);
        sigaction(SIGQUIT, &sa, &oquit);
        sa.sa_handler = pass_on;
        sigaction(SIGHUP, &sa, &ohup);
        sigaction(SIGTERM, &sa, &oterm);
        if ((pid = fork()) < 0) {
                fail("cannot fork", NULL);
                error = 1;
                goto out;
        }
        if (pid == 0) {
                sigaction(SIGINT, &oint, NULL);
                sigaction(SIGQUIT, &oquit, NULL);
                sigaction(SIGHUP, &ohup, NULL);
                sigaction(SIGTERM, &oterm, NULL);
                close(sysrootfd);
                if (setgid(rgid) != 0 || setuid(ruid) != 0 ||
                    (ruid != 0 && (setuid(0) == 0 || geteuid() == 0))) {
                        fail("cannot take the caller's ids", NULL);
                        _exit(125);
                }
                if (chdir(dir) != 0) {
                        fail("cannot change to", dir);
                        _exit(125);
                }
                execvp(argv[0], argv);
                fail("cannot run", argv[0]);
                _exit(errno == ENOENT ? 127 : 126);
        }
        child = pid;
        while (waitpid(pid, &status, 0) < 0) {
                if (errno != EINTR) {
                        fail("cannot wait", NULL);
                        status = 125 << 8;
                        break;
                }
        }
        child = 0;

out:
        /* The binds, newest first, inside the view; then the view. */
        while (--mounted >= 0) {
                if (unmount(binds[mounted].dst) != 0) {
                        fprintf(stderr, "bindroot: %s%s left mounted: %s\n",
                            view, binds[mounted].dst, strerror(errno));
                        error = 2;
                }
        }
        if (fchdir(sysrootfd) != 0 || chroot(".") != 0) {
                fail("cannot leave", view);
                return 125;
        }
        if (error == 2 || unmount(view) != 0) {
                if (error != 2)
                        fprintf(stderr, "bindroot: %s left mounted: %s\n",
                            view, strerror(errno));
                fprintf(stderr, "bindroot: bindroot -u %s removes it\n",
                    root);
                error = error == 1 ? 1 : 2;
        } else {
                rmdir(view);
        }
        if (error == 1)
                return 125;
        if (WIFSIGNALED(status))
                return 128 + WTERMSIG(status);
        return WEXITSTATUS(status);
}

/*
 * bindroot -u root: unmount the views of root that the caller made and
 * whose bindroot has gone, with what is mounted in them.
 */
struct mnt {
        char    special[PATH_MAX];
        char    at[PATH_MAX];
};

static int
by_depth(const void *a, const void *b)
{
        return (int)strlen(((const struct mnt *)b)->at) -
            (int)strlen(((const struct mnt *)a)->at);
}

static int
clean(char *root)
{
        static struct mnt m[MAXMOUNTS];
        char line[2 * PATH_MAX + 128], *rootreal, mine[24];
        int n = 0, status = 0;
        FILE *f;

        become(1);
        if ((rootreal = realpath(root, NULL)) == NULL) {
                fail("cannot resolve", root);
                return 125;
        }
        become(0);
        if ((f = fopen(MNTTAB, "r")) == NULL) {
                fail("cannot read", MNTTAB);
                return 125;
        }
        while (n < MAXMOUNTS && fgets(line, sizeof(line), f) != NULL) {
                char *sp = strtok(line, "\t"), *at = strtok(NULL, "\t");

                if (sp == NULL || at == NULL ||
                    strncmp(at, VIEWS "/", sizeof(VIEWS)) != 0 ||
                    strlen(sp) >= PATH_MAX || strlen(at) >= PATH_MAX)
                        continue;
                strcpy(m[n].special, sp);
                strcpy(m[n].at, at);
                n++;
        }
        fclose(f);
        snprintf(mine, sizeof(mine), "%u.", (unsigned)ruid);
        qsort(m, (size_t)n, sizeof(m[0]), by_depth);
        /* Each view of root: VIEWS/UID.PID, its special root's path. */
        for (int i = n - 1; i >= 0; i--) {
                const char *name = m[i].at + sizeof(VIEWS);
                char *end;
                long pid;
                size_t vlen;

                if (strcmp(m[i].special, rootreal) != 0 ||
                    strchr(name, '/') != NULL)
                        continue;
                if (ruid != 0 && strncmp(name, mine, strlen(mine)) != 0)
                        continue;
                if ((end = strchr(name, '.')) == NULL)
                        continue;
                pid = strtol(end + 1, &end, 10);
                if (*end != '\0' || pid <= 0)
                        continue;
                if (kill((pid_t)pid, 0) == 0 || errno == EPERM) {
                        fprintf(stderr, "bindroot: %s: in use by process "
                            "%ld\n", m[i].at, pid);
                        status = 1;
                        continue;
                }
                vlen = strlen(m[i].at);
                for (int j = 0; j < n; j++) {
                        if (j == i || strncmp(m[j].at, m[i].at, vlen) != 0 ||
                            m[j].at[vlen] != '/')
                                continue;
                        if (umount(m[j].at) != 0) {
                                fail("cannot unmount", m[j].at);
                                status = 1;
                        }
                }
                if (umount(m[i].at) != 0) {
                        fail("cannot unmount", m[i].at);
                        status = 1;
                } else {
                        rmdir(m[i].at);
                }
        }
        return status;
}

int
main(int argc, char **argv)
{
        char *dir = "/";
        int c, uflag = 0;

        ruid = getuid();
        rgid = getgid();
        if (geteuid() != 0) {
                fprintf(stderr, "bindroot: not installed set-user-ID "
                    "root\n");
                return 125;
        }
        while ((c = getopt(argc, argv, "+b:d:r:u")) != -1) {
                switch (c) {
                case 'b':
                        add_bind(optarg, 0);
                        break;
                case 'r':
                        add_bind(optarg, 1);
                        break;
                case 'd':
                        dir = optarg;
                        break;
                case 'u':
                        uflag = 1;
                        break;
                default:
                        usage();
                }
        }
        argc -= optind;
        argv += optind;
        if (uflag) {
                if (argc != 1 || nbinds != 0)
                        usage();
                return clean(argv[0]);
        }
        if (argc < 2)
                usage();
        return run(argv[0], dir, argv + 1);
}
