/* SPDX-License-Identifier: MIT */
/*
 * ukdm_devices.c - the input devices handed to the session's user and
 * taken back, on platforms where no seat manager does it (Belka).
 *
 * While the login shows, every eventN in the folder is root's, mode
 * 0600; while a session runs, its user's, mode 0600, so that the
 * session's display server can open them. Nothing is remembered between
 * calls: taking back sets root's ownership whatever it was, so it also
 * mends devices a ukdm that died mid-session left with a user.
 *
 * Taking a device back does not close what the user's programs opened.
 * devs_revoke() does, with revoke(2) where the system has it, before the
 * greeter opens the devices: no program left from a session can read
 * the next login or hold a device grabbed.
 *
 * Only character devices are touched, by their names (lchown, so a link
 * is never followed; the folder is root's, so a name cannot be swapped
 * under us). POSIX.1-2001 only.
 */
#define _DEFAULT_SOURCE

#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ukdm.h"

/* Each eventN in d's folder that may be changed: f(path) for each, the
 * count of those for which it returned 0, or -1 if the folder cannot be
 * read. */
static int each(const struct devices *d,
                int (*f)(const struct devices *, const char *, void *),
                void *arg)
{
    char path[300];
    struct dirent *e;
    struct stat st;
    DIR *dir;
    int n = 0;

    if ((dir = opendir(d->dir)) == NULL)
        return -1;
    while ((e = readdir(dir)) != NULL) {
        if (strncmp(e->d_name, "event", 5) != 0)
            continue;
        snprintf(path, sizeof(path), "%s/%s", d->dir, e->d_name);
        if (lstat(path, &st) != 0)
            continue;
        if (!(S_ISCHR(st.st_mode) || (d->any && S_ISREG(st.st_mode))))
            continue;
        if (f(d, path, arg) == 0)
            n++;
    }
    closedir(dir);
    return n;
}

struct owner {
    uid_t uid;
    gid_t gid;
};

static int own(const struct devices *d, const char *path, void *arg)
{
    const struct owner *o = arg;

    (void)d;
    if (lchown(path, o->uid, o->gid) != 0)
        return -1;
    return chmod(path, 0600);
}

int devs_give(const struct devices *d, uid_t uid, gid_t gid)
{
    struct owner o = { uid, gid };

    return each(d, own, &o);
}

int devs_take(const struct devices *d)
{
    struct owner o = { d->root_uid, d->root_gid };

    return each(d, own, &o);
}

#ifdef UKDM_HAVE_REVOKE
static int revoke_one(const struct devices *d, const char *path, void *arg)
{
    int *err = arg;

    (void)d;
    if (revoke(path) == 0)
        return 0;
    if (*err == 0)
        *err = errno;
    return -1;
}
#endif

int devs_revoke(const struct devices *d)
{
#ifdef UKDM_HAVE_REVOKE
    int err = 0, n = each(d, revoke_one, &err);

    if (n < 0 || err == 0)
        return n;
    errno = err;
    return -1;
#else
    (void)d;
    errno = ENOSYS;
    return -1;
#endif
}
