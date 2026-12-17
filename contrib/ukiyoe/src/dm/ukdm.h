/* SPDX-License-Identifier: MIT */
/*
 * ukdm.h - ukdm, Ukiyo-e's display manager on Belka: its parts.
 *
 *   - ukdm.c: the driver it starts (skld -S), the login checked, the
 *     session started with the display handed to it, and back;
 *   - ukdm_greet.c: the greeter, drawn through libdisplay: a panel with the
 *     host's name, a login and a password field, and a message;
 *   - ukdm_input.c: the keyboards and mice (/dev/input), grabbed while the
 *     greeter shows, their keys typed as a US keyboard's.
 */

#ifndef UKIYOE_UKDM_H
#define UKIYOE_UKDM_H

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include <display.h> /* Belka's libdisplay */

#define UKDM_LOGINMAX   32
#define UKDM_PASSMAX    128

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
/* Each device the user's (owner, 0600), as new ones come; root's again. */
void input_give(const struct input *, uid_t);
void input_take(const struct input *);
/*
 * Device i's events read: the keys typed into keys (at most max; their
 * number returned), its motion and clicks added to dx, dy and click.
 * A device gone is closed.
 */
int input_read(struct input *, int i, struct key *keys, int max);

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
