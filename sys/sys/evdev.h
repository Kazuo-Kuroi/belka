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
 * context. Each open is a client with a queue of its own; a grab sends
 * the events to the grabbing client only. See <sys/input.h> for what a
 * reader sees.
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
#define EVDEV_QLEN      512             /* events queued for each open */
#define EVDEV_NAMELEN   64

#define EVDEV_BITS(n)   (((n) + 8) / 8)

struct evdev;

/*
 * An open of a device (a client): its own queue of the device's events,
 * on the device's list. Its fields are under the device's ev_lock.
 */
struct evdev_client {
        struct evdev    *ec_ev;
        struct evdev_client *ec_next;
        struct input_event ec_q[EVDEV_QLEN];
        unsigned int    ec_head;        /* the oldest */
        unsigned int    ec_ready;       /* in whole frames, for reading */
        unsigned int    ec_count;       /* and the frame being sent */
        int             ec_dropped;     /* a SYN_DROPPED to read first */
        int             ec_skip;        /* the rest of a lost frame */
        int             ec_revoked;     /* ENODEV from now on */
};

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
        volatile uint32_t ev_refs;      /* registered, and each client */
        void            (*ev_release)(struct evdev *);  /* after unregister */

        /* Under ev_lock: */
        struct spinlock ev_lock;
        uint8_t         ev_keydown[EVDEV_BITS(KEY_MAX)];
        uint8_t         ev_ledon[EVDEV_BITS(LED_MAX)];
        struct input_absinfo ev_abs[ABS_MAX + 1];       /* values too */
        struct evdev_client *ev_clients; /* the opens */
        struct evdev_client *ev_grab;   /* the one that has it, or NULL */
        struct timeval  ev_ftime;       /* the frame's time */
        int             ev_inframe;     /* a frame is being sent */
        struct sv       ev_sv;          /* the clients' readers */
        struct pollhead ev_ph;          /* and pollers */
        int             ev_gone;        /* unregistered */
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
/*
 * The device has gone (unplugged): /dev/input/eventN no more, and its
 * unit free for the next. Its readers are revoked (ENODEV, POLLHUP) and
 * events sent from now on are dropped; release(ev) is called when the
 * last of them has closed, at once if there are none, so the caller
 * must touch ev no more after this. Thread context.
 */
void evdev_unregister(struct evdev *, void (*)(struct evdev *));
/* A release for an evdev of its own kmem allocation. */
void evdev_kmem_release(struct evdev *);
void evdev_push(struct evdev *, unsigned int, unsigned int, int32_t);
void evdev_sync(struct evdev *);
/* Whether a reader has grabbed it (a keyboard then leaves the console). */
int evdev_grabbed(struct evdev *);

/*
 * devfs's /dev/input (fs/devfs): each open of a device is a client of
 * its own (evdev_attach, which may sleep), ended by evdev_detach. An
 * ioctl's privileged is whether the superuser makes it (EVIOCREVOKEALL).
 */
struct uio;
struct evdev *evdev_unit(unsigned int);         /* whether there is one */
struct evdev *evdev_hold(unsigned int);         /* held, for an open */
void evdev_rele(struct evdev *);
struct evdev_client *evdev_attach(struct evdev *);
void evdev_revoke_all(struct evdev *);          /* revoke(2) */
void evdev_detach(struct evdev_client *);
int evdev_read(struct evdev_client *, struct uio *, int);
int evdev_ioctl(struct evdev_client *, unsigned long, uint64_t, int);
int evdev_poll(struct evdev_client *, short, short *, struct pollhead **);

/* Up to n whole-frame records taken from a client's queue (self-tests). */
size_t evdev_take(struct evdev_client *, struct input_event *, size_t);
int evdev_selftest(void);

#endif /* _SYS_EVDEV_H_ */
