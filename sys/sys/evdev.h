/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * Input event devices, as their drivers see them (dev/input/evdev.c):
 * a keyboard or pointing device registers a struct evdev of its own,
 * saying which events it may send, and is /dev/input/eventN from then
 * on. It sends a frame of events (evdev_push), then ends it
 * (evdev_sync); evdev_push and evdev_sync may be called from interrupt
 * context. See <sys/input.h> for what a reader sees.
 */

#ifndef _SYS_EVDEV_H_
#define _SYS_EVDEV_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/input.h>
#include <sys/poll.h>
#include <sys/spinlock.h>
#include <sys/synch.h>

#define EVDEV_MAX       32              /* devices, /dev/input/event0-31 */
#define EVDEV_QLEN      512             /* events queued for the readers */
#define EVDEV_NAMELEN   64

#define EVDEV_BITS(n)   (((n) + 8) / 8)

struct evdev {
        char            ev_name[EVDEV_NAMELEN];
        struct input_id ev_id;
        uint8_t         ev_types[EVDEV_BITS(EV_MAX)];
        uint8_t         ev_keys[EVDEV_BITS(KEY_MAX)];
        uint8_t         ev_rels[EVDEV_BITS(REL_MAX)];
        uint8_t         ev_leds[EVDEV_BITS(LED_MAX)];
        uint8_t         ev_abss[EVDEV_BITS(ABS_MAX)];
        uint8_t         ev_props[EVDEV_BITS(INPUT_PROP_MAX)];
        int             ev_unit;        /* -1 until registered */

        /* Under ev_lock: */
        struct spinlock ev_lock;
        uint8_t         ev_keydown[EVDEV_BITS(KEY_MAX)];
        uint8_t         ev_ledon[EVDEV_BITS(LED_MAX)];
        struct input_absinfo ev_abs[ABS_MAX + 1];       /* values too */
        struct input_event ev_q[EVDEV_QLEN];
        unsigned int    ev_head;        /* the oldest */
        unsigned int    ev_ready;       /* in whole frames, for readers */
        unsigned int    ev_count;       /* and the frame being sent */
        struct timeval  ev_ftime;       /* the frame's time */
        int             ev_dropped;     /* a SYN_DROPPED to read first */
        int             ev_skip;        /* the rest of a lost frame */
        unsigned int    ev_opens;
        int             ev_grab;        /* grabbed: not for the console */
        struct sv       ev_sv;          /* readers */
        struct pollhead ev_ph;
};

/* name, as EVIOCGNAME gives it; the bus and ids, as EVIOCGID. */
void evdev_init(struct evdev *, const char *, uint16_t, uint16_t, uint16_t);
/* The device may send type with code (for EV_KEY, EV_REL, EV_LED). */
void evdev_support(struct evdev *, unsigned int, unsigned int);
void evdev_prop(struct evdev *, unsigned int);
/* An absolute axis it may send, from min to max (units per mm, or 0). */
void evdev_abs(struct evdev *, unsigned int, int32_t, int32_t, int32_t);
/* /dev/input/eventN from now on: N, or -1 if there are EVDEV_MAX. */
int evdev_register(struct evdev *);
void evdev_push(struct evdev *, unsigned int, unsigned int, int32_t);
void evdev_sync(struct evdev *);
/* Whether a reader has grabbed it (a keyboard then leaves the console). */
int evdev_grabbed(struct evdev *);

/* devfs's /dev/input (fs/devfs). */
struct uio;
struct evdev *evdev_unit(unsigned int);
int evdev_open(struct evdev *);
void evdev_close(struct evdev *);
int evdev_read(struct evdev *, struct uio *, int);
int evdev_ioctl(struct evdev *, unsigned long, uint64_t);
int evdev_poll(struct evdev *, short, short *, struct pollhead **);

/* Up to n whole-frame records taken from the queue (self-tests). */
size_t evdev_take(struct evdev *, struct input_event *, size_t);
int evdev_selftest(void);

#endif /* _SYS_EVDEV_H_ */
