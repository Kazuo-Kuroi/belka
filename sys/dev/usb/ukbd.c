/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-28
 * SPDX-License-Identifier: MIT
 */

/*
 * USB keyboards, in the HID boot protocol (HID 1.11, appendix B), for
 * the console: what they type goes to cons_input, as the PS/2 keyboard
 * sends it (dev/ic/pckbd.c): a VT100's keys, the cursor keys following
 * the output's mode (cons_appcursor).
 *
 * A boot keyboard sends an 8-byte report whenever its keys change: the
 * modifiers, a reserved byte, and up to six keys down (HID usages). A
 * key is pressed when it is in a report and was not in the one before.
 * USB keyboards do not repeat: a kernel thread per keyboard repeats the
 * last key pressed while it is held (after half a second, thirty times
 * a second), and sets the Caps Lock and Num Lock LEDs (SET_REPORT): a
 * control transfer, which the reports' callback, in the controller's
 * interrupt thread, cannot wait for itself.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cons.h>
#include <sys/evdev.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include "dev/usb/ukbdvar.h"
#include "dev/usb/usbvar.h"

#define UKBD_REPORT     8
#define UKBD_NKEYS      6
#define UKBD_DELAY      (HZ / 2)        /* before a key repeats */
#define UKBD_RATE       (HZ / 30)       /* between repeats */
#define UKBD_ROLLOVER   0x01            /* too many keys: ignore it */

/* Modifier bits in the report's first byte. */
#define UKBD_CTRL       (0x01 | 0x10)
#define UKBD_SHIFT      (0x02 | 0x20)
#define UKBD_ALT        (0x04 | 0x40)

/* HID usages. */
#define U_A             0x04
#define U_Z             0x1d
#define U_ENTER         0x28
#define U_CAPSLOCK      0x39
#define U_F1            0x3a
#define U_F12           0x45
#define U_NUMLOCK       0x53
#define U_KP_FIRST      0x54
#define U_KP_LAST       0x63

/* The usages that type characters: unshifted, shifted. */
static const unsigned char plain[0x39][2] = {
        [0x1e] = { '1', '!' }, [0x1f] = { '2', '@' }, [0x20] = { '3', '#' },
        [0x21] = { '4', '$' }, [0x22] = { '5', '%' }, [0x23] = { '6', '^' },
        [0x24] = { '7', '&' }, [0x25] = { '8', '*' }, [0x26] = { '9', '(' },
        [0x27] = { '0', ')' }, [0x28] = { '\r', '\r' }, [0x29] = { 27, 27 },
        [0x2a] = { 127, 127 }, [0x2b] = { '\t', '\t' }, [0x2c] = { ' ', ' ' },
        [0x2d] = { '-', '_' }, [0x2e] = { '=', '+' }, [0x2f] = { '[', '{' },
        [0x30] = { ']', '}' }, [0x31] = { '\\', '|' }, [0x32] = { '#', '~' },
        [0x33] = { ';', ':' }, [0x34] = { '\'', '"' }, [0x35] = { '`', '~' },
        [0x36] = { ',', '<' }, [0x37] = { '.', '>' }, [0x38] = { '/', '?' },
};

/*
 * HID keyboard usages (HID Usage Tables, page 7) as evdev keys; 0: none.
 * The modifiers' usages, 0xe0 to 0xe7, are the report's first byte's
 * bits 0 to 7.
 */
static const uint16_t ukbd_evkey[256] = {
        [0x04] = KEY_A, [0x05] = KEY_B, [0x06] = KEY_C, [0x07] = KEY_D,
        [0x08] = KEY_E, [0x09] = KEY_F, [0x0a] = KEY_G, [0x0b] = KEY_H,
        [0x0c] = KEY_I, [0x0d] = KEY_J, [0x0e] = KEY_K, [0x0f] = KEY_L,
        [0x10] = KEY_M, [0x11] = KEY_N, [0x12] = KEY_O, [0x13] = KEY_P,
        [0x14] = KEY_Q, [0x15] = KEY_R, [0x16] = KEY_S, [0x17] = KEY_T,
        [0x18] = KEY_U, [0x19] = KEY_V, [0x1a] = KEY_W, [0x1b] = KEY_X,
        [0x1c] = KEY_Y, [0x1d] = KEY_Z,
        [0x1e] = KEY_1, [0x1f] = KEY_2, [0x20] = KEY_3, [0x21] = KEY_4,
        [0x22] = KEY_5, [0x23] = KEY_6, [0x24] = KEY_7, [0x25] = KEY_8,
        [0x26] = KEY_9, [0x27] = KEY_0,
        [0x28] = KEY_ENTER, [0x29] = KEY_ESC, [0x2a] = KEY_BACKSPACE,
        [0x2b] = KEY_TAB, [0x2c] = KEY_SPACE, [0x2d] = KEY_MINUS,
        [0x2e] = KEY_EQUAL, [0x2f] = KEY_LEFTBRACE, [0x30] = KEY_RIGHTBRACE,
        [0x31] = KEY_BACKSLASH, [0x32] = KEY_BACKSLASH,
        [0x33] = KEY_SEMICOLON, [0x34] = KEY_APOSTROPHE, [0x35] = KEY_GRAVE,
        [0x36] = KEY_COMMA, [0x37] = KEY_DOT, [0x38] = KEY_SLASH,
        [0x39] = KEY_CAPSLOCK,
        [0x3a] = KEY_F1, [0x3b] = KEY_F2, [0x3c] = KEY_F3, [0x3d] = KEY_F4,
        [0x3e] = KEY_F5, [0x3f] = KEY_F6, [0x40] = KEY_F7, [0x41] = KEY_F8,
        [0x42] = KEY_F9, [0x43] = KEY_F10, [0x44] = KEY_F11, [0x45] = KEY_F12,
        [0x46] = KEY_SYSRQ, [0x47] = KEY_SCROLLLOCK, [0x48] = KEY_PAUSE,
        [0x49] = KEY_INSERT, [0x4a] = KEY_HOME, [0x4b] = KEY_PAGEUP,
        [0x4c] = KEY_DELETE, [0x4d] = KEY_END, [0x4e] = KEY_PAGEDOWN,
        [0x4f] = KEY_RIGHT, [0x50] = KEY_LEFT, [0x51] = KEY_DOWN,
        [0x52] = KEY_UP, [0x53] = KEY_NUMLOCK,
        [0x54] = KEY_KPSLASH, [0x55] = KEY_KPASTERISK, [0x56] = KEY_KPMINUS,
        [0x57] = KEY_KPPLUS, [0x58] = KEY_KPENTER, [0x59] = KEY_KP1,
        [0x5a] = KEY_KP2, [0x5b] = KEY_KP3, [0x5c] = KEY_KP4,
        [0x5d] = KEY_KP5, [0x5e] = KEY_KP6, [0x5f] = KEY_KP7,
        [0x60] = KEY_KP8, [0x61] = KEY_KP9, [0x62] = KEY_KP0,
        [0x63] = KEY_KPDOT, [0x64] = KEY_102ND, [0x65] = KEY_COMPOSE,
        [0x66] = KEY_POWER, [0x67] = KEY_KPEQUAL,
        [0x68] = KEY_F13, [0x69] = KEY_F14, [0x6a] = KEY_F15,
        [0x6b] = KEY_F16, [0x6c] = KEY_F17, [0x6d] = KEY_F18,
        [0x6e] = KEY_F19, [0x6f] = KEY_F20, [0x70] = KEY_F21,
        [0x71] = KEY_F22, [0x72] = KEY_F23, [0x73] = KEY_F24,
        [0x7f] = KEY_MUTE, [0x80] = KEY_VOLUMEUP, [0x81] = KEY_VOLUMEDOWN,
        [0x85] = KEY_KPCOMMA, [0x87] = KEY_RO, [0x88] = KEY_KATAKANAHIRAGANA,
        [0x89] = KEY_YEN, [0x8a] = KEY_HENKAN, [0x8b] = KEY_MUHENKAN,
        [0x8c] = KEY_KPJPCOMMA, [0x90] = KEY_HANGEUL, [0x91] = KEY_HANJA,
        [0xe0] = KEY_LEFTCTRL, [0xe1] = KEY_LEFTSHIFT, [0xe2] = KEY_LEFTALT,
        [0xe3] = KEY_LEFTMETA, [0xe4] = KEY_RIGHTCTRL,
        [0xe5] = KEY_RIGHTSHIFT, [0xe6] = KEY_RIGHTALT,
        [0xe7] = KEY_RIGHTMETA,
};

/* F1 to F12, as the PS/2 keyboard sends them. */
static const char *const fkey[12] = {
        "\033OP", "\033OQ", "\033OR", "\033OS", "\033[15~", "\033[17~",
        "\033[18~", "\033[19~", "\033[20~", "\033[21~", "\033[23~", "\033[24~",
};

/* The cursor keys, and Home and End: ESC [ x, or ESC O x. */
static unsigned char
ukbd_cursor(unsigned int u)
{
        switch (u) {
        case 0x52: return 'A';
        case 0x51: return 'B';
        case 0x4f: return 'C';
        case 0x50: return 'D';
        case 0x4a: return 'H';
        case 0x4d: return 'F';
        default: return 0;
        }
}

/* The editing keys: ESC [ n ~. */
static unsigned char
ukbd_tilde(unsigned int u)
{
        switch (u) {
        case 0x49: return 2;
        case 0x4c: return 3;
        case 0x4b: return 5;
        case 0x4e: return 6;
        default: return 0;
        }
}

/* The keypad (0x54 to 0x63): with Num Lock, and as the editing keys. */
static const struct {
        unsigned char   num;
        unsigned char   nav;            /* the usage it stands for, or 0 */
        unsigned char   c;              /* what it types anyway */
} keypad[U_KP_LAST - U_KP_FIRST + 1] = {
        { 0, 0, '/' }, { 0, 0, '*' }, { 0, 0, '-' }, { 0, 0, '+' },
        { 0, 0, '\r' },
        { '1', 0x4d, 0 }, { '2', 0x51, 0 }, { '3', 0x4e, 0 },
        { '4', 0x50, 0 }, { '5', 0, 0 },    { '6', 0x4f, 0 },
        { '7', 0x4a, 0 }, { '8', 0x52, 0 }, { '9', 0x4b, 0 },
        { '0', 0x49, 0 }, { '.', 0x4c, 0 },
};

static void
ukbd_send(struct ukbd *k, const char *s)
{
        while (*s != '\0')
                k->k_input((unsigned char)*s++);
}

static int
ukbd_control(int c)
{
        if (c >= 'a' && c <= 'z')
                return c - 'a' + 1;
        if (c >= 'A' && c <= 'Z')
                return c - 'A' + 1;
        if (c >= '@' && c <= '_')
                return c - '@';
        if (c == ' ')
                return 0;
        if (c == '?')
                return 127;
        return c;
}

/* Usage u pressed, with the report's modifiers mods: what it types. */
static void
ukbd_key(struct ukbd *k, unsigned int u, unsigned int mods)
{
        int shift = (mods & UKBD_SHIFT) != 0, c = 0;
        unsigned char x;

        if (u >= U_KP_FIRST && u <= U_KP_LAST) {
                const unsigned int i = u - U_KP_FIRST;

                if (keypad[i].c != 0) {
                        c = keypad[i].c;
                } else if (keypad[i].num != 0 && k->k_num != shift) {
                        c = keypad[i].num;
                } else if (keypad[i].nav != 0) {
                        u = keypad[i].nav;
                } else {
                        return;
                }
        }
        if (c == 0) {
                if (u >= U_A && u <= U_Z) {
                        c = 'a' + (int)(u - U_A);
                        if (shift != k->k_caps)
                                c -= 'a' - 'A';
                } else if (u < sizeof(plain) / sizeof(plain[0]) &&
                    plain[u][0] != 0) {
                        if (u == 0x2b && shift) {
                                ukbd_send(k, "\033[Z"); /* Shift-Tab */
                                return;
                        }
                        c = plain[u][shift];
                } else if (u >= U_F1 && u <= U_F12) {
                        ukbd_send(k, fkey[u - U_F1]);
                        return;
                } else if ((x = ukbd_cursor(u)) != 0) {
                        char seq[4] = { 27, '[', (char)x, '\0' };

                        if (k->k_appcursor != NULL && k->k_appcursor())
                                seq[1] = 'O';
                        ukbd_send(k, seq);
                        return;
                } else if ((x = ukbd_tilde(u)) != 0) {
                        char seq[5] = { 27, '[', (char)('0' + x), '~', '\0' };

                        ukbd_send(k, seq);
                        return;
                } else {
                        return;
                }
        }
        if ((mods & UKBD_CTRL) != 0)
                c = ukbd_control(c);
        if ((mods & UKBD_ALT) != 0)
                k->k_input(27);
        k->k_input(c);
}

/* Whether the keys of report r include usage u. */
static int
ukbd_has(const uint8_t *r, unsigned int u)
{
        for (int i = 2; i < UKBD_REPORT; i++)
                if (r[i] == u)
                        return 1;
        return 0;
}

/*
 * The report's frame of evdev events: the modifiers that changed, the
 * keys let go, then the keys pressed. Nothing if nothing changed.
 */
static void
ukbd_events(struct ukbd *k, const uint8_t *r)
{
        uint8_t mods = r[0] ^ k->k_last[0];
        int any = 0;

        for (unsigned int i = 0; i < 8; i++)
                if ((mods >> i & 1) != 0) {
                        evdev_push(k->k_ev, EV_KEY, ukbd_evkey[0xe0 + i],
                            r[0] >> i & 1);
                        any = 1;
                }
        for (int i = 2; i < UKBD_REPORT; i++) {
                unsigned int u = k->k_last[i];

                if (u >= U_A && ukbd_evkey[u] != 0 && !ukbd_has(r, u)) {
                        evdev_push(k->k_ev, EV_KEY, ukbd_evkey[u], 0);
                        any = 1;
                }
        }
        for (int i = 2; i < UKBD_REPORT; i++) {
                unsigned int u = r[i];

                if (u >= U_A && ukbd_evkey[u] != 0 &&
                    !ukbd_has(k->k_last, u)) {
                        evdev_push(k->k_ev, EV_KEY, ukbd_evkey[u], 1);
                        any = 1;
                }
        }
        if (any)
                evdev_sync(k->k_ev);
}

int
ukbd_report(struct ukbd *k, const uint8_t *r, size_t len)
{
        int repeat = 0;

        if (len < UKBD_REPORT || r[2] == UKBD_ROLLOVER)
                return 0;
        if (k->k_ev != NULL) {
                ukbd_events(k, r);
                if (evdev_grabbed(k->k_ev)) {   /* not for the console */
                        k->k_repeat = 0;
                        memcpy(k->k_last, r, UKBD_REPORT);
                        return 0;
                }
        }
        for (int i = 2; i < UKBD_REPORT; i++) {
                unsigned int u = r[i];

                if (u < U_A || ukbd_has(k->k_last, u))
                        continue;
                if (u == U_CAPSLOCK || u == U_NUMLOCK) {
                        if (u == U_CAPSLOCK)
                                k->k_caps = !k->k_caps;
                        else
                                k->k_num = !k->k_num;
                        k->k_leds = 1;
                        continue;
                }
                ukbd_key(k, u, r[0]);
                k->k_repeat = u;
                repeat = 1;
        }
        /* The key repeating, released: no more of it. */
        if (k->k_repeat != 0 && !ukbd_has(r, k->k_repeat))
                k->k_repeat = 0;
        memcpy(k->k_last, r, UKBD_REPORT);
        return repeat || k->k_leds;
}

/* --- Attached keyboards. --- */

static void
ukbd_input(void *arg, const uint8_t *data, size_t len)
{
        struct ukbd *k = arg;
        int wake;

        mutex_lock(&k->k_lock);
        wake = ukbd_report(k, data, len);
        k->k_gen++;
        mutex_unlock(&k->k_lock);
        if (wake)
                vsema(&k->k_wake);
}

/* The keyboard's thread: the LEDs, and the held key repeated. */
static void
ukbd_thread(void *arg)
{
        struct ukbd *k = arg;

        for (;;) {
                unsigned int key, gen;
                int leds, mods;
                uint8_t out;

                psema(&k->k_wake);
                mutex_lock(&k->k_lock);
                leds = k->k_leds;
                k->k_leds = 0;
                out = (uint8_t)((k->k_num ? 1 : 0) | (k->k_caps ? 2 : 0));
                key = k->k_repeat;
                gen = k->k_gen;
                mutex_unlock(&k->k_lock);
                if (leds)
                        (void)usb_control(k->k_dev, UT_WRITE | UT_CLASS |
                            UT_INTERFACE, UR_HID_SET_REPORT, 0x0200, k->k_iface,
                            &out, 1);
                if (key == 0)
                        continue;
                /* Held through the delay, with no report since: repeat. */
                delay(UKBD_DELAY);
                for (;;) {
                        mutex_lock(&k->k_lock);
                        if (k->k_repeat != key || k->k_gen != gen) {
                                mutex_unlock(&k->k_lock);
                                break;
                        }
                        mods = k->k_last[0];
                        ukbd_key(k, key, (unsigned int)mods);
                        mutex_unlock(&k->k_lock);
                        delay(UKBD_RATE > 0 ? UKBD_RATE : 1);
                }
        }
}

static unsigned int ukbd_nunits;

/* An event device for keyboard k, saying every key it can send. */
static struct evdev *
ukbd_evdev(const char *name, uint16_t vendor, uint16_t product)
{
        struct evdev *ev = kmem_zalloc(sizeof(*ev), KM_SLEEP);

        evdev_init(ev, name, BUS_USB, vendor, product);
        for (unsigned int u = 0; u < 256; u++)
                if (ukbd_evkey[u] != 0)
                        evdev_support(ev, EV_KEY, ukbd_evkey[u]);
        evdev_support(ev, EV_LED, LED_NUML);
        evdev_support(ev, EV_LED, LED_CAPSL);
        evdev_support(ev, EV_LED, LED_SCROLLL);
        return ev;
}

int
ukbd_probe(struct usb_dev *ud, const uint8_t *id, size_t len)
{
        struct ukbd *k;
        size_t off;

        if (id[UID_CLASS] != UICLASS_HID ||
            id[UID_SUBCLASS] != UISUBCLASS_BOOT ||
            id[UID_PROTOCOL] != UIPROTO_KEYBOARD)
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
        k = kmem_zalloc(sizeof(*k), KM_SLEEP);
        k->k_dev = ud;
        k->k_iface = id[UID_NUMBER];
        k->k_input = cons_input;
        k->k_appcursor = cons_appcursor;
        mutex_init(&k->k_lock, "ukbd");
        sema_init(&k->k_wake, 0, "ukbd");
        /* The boot protocol; a report only on a change (some refuse it). */
        (void)usb_control(ud, UT_WRITE | UT_CLASS | UT_INTERFACE,
            UR_HID_SET_PROTOCOL, 0, k->k_iface, NULL, 0);
        (void)usb_control(ud, UT_WRITE | UT_CLASS | UT_INTERFACE,
            UR_HID_SET_IDLE, 0, k->k_iface, NULL, 0);
        if (usb_intr_open(ud, id[off + UED_ADDRESS],
            (uint16_t)(id[off + UED_MAXPACKET] |
            (id[off + UED_MAXPACKET + 1] & 0x07) << 8),
            id[off + UED_INTERVAL], ukbd_input, k) != 0) {
                kmem_free(k, sizeof(*k));
                return -1;
        }
        k->k_ev = ukbd_evdev("USB boot keyboard", usb_vendor(ud),
            usb_product(ud));
        if (evdev_register(k->k_ev) < 0) {
                kmem_free(k->k_ev, sizeof(*k->k_ev));
                k->k_ev = NULL;
        }
        (void)kthread_create(ukbd_thread, k, PRI_KERNEL, "ukbd");
        if (k->k_ev != NULL)
                printf("ukbd%u: %s, boot keyboard, for the console and "
                    "/dev/input/event%d\n", ukbd_nunits++, usb_name(ud),
                    k->k_ev->ev_unit);
        else
                printf("ukbd%u: %s, boot keyboard, for the console\n",
                    ukbd_nunits++, usb_name(ud));
        return 0;
}

/* --- The self-test: reports to a keyboard of its own. --- */

static char ukt_out[64];
static size_t ukt_len;
static int ukt_app;

static void
ukt_input(int c)
{
        if (ukt_len + 1 < sizeof(ukt_out))
                ukt_out[ukt_len++] = (char)c;
        ukt_out[ukt_len] = '\0';
}

static int
ukt_appcursor(void)
{
        return ukt_app;
}

int
ukbd_selftest(void)
{
        struct ukbd k;
        int bad = 0;

#define UKT(want, ...) do {                                             \
                static const uint8_t r_[][UKBD_REPORT] = { __VA_ARGS__ }; \
                ukt_len = 0;                                            \
                ukt_out[0] = '\0';                                      \
                for (size_t i_ = 0; i_ < sizeof(r_) / sizeof(r_[0]); i_++) \
                        (void)ukbd_report(&k, r_[i_], UKBD_REPORT);     \
                if (strcmp(ukt_out, (want)) != 0) {                     \
                        printf("selftest: ukbd: %d: got \"%s\"\n",      \
                            __LINE__, ukt_out);                         \
                        bad++;                                          \
                }                                                       \
        } while (0)
        memset(&k, 0, sizeof(k));
        k.k_input = ukt_input;
        k.k_appcursor = ukt_appcursor;

        /* a, then a held while b is added: only b is new. */
        UKT("ab", { 0, 0, 0x04 }, { 0, 0, 0x04, 0x05 }, { 0 });
        /* Shift; Caps Lock; Ctrl-C; a rollover report changes nothing. */
        UKT("A", { 0x02, 0, 0x04 }, { 0 });
        UKT("Bb", { 0, 0, 0x39 }, { 0 }, { 0, 0, 0x05 }, { 0 },
            { 0x20, 0, 0x05 }, { 0 }, { 0, 0, 0x39 }, { 0 });
        UKT("\003", { 0x01, 0, 0x06 }, { 0x01, 0, 1, 1, 1, 1, 1, 1 }, { 0 });
        /* Cursor keys in both modes, F-keys, the editing keys. */
        ukt_app = 0;
        UKT("\033[A", { 0, 0, 0x52 }, { 0 });
        ukt_app = 1;
        UKT("\033OB", { 0, 0, 0x51 }, { 0 });
        ukt_app = 0;
        UKT("\033OP\033[24~\033[3~", { 0, 0, 0x3a }, { 0, 0, 0x45 },
            { 0, 0, 0x4c }, { 0 });
        /* The keypad without Num Lock, then with it; Shift-Tab; Enter. */
        UKT("\033[D", { 0, 0, 0x5c }, { 0 });
        UKT("4", { 0, 0, 0x53 }, { 0 }, { 0, 0, 0x5c }, { 0 },
            { 0, 0, 0x53 }, { 0 });
        UKT("\033[Z\r-", { 0x02, 0, 0x2b }, { 0 }, { 0, 0, 0x28 },
            { 0, 0, 0x56 }, { 0 });
        /* The key held is the one to repeat, until released. */
        UKT("x", { 0, 0, 0x1b });
        if (k.k_repeat != 0x1b) {
                printf("selftest: ukbd: no repeat key\n");
                bad++;
        }
        UKT("", { 0 });
        if (k.k_repeat != 0) {
                printf("selftest: ukbd: still repeating\n");
                bad++;
        }

        /*
         * Its events: Left Shift and a down, then a up and b down, then
         * all up. Grabbed, the same events, and nothing typed.
         */
        {
                struct input_event e[8];
                size_t n;

                k.k_ev = ukbd_evdev("selftest keyboard", 0, 0);
                (void)evdev_open(k.k_ev);
                UKT("A", { 0x02, 0, 0x04 });
                n = evdev_take(k.k_ev, e, 8);
                if (n != 3 || e[0].code != KEY_LEFTSHIFT || e[0].value != 1 ||
                    e[1].code != KEY_A || e[1].value != 1 ||
                    e[2].type != EV_SYN) {
                        printf("selftest: ukbd: shift-a events (%zu)\n", n);
                        bad++;
                }
                UKT("B", { 0x02, 0, 0x05 });
                n = evdev_take(k.k_ev, e, 8);
                if (n != 3 || e[0].code != KEY_A || e[0].value != 0 ||
                    e[1].code != KEY_B || e[1].value != 1) {
                        printf("selftest: ukbd: a up, b down (%zu)\n", n);
                        bad++;
                }
                UKT("", { 0 });
                n = evdev_take(k.k_ev, e, 8);
                if (n != 3 || e[0].code != KEY_LEFTSHIFT || e[0].value != 0 ||
                    e[1].code != KEY_B || e[1].value != 0) {
                        printf("selftest: ukbd: all up (%zu)\n", n);
                        bad++;
                }
                (void)evdev_ioctl(k.k_ev, EVIOCGRAB, 1);
                UKT("", { 0, 0, 0x06 }, { 0 });
                n = evdev_take(k.k_ev, e, 8);
                if (n != 4 || e[0].code != KEY_C || e[0].value != 1 ||
                    e[2].code != KEY_C || e[2].value != 0) {
                        printf("selftest: ukbd: grabbed (%zu)\n", n);
                        bad++;
                }
                evdev_close(k.k_ev);
                UKT("d", { 0, 0, 0x07 }, { 0 });
                kmem_free(k.k_ev, sizeof(*k.k_ev));
                k.k_ev = NULL;
        }
#undef UKT
        return bad;
}

int
ukbd_count(void)
{
        return (int)ukbd_nunits;
}
