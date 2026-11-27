/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-27
 * SPDX-License-Identifier: MIT
 */

/*
 * IA-PC 8042 keyboard port. Configure and read command replies at boot,
 * then let the IRQ 1 thread own the controller and set-2 decoder.
 */

#include <stddef.h>
#include <stdint.h>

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
#define KBD_SET_SCANS   0xf0
#define KBD_SCAN_ON     0xf4
#define KBD_SCAN_OFF    0xf5

#define KBD_EXTENDED    0xe0
#define KBD_PAUSE       0xe1
#define KBD_RELEASE     0xf0

#define KBD_LSHIFT      0x01
#define KBD_RSHIFT      0x02
#define KBD_LCTRL       0x04
#define KBD_RCTRL       0x08
#define KBD_LALT        0x10
#define KBD_RALT        0x20

#define KBC_STEP_US     50
#define KBC_WAIT_US     50000
#define KBD_BAT_WAIT_US 1000000
#define KBC_DRAIN_MAX   64

/* US ASCII key positions, using the native set-2 make codes. */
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

static const char *const nav[128] = {
        [0x69] = "\033[F",  [0x6b] = "\033[D",
        [0x6c] = "\033[H",  [0x70] = "\033[2~",
        [0x71] = "\033[3~", [0x72] = "\033[B",
        [0x74] = "\033[C",  [0x75] = "\033[A",
        [0x7a] = "\033[6~", [0x7d] = "\033[5~",
};

static const unsigned char keypad[128] = {
        [0x69] = '1', [0x6b] = '4', [0x6c] = '7', [0x70] = '0',
        [0x71] = '.', [0x72] = '2', [0x73] = '5', [0x74] = '6',
        [0x75] = '8', [0x7a] = '3', [0x7d] = '9',
};

static struct pckbd {
        void            (*input)(int);
        unsigned int    mods;
        unsigned int    pause;
        int             extended;
        int             release;
        int             caps;
        int             caps_down;
        int             num;
        int             num_down;
} keyboard;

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

                if (!release && !*down)
                        *lock = !*lock;
                *down = !release;
                return;
        }
        if (release || code >= sizeof(keys) / sizeof(keys[0]))
                return;
        shift = (kbd->mods & (KBD_LSHIFT | KBD_RSHIFT)) != 0;
        if (!extended && keypad[code] != 0 && (kbd->num != shift)) {
                c = keypad[code];
        } else if (nav[code] != NULL) {
                const char *s = nav[code];

                while (*s != '\0')
                        kbd->input(*s++);
                return;
        } else if (extended) {
                if (code == 0x5a)
                        c = '\r';       /* keypad Enter */
                else if (code == 0x4a)
                        c = '/';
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
                kbd->pause = 7;        /* rest of the set-2 Pause sequence */
                kbd->extended = kbd->release = 0;
                return;
        case KBD_EXTENDED:
                kbd->extended = 1;
                return;
        case KBD_RELEASE:
                kbd->release = 1;
                return;
        default:
                kbd_key(kbd, code, kbd->extended, kbd->release);
                kbd->extended = kbd->release = 0;
                return;
        }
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
                if ((status & KBC_ERROR) != 0 || data == 0 || data == 0xff ||
                    data == KBD_BAT_OK) {
                        kbd->extended = kbd->release = 0;
                        kbd->pause = kbd->mods = 0;
                        kbd->caps_down = kbd->num_down = 0;
                        continue;
                }
                kbd_decode(kbd, data);
        }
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
            kbd_command(KBD_SCAN_OFF) != 0 ||
            kbd_command(KBD_SET_SCANS) != 0 || kbd_command(2) != 0)
                goto fail;

        keyboard.input = input;
        ih = intr_establish(KBC_IRQ, INTR_ISA, pckbd_intr, &keyboard, "pckbd");
        if (ih == NULL || kbd_command(KBD_SCAN_ON) != 0 ||
            kbc_write(KBC_CMD, KBC_KBD_OFF) != 0)
                goto fail;
        /* Open the clock after arming IRQ 1, with no reply left pending. */
        kbc_drain();
        if (kbc_config(cfg | KBC_CFG_IRQ1) != 0 ||
            kbc_write(KBC_CMD, KBC_KBD_ON) != 0)
                goto fail;
        printf("pckbd: PS/2 console keyboard, IRQ %d, scan set 2\n", KBC_IRQ);
        return;

fail:
        (void)kbc_write(KBC_CMD, KBC_KBD_OFF);
        if (ih != NULL) {
                (void)kbc_config(cfg);
                intr_disestablish(ih);
        }
        printf("pckbd: PS/2 keyboard unavailable\n");
}
