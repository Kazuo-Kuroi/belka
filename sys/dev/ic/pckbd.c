/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-27
 * SPDX-License-Identifier: MIT
 */

/*
 * IA-PC 8042 keyboard port, for the console. At boot the controller is
 * configured and the keyboard reset, with command replies read by
 * polling; then the IRQ 1 thread owns the controller and the decoder.
 *
 * The keyboard is asked for scan code set 2, which it sends as it is
 * (no translation). If it will not take set 2, as some firmware's USB
 * keyboard emulations will not, the controller translates whatever it
 * sends to set 1 instead, and set 1 is decoded. Either way the keys are
 * known by their set-2 codes, and produce what a VT100 sends: the
 * cursor keys ESC [ A or, once the output has set application mode
 * (DECCKM, cons_appcursor), ESC O A; F1 to F4 ESC O P to S, F5 to F12
 * ESC [ 15 ~ to 24 ~ as xterm does; Shift-Tab ESC [ Z. Caps Lock and Num
 * Lock light their LEDs.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/cons.h>
#include <sys/intr.h>
#include <sys/systm.h>

#include <machine/cpufunc.h>

#include "dev/ic/pckbdvar.h"

#define KBC_DATA        0x60
#define KBC_CMD         0x64
#define KBC_STATUS      0x64
#define KBC_IRQ         1

/* Status register. */
#define KBC_OBF         0x01
#define KBC_IBF         0x02
#define KBC_AUX         0x20
#define KBC_ERROR       0xc0

/* Controller commands and configuration byte. */
#define KBC_READ_CFG    0x20
#define KBC_WRITE_CFG   0x60
#define KBC_AUX_OFF     0xa7
#define KBC_KBD_OFF     0xad
#define KBC_KBD_ON      0xae
#define KBC_CFG_IRQ1    0x01
#define KBC_CFG_IRQ12   0x02
#define KBC_CFG_AUX_OFF 0x20
#define KBC_CFG_KBD_OFF 0x10
#define KBC_CFG_XLATE   0x40

#define KBD_ACK         0xfa
#define KBD_RETRY       0xfe
#define KBD_RESET       0xff
#define KBD_BAT_OK      0xaa
#define KBD_SET_LEDS    0xed
#define KBD_SET_SCANS   0xf0
#define KBD_SCAN_ON     0xf4
#define KBD_SCAN_OFF    0xf5

#define KBD_LED_SCROLL  0x01
#define KBD_LED_NUM     0x02
#define KBD_LED_CAPS    0x04

#define KBD_EXTENDED    0xe0
#define KBD_PAUSE       0xe1
#define KBD_RELEASE     0xf0            /* set 2 */
#define KBD_SET1_BREAK  0x80            /* set 1 */

#define KBD_LSHIFT      0x01
#define KBD_RSHIFT      0x02
#define KBD_LCTRL       0x04
#define KBD_RCTRL       0x08
#define KBD_LALT        0x10
#define KBD_RALT        0x20

#define KBC_STEP_US     50
#define KBC_WAIT_US     50000
#define KBD_LED_WAIT_US 20000
#define KBD_BAT_WAIT_US 1000000
#define KBC_DRAIN_MAX   64

/* US ASCII key positions, using the set-2 make codes. */
static const struct key {
        unsigned char   plain;
        unsigned char   shifted;
} keys[128] = {
        [0x0d] = { '\t', '\t' }, [0x0e] = { '`', '~' },
        [0x15] = { 'q', 'Q' },   [0x16] = { '1', '!' },
        [0x1a] = { 'z', 'Z' },   [0x1b] = { 's', 'S' },
        [0x1c] = { 'a', 'A' },   [0x1d] = { 'w', 'W' },
        [0x1e] = { '2', '@' },   [0x21] = { 'c', 'C' },
        [0x22] = { 'x', 'X' },   [0x23] = { 'd', 'D' },
        [0x24] = { 'e', 'E' },   [0x25] = { '4', '$' },
        [0x26] = { '3', '#' },   [0x29] = { ' ', ' ' },
        [0x2a] = { 'v', 'V' },   [0x2b] = { 'f', 'F' },
        [0x2c] = { 't', 'T' },   [0x2d] = { 'r', 'R' },
        [0x2e] = { '5', '%' },   [0x31] = { 'n', 'N' },
        [0x32] = { 'b', 'B' },   [0x33] = { 'h', 'H' },
        [0x34] = { 'g', 'G' },   [0x35] = { 'y', 'Y' },
        [0x36] = { '6', '^' },   [0x3a] = { 'm', 'M' },
        [0x3b] = { 'j', 'J' },   [0x3c] = { 'u', 'U' },
        [0x3d] = { '7', '&' },   [0x3e] = { '8', '*' },
        [0x41] = { ',', '<' },   [0x42] = { 'k', 'K' },
        [0x43] = { 'i', 'I' },   [0x44] = { 'o', 'O' },
        [0x45] = { '0', ')' },   [0x46] = { '9', '(' },
        [0x49] = { '.', '>' },   [0x4a] = { '/', '?' },
        [0x4b] = { 'l', 'L' },   [0x4c] = { ';', ':' },
        [0x4d] = { 'p', 'P' },   [0x4e] = { '-', '_' },
        [0x52] = { '\'', '"' },  [0x54] = { '[', '{' },
        [0x55] = { '=', '+' },   [0x5a] = { '\r', '\r' },
        [0x5b] = { ']', '}' },   [0x5d] = { '\\', '|' },
        [0x66] = { 127, 127 },   [0x76] = { 27, 27 },
        [0x79] = { '+', '+' },   [0x7b] = { '-', '-' },
        [0x7c] = { '*', '*' },
};

/* The cursor keys' final characters (ESC [ x, or ESC O x). */
static const unsigned char cursor[128] = {
        [0x75] = 'A', [0x72] = 'B', [0x74] = 'C', [0x6b] = 'D',
        [0x6c] = 'H', [0x69] = 'F',
};

/* The editing keys: ESC [ n ~. */
static const unsigned char tilde[128] = {
        [0x70] = 2, [0x71] = 3, [0x7d] = 5, [0x7a] = 6,
};

/* The function keys, F1 to F12 by their set-2 codes (F7 is 0x83). */
static const struct fkey {
        unsigned char   code;
        const char      *seq;
} fkeys[] = {
        { 0x05, "\033OP" },   { 0x06, "\033OQ" },   { 0x04, "\033OR" },
        { 0x0c, "\033OS" },   { 0x03, "\033[15~" }, { 0x0b, "\033[17~" },
        { 0x83, "\033[18~" }, { 0x0a, "\033[19~" }, { 0x01, "\033[20~" },
        { 0x09, "\033[21~" }, { 0x78, "\033[23~" }, { 0x07, "\033[24~" },
};

static const unsigned char keypad[128] = {
        [0x69] = '1', [0x6b] = '4', [0x6c] = '7', [0x70] = '0',
        [0x71] = '.', [0x72] = '2', [0x73] = '5', [0x74] = '6',
        [0x75] = '8', [0x7a] = '3', [0x7d] = '9',
};

/* Set 1 (as the controller translates) to set 2, the same keys. */
static const unsigned char set1to2[128] = {
        [0x01] = 0x76, [0x02] = 0x16, [0x03] = 0x1e, [0x04] = 0x26,
        [0x05] = 0x25, [0x06] = 0x2e, [0x07] = 0x36, [0x08] = 0x3d,
        [0x09] = 0x3e, [0x0a] = 0x46, [0x0b] = 0x45, [0x0c] = 0x4e,
        [0x0d] = 0x55, [0x0e] = 0x66, [0x0f] = 0x0d, [0x10] = 0x15,
        [0x11] = 0x1d, [0x12] = 0x24, [0x13] = 0x2d, [0x14] = 0x2c,
        [0x15] = 0x35, [0x16] = 0x3c, [0x17] = 0x43, [0x18] = 0x44,
        [0x19] = 0x4d, [0x1a] = 0x54, [0x1b] = 0x5b, [0x1c] = 0x5a,
        [0x1d] = 0x14, [0x1e] = 0x1c, [0x1f] = 0x1b, [0x20] = 0x23,
        [0x21] = 0x2b, [0x22] = 0x34, [0x23] = 0x33, [0x24] = 0x3b,
        [0x25] = 0x42, [0x26] = 0x4b, [0x27] = 0x4c, [0x28] = 0x52,
        [0x29] = 0x0e, [0x2a] = 0x12, [0x2b] = 0x5d, [0x2c] = 0x1a,
        [0x2d] = 0x22, [0x2e] = 0x21, [0x2f] = 0x2a, [0x30] = 0x32,
        [0x31] = 0x31, [0x32] = 0x3a, [0x33] = 0x41, [0x34] = 0x49,
        [0x35] = 0x4a, [0x36] = 0x59, [0x37] = 0x7c, [0x38] = 0x11,
        [0x39] = 0x29, [0x3a] = 0x58, [0x3b] = 0x05, [0x3c] = 0x06,
        [0x3d] = 0x04, [0x3e] = 0x0c, [0x3f] = 0x03, [0x40] = 0x0b,
        [0x41] = 0x83, [0x42] = 0x0a, [0x43] = 0x01, [0x44] = 0x09,
        [0x45] = 0x77, [0x46] = 0x7e, [0x47] = 0x6c, [0x48] = 0x75,
        [0x49] = 0x7d, [0x4a] = 0x7b, [0x4b] = 0x6b, [0x4c] = 0x73,
        [0x4d] = 0x74, [0x4e] = 0x79, [0x4f] = 0x69, [0x50] = 0x72,
        [0x51] = 0x7a, [0x52] = 0x70, [0x53] = 0x71, [0x57] = 0x78,
        [0x58] = 0x07,
};

struct pckbd {
        void            (*input)(int);
        int             (*appcursor)(void);
        int             set1;           /* translated: decode set 1 */
        unsigned int    mods;
        unsigned int    pause;
        int             extended;
        int             release;
        int             caps;
        int             caps_down;
        int             num;
        int             num_down;
        int             leds;           /* the LEDs need sending */
};

static struct pckbd keyboard;

static int
kbc_write(unsigned int port, unsigned int data)
{
        for (unsigned int elapsed = 0; elapsed < KBC_WAIT_US;
            elapsed += KBC_STEP_US) {
                uint8_t status = inb(KBC_STATUS);

                if (status == 0xff)
                        break;
                if ((status & KBC_IBF) == 0) {
                        outb(port, data);
                        return 0;
                }
                drv_usecwait(KBC_STEP_US);
        }
        return -1;
}

/* During initialization the keyboard interrupt is disabled. */
static int
kbc_read(unsigned int usecs)
{
        for (unsigned int elapsed = 0; elapsed < usecs;
            elapsed += KBC_STEP_US) {
                uint8_t status = inb(KBC_STATUS);

                if (status == 0xff)
                        break;
                if ((status & KBC_OBF) != 0) {
                        int data = inb(KBC_DATA);

                        if ((status & (KBC_ERROR | KBC_AUX)) == 0)
                                return data;
                }
                drv_usecwait(KBC_STEP_US);
        }
        return -1;
}

static void
kbc_drain(void)
{
        for (unsigned int i = 0; i < KBC_DRAIN_MAX; i++) {
                uint8_t status = inb(KBC_STATUS);

                if (status == 0xff || (status & KBC_OBF) == 0)
                        break;
                (void)inb(KBC_DATA);
        }
}

static int
kbc_config(unsigned int cfg)
{
        if (kbc_write(KBC_CMD, KBC_WRITE_CFG) != 0)
                return -1;
        return kbc_write(KBC_DATA, cfg);
}

static int
kbd_command(unsigned int command)
{
        for (unsigned int n = 0; n < 3; n++) {
                int reply;

                if (kbc_write(KBC_DATA, command) != 0)
                        return -1;
                reply = kbc_read(KBC_WAIT_US);
                if (reply == KBD_ACK)
                        return 0;
                if (reply != KBD_RETRY)
                        break;
        }
        return -1;
}

static unsigned int
kbd_modifier(unsigned int code, int extended)
{
        switch (code) {
        case 0x12:
                return extended ? 0 : KBD_LSHIFT;
        case 0x59:
                return extended ? 0 : KBD_RSHIFT;
        case 0x14:
                return extended ? KBD_RCTRL : KBD_LCTRL;
        case 0x11:
                return extended ? KBD_RALT : KBD_LALT;
        default:
                return 0;
        }
}

static int
kbd_control(int c)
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

static void
kbd_send(struct pckbd *kbd, const char *s)
{
        while (*s != '\0')
                kbd->input((unsigned char)*s++);
}

/* A key of set-2 code, as the console's input. */
static void
kbd_key(struct pckbd *kbd, unsigned int code, int extended, int release)
{
        unsigned int mod = kbd_modifier(code, extended);
        int shift, c = 0;

        if (mod != 0) {
                if (release)
                        kbd->mods &= ~mod;
                else
                        kbd->mods |= mod;
                return;
        }
        if (!extended && (code == 0x58 || code == 0x77)) {
                int *lock = code == 0x58 ? &kbd->caps : &kbd->num;
                int *down = code == 0x58 ? &kbd->caps_down : &kbd->num_down;

                if (!release && !*down) {
                        *lock = !*lock;
                        kbd->leds = 1;
                }
                *down = !release;
                return;
        }
        if (release)
                return;
        if (!extended)
                for (size_t i = 0; i < sizeof(fkeys) / sizeof(fkeys[0]); i++)
                        if (fkeys[i].code == code) {
                                kbd_send(kbd, fkeys[i].seq);
                                return;
                        }
        if (code >= sizeof(keys) / sizeof(keys[0]))
                return;
        shift = (kbd->mods & (KBD_LSHIFT | KBD_RSHIFT)) != 0;
        if (!extended && keypad[code] != 0 && (kbd->num != shift)) {
                c = keypad[code];
        } else if (cursor[code] != 0 && (extended || keypad[code] != 0)) {
                char seq[4] = { 27, '[', (char)cursor[code], '\0' };

                if (kbd->appcursor != NULL && kbd->appcursor())
                        seq[1] = 'O';
                kbd_send(kbd, seq);
                return;
        } else if (tilde[code] != 0 && (extended || keypad[code] != 0)) {
                char seq[5] = { 27, '[', (char)('0' + tilde[code]), '~',
                    '\0' };

                kbd_send(kbd, seq);
                return;
        } else if (extended) {
                if (code == 0x5a)
                        c = '\r';       /* keypad Enter */
                else if (code == 0x4a)
                        c = '/';
        } else if (code == 0x0d && shift) {
                kbd_send(kbd, "\033[Z");        /* Shift-Tab */
                return;
        } else {
                if (keys[code].plain >= 'a' && keys[code].plain <= 'z')
                        shift ^= kbd->caps;
                c = shift ? keys[code].shifted : keys[code].plain;
        }
        if (c == 0)
                return;
        if ((kbd->mods & (KBD_LCTRL | KBD_RCTRL)) != 0)
                c = kbd_control(c);
        if ((kbd->mods & (KBD_LALT | KBD_RALT)) != 0)
                kbd->input(27);
        kbd->input(c);
}

static void
kbd_decode(struct pckbd *kbd, unsigned int code)
{
        if (kbd->pause != 0) {
                kbd->pause--;
                return;
        }
        switch (code) {
        case KBD_PAUSE:
                /* The rest of Pause: 7 bytes in set 2, 5 in set 1. */
                kbd->pause = kbd->set1 ? 5 : 7;
                kbd->extended = kbd->release = 0;
                return;
        case KBD_EXTENDED:
                kbd->extended = 1;
                return;
        case KBD_ACK:
                return;
        default:
                break;
        }
        if (kbd->set1) {
                unsigned int make = code & ~(unsigned int)KBD_SET1_BREAK;

                if (set1to2[make] != 0)
                        kbd_key(kbd, set1to2[make], kbd->extended,
                            (code & KBD_SET1_BREAK) != 0);
        } else if (code == KBD_RELEASE) {
                kbd->release = 1;
                return;
        } else {
                kbd_key(kbd, code, kbd->extended, kbd->release);
        }
        kbd->extended = kbd->release = 0;
}

/* A byte to the keyboard, waiting for its ACK; what else comes, decoded. */
static int
kbd_send_wait(struct pckbd *kbd, unsigned int byte)
{
        if (kbc_write(KBC_DATA, byte) != 0)
                return -1;
        for (unsigned int elapsed = 0; elapsed < KBD_LED_WAIT_US;
            elapsed += KBC_STEP_US) {
                uint8_t status = inb(KBC_STATUS);

                if (status == 0xff)
                        return -1;
                if ((status & KBC_OBF) != 0) {
                        unsigned int data = inb(KBC_DATA);

                        if ((status & (KBC_AUX | KBC_ERROR)) != 0)
                                continue;
                        if (data == KBD_ACK)
                                return 0;
                        if (data == KBD_RETRY)
                                return -1;
                        kbd_decode(kbd, data);
                        continue;
                }
                drv_usecwait(KBC_STEP_US);
        }
        return -1;
}

/* The lock keys' LEDs, from the IRQ thread once the bytes are read. */
static void
kbd_leds(struct pckbd *kbd)
{
        for (int tries = 0; tries < 2 && kbd->leds; tries++) {
                kbd->leds = 0;
                if (kbd_send_wait(kbd, KBD_SET_LEDS) == 0)
                        (void)kbd_send_wait(kbd, (kbd->caps ? KBD_LED_CAPS : 0) |
                            (kbd->num ? KBD_LED_NUM : 0));
        }
        kbd->leds = 0;
}

static int
pckbd_intr(void *arg)
{
        struct pckbd *kbd = arg;
        int claimed = 0;

        for (unsigned int i = 0; i < KBC_DRAIN_MAX; i++) {
                uint8_t status = inb(KBC_STATUS);
                unsigned int data;

                if (status == 0xff || (status & KBC_OBF) == 0)
                        break;
                data = inb(KBC_DATA);
                claimed = 1;
                if ((status & KBC_AUX) != 0)
                        continue;
                /*
                 * An error, or the keyboard reset (BAT; in set 1 0xaa is
                 * left Shift's release, and not to be taken for it).
                 */
                if ((status & KBC_ERROR) != 0 || data == 0 || data == 0xff ||
                    (!kbd->set1 && data == KBD_BAT_OK)) {
                        kbd->extended = kbd->release = 0;
                        kbd->pause = kbd->mods = 0;
                        kbd->caps_down = kbd->num_down = 0;
                        continue;
                }
                kbd_decode(kbd, data);
        }
        if (kbd->leds)
                kbd_leds(kbd);
        return claimed;
}

void
pckbd_attach(void (*input)(int))
{
        void *ih = NULL;
        int cfg;

        if (kbc_write(KBC_CMD, KBC_KBD_OFF) != 0 ||
            kbc_write(KBC_CMD, KBC_AUX_OFF) != 0)
                goto fail;
        kbc_drain();
        if (kbc_write(KBC_CMD, KBC_READ_CFG) != 0 ||
            (cfg = kbc_read(KBC_WAIT_US)) < 0)
                goto fail;
        cfg &= ~(KBC_CFG_IRQ1 | KBC_CFG_IRQ12 | KBC_CFG_XLATE);
        cfg |= KBC_CFG_AUX_OFF | KBC_CFG_KBD_OFF;
        if (kbc_config(cfg) != 0 || kbc_write(KBC_CMD, KBC_KBD_ON) != 0 ||
            kbd_command(KBD_RESET) != 0 ||
            kbc_read(KBD_BAT_WAIT_US) != KBD_BAT_OK ||
            kbd_command(KBD_SCAN_OFF) != 0)
                goto fail;
        /* Set 2 untranslated; else whatever it sends, translated to set 1. */
        if (kbd_command(KBD_SET_SCANS) != 0 || kbd_command(2) != 0) {
                keyboard.set1 = 1;
                cfg |= KBC_CFG_XLATE;
                if (kbc_config(cfg) != 0)
                        goto fail;
        }

        keyboard.input = input;
        keyboard.appcursor = cons_appcursor;
        ih = intr_establish(KBC_IRQ, INTR_ISA, pckbd_intr, &keyboard, "pckbd");
        if (ih == NULL || kbd_command(KBD_SCAN_ON) != 0 ||
            kbc_write(KBC_CMD, KBC_KBD_OFF) != 0)
                goto fail;
        /* Open the clock after arming IRQ 1, with no reply left pending. */
        kbc_drain();
        if (kbc_config(cfg | KBC_CFG_IRQ1) != 0 ||
            kbc_write(KBC_CMD, KBC_KBD_ON) != 0)
                goto fail;
        printf("pckbd: PS/2 console keyboard, IRQ %d, scan set %s\n",
            KBC_IRQ, keyboard.set1 ? "1 (translated)" : "2");
        return;

fail:
        (void)kbc_write(KBC_CMD, KBC_KBD_OFF);
        if (ih != NULL) {
                (void)kbc_config(cfg);
                intr_disestablish(ih);
        }
        printf("pckbd: PS/2 keyboard unavailable\n");
}

/* --- The self-test: the decoder, on a keyboard of its own. --- */

static char kbt_out[64];
static size_t kbt_len;
static int kbt_app;

static void
kbt_input(int c)
{
        if (kbt_len + 1 < sizeof(kbt_out))
                kbt_out[kbt_len++] = (char)c;
        kbt_out[kbt_len] = '\0';
}

static int
kbt_appcursor(void)
{
        return kbt_app;
}

/* Feed the bytes; whether the keyboard said want. */
static int
kbt(struct pckbd *kbd, const unsigned char *codes, size_t n, const char *want)
{
        kbt_len = 0;
        kbt_out[0] = '\0';
        for (size_t i = 0; i < n; i++)
                kbd_decode(kbd, codes[i]);
        return strcmp(kbt_out, want) == 0;
}

int
pckbd_selftest(void)
{
        struct pckbd k;
        int bad = 0;

#define KBT(set, want, ...) do {                                        \
                static const unsigned char codes_[] = { __VA_ARGS__ };  \
                k.set1 = (set);                                         \
                if (!kbt(&k, codes_, sizeof(codes_), (want))) {         \
                        printf("selftest: pckbd: %d: got \"%s\"\n",     \
                            __LINE__, kbt_out);                         \
                        bad++;                                          \
                }                                                       \
        } while (0)
        memset(&k, 0, sizeof(k));
        k.input = kbt_input;
        k.appcursor = kbt_appcursor;

        /* Set 2: a, Shift-a, Caps Lock, Ctrl-C, releases ignored. */
        KBT(0, "a", 0x1c, 0xf0, 0x1c);
        KBT(0, "A", 0x12, 0x1c, 0xf0, 0x1c, 0xf0, 0x12);
        KBT(0, "Bb", 0x58, 0xf0, 0x58, 0x32, 0x12, 0x32, 0xf0, 0x12);
        KBT(0, "", 0x58, 0xf0, 0x58);
        KBT(0, "\003", 0x14, 0x21, 0xf0, 0x21, 0xf0, 0x14);
        /* Cursor keys, normal and application; function keys. */
        kbt_app = 0;
        KBT(0, "\033[A\033[D", 0xe0, 0x75, 0xe0, 0xf0, 0x75, 0xe0, 0x6b);
        kbt_app = 1;
        KBT(0, "\033OA\033OH", 0xe0, 0x75, 0xe0, 0x6c);
        kbt_app = 0;
        KBT(0, "\033OP\033[18~\033[24~", 0x05, 0x83, 0x07);
        KBT(0, "\033[3~\033[5~", 0xe0, 0x71, 0xe0, 0x7d);
        KBT(0, "\033[Z", 0x12, 0x0d, 0xf0, 0x0d, 0xf0, 0x12);
        KBT(0, "/\r", 0xe0, 0x4a, 0xe0, 0x5a);
        /* Pause's eight bytes produce nothing; the next key comes. */
        KBT(0, "q", 0xe1, 0x14, 0x77, 0xe1, 0xf0, 0x14, 0xf0, 0x77, 0x15);

        /* Set 1: the same keys; 0xaa is left Shift's release here. */
        KBT(1, "a", 0x1e, 0x9e);
        KBT(1, "Aa", 0x2a, 0x1e, 0x9e, 0xaa, 0x1e);
        KBT(1, "\033[B", 0xe0, 0x50, 0xe0, 0xd0);
        KBT(1, "\033[15~", 0x3f, 0xbf);
        KBT(1, "z", 0xe1, 0x1d, 0x45, 0xe1, 0x9d, 0xc5, 0x2c);
#undef KBT
        return bad;
}
