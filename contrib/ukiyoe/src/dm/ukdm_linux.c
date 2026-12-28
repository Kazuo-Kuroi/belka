/* SPDX-License-Identifier: MIT */
/*
 * ukdm_linux.c - ukdm's platform on Linux: the greeter on its own VT,
 * drawn through KMS (ukdm_kms.c) as the card's DRM master.
 *
 * ukdm brings its VT to the front and puts it in graphics mode, so the
 * console does not draw over the greeter; the keyboards are grabbed
 * (ukdm_input.c), so Ctrl+Alt+Fn does not switch away from it. For the
 * session it lets the card go: the session's server (ukiyoe --backend
 * kms) takes it, through logind when PAM opened a logind session for it
 * on this VT and seat (XDG_SEAT, XDG_VTNR), or directly, as a member of
 * the video and input groups, otherwise.
 *
 * Settings: card (a /dev/dri/cardN; empty, the first with a connected
 * output), vt (the VT, 7 by default; 0 leaves the VTs alone) and seat
 * (seat0).
 */

#define _GNU_SOURCE

#include <sys/ioctl.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <linux/kd.h>
#include <linux/vt.h>

#include "ukdm.h"

static struct {
    char    card[64];
    char    seat[32];
    int     vt;
} conf = {
    "", "seat0", 7,
};

static int tty = -1;
static char tty_path[32];

int plat_setting(const char *key, const char *val)
{
    if (strcmp(key, "card") == 0 || strcmp(key, "seat") == 0) {
        char *dst = key[0] == 'c' ? conf.card : conf.seat;
        size_t size = key[0] == 'c' ? sizeof(conf.card) : sizeof(conf.seat);

        if (strlen(val) >= size)
            return -1;
        strcpy(dst, val);
        return 1;
    }
    if (strcmp(key, "vt") == 0) {
        char *end;
        long v = strtol(val, &end, 10);

        if (*val == '\0' || *end != '\0' || v < 0 || v > 63)
            return -1;
        conf.vt = (int)v;
        return 1;
    }
    return 0;
}

int plat_check(const char *config)
{
    if (conf.seat[0] == '\0') {
        fprintf(stderr, "%s: %s: no seat\n", prog, config);
        return -1;
    }
    return 0;
}

const char *plat_hostname(void)
{
    return "Linux";
}

const char *plat_runtime(void)
{
    return "/run/user";
}

/* ukdm's VT in front and in graphics mode. 0, or -1 (said). */
static int take_vt(void)
{
    if (conf.vt == 0)
        return 0;
    if (tty < 0) {
        snprintf(tty_path, sizeof(tty_path), "/dev/tty%d", conf.vt);
        if ((tty = open(tty_path, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) {
            say(LOG_ERR, "%s: %s", tty_path, strerror(errno));
            return -1;
        }
    }
    if (ioctl(tty, VT_ACTIVATE, conf.vt) != 0 ||
        ioctl(tty, VT_WAITACTIVE, conf.vt) != 0) {
        say(LOG_ERR, "%s: cannot switch to it: %s", tty_path,
            strerror(errno));
        return -1;
    }
    if (ioctl(tty, KDSETMODE, KD_GRAPHICS) != 0)
        say(LOG_WARNING, "%s: graphics mode: %s", tty_path,
            strerror(errno));
    return 0;
}

struct dsp *plat_connect(void)
{
    int said = 0;

    for (;;) {
        struct dsp *d;

        if (stopping)
            return NULL;
        if (take_vt() == 0) {
            if ((d = dsp_open(conf.card[0] != '\0' ? conf.card : NULL)) !=
                NULL)
                return d;
            if (!said)
                say(LOG_ERR, "the display: %s%s", strerror(errno),
                    errno == EBUSY ? " (another program has it)" : "");
            said = 1;
        }
        sleep(2);
    }
}

int plat_lost(void)
{
    return 0;
}

int plat_reaped(pid_t pid, int status)
{
    (void)pid;
    (void)status;
    return 0;
}

int plat_session(struct dsp *d,
                 void (*add)(const char *name, const char *val))
{
    char num[16];

    dsp_detach(d);              /* the card is the session's to take */
    if (tty >= 0)
        close(tty);
    add("XDG_SEAT", conf.seat);
    if (conf.vt > 0) {
        snprintf(num, sizeof(num), "%d", conf.vt);
        add("XDG_VTNR", num);
    }
    return 3;
}

const char *plat_tty(void)
{
    return conf.vt > 0 ? tty_path : NULL;
}

const char *plat_seat(void)
{
    return conf.seat;
}

int plat_vt(void)
{
    return conf.vt;
}

void plat_stop(void)
{
    if (tty >= 0) {
        (void)ioctl(tty, KDSETMODE, KD_TEXT);
        close(tty);
        tty = -1;
    }
}

const char *plat_devices(void)
{
    return NULL;            /* logind's, with PAM; else the input group */
}

int plat_probe(void)
{
    if (dsp_probe(conf.card[0] != '\0' ? conf.card : NULL, stdout) != 0) {
        fprintf(stderr, "%s: %s: %s\n", prog,
                conf.card[0] != '\0' ? conf.card : "no card with a "
                "connected output", strerror(errno));
        return 1;
    }
    printf("vt: %d\nseat: %s\n", conf.vt, conf.seat);
    return 0;
}
