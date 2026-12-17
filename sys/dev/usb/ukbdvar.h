/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-28
 * SPDX-License-Identifier: MIT
 */

#ifndef _DEV_USB_UKBDVAR_H_
#define _DEV_USB_UKBDVAR_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/synch.h>

struct evdev;
struct usb_dev;

/* A USB boot keyboard (ukbd.c). */
struct ukbd {
        struct usb_dev  *k_dev;
        unsigned int    k_iface;
        void            (*k_input)(int);
        int             (*k_appcursor)(void);
        struct mutex    k_lock;         /* the state below; input under it */
        struct sema     k_wake;         /* the thread: LEDs, a repeat */
        uint8_t         k_last[8];      /* the report before */
        unsigned int    k_gen;          /* reports so far */
        unsigned int    k_repeat;       /* the key to repeat, or 0 */
        int             k_caps;
        int             k_num;
        int             k_leds;         /* to be sent */
        struct evdev    *k_ev;          /* its /dev/input/eventN, or NULL */
        int             k_gone;         /* unplugged: the thread ends */
};

/*
 * A report (len bytes) to keyboard k: its keys' presses and releases to
 * k_ev, and, unless a reader has grabbed k_ev, what it types to k_input.
 * Nonzero if the thread is wanted (a key to repeat, LEDs to send).
 */
int ukbd_report(struct ukbd *, const uint8_t *, size_t);

/* The decoder's self-test, on a keyboard of its own; its failures. */
int ukbd_selftest(void);

/* The USB keyboards attached so far. */
int ukbd_count(void);

#endif /* _DEV_USB_UKBDVAR_H_ */
