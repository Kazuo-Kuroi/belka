/* SPDX-License-Identifier: MIT */
/*
 * ukdm_input.c - the greeter's input: every /dev/input/eventN, each
 * grabbed (EVIOCGRAB) so that its keys do not also type on the console,
 * read as Belka's evdev records. Keys are typed as a US keyboard's, with
 * Shift and Caps Lock; Control-U clears a field. Relative motion moves
 * the pointer, and the left button's press is a click.
 *
 * Before it grabs a device, ukdm revokes every other open of it
 * (EVIOCREVOKEALL), so that nothing left from a session can read the
 * next login or hold the device.
 *
 * While a session runs, the devices are its user's (input_give): their
 * owner, mode 0600, so that the session's display server opens them;
 * those that come during the session are given as they come. After it,
 * they are root's again (input_take), and revoked as the greeter opens
 * them.
 *
 * ukdm -i names the devices instead (a FIFO of records, for the tests),
 * which are opened as they are, not revoked or grabbed, but given and
 * taken as the devices are.
 */

#define _DEFAULT_SOURCE

#include <sys/ioctl.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/input.h>

#include "ukdm.h"

/* A US keyboard's keys, from KEY_1 (2) to KEY_SPACE (57). */
static const char plain[] =
    "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`"
    "\0" "\\zxcvbnm,./" "\0" "*" "\0" " ";
static const char shifted[] =
    "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0" "ASDFGHJKL:\"~"
    "\0" "|ZXCVBNM<>?" "\0" "*" "\0" " ";

void input_init(struct input *in, const char *const *only)
{
    memset(in, 0, sizeof(*in));
    in->only = only;
}

static int known(const struct input *in, const char *path)
{
    for (int i = 0; i < in->n; i++)
        if (strcmp(in->path[i], path) == 0)
            return 1;
    return 0;
}

static void add(struct input *in, const char *path)
{
    int fd;

    if (in->n == INPUT_MAX || known(in, path))
        return;
    if ((fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
        return;
#ifdef EVIOCREVOKEALL
    /* Every other open ended: a session's, and its grab. */
    if (in->only == NULL)
        (void)ioctl(fd, EVIOCREVOKEALL, 0);
#endif
    if (in->only == NULL && ioctl(fd, EVIOCGRAB, 1) != 0) {
        close(fd);              /* another has it */
        return;
    }
    if ((in->path[in->n] = strdup(path)) == NULL) {
        close(fd);
        return;
    }
    in->fd[in->n++] = fd;
}

void input_scan(struct input *in)
{
    char path[300];
    struct dirent *e;
    DIR *dir;

    if (in->only != NULL) {
        for (const char *const *p = in->only; *p != NULL; p++)
            add(in, *p);
        return;
    }
    if ((dir = opendir("/dev/input")) == NULL)
        return;
    while ((e = readdir(dir)) != NULL)
        if (strncmp(e->d_name, "event", 5) == 0) {
            snprintf(path, sizeof(path), "/dev/input/%s",
                     e->d_name);
            add(in, path);
        }
    closedir(dir);
}

static void drop(struct input *in, int i)
{
    if (in->only == NULL)
        (void)ioctl(in->fd[i], EVIOCGRAB, 0);
    close(in->fd[i]);
    free(in->path[i]);
    in->n--;
    in->fd[i] = in->fd[in->n];
    in->path[i] = in->path[in->n];
}

/* Each device's path: f(path, arg) for each, /dev/input's or -i's. */
static void each_device(const struct input *in, void (*f)(const char *,
                        const void *), const void *arg)
{
    char path[300];
    struct dirent *e;
    DIR *dir;

    if (in->only != NULL) {
        for (const char *const *p = in->only; *p != NULL; p++)
            f(*p, arg);
        return;
    }
    if ((dir = opendir("/dev/input")) == NULL)
        return;
    while ((e = readdir(dir)) != NULL)
        if (strncmp(e->d_name, "event", 5) == 0) {
            snprintf(path, sizeof(path), "/dev/input/%s",
                     e->d_name);
            f(path, arg);
        }
    closedir(dir);
}

static void own(const char *path, const void *arg)
{
    const uid_t *uid = arg;
    struct stat sb;

    /* Not again, nor through a link: only the nodes as they are. */
    if (lstat(path, &sb) != 0 || (!S_ISCHR(sb.st_mode) &&
        !S_ISFIFO(sb.st_mode)))
        return;
    if (sb.st_uid != *uid && chown(path, *uid, (gid_t)-1) != 0)
        return;
    if ((sb.st_mode & 07777) != 0600)
        (void)chmod(path, 0600);
}

void input_give(const struct input *in, uid_t uid)
{
    each_device(in, own, &uid);
}

void input_take(const struct input *in)
{
    uid_t root = 0;

    each_device(in, own, &root);
}

void input_release(struct input *in)
{
    while (in->n > 0)
        drop(in, in->n - 1);
    in->shift = in->caps = in->ctrl = 0;
    in->dx = in->dy = in->click = 0;
}

/* A key pressed (or repeated): what it types, if anything. */
static struct key press(struct input *in, unsigned int code)
{
    struct key k = { K_NONE, 0 };
    char c;

    switch (code) {
    case KEY_BACKSPACE:
        k.k = K_BACKSPACE;
        return k;
    case KEY_TAB:
        k.k = in->shift ? K_BACKTAB : K_TAB;
        return k;
    case KEY_ENTER:
    case KEY_KPENTER:
        k.k = K_ENTER;
        return k;
    case KEY_ESC:
        k.k = K_CLEAR;
        return k;
    case KEY_CAPSLOCK:
        in->caps ^= 1;
        return k;
    default:
        break;
    }
    if (code >= sizeof(plain) - 1)
        return k;
    c = in->shift ? shifted[code] : plain[code];
    if (c >= 'a' && c <= 'z' && in->caps)
        c = (char)(c - 'a' + 'A');
    else if (c >= 'A' && c <= 'Z' && in->caps)
        c = (char)(c - 'A' + 'a');
    if (c == '\0')
        return k;
    if (in->ctrl) {
        if (c == 'u' || c == 'U')
            k.k = K_CLEAR;
        return k;
    }
    k.k = K_CHAR;
    k.ch = c;
    return k;
}

int input_read(struct input *in, int i, struct key *keys, int max)
{
    struct input_event ev[32];
    int nk = 0;

    for (;;) {
        ssize_t r = read(in->fd[i], ev, sizeof(ev));

        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno == EAGAIN)
            return nk;
        if (r <= 0) {
            drop(in, i);    /* gone, or the FIFO's end */
            return nk;
        }
        for (size_t j = 0; j < (size_t)r / sizeof(ev[0]); j++) {
            const struct input_event *e = &ev[j];

            if (e->type == EV_REL && e->code == REL_X)
                in->dx += e->value;
            else if (e->type == EV_REL && e->code == REL_Y)
                in->dy += e->value;
            else if (e->type == EV_KEY && e->code == BTN_LEFT &&
                     e->value == 1)
                in->click++;
            else if (e->type == EV_KEY && (e->code == KEY_LEFTSHIFT ||
                                           e->code == KEY_RIGHTSHIFT))
                in->shift = e->value != 0;
            else if (e->type == EV_KEY && (e->code == KEY_LEFTCTRL ||
                                           e->code == KEY_RIGHTCTRL))
                in->ctrl = e->value != 0;
            else if (e->type == EV_KEY && e->value != 0 &&
                     nk < max) {
                struct key k = press(in, e->code);

                if (k.k != K_NONE)
                    keys[nk++] = k;
            }
        }
    }
}
