/* SPDX-License-Identifier: MIT */
/*
 * ukdm.h - ukdm, Ukiyo-e's display manager: its parts.
 *
 * Shared by every platform:
 *   - ukdm.c: the settings, the greeter's loop, the session started as
 *     the user once the login is checked, and back;
 *   - ukdm_greet.c: the greeter, drawn through the display API below: a
 *     panel with the host's name, a login and a password field, and a
 *     message;
 *   - ukdm_input.c: the keyboards and mice (/dev/input, evdev records),
 *     grabbed while the greeter shows, their keys typed as a US
 *     keyboard's.
 * One of each pair, chosen by the build:
 *   - the platform (struct below): ukdm_belka.c (Belka's display driver,
 *     skld, and its libdisplay) or ukdm_linux.c (KMS and the VTs);
 *   - the login check: ukdm_auth_shadow.c (/etc/shadow and crypt) or
 *     ukdm_auth_pam.c (PAM, which also opens the session: logind's).
 *
 * The display API is the part of Belka's libdisplay that the greeter
 * uses: <display.h> is Belka's own there, and src/dm/linux/display.h, the
 * same calls over KMS (ukdm_kms.c), on Linux.
 */

#ifndef UKIYOE_UKDM_H
#define UKIYOE_UKDM_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <display.h> /* Belka's libdisplay, or src/dm/linux/display.h */

#define UKDM_LOGINMAX   32
#define UKDM_PASSMAX    128

/* --- ukdm.c --- */

extern const char *prog;                /* "ukdm" */
extern int foreground;                  /* -f */
extern volatile sig_atomic_t stopping;  /* SIGTERM, SIGINT, SIGHUP */

/* To syslog (LOG_AUTH), and with -f to standard error as well. */
void say(int pri, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

struct user {
    uid_t   uid;
    gid_t   gid;
    char    name[UKDM_LOGINMAX + 1];
    char    home[256];
    char    shell[256];
};

/* --- The platform: ukdm_belka.c or ukdm_linux.c --- */

/* A setting of the platform's own from ukdm.conf: 1 if taken, 0 if it
 * is not one of its settings, -1 if the value is bad (or too long). */
int  plat_setting(const char *key, const char *val);
/* The settings read: 0, or -1 with the problem on standard error. */
int  plat_check(const char *config);
/* The host's name when gethostname gives none. */
const char *plat_hostname(void);
/* Where users' runtime folders go by default (XDG_RUNTIME_DIR). */
const char *plat_runtime(void);
/*
 * Connected to the display, starting whatever serves it if need be.
 * Blocks; NULL only once stopping is set.
 */
struct dsp *plat_connect(void);
/* Has the display gone (its driver ended)? Never blocks. */
int  plat_lost(void);
/* A child reaped while a session runs: 1 if it was the display's driver
 * (and the session must end). */
int  plat_reaped(pid_t pid, int status);
/*
 * In the session's child, still root: the display connection d handed
 * on as the platform does it, and "NAME=value" settings for the session
 * added with add (Belka's DSP_FD; Linux's XDG_SEAT and XDG_VTNR).
 * Returns the lowest descriptor the session does not keep: every one
 * from it up is closed.
 */
int  plat_session(struct dsp *d,
                  void (*add)(const char *name, const char *val));
/* The session's terminal and seat for the login records and PAM (NULL
 * when there are none), and its VT (0 if none). */
const char *plat_tty(void);
const char *plat_seat(void);
int  plat_vt(void);
/* Everything let go: ukdm is stopping. */
void plat_stop(void);
/* -p: the display ukdm would use, on standard output. 0, or 1. */
int  plat_probe(void);
/* Where ukdm hands the input devices to the session's user and takes
 * them back (ukdm_devices.c), their folder; NULL where a seat manager
 * does it (Linux, with logind). */
const char *plat_devices(void);

/* --- The login check: ukdm_auth_shadow.c or ukdm_auth_pam.c --- */

/* The login checked: NULL and *u, or a reason for the greeter. */
const char *auth_check(const char *name, const char *pass, struct user *u);
/*
 * In the session's process, as root with the user's groups set: the
 * session opened (PAM's open_session, which registers it with logind),
 * and the settings for its environment added with add. 1 if a session
 * was opened (this process must then stay to close it), 0 if there is
 * none to open, -1 if it failed.
 */
int  auth_open(const struct user *u,
               void (*add)(const char *name, const char *val));
/* The same process, once the user's program has ended. */
void auth_close(void);
/* In ukdm, once the session's process has its own copy: ours dropped. */
void auth_forget(void);

/* What a key typed means to the greeter. */
enum {
    K_NONE = 0,
    K_CHAR,                 /* ch */
    K_BACKSPACE,
    K_TAB,                  /* the next field */
    K_BACKTAB,              /* the previous one */
    K_ENTER,
    K_CLEAR,                /* Escape, ^U: the field emptied */
};

struct key {
    int             k;
    char            ch;
};

/* --- ukdm_input.c --- */

#define INPUT_MAX       16

struct input {
    int             fd[INPUT_MAX];
    char            *path[INPUT_MAX];
    int             n;
    const char      *const *only;   /* -i: these, not /dev/input */
    int             shift, caps, ctrl;
    int             dx, dy, click;  /* the pointer's, since read */
};

void input_init(struct input *, const char *const *only);
void input_scan(struct input *);        /* new devices opened, grabbed */
void input_release(struct input *);     /* each let go and closed */
/*
 * Device i's events read: the keys typed into keys (at most max; their
 * number returned), its motion and clicks added to dx, dy and click.
 * A device gone is closed.
 */
int input_read(struct input *, int i, struct key *keys, int max);

/* --- ukdm_devices.c --- */

struct devices {
    const char      *dir;           /* /dev/input */
    uid_t           root_uid;       /* their owner while the login shows */
    gid_t           root_gid;
    int             any;            /* regular files too (for tests) */
};

/* Each eventN made uid's (or root's again), mode 0600: the number
 * changed, or -1 if the folder cannot be read. */
int devs_give(const struct devices *, uid_t uid, gid_t gid);
int devs_take(const struct devices *);
/* Every open of each eventN revoked: the number, or -1 (errno: ENOSYS
 * where the system cannot revoke). */
int devs_revoke(const struct devices *);

/* --- ukdm_greet.c --- */

struct greeter {
    struct dsp      *d;
    struct dsp_buf  buf[2];
    int             nbuf;
    int             back;           /* the buffer to draw next */
    int             drawn[2];       /* each drawn whole once */
    int             busy;           /* a present not yet shown */
    int             dirty;
    uint32_t        w, h;
    int             scale;
    int             px, py, pw, ph; /* the panel */
    int             curx, cury;
    int             focus;          /* 0: login, 1: password */
    char            host[64];
    char            login[UKDM_LOGINMAX + 1];
    char            pass[UKDM_PASSMAX + 1];
    char            msg[96];
};

/* The greeter up on d: its mode set, buffers made. 0, or -1 (errno). */
int greet_open(struct greeter *, struct dsp *, const char *host);
/* Its buffers freed and cursor hidden: the display as the console's. */
void greet_close(struct greeter *);
/* Drawn and presented, if it has changed and no present waits. */
int greet_draw(struct greeter *);
/* The driver's events read: 0, or -1 if the connection is lost. */
int greet_events(struct greeter *);
/* A key typed: 1 if it asks to log in (Enter on the password). */
int greet_key(struct greeter *, const struct key *);
/* The pointer moved by dx, dy and clicked click times. */
void greet_pointer(struct greeter *, int dx, int dy, int click);
void greet_message(struct greeter *, const char *);
void greet_clear(struct greeter *, int all);

#endif /* UKIYOE_UKDM_H */
