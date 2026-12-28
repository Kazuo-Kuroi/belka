/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * inputtest: the input event devices (<sys/input.h>) as a program sees
 * them. The test boot has USB, virtio and PS/2 input devices; each is a
 * /dev/input/eventN, which this finds, asks what it is (EVIOCGVERSION,
 * EVIOCGID, EVIOCGNAME, EVIOCGBIT, EVIOCGPROP, EVIOCGKEY, EVIOCGABS),
 * and reads without blocking (nothing is typed or moved, so EAGAIN,
 * and poll says nothing to read), grabs (once at a time), and revokes
 * (EVIOCREVOKEALL, the superuser's only, and EVIOCREVOKE, and revoke(2)
 * of the node). It prints only "inputtest: N failures".
 */

#define _DEFAULT_SOURCE                 /* revoke */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../sys/sys/input.h"

static int failures;

static void
check(int ok, const char *what, const char *dev)
{
        if (!ok) {
                printf("inputtest: FAIL: %s: %s (%s)\n", dev, what,
                    strerror(errno));
                failures++;
        }
}

static void revoking(const char *, int);

static int
bit(const unsigned char *b, unsigned int n)
{
        return b[n / 8] >> (n % 8) & 1;
}

/* One device: 1 if a mouse, 2 if a keyboard, 3 if a tablet, or 0. */
static int
device(const char *path)
{
        unsigned char types[EV_MAX / 8 + 1], keys[KEY_MAX / 8 + 1];
        unsigned char rels[REL_MAX / 8 + 1], props[INPUT_PROP_MAX / 8 + 1];
        unsigned char abss[ABS_MAX / 8 + 1];
        struct input_absinfo ai;
        struct input_event ev[4];
        struct input_id id;
        struct pollfd p;
        char name[64];
        int fd, fd2, v, kind = 0;

        if ((fd = open(path, O_RDONLY | O_NONBLOCK)) < 0) {
                check(0, "open", path);
                return 0;
        }
        check(ioctl(fd, EVIOCGVERSION, &v) == 0 && v == EV_VERSION,
            "EVIOCGVERSION", path);
        check(ioctl(fd, EVIOCGID, &id) == 0 && (id.bustype == BUS_USB ||
            id.bustype == BUS_I8042 || id.bustype == BUS_VIRTUAL),
            "EVIOCGID: a USB, PS/2 or virtio device", path);
        memset(name, 0, sizeof(name));
        check(ioctl(fd, EVIOCGNAME(sizeof(name)), name) == 0 &&
            name[0] != '\0', "EVIOCGNAME", path);
        memset(types, 0, sizeof(types));
        memset(keys, 0, sizeof(keys));
        memset(rels, 0, sizeof(rels));
        memset(props, 0, sizeof(props));
        check(ioctl(fd, EVIOCGBIT(0, sizeof(types)), types) == 0 &&
            bit(types, EV_SYN) && bit(types, EV_KEY), "EVIOCGBIT: types",
            path);
        check(ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) == 0,
            "EVIOCGBIT: keys", path);
        check(ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rels)), rels) == 0,
            "EVIOCGBIT: relative axes", path);
        check(ioctl(fd, EVIOCGPROP(sizeof(props)), props) == 0,
            "EVIOCGPROP", path);
        memset(abss, 0, sizeof(abss));
        check(ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abss)), abss) == 0,
            "EVIOCGBIT: absolute axes", path);
        memset(&ai, 0, sizeof(ai));
        if (bit(types, EV_ABS) && bit(abss, ABS_X) && bit(abss, ABS_Y) &&
            bit(keys, BTN_LEFT)) {
                check(ioctl(fd, EVIOCGABS(ABS_X), &ai) == 0 &&
                    ai.maximum > ai.minimum, "EVIOCGABS: X's extent", path);
                kind = 3;
        } else if (bit(keys, BTN_LEFT) && bit(rels, REL_X) &&
            bit(rels, REL_Y) &&
            bit(types, EV_REL) && bit(props, INPUT_PROP_POINTER))
                kind = 1;
        else if (bit(keys, KEY_A) && bit(keys, KEY_ENTER) &&
            bit(keys, KEY_LEFTSHIFT))
                kind = 2;
        check(kind != 0, "a mouse, a keyboard or a tablet", path);
        memset(keys, 0xff, sizeof(keys));
        check(ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) == 0 &&
            !bit(keys, KEY_A) && !bit(keys, BTN_LEFT),
            "EVIOCGKEY: nothing held", path);

        errno = 0;
        check(read(fd, ev, sizeof(ev)) < 0 && errno == EAGAIN,
            "read without blocking: EAGAIN", path);
        errno = 0;
        check(read(fd, ev, sizeof(ev[0]) - 1) < 0 && errno == EINVAL,
            "read of less than a record: EINVAL", path);
        p.fd = fd;
        p.events = POLLIN;
        p.revents = 0;
        check(poll(&p, 1, 0) == 0, "poll: nothing to read", path);

        check(ioctl(fd, EVIOCGRAB, 1) == 0, "EVIOCGRAB", path);
        fd2 = open(path, O_RDONLY | O_NONBLOCK);
        errno = 0;
        check(fd2 >= 0 && ioctl(fd2, EVIOCGRAB, 1) < 0 && errno == EBUSY,
            "a second grab: EBUSY", path);
        check(ioctl(fd, EVIOCGRAB, 0) == 0, "EVIOCGRAB, 0", path);
        if (fd2 >= 0) {
                check(ioctl(fd2, EVIOCGRAB, 1) == 0,
                    "grabbed by the other open once let go", path);
                check(ioctl(fd2, EVIOCGRAB, 0) == 0, "and let go", path);
                close(fd2);
        }
        check(ioctl(fd, EVIOCGRAB, 1) == 0, "grabbed again", path);
        errno = 0;
        check(ioctl(fd, 0x5401, &v) < 0, "another ioctl refused", path);
        revoking(path, fd);
        close(fd);
        return kind;
}

/*
 * Revoking, fd being an open that has the device grabbed: another
 * user's EVIOCREVOKEALL is EPERM; the superuser's, through another open,
 * ends fd (ENODEV; POLLHUP, as it is open only to read) and its grab;
 * EVIOCREVOKE ends the open it is made on.
 */
static void revoke_node(const char *);

static void
revoking(const char *path, int fd)
{
        struct input_event ev[4];
        struct pollfd p;
        pid_t pid;
        int fd2, st = -1;

        if ((fd2 = open(path, O_RDONLY | O_NONBLOCK)) < 0) {
                check(0, "a second open, to revoke", path);
                return;
        }
        if ((pid = fork()) == 0) {
                if (setuid(100) != 0)
                        _exit(2);
                _exit(ioctl(fd2, EVIOCREVOKEALL, 0) < 0 && errno == EPERM ?
                    0 : 1);
        }
        errno = 0;
        check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0, "EVIOCREVOKEALL, not root: EPERM", path);
        check(ioctl(fd2, EVIOCREVOKEALL, 0) == 0, "EVIOCREVOKEALL", path);
        errno = 0;
        check(read(fd, ev, sizeof(ev)) < 0 && errno == ENODEV,
            "a revoked open reads ENODEV", path);
        p.fd = fd;
        p.events = POLLIN;
        p.revents = 0;
        check(poll(&p, 1, 0) == 1 && p.revents == POLLHUP,
            "a revoked open polls POLLHUP", path);
        errno = 0;
        check(ioctl(fd, EVIOCGRAB, 1) < 0 && errno == ENODEV,
            "a revoked open's ioctls: ENODEV", path);
        check(ioctl(fd2, EVIOCGRAB, 1) == 0 && ioctl(fd2, EVIOCGRAB, 0) == 0,
            "the revoked open's grab ended", path);
        errno = 0;
        check(read(fd2, ev, sizeof(ev)) < 0 && errno == EAGAIN,
            "the revoker still reads", path);
        errno = 0;
        check(ioctl(fd2, EVIOCREVOKE, 1) < 0 && errno == EINVAL,
            "EVIOCREVOKE, 1: EINVAL", path);
        errno = 0;
        check(ioctl(fd2, EVIOCREVOKE, 0) == 0 &&
            read(fd2, ev, sizeof(ev)) < 0 && errno == ENODEV,
            "EVIOCREVOKE ends its own open", path);
        close(fd2);
        revoke_node(path);
}

/*
 * revoke(2) of the node: another user's (the node is root's) is EPERM;
 * root's ends every open, the caller's too, and a new open reads.
 */
static void
revoke_node(const char *path)
{
        struct input_event ev[4];
        struct pollfd p;
        pid_t pid;
        int a, b, c, st = -1;

        a = open(path, O_RDONLY | O_NONBLOCK);
        b = open(path, O_RDONLY | O_NONBLOCK);
        if (a < 0 || b < 0) {
                check(0, "two opens, for revoke(2)", path);
                return;
        }
        if ((pid = fork()) == 0) {
                if (setuid(100) != 0)
                        _exit(2);
                _exit(revoke(path) < 0 && errno == EPERM ? 0 : 1);
        }
        errno = 0;
        check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0, "revoke(2), not the owner: EPERM", path);
        errno = 0;
        check(read(a, ev, sizeof(ev)) < 0 && errno == EAGAIN,
            "not revoked by the refusal", path);
        check(revoke(path) == 0, "revoke(2)", path);
        errno = 0;
        check(read(a, ev, sizeof(ev)) < 0 && errno == ENODEV &&
            read(b, ev, sizeof(ev)) < 0 && errno == ENODEV,
            "revoke(2) ends every open", path);
        p.fd = b;
        p.events = POLLIN;
        p.revents = 0;
        check(poll(&p, 1, 0) == 1 && p.revents == POLLHUP,
            "a revoked open polls POLLHUP", path);
        c = open(path, O_RDONLY | O_NONBLOCK);
        errno = 0;
        check(c >= 0 && read(c, ev, sizeof(ev)) < 0 && errno == EAGAIN,
            "a new open after revoke(2) reads", path);
        if (c >= 0)
                close(c);
        close(a);
        close(b);
}

int
main(void)
{
        DIR *d;
        struct dirent *de;
        int mice = 0, kbds = 0, tablets = 0;

        if ((d = opendir("/dev/input")) == NULL) {
                check(0, "opendir", "/dev/input");
        } else {
                while ((de = readdir(d)) != NULL) {
                        char path[300];
                        int k;

                        if (strncmp(de->d_name, "event", 5) != 0)
                                continue;
                        snprintf(path, sizeof(path), "/dev/input/%s",
                            de->d_name);
                        k = device(path);
                        mice += k == 1;
                        kbds += k == 2;
                        tablets += k == 3;
                }
                closedir(d);
        }
        errno = 0;
        check(mice >= 1, "a mouse found", "/dev/input");
        check(kbds >= 1, "a keyboard found", "/dev/input");
        check(tablets >= 1, "a tablet found (report protocol)", "/dev/input");
        errno = 0;
        check(open("/dev/input/event31", O_RDONLY) < 0 && errno == ENOENT,
            "an unused node: ENOENT", "/dev/input/event31");
        check(open("/dev/input/event01", O_RDONLY) < 0,
            "a leading zero: not a node", "/dev/input/event01");
        errno = 0;
        check(revoke("/dev/null") < 0 && errno == ENOTSUP,
            "revoke(2) of a device that cannot: ENOTSUP", "/dev/null");
        errno = 0;
        check(revoke("/tmp") < 0 && errno == EINVAL,
            "revoke(2) of a directory: EINVAL", "/tmp");
        printf("inputtest: %d failures\n", failures);
        return failures != 0;
}
