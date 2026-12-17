/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * USB mice, in the HID boot protocol (HID 1.11, appendix B), as input
 * event devices (<sys/evdev.h>): /dev/input/eventN. Only those whose
 * report descriptor uhid.c cannot use come here: a mouse may stay in the
 * report protocol when asked for the boot one, and its reports then are
 * not as this reads them.
 *
 * A boot mouse's report is a byte of buttons (bit 0 the left, 1 the
 * right, 2 the middle), then the motion in X and in Y since the last,
 * signed bytes. Most mice send more in their boot reports: a fourth
 * byte, the wheel, signed, up positive (as REL_WHEEL counts it), and
 * the further buttons (bits 3 and 4: side and extra) in the first. A
 * report becomes a frame: the buttons that changed, then any motion.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/evdev.h>
#include <sys/kmem.h>
#include <sys/systm.h>

#include "dev/usb/usbvar.h"

#define UMS_NBUTTONS    5

struct ums {
        struct evdev    m_ev;           /* first */
        struct usb_dev  *m_dev;
        uint8_t         m_buttons;      /* down in the last report */
};

/* Report bits 0 to 4, as evdev numbers them. */
static const uint16_t ums_button[UMS_NBUTTONS] = {
        BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA,
};

/* One report: its frame of events. 0, or -1 if it is too short. */
static int
ums_report(struct ums *m, const uint8_t *r, size_t len)
{
        uint8_t changed;

        if (len < 3)
                return -1;
        changed = (uint8_t)((r[0] ^ m->m_buttons) & ((1u << UMS_NBUTTONS) -
            1));
        for (unsigned int i = 0; i < UMS_NBUTTONS; i++)
                if ((changed >> i & 1) != 0)
                        evdev_push(&m->m_ev, EV_KEY, ums_button[i],
                            r[0] >> i & 1);
        m->m_buttons = r[0];
        if (r[1] != 0)
                evdev_push(&m->m_ev, EV_REL, REL_X, (int8_t)r[1]);
        if (r[2] != 0)
                evdev_push(&m->m_ev, EV_REL, REL_Y, (int8_t)r[2]);
        if (len >= 4 && r[3] != 0)
                evdev_push(&m->m_ev, EV_REL, REL_WHEEL, (int8_t)r[3]);
        evdev_sync(&m->m_ev);
        return 0;
}

static void
ums_input(void *arg, const uint8_t *data, size_t len)
{
        (void)ums_report(arg, data, len);
}

static void
ums_setup(struct ums *m, const char *name, uint16_t vendor, uint16_t product)
{
        evdev_init(&m->m_ev, name, BUS_USB, vendor, product);
        for (unsigned int i = 0; i < UMS_NBUTTONS; i++)
                evdev_support(&m->m_ev, EV_KEY, ums_button[i]);
        evdev_support(&m->m_ev, EV_REL, REL_X);
        evdev_support(&m->m_ev, EV_REL, REL_Y);
        evdev_support(&m->m_ev, EV_REL, REL_WHEEL);
        evdev_prop(&m->m_ev, INPUT_PROP_POINTER);
}

static unsigned int ums_nunits;

/* The last reader of an unplugged mouse has gone: the mouse goes. */
static void
ums_release(struct evdev *ev)
{
        kmem_free((struct ums *)(void *)ev, sizeof(struct ums));
}

static void
ums_detach(void *arg)
{
        struct ums *m = arg;

        printf("ums: %s: /dev/input/event%d gone\n", usb_name(m->m_dev),
            m->m_ev.ev_unit);
        evdev_unregister(&m->m_ev, ums_release);
}

int
ums_probe(struct usb_dev *ud, const uint8_t *id, size_t len)
{
        struct ums *m;
        size_t off;
        uint8_t iface = id[UID_NUMBER];

        if (id[UID_CLASS] != UICLASS_HID ||
            id[UID_SUBCLASS] != UISUBCLASS_BOOT ||
            id[UID_PROTOCOL] != UIPROTO_MOUSE)
                return -1;
        /* Its interrupt IN endpoint, before the next interface. */
        for (off = id[0]; off + 7 <= len && id[off] >= 2; off += id[off]) {
                if (id[off + 1] == UDESC_INTERFACE)
                        break;
                if (id[off + 1] == UDESC_ENDPOINT &&
                    (id[off + UED_ADDRESS] & UE_DIR_IN) != 0 &&
                    (id[off + UED_ATTRIBUTES] & 3) == UE_INTERRUPT)
                        break;
        }
        if (off + 7 > len || id[off + 1] != UDESC_ENDPOINT)
                return -1;
        m = kmem_zalloc(sizeof(*m), KM_SLEEP);
        m->m_dev = ud;
        ums_setup(m, "USB boot mouse", usb_vendor(ud), usb_product(ud));
        /* The boot protocol; reports only on a change. */
        (void)usb_control(ud, UT_WRITE | UT_CLASS | UT_INTERFACE,
            UR_HID_SET_PROTOCOL, 0, iface, NULL, 0);
        (void)usb_control(ud, UT_WRITE | UT_CLASS | UT_INTERFACE,
            UR_HID_SET_IDLE, 0, iface, NULL, 0);
        if (evdev_register(&m->m_ev) < 0) {
                printf("ums: %s: no input device left\n", usb_name(ud));
                kmem_free(m, sizeof(*m));
                return -1;
        }
        (void)usb_on_detach(ud, ums_detach, m);
        if (usb_intr_open(ud, id[off + UED_ADDRESS],
            (uint16_t)(id[off + UED_MAXPACKET] |
            (id[off + UED_MAXPACKET + 1] & 0x07) << 8),
            id[off + UED_INTERVAL], ums_input, m) != 0)
                return -1;              /* registered: kept, silent */
        printf("ums%u: %s, boot mouse, /dev/input/event%d\n", ums_nunits++,
            usb_name(ud), m->m_ev.ev_unit);
        return 0;
}

int
ums_count(void)
{
        return (int)ums_nunits;
}

/* --- The self-test: reports to a mouse of its own. --- */

int
ums_selftest(void)
{
        static struct ums m;
        struct evdev_client *c;
        struct input_event e[8];
        int bad = 0;

#define UMT(c, msg) do {                                                \
                if (!(c)) {                                             \
                        printf("selftest: ums: %s\n", (msg));           \
                        bad++;                                          \
                }                                                       \
        } while (0)
        memset(&m, 0, sizeof(m));
        ums_setup(&m, "selftest mouse", 0, 0);
        c = evdev_attach(&m.m_ev);

        /* Left down, moved right 5 and up 3: BTN_LEFT 1, REL_X, REL_Y. */
        UMT(ums_report(&m, (const uint8_t[]){ 0x01, 5, 0xfd }, 3) == 0 &&
            evdev_take(c, e, 8) == 4 && e[0].type == EV_KEY &&
            e[0].code == BTN_LEFT && e[0].value == 1 &&
            e[1].code == REL_X && e[1].value == 5 &&
            e[2].code == REL_Y && e[2].value == -3 &&
            e[3].type == EV_SYN && e[3].code == SYN_REPORT,
            "left down, moved (5, -3)");
        /* Left still down, nothing moved: no frame at all. */
        UMT(ums_report(&m, (const uint8_t[]){ 0x01, 0, 0 }, 3) == 0 &&
            evdev_take(c, e, 8) == 0, "no change, no frame");
        /* Left up, right and middle down, the wheel down one. */
        UMT(ums_report(&m, (const uint8_t[]){ 0x06, 0, 0, 0xff }, 4) == 0 &&
            evdev_take(c, e, 8) == 5 && e[0].code == BTN_LEFT &&
            e[0].value == 0 && e[1].code == BTN_RIGHT && e[1].value == 1 &&
            e[2].code == BTN_MIDDLE && e[2].value == 1 &&
            e[3].type == EV_REL && e[3].code == REL_WHEEL &&
            e[3].value == -1, "buttons changed, the wheel turned");
        /* The side and extra buttons; a short report refused. */
        UMT(ums_report(&m, (const uint8_t[]){ 0x18, 0, 0 }, 3) == 0 &&
            evdev_take(c, e, 8) == 5 && e[0].code == BTN_RIGHT &&
            e[2].code == BTN_SIDE && e[3].code == BTN_EXTRA,
            "side and extra buttons");
        UMT(ums_report(&m, (const uint8_t[]){ 0x00, 1 }, 2) == -1,
            "a 2-byte report refused");
#undef UMT
        evdev_detach(c);
        return bad;
}
