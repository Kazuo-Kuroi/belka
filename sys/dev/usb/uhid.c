/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * USB HID devices in the report protocol (HID 1.11), as input event
 * devices: the interfaces of the HID class but boot keyboards (ukbd.c),
 * boot mice among them, which are asked for the report protocol: some
 * mice do not leave it when asked for the boot protocol, and send their
 * reports as their descriptors say whatever ums.c assumes. Their report
 * descriptor (dev/hid/hid.c) says what each report holds; each
 * application collection this knows becomes a /dev/input/eventN of its
 * own, as a display server tells a mouse from a keyboard by what it
 * sends:
 *
 *   Generic Desktop Mouse, Pointer    buttons, relative X, Y, the wheel
 *                                     (and absolute X and Y: a tablet)
 *   Generic Desktop Keyboard, Keypad  keys, from variables or arrays
 *   Consumer Control                  media keys; AC Pan as REL_HWHEEL
 *   Digitizer Pen, Touch Screen       tip, in range, pressure, X and Y
 *
 * A variable that is a key or button sends a press or a release when
 * it changes; a relative axis sends its value when it is not 0; an
 * absolute axis sends its value when it changes. An array's slots hold
 * the usages down: those gone are released, those new pressed, and a
 * keyboard's ErrorRollOver (1 in every slot) changes nothing. Each
 * report's events end in a frame on each device it touched.
 *
 * Multi-touch (contact counts and identifiers) is not yet sent: a
 * touch screen or touchpad reports its first finger only.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/evdev.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "dev/hid/hid.h"
#include "dev/usb/usbvar.h"

#define UHID_MAXAPPS    4               /* event devices per interface */
#define UHID_MAXSLOTS   32              /* an array's slots kept */
#define UHID_MAXDESC    4096            /* a report descriptor's bytes */
#define UDESC_HID       0x21
#define UDESC_REPORT    0x22

#define APP(page, usage)        ((uint32_t)(page) << 16 | (usage))

/* What a field's value becomes. */
struct uhid_map {
        uint16_t        m_type;         /* 0: nothing */
        uint16_t        m_code;
        int8_t          m_dev;          /* its event device */
        int32_t         m_prev;         /* a variable's last value */
        uint32_t        *m_slots;       /* an array's last usages */
};

struct uhid {
        struct usb_dev  *h_dev;
        struct hid_desc *h_d;
        struct evdev    *h_ev[UHID_MAXAPPS];
        uint32_t        h_app[UHID_MAXAPPS];
        unsigned int    h_napps;
        struct uhid_map h_map[HID_MAXFIELDS];
        uint32_t        *h_pool;        /* the arrays' slots */
        size_t          h_poolsize;
        unsigned int    h_firstfinger;  /* a touch device's first finger */
};

/* A consumer usage as an evdev key; 0: none. */
static uint16_t
consumer_key(uint32_t u)
{
        switch (u & 0xffff) {
        case 0x6f:      return KEY_BRIGHTNESSUP;
        case 0x70:      return KEY_BRIGHTNESSDOWN;
        case 0xb5:      return KEY_NEXTSONG;
        case 0xb6:      return KEY_PREVIOUSSONG;
        case 0xb7:      return KEY_STOPCD;
        case 0xcd:      return KEY_PLAYPAUSE;
        case 0xe2:      return KEY_MUTE;
        case 0xe9:      return KEY_VOLUMEUP;
        case 0xea:      return KEY_VOLUMEDOWN;
        case 0x183:     return KEY_CONFIG;
        case 0x18a:     return KEY_MAIL;
        case 0x192:     return KEY_CALC;
        case 0x194:     return KEY_FILE;
        case 0x221:     return KEY_SEARCH;
        case 0x223:     return KEY_HOMEPAGE;
        case 0x224:     return KEY_BACK;
        case 0x225:     return KEY_FORWARD;
        case 0x226:     return KEY_STOP;
        case 0x227:     return KEY_REFRESH;
        case 0x22a:     return KEY_BOOKMARKS;
        }
        return 0;
}

static int
is_touch(uint32_t app)
{
        return app == APP(HUP_DIGITIZER, HUDI_TOUCHSCREEN) ||
            app == APP(HUP_DIGITIZER, HUDI_TOUCHPAD);
}

static int
is_pen(uint32_t app)
{
        return app == APP(HUP_DIGITIZER, HUDI_PEN);
}

/* Whether this knows the application collection app. */
static int
known_app(uint32_t app)
{
        return app == APP(HUP_DESKTOP, HUD_MOUSE) ||
            app == APP(HUP_DESKTOP, HUD_POINTER) ||
            app == APP(HUP_DESKTOP, HUD_KEYBOARD) ||
            app == APP(HUP_DESKTOP, 0x07) ||            /* keypad */
            app == APP(HUP_CONSUMER, 0x01) ||           /* control */
            is_pen(app) || is_touch(app);
}

/*
 * The event usage u stands for, in application app; rel: a relative
 * value. 0 in *type if none.
 */
static void
map_usage(uint32_t app, uint32_t u, int rel, uint16_t *type, uint16_t *code)
{
        unsigned int page = u >> 16, n = u & 0xffff;

        *type = 0;
        *code = 0;
        switch (page) {
        case HUP_DESKTOP:
                if (n == HUD_X || n == HUD_Y) {
                        *type = rel ? EV_REL : EV_ABS;
                        *code = n == HUD_X ? (rel ? REL_X : ABS_X) :
                            (rel ? REL_Y : ABS_Y);
                } else if (n == HUD_WHEEL && rel) {
                        *type = EV_REL;
                        *code = REL_WHEEL;
                }
                break;
        case HUP_BUTTON:
                if (n == 0)
                        break;
                *type = EV_KEY;
                if (is_pen(app) || is_touch(app))
                        *code = n == 1 ? BTN_LEFT : n == 2 ? BTN_STYLUS :
                            BTN_STYLUS2;
                else if (n <= 8)
                        *code = (uint16_t)(BTN_MOUSE + n - 1);
                else if (n <= 18)
                        *code = (uint16_t)(BTN_MISC + n - 9);
                else
                        *type = 0;
                break;
        case HUP_KEYBOARD:
                if (n < 256 && hid_kbd_evkey[n] != 0) {
                        *type = EV_KEY;
                        *code = hid_kbd_evkey[n];
                }
                break;
        case HUP_CONSUMER:
                if (n == HUC_AC_PAN && rel) {
                        *type = EV_REL;
                        *code = REL_HWHEEL;
                } else if ((*code = consumer_key(u)) != 0) {
                        *type = EV_KEY;
                }
                break;
        case HUP_DIGITIZER:
                *type = EV_KEY;
                if (n == HUDI_TIP_SWITCH)
                        *code = BTN_TOUCH;
                else if (n == HUDI_IN_RANGE)
                        *code = is_pen(app) ? BTN_TOOL_PEN : BTN_TOOL_FINGER;
                else if (n == 0x44)                     /* barrel switch */
                        *code = BTN_STYLUS;
                else if (n == HUDI_TIP_PRESSURE) {
                        *type = EV_ABS;
                        *code = ABS_PRESSURE;
                } else
                        *type = 0;
                break;
        }
}

static const char *
app_name(uint32_t app)
{
        if (app == APP(HUP_DESKTOP, HUD_KEYBOARD) ||
            app == APP(HUP_DESKTOP, 0x07))
                return "keyboard";
        if (app == APP(HUP_CONSUMER, 0x01))
                return "consumer control";
        if (is_pen(app))
                return "pen";
        if (app == APP(HUP_DIGITIZER, HUDI_TOUCHSCREEN))
                return "touch screen";
        if (app == APP(HUP_DIGITIZER, HUDI_TOUCHPAD))
                return "touchpad";
        return "mouse";
}

/* The event device for application app, made if new; -1 if no room. */
static int
app_dev(struct uhid *h, uint32_t app, uint16_t vendor, uint16_t product)
{
        char name[EVDEV_NAMELEN];

        for (unsigned int i = 0; i < h->h_napps; i++)
                if (h->h_app[i] == app)
                        return (int)i;
        if (h->h_napps >= UHID_MAXAPPS)
                return -1;
        h->h_ev[h->h_napps] = kmem_zalloc(sizeof(struct evdev), KM_SLEEP);
        snprintf(name, sizeof(name), "USB HID %s", app_name(app));
        evdev_init(h->h_ev[h->h_napps], name, BUS_USB, vendor, product);
        h->h_app[h->h_napps] = app;
        return (int)h->h_napps++;
}

/*
 * The fields' events, and the event devices they need: 0, or -1 if
 * nothing in the descriptor is something this sends.
 */
static int
uhid_setup(struct uhid *h, uint16_t vendor, uint16_t product)
{
        const struct hid_desc *d = h->h_d;
        size_t slots = 0, used = 0;
        int any = 0;

        h->h_firstfinger = 0;
        for (unsigned int i = 0; i < d->d_n; i++) {
                const struct hid_field *f = &d->d_f[i];

                if (f->f_kind == HID_INPUT &&
                    (f->f_flags & HID_VARIABLE) == 0)
                        slots += f->f_count < UHID_MAXSLOTS ? f->f_count :
                            UHID_MAXSLOTS;
                if (f->f_kind == HID_INPUT && is_touch(f->f_app) &&
                    f->f_phys == APP(HUP_DIGITIZER, HUDI_FINGER) &&
                    h->h_firstfinger == 0)
                        h->h_firstfinger = f->f_collno;
        }
        h->h_poolsize = slots;
        h->h_pool = slots > 0 ? kmem_zalloc(slots * sizeof(uint32_t),
            KM_SLEEP) : NULL;
        for (unsigned int i = 0; i < d->d_n; i++) {
                const struct hid_field *f = &d->d_f[i];
                struct uhid_map *m = &h->h_map[i];
                int rel = (f->f_flags & HID_RELATIVE) != 0, dev;

                memset(m, 0, sizeof(*m));
                if (f->f_kind != HID_INPUT || !known_app(f->f_app))
                        continue;
                if (is_touch(f->f_app) && h->h_firstfinger != 0 &&
                    f->f_phys == APP(HUP_DIGITIZER, HUDI_FINGER) &&
                    f->f_collno != h->h_firstfinger)
                        continue;               /* not the first finger */
                if ((dev = app_dev(h, f->f_app, vendor, product)) < 0)
                        continue;
                m->m_dev = (int8_t)dev;
                if ((f->f_flags & HID_VARIABLE) == 0) {
                        unsigned int n = f->f_count < UHID_MAXSLOTS ?
                            f->f_count : UHID_MAXSLOTS;

                        m->m_slots = h->h_pool + used;
                        used += n;
                        /* Each usage the array may hold. */
                        for (int32_t v = f->f_lmin; v <= f->f_lmax &&
                            v - f->f_lmin < 1024; v++) {
                                uint16_t t, c;

                                map_usage(f->f_app, hid_array_usage(d, f, v),
                                    0, &t, &c);
                                if (t == EV_KEY) {
                                        evdev_support(h->h_ev[dev], t, c);
                                        m->m_type = EV_KEY;
                                        any = 1;
                                }
                        }
                        continue;
                }
                map_usage(f->f_app, (uint32_t)f->f_page << 16 | f->f_usage,
                    rel, &m->m_type, &m->m_code);
                if (m->m_type == 0)
                        continue;
                any = 1;
                if (m->m_type == EV_ABS)
                        evdev_abs(h->h_ev[dev], m->m_code, f->f_lmin,
                            f->f_lmax, 0);
                else
                        evdev_support(h->h_ev[dev], m->m_type, m->m_code);
                m->m_prev = m->m_type == EV_ABS ? INT32_MIN : 0;
        }
        for (unsigned int i = 0; i < h->h_napps; i++) {
                uint32_t app = h->h_app[i];

                if (is_pen(app) || app == APP(HUP_DIGITIZER,
                    HUDI_TOUCHSCREEN))
                        evdev_prop(h->h_ev[i], INPUT_PROP_DIRECT);
                else if (app == APP(HUP_DIGITIZER, HUDI_TOUCHPAD) ||
                    app == APP(HUP_DESKTOP, HUD_MOUSE) ||
                    app == APP(HUP_DESKTOP, HUD_POINTER))
                        evdev_prop(h->h_ev[i], INPUT_PROP_POINTER);
        }
        return any ? 0 : -1;
}

static int
has_usage(const uint32_t *slots, unsigned int n, uint32_t u)
{
        for (unsigned int i = 0; i < n; i++)
                if (slots[i] == u)
                        return 1;
        return 0;
}

/* An array field's slots: releases, then presses. */
static int
uhid_array(struct uhid *h, const struct hid_field *f, struct uhid_map *m,
    const uint8_t *r, size_t len)
{
        const struct hid_desc *d = h->h_d;
        uint32_t now[UHID_MAXSLOTS];
        unsigned int n = f->f_count < UHID_MAXSLOTS ? f->f_count :
            UHID_MAXSLOTS, rollover = 1;
        struct evdev *ev = h->h_ev[m->m_dev];
        int any = 0;

        for (unsigned int i = 0; i < n; i++) {
                now[i] = hid_array_usage(d, f, hid_get(d, f, r, len, i));
                if (now[i] != APP(HUP_KEYBOARD, 1))
                        rollover = 0;
        }
        if (rollover)
                return 0;
        for (unsigned int i = 0; i < n; i++) {
                uint16_t t, c;

                if (m->m_slots[i] == 0 || has_usage(now, n, m->m_slots[i]))
                        continue;
                map_usage(f->f_app, m->m_slots[i], 0, &t, &c);
                if (t == EV_KEY) {
                        evdev_push(ev, EV_KEY, c, 0);
                        any = 1;
                }
        }
        for (unsigned int i = 0; i < n; i++) {
                uint16_t t, c;

                if (now[i] == 0 || has_usage(m->m_slots, n, now[i]))
                        continue;
                map_usage(f->f_app, now[i], 0, &t, &c);
                if (t == EV_KEY) {
                        evdev_push(ev, EV_KEY, c, 1);
                        any = 1;
                }
        }
        memcpy(m->m_slots, now, n * sizeof(now[0]));
        return any;
}

/* One report: its events, a frame on each device it touched. */
static void
uhid_report(struct uhid *h, const uint8_t *r, size_t len)
{
        const struct hid_desc *d = h->h_d;
        unsigned int touched = 0;
        uint8_t id = 0;

        if (d->d_ids) {
                if (len < 1)
                        return;
                id = r[0];
        }
        for (unsigned int i = 0; i < d->d_n; i++) {
                const struct hid_field *f = &d->d_f[i];
                struct uhid_map *m = &h->h_map[i];
                struct evdev *ev;
                int32_t v;

                if (m->m_type == 0 || f->f_report != id)
                        continue;
                ev = h->h_ev[m->m_dev];
                if (m->m_slots != NULL) {
                        if (uhid_array(h, f, m, r, len))
                                touched |= 1u << m->m_dev;
                        continue;
                }
                v = hid_get(d, f, r, len, 0);
                switch (m->m_type) {
                case EV_KEY:
                        v = v != 0;
                        if (v == m->m_prev)
                                continue;
                        break;
                case EV_REL:
                        if (v == 0)
                                continue;
                        break;
                case EV_ABS:
                        if (v == m->m_prev)
                                continue;
                        break;
                }
                m->m_prev = v;
                evdev_push(ev, m->m_type, m->m_code, v);
                touched |= 1u << m->m_dev;
        }
        for (unsigned int i = 0; i < h->h_napps; i++)
                if ((touched >> i & 1) != 0)
                        evdev_sync(h->h_ev[i]);
}

static void
uhid_input(void *arg, const uint8_t *data, size_t len)
{
        uhid_report(arg, data, len);
}

static unsigned int uhid_nunits;

/* Unplugged: its event devices go (each freed by its last reader). */
static void
uhid_detach(void *arg)
{
        struct uhid *h = arg;

        for (unsigned int i = 0; i < h->h_napps; i++) {
                printf("uhid: %s: /dev/input/event%d gone\n",
                    usb_name(h->h_dev), h->h_ev[i]->ev_unit);
                evdev_unregister(h->h_ev[i], evdev_kmem_release);
        }
        if (h->h_pool != NULL)
                kmem_free(h->h_pool, h->h_poolsize * sizeof(uint32_t));
        kmem_free(h->h_d, sizeof(*h->h_d));
        kmem_free(h, sizeof(*h));
}

int
uhid_probe(struct usb_dev *ud, const uint8_t *id, size_t len)
{
        struct uhid *h;
        uint8_t *desc;
        size_t off, ep = 0;
        unsigned int dlen = 0;
        uint8_t iface = id[UID_NUMBER];
        int got;

        if (id[UID_CLASS] != UICLASS_HID)
                return -1;
        /* Its HID descriptor and interrupt IN endpoint, before the next. */
        for (off = id[0]; off + 2 <= len && id[off] >= 2; off += id[off]) {
                if (id[off + 1] == UDESC_INTERFACE)
                        break;
                if (id[off + 1] == UDESC_HID && off + 9 <= len &&
                    id[off + 6] == UDESC_REPORT)
                        dlen = id[off + 7] | (unsigned int)id[off + 8] << 8;
                if (id[off + 1] == UDESC_ENDPOINT && off + 7 <= len &&
                    (id[off + UED_ADDRESS] & UE_DIR_IN) != 0 &&
                    (id[off + UED_ATTRIBUTES] & 3) == UE_INTERRUPT && ep == 0)
                        ep = off;
        }
        if (dlen == 0 || dlen > UHID_MAXDESC || ep == 0)
                return -1;
        desc = kmem_alloc(dlen, KM_SLEEP);
        /* A boot interface in the report protocol, whatever left it. */
        if (id[UID_SUBCLASS] == UISUBCLASS_BOOT)
                (void)usb_control(ud, UT_WRITE | UT_CLASS | UT_INTERFACE,
                    UR_HID_SET_PROTOCOL, 1, iface, NULL, 0);
        (void)usb_control(ud, UT_WRITE | UT_CLASS | UT_INTERFACE,
            UR_HID_SET_IDLE, 0, iface, NULL, 0);
        got = usb_control(ud, UT_READ | UT_INTERFACE, UR_GET_DESCRIPTOR,
            UDESC_REPORT << 8, iface, desc, (uint16_t)dlen);
        h = kmem_zalloc(sizeof(*h), KM_SLEEP);
        h->h_dev = ud;
        h->h_d = kmem_zalloc(sizeof(*h->h_d), KM_SLEEP);
        if (got <= 0 || hid_parse(h->h_d, desc, (size_t)got) != 0 ||
            uhid_setup(h, usb_vendor(ud), usb_product(ud)) != 0) {
                printf("uhid: %s: interface %u: no input this knows\n",
                    usb_name(ud), iface);
                kmem_free(desc, dlen);
                for (unsigned int i = 0; i < h->h_napps; i++)
                        kmem_free(h->h_ev[i], sizeof(struct evdev));
                if (h->h_pool != NULL)
                        kmem_free(h->h_pool, h->h_poolsize *
                            sizeof(uint32_t));
                kmem_free(h->h_d, sizeof(*h->h_d));
                kmem_free(h, sizeof(*h));
                return -1;
        }
        kmem_free(desc, dlen);
        for (unsigned int i = 0; i < h->h_napps; i++)
                (void)evdev_register(h->h_ev[i]);
        (void)usb_on_detach(ud, uhid_detach, h);
        if (usb_intr_open(ud, id[ep + UED_ADDRESS],
            (uint16_t)(id[ep + UED_MAXPACKET] |
            (id[ep + UED_MAXPACKET + 1] & 0x07) << 8),
            id[ep + UED_INTERVAL], uhid_input, h) != 0)
                return 0;               /* registered: kept, silent */
        for (unsigned int i = 0; i < h->h_napps; i++)
                printf("uhid%u: %s, %s, /dev/input/event%d\n", uhid_nunits,
                    usb_name(ud), app_name(h->h_app[i]),
                    h->h_ev[i]->ev_unit);
        uhid_nunits++;
        return 0;
}

int
uhid_count(void)
{
        return (int)uhid_nunits;
}

/* --- The self-test: made-up descriptors and reports. --- */

/*
 * A mouse of report 2: five buttons and three of padding, X and Y of
 * 12 bits each (relative, -2047 to 2047), the wheel and AC Pan a byte
 * each; and a consumer control of report 3: an array of one 16-bit slot.
 */
static const uint8_t st_mouse[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,     /* Desktop, Mouse, App */
        0x85, 0x02,                             /* report 2 */
        0x09, 0x01, 0xa1, 0x00,                 /* Pointer, Physical */
        0x05, 0x09, 0x19, 0x01, 0x29, 0x05,     /* Buttons 1-5 */
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x05,
        0x81, 0x02,                             /* Input: data, var, abs */
        0x95, 0x03, 0x81, 0x01,                 /* 3 bits of padding */
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31,     /* X, Y */
        0x16, 0x01, 0xf8, 0x26, 0xff, 0x07,     /* -2047 to 2047 */
        0x75, 0x0c, 0x95, 0x02, 0x81, 0x06,     /* 12 bits x2, rel */
        0x09, 0x38, 0x15, 0x81, 0x25, 0x7f,     /* Wheel, -127 to 127 */
        0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
        0x05, 0x0c, 0x0a, 0x38, 0x02,           /* Consumer, AC Pan */
        0x81, 0x06,
        0xc0, 0xc0,
        0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,     /* Consumer Control */
        0x85, 0x03, 0x15, 0x00, 0x26, 0xff, 0x03,
        0x19, 0x00, 0x2a, 0xff, 0x03,           /* usages 0-0x3ff */
        0x75, 0x10, 0x95, 0x01, 0x81, 0x00,     /* an array of one */
        0xc0,
};

/* A keyboard: the modifiers, a reserved byte, six slots of an array. */
static const uint8_t st_kbd[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
        0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
        0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
        0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,
        0xc0,
};

/* A tablet: three buttons, then absolute X and Y, 0 to 32767. */
static const uint8_t st_tablet[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
        0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05,
        0x81, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f,
        0x35, 0x00, 0x46, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
        0xc0, 0xc0,
};

/* The self-test's clients, one for each of its device's applications. */
static struct evdev_client *st_client[UHID_MAXAPPS];

static int
st_take(struct uhid *h, unsigned int dev, struct input_event *e, size_t n)
{
        (void)h;
        return (int)evdev_take(st_client[dev], e, n);
}

static void
st_free(struct uhid *h)
{
        for (unsigned int i = 0; i < h->h_napps; i++) {
                if (st_client[i] != NULL)
                        evdev_detach(st_client[i]);
                st_client[i] = NULL;
                kmem_free(h->h_ev[i], sizeof(struct evdev));
        }
        if (h->h_pool != NULL)
                kmem_free(h->h_pool, h->h_poolsize * sizeof(uint32_t));
        kmem_free(h->h_d, sizeof(*h->h_d));
        kmem_free(h, sizeof(*h));
}

static struct uhid *
st_dev(const uint8_t *desc, size_t len)
{
        struct uhid *h = kmem_zalloc(sizeof(*h), KM_SLEEP);

        h->h_d = kmem_zalloc(sizeof(*h->h_d), KM_SLEEP);
        if (hid_parse(h->h_d, desc, len) != 0 || uhid_setup(h, 0, 0) != 0) {
                st_free(h);
                return NULL;
        }
        for (unsigned int i = 0; i < h->h_napps; i++)
                st_client[i] = evdev_attach(h->h_ev[i]);
        return h;
}

int
uhid_selftest(void)
{
        struct input_event e[16];
        struct uhid *h;
        int bad = 0, n;

#define UHT(c, msg) do {                                                \
                if (!(c)) {                                             \
                        printf("selftest: uhid: %s\n", (msg));          \
                        bad++;                                          \
                }                                                       \
        } while (0)
        bad += hid_selftest();

        /* The mouse: two devices, the mouse's and the consumer's. */
        h = st_dev(st_mouse, sizeof(st_mouse));
        UHT(h != NULL && h->h_napps == 2 && h->h_d->d_ids &&
            h->h_d->d_inlen[2] == 7 && h->h_d->d_inlen[3] == 3,
            "the mouse's descriptor: two applications, reports of 7 and 3");
        if (h != NULL) {
                /* Left and side down; X -5, Y +300; wheel -1; pan 2. */
                const uint8_t r1[] = { 2, 0x09, 0xfb, 0xcf, 0x12, 0xff,
                    0x02 };
                const uint8_t r2[] = { 3, 0xe9, 0x00 };
                const uint8_t r3[] = { 3, 0x00, 0x00 };

                uhid_report(h, r1, sizeof(r1));
                n = st_take(h, 0, e, 16);
                UHT(n == 7 && e[0].code == BTN_LEFT && e[0].value == 1 &&
                    e[1].code == BTN_SIDE && e[2].code == REL_X &&
                    e[2].value == -5 && e[3].code == REL_Y &&
                    e[3].value == 300 && e[4].code == REL_WHEEL &&
                    e[4].value == -1 && e[5].code == REL_HWHEEL &&
                    e[5].value == 2 && e[6].type == EV_SYN,
                    "a mouse report: buttons, 12-bit X and Y, wheel, pan");
                uhid_report(h, r2, sizeof(r2));
                n = st_take(h, 1, e, 16);
                UHT(n == 2 && e[0].code == KEY_VOLUMEUP && e[0].value == 1,
                    "a consumer report: Volume Up down");
                uhid_report(h, r3, sizeof(r3));
                n = st_take(h, 1, e, 16);
                UHT(n == 2 && e[0].code == KEY_VOLUMEUP && e[0].value == 0,
                    "and up");
                UHT(st_take(h, 0, e, 16) == 0, "nothing on the mouse");
                st_free(h);
        }

        /* The keyboard: modifiers as variables, keys in an array. */
        h = st_dev(st_kbd, sizeof(st_kbd));
        UHT(h != NULL && h->h_napps == 1 && !h->h_d->d_ids &&
            h->h_d->d_inlen[0] == 8, "the keyboard's descriptor");
        if (h != NULL) {
                const uint8_t a[] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };
                const uint8_t ab[] = { 0x00, 0, 0x05, 0x04, 0, 0, 0, 0 };
                const uint8_t roll[] = { 0, 0, 1, 1, 1, 1, 1, 1 };

                uhid_report(h, a, sizeof(a));
                n = st_take(h, 0, e, 16);
                UHT(n == 3 && e[0].code == KEY_LEFTSHIFT &&
                    e[0].value == 1 && e[1].code == KEY_A &&
                    e[1].value == 1, "Shift and a");
                uhid_report(h, roll, sizeof(roll));
                UHT(st_take(h, 0, e, 16) == 2 && e[0].code == KEY_LEFTSHIFT &&
                    e[0].value == 0, "a rollover: the modifiers only");
                uhid_report(h, ab, sizeof(ab));
                n = st_take(h, 0, e, 16);
                UHT(n == 2 && e[0].code == KEY_B && e[0].value == 1,
                    "b added, a still down");
                st_free(h);
        }

        /* The tablet: absolute axes, sent on a change. */
        h = st_dev(st_tablet, sizeof(st_tablet));
        UHT(h != NULL && h->h_napps == 1 &&
            h->h_ev[0]->ev_abs[ABS_X].maximum == 32767,
            "the tablet's descriptor: X to 32767");
        if (h != NULL) {
                const uint8_t r1[] = { 0x01, 0x00, 0x40, 0x34, 0x12 };
                const uint8_t r2[] = { 0x00, 0x00, 0x40, 0x35, 0x12 };

                uhid_report(h, r1, sizeof(r1));
                n = st_take(h, 0, e, 16);
                UHT(n == 4 && e[0].code == BTN_LEFT && e[1].type == EV_ABS &&
                    e[1].code == ABS_X && e[1].value == 0x4000 &&
                    e[2].code == ABS_Y && e[2].value == 0x1234,
                    "the tablet: button, X, Y");
                uhid_report(h, r2, sizeof(r2));
                n = st_take(h, 0, e, 16);
                UHT(n == 3 && e[0].code == BTN_LEFT && e[0].value == 0 &&
                    e[1].code == ABS_Y && e[1].value == 0x1235,
                    "only what changed");
                st_free(h);
        }
#undef UHT
        return bad;
}
