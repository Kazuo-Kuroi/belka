/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * Input event devices (dev/input/evdev.c): /dev/input/eventN, one for
 * each keyboard and pointing device, reads its events as evdev does:
 * records of a time, a type, a code and a value, a frame of them ended
 * by EV_SYN/SYN_REPORT. The types, codes and properties are evdev's,
 * from FreeBSD's <dev/evdev/input-event-codes.h> (BSD licensed, here
 * as <sys/input-event-codes.h>), so that xkbcommon's keycodes (evdev's
 * plus 8) and a libinput-style reader need no table of their own.
 *
 * A read returns whole records, as many as fit, waiting for one unless
 * O_NONBLOCK (EAGAIN). poll says POLLIN while there is one. If an
 * open's queue fills before it is read, the oldest frames are lost
 * and the reader is told by an EV_SYN/SYN_DROPPED record, after which
 * it should ask for the state again (EVIOCGKEY). Each open has a queue
 * of its own, and each gets every event, unless one has grabbed it.
 *
 * An open grabs a device with EVIOCGRAB, 1: its events then go to that
 * open alone, and a keyboard no longer types on the console. The grab
 * ends with EVIOCGRAB, 0 (EINVAL from another open), or that open's
 * close; a second grab is EBUSY.
 *
 * EVIOCREVOKE, 0 ends the open it is made on: its reads, ioctls and
 * polls fail with ENODEV (poll: POLLHUP, and POLLERR to an open for
 * writing) from then on, and its grab ends. EVIOCREVOKEALL, Belka's,
 * does that to every other open of the device, and only the superuser
 * may make it: a display manager makes it before it reads a login, so
 * that no process left from a session can read or hold the device.
 *
 * The ioctls are evdev's, numbered as the BSDs number them (the length
 * a variable-length one moves is in bits 28:16).
 */

#ifndef _SYS_INPUT_H_
#define _SYS_INPUT_H_

#include <stdint.h>

#include "input-event-codes.h"
#include <sys/time.h>

struct input_event {
        struct timeval  time;
        uint16_t        type;
        uint16_t        code;
        int32_t         value;
};

#define EV_VERSION              0x010001

struct input_id {
        uint16_t        bustype;
        uint16_t        vendor;
        uint16_t        product;
        uint16_t        version;
};

/* An absolute axis: its value now, its extent, its noise and dead zone. */
struct input_absinfo {
        int32_t         value;
        int32_t         minimum;
        int32_t         maximum;
        int32_t         fuzz;
        int32_t         flat;
        int32_t         resolution;     /* units per mm, or 0 */
};

#define BUS_USB                 0x03
#define BUS_VIRTUAL             0x06
#define BUS_I8042               0x11

/* The BSDs' ioctl encoding: direction, length, group, number. */
#define EVIOC_VOID              0x20000000UL
#define EVIOC_OUT               0x40000000UL    /* the kernel writes */
#define EVIOC_IN                0x80000000UL    /* the kernel reads */
#define EVIOC_LENMASK           0x1fffUL
#define EVIOC(dir, nr, len)     ((dir) | (((unsigned long)(len) & \
                                    EVIOC_LENMASK) << 16) | \
                                    ((unsigned long)'E' << 8) | (nr))
#define EVIOC_NR(cmd)           ((unsigned int)(cmd) & 0xff)
#define EVIOC_LEN(cmd)          ((size_t)((cmd) >> 16 & EVIOC_LENMASK))

#define EVIOCGVERSION           EVIOC(EVIOC_OUT, 0x01, sizeof(int))
#define EVIOCGID                EVIOC(EVIOC_OUT, 0x02, \
                                    sizeof(struct input_id))
#define EVIOCGNAME(len)         EVIOC(EVIOC_OUT, 0x06, len)
#define EVIOCGPROP(len)         EVIOC(EVIOC_OUT, 0x09, len)
#define EVIOCGKEY(len)          EVIOC(EVIOC_OUT, 0x18, len)
#define EVIOCGLED(len)          EVIOC(EVIOC_OUT, 0x19, len)
#define EVIOCGBIT(ev, len)      EVIOC(EVIOC_OUT, 0x20 + (ev), len)
#define EVIOCGABS(abs)          EVIOC(EVIOC_OUT, 0x40 + (abs), \
                                    sizeof(struct input_absinfo))
#define EVIOCGRAB               EVIOC(EVIOC_VOID, 0x90, 0)
#define EVIOCREVOKE             EVIOC(EVIOC_VOID, 0x91, 0)
#define EVIOCREVOKEALL          EVIOC(EVIOC_VOID, 0xb0, 0)      /* Belka's */

#endif /* _SYS_INPUT_H_ */
