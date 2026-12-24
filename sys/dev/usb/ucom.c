/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-24
 * SPDX-License-Identifier: MIT
 */

/*
 * USB serial ports, as terminals at /dev/ttyU0 and on (kern/tty_dev.c):
 * the communications class's abstract control model (CDC-ACM), written
 * from the USB Class Definitions for Communications Devices (1.2) and
 * its PSTN subclass, and FTDI's FT232 family, written from FTDI's
 * application notes (AN232B-05 for the baud divisor) and the register
 * use the BSD uftdi(4) drivers document.
 *
 * An ACM port is a communications interface (class 2, subclass 2) and
 * the data interface its Union descriptor names, with a bulk endpoint
 * each way; line coding and DTR/RTS are class requests to the first.
 * An FTDI port is a vendor-class interface of a known device; each of
 * its IN packets starts with two bytes of modem and line status, and
 * line settings are vendor requests with the port's index.
 *
 * Each port has two kernel threads: one reads the bulk IN endpoint (a
 * transfer of one packet at a time, waited for briefly, so it notices an
 * unplug) and hands the bytes to tty_input; the other moves what the
 * line discipline wrote, through a ring, to the bulk OUT endpoint, and
 * sets the line when the terminal's modes change (t_param). DTR and RTS
 * are raised at attach, and dropped by a speed of B0.
 *
 * Terminals cannot be taken away (tty_dev.c), so when a port is
 * unplugged its terminal is hung up and kept; the next port plugged in
 * takes the first such unit, once both of its threads have ended.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/tty.h>

#include "dev/usb/usbvar.h"

#define UCOM_MAX        4               /* units */
#define UCOM_RING       4096            /* output waiting for the device */
#define UCOM_TXLEN      512             /* written to it at once */
#define UCOM_RXLEN      512             /* a packet read, at most */
#define UCOM_RX_MS      250             /* a read waited for, then again */
#define UCOM_TX_MS      2000

/* CDC: functional descriptors, and the ACM requests. */
#define UDESC_CS_INTERFACE      0x24
#define UCDC_UNION              6
#define UR_SET_LINE_CODING      0x20
#define UR_SET_CONTROL_LINE     0x22
#define UCDC_DTR                0x0001
#define UCDC_RTS                0x0002

/* FTDI: vendor requests, and their values. */
#define FTDI_VENDOR             0x0403
#define FTDI_OUT                (UT_WRITE | UT_VENDOR | UT_DEVICE)
#define FTDI_RESET              0
#define FTDI_MODEM              1
#define FTDI_FLOW               2
#define FTDI_BAUD               3
#define FTDI_DATA               4
#define FTDI_DTR_ON             0x0101
#define FTDI_DTR_OFF            0x0100
#define FTDI_RTS_ON             0x0202
#define FTDI_RTS_OFF            0x0200
#define FTDI_STATUS_LEN         2       /* in each IN packet */

enum { UCOM_ACM, UCOM_FTDI };

struct ucom {
        struct tty      u_tty;
        int             u_unit;
        int             u_kind;
        struct usb_dev  *u_dev;
        struct usb_bulk *u_in, *u_out;
        uint16_t        u_inmps;
        uint8_t         u_iface;        /* ACM: the communications one */
        uint16_t        u_index;        /* FTDI: the port's wIndex */
        volatile int    u_gone;
        volatile int    u_threads;      /* still running */
        volatile int    u_param;        /* the line to be set again */
        struct sema     u_work;         /* output, new modes, or the unplug */
        struct spinlock u_lock;         /* the ring */
        char            u_ring[UCOM_RING];
        size_t          u_head, u_count;
        uint8_t         u_tx[UCOM_TXLEN];
        uint8_t         u_rx[UCOM_RXLEN];
};

static struct ucom *ucom_units[UCOM_MAX];
static struct mutex ucom_lock;          /* the table, and attach */
static int ucom_ready;

/* The known FTDI devices: product, and whether it has several ports. */
static const struct {
        uint16_t        product;
        int             multi;
        const char      *name;
} ftdi_devs[] = {
        { 0x6001, 0, "FT232" },
        { 0x6010, 1, "FT2232" },
        { 0x6011, 1, "FT4232" },
        { 0x6014, 0, "FT232H" },
        { 0x6015, 0, "FT-X" },
};

/* A speed code's bits per second; 0 for B0. */
static uint32_t
ucom_baud(tcflag_t cflag)
{
        static const uint32_t bauds[32] = {
                0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400,
                4800, 9600, 19200, 38400, 57600, 76800, 115200, 153600,
                230400, 307200, 460800, 921600, 1000000, 1152000, 1500000,
                2000000, 2500000, 3000000, 3500000, 4000000
        };

        return bauds[TERMIOS_SPEED(cflag)];
}

/*
 * The FT232's divisor for baud, of its 3 MHz clock, in eighths: the
 * whole part in bits 13-0, the eighths' code in bits 16-14 (bit 16 goes
 * in wIndex). 3 and 2 Mbaud are the special divisors 0 and 1.
 */
static uint32_t
ftdi_divisor(uint32_t baud)
{
        static const uint8_t code[8] = { 0, 3, 2, 4, 1, 5, 6, 7 };
        uint32_t d8;

        if (baud >= 3000000)
                return 0;
        if (baud >= 2000000)
                return 1;
        d8 = (3000000u * 8 + baud / 2) / baud;
        if ((d8 >> 3) > 0x3fff)
                d8 = 0x3fffu << 3;
        return (d8 >> 3) | (uint32_t)code[d8 & 7] << 14;
}

/* DTR and RTS, on or off. */
static void
ucom_lines(struct ucom *u, int on)
{
        if (u->u_kind == UCOM_ACM) {
                (void)usb_control(u->u_dev, UT_WRITE | UT_CLASS |
                    UT_INTERFACE, UR_SET_CONTROL_LINE,
                    on ? UCDC_DTR | UCDC_RTS : 0, u->u_iface, NULL, 0);
                return;
        }
        (void)usb_control(u->u_dev, FTDI_OUT, FTDI_MODEM,
            on ? FTDI_DTR_ON : FTDI_DTR_OFF, u->u_index, NULL, 0);
        (void)usb_control(u->u_dev, FTDI_OUT, FTDI_MODEM,
            on ? FTDI_RTS_ON : FTDI_RTS_OFF, u->u_index, NULL, 0);
}

/* The line set from the terminal's modes: speed, size, parity, stops. */
static void
ucom_set_line(struct ucom *u)
{
        tcflag_t cflag;
        uint32_t baud;
        unsigned int bits, parity, stop2;

        mutex_lock(&u->u_tty.t_lock);
        cflag = u->u_tty.t_termios.c_cflag;
        mutex_unlock(&u->u_tty.t_lock);
        baud = ucom_baud(cflag);
        switch (cflag & CSIZE) {
        case CS5:       bits = 5; break;
        case CS6:       bits = 6; break;
        case CS7:       bits = 7; break;
        default:        bits = 8; break;
        }
        parity = (cflag & PARENB) == 0 ? 0 : (cflag & PARODD) != 0 ? 1 : 2;
        stop2 = (cflag & CSTOPB) != 0;
        if (baud == 0) {
                ucom_lines(u, 0);
                return;
        }
        if (u->u_kind == UCOM_ACM) {
                uint8_t lc[7];

                lc[0] = (uint8_t)baud;
                lc[1] = (uint8_t)(baud >> 8);
                lc[2] = (uint8_t)(baud >> 16);
                lc[3] = (uint8_t)(baud >> 24);
                lc[4] = stop2 ? 2 : 0;
                lc[5] = (uint8_t)parity;
                lc[6] = (uint8_t)bits;
                (void)usb_control(u->u_dev, UT_WRITE | UT_CLASS |
                    UT_INTERFACE, UR_SET_LINE_CODING, 0, u->u_iface, lc,
                    sizeof(lc));
        } else {
                uint32_t div = ftdi_divisor(baud);

                (void)usb_control(u->u_dev, FTDI_OUT, FTDI_BAUD,
                    (uint16_t)div, (uint16_t)(u->u_index | div >> 16),
                    NULL, 0);
                (void)usb_control(u->u_dev, FTDI_OUT, FTDI_DATA,
                    (uint16_t)(bits | parity << 8 | (stop2 ? 2u : 0u) << 11),
                    u->u_index, NULL, 0);
        }
        ucom_lines(u, 1);
}

/* The line discipline's output, into the ring. t_lock is held. */
static void
ucom_output(struct tty *tp, const char *buf, size_t n)
{
        struct ucom *u = tp->t_softc;
        int s = spin_lock(&u->u_lock);

        for (size_t i = 0; i < n && u->u_count < UCOM_RING; i++) {
                u->u_ring[(u->u_head + u->u_count) % UCOM_RING] = buf[i];
                u->u_count++;
        }
        spin_unlock(&u->u_lock, s);
        vsema(&u->u_work);
}

static size_t
ucom_outspace(struct tty *tp)
{
        struct ucom *u = tp->t_softc;
        int s = spin_lock(&u->u_lock);
        size_t room = UCOM_RING - u->u_count;

        spin_unlock(&u->u_lock, s);
        return room;
}

/* The modes changed: the output thread sets the line. t_lock is held. */
static void
ucom_param(struct tty *tp)
{
        struct ucom *u = tp->t_softc;

        u->u_param = 1;
        vsema(&u->u_work);
}

static void
ucom_exit(struct ucom *u)
{
        mutex_lock(&ucom_lock);
        u->u_threads--;
        mutex_unlock(&ucom_lock);
        kthread_exit();
}

static void
ucom_rx_thread(void *arg)
{
        struct ucom *u = arg;
        size_t len = u->u_inmps <= UCOM_RXLEN ? u->u_inmps : UCOM_RXLEN;

        while (!u->u_gone) {
                size_t done, skip = 0;
                int r;

                r = usb_bulk_xfer(u->u_in, u->u_rx, len, &done, UCOM_RX_MS);
                if (r == USB_ERR_GONE)
                        break;
                if (r == USB_ERR_STALL) {
                        (void)usb_bulk_clear(u->u_in);
                        continue;
                }
                if (r != 0)
                        continue;
                if (u->u_kind == UCOM_FTDI)
                        skip = FTDI_STATUS_LEN;
                for (size_t i = skip; i < done; i++)
                        tty_input(&u->u_tty, u->u_rx[i]);
        }
        ucom_exit(u);
}

static void
ucom_tx_thread(void *arg)
{
        struct ucom *u = arg;

        for (;;) {
                size_t n, done;
                int s, r;

                psema(&u->u_work);
                if (u->u_gone)
                        break;
                if (u->u_param) {
                        u->u_param = 0;
                        ucom_set_line(u);
                }
                for (;;) {
                        s = spin_lock(&u->u_lock);
                        n = u->u_count < UCOM_TXLEN ? u->u_count : UCOM_TXLEN;
                        for (size_t i = 0; i < n; i++)
                                u->u_tx[i] = (uint8_t)u->u_ring[(u->u_head +
                                    i) % UCOM_RING];
                        spin_unlock(&u->u_lock, s);
                        if (n == 0)
                                break;
                        r = usb_bulk_xfer(u->u_out, u->u_tx, n, &done,
                            UCOM_TX_MS);
                        if (r == USB_ERR_GONE)
                                goto out;
                        if (r == USB_ERR_STALL)
                                (void)usb_bulk_clear(u->u_out);
                        /* What failed is dropped, as a line would lose it. */
                        s = spin_lock(&u->u_lock);
                        u->u_head = (u->u_head + n) % UCOM_RING;
                        u->u_count -= n;
                        spin_unlock(&u->u_lock, s);
                        mutex_lock(&u->u_tty.t_lock);
                        sv_broadcast(&u->u_tty.t_outsv);
                        mutex_unlock(&u->u_tty.t_lock);
                }
        }
out:
        ucom_exit(u);
}

/* Unplugged: the threads told, the terminal hung up and kept. */
static void
ucom_detach(void *arg)
{
        struct ucom *u = arg;

        u->u_gone = 1;
        vsema(&u->u_work);
        tty_hangup(&u->u_tty);
        printf("ttyU%d: disconnected\n", u->u_unit);
}

/*
 * A port, its endpoints found: a unit for it (one an unplugged port left,
 * or a new one), its line set, its threads started.
 */
static void
ucom_attach(struct usb_dev *ud, int kind, uint8_t iface, uint16_t index,
    uint8_t inep, uint16_t inmps, uint8_t outep, uint16_t outmps,
    const char *what)
{
        struct usb_bulk *in, *out;
        struct ucom *u = NULL;
        char name[TTYDEV_NAMELEN];
        int unit = -1, fresh = 0;

        if ((in = usb_bulk_open(ud, inep, inmps, 0)) == NULL ||
            (out = usb_bulk_open(ud, outep, outmps, 0)) == NULL) {
                printf("%s: cannot open its bulk endpoints\n", usb_name(ud));
                return;
        }
        if (!ucom_ready) {
                mutex_init(&ucom_lock, "ucom");
                ucom_ready = 1;
        }
        mutex_lock(&ucom_lock);
        for (int i = 0; i < UCOM_MAX; i++) {
                if (ucom_units[i] == NULL) {
                        if (unit < 0)
                                unit = i;
                } else if (ucom_units[i]->u_gone &&
                    ucom_units[i]->u_threads == 0) {
                        unit = i;
                        break;
                }
        }
        if (unit < 0) {
                mutex_unlock(&ucom_lock);
                printf("%s: no room for another serial port\n",
                    usb_name(ud));
                return;
        }
        if ((u = ucom_units[unit]) == NULL) {
                u = kmem_zalloc(sizeof(*u), KM_SLEEP);
                tty_init(&u->u_tty);
                u->u_tty.t_output = ucom_output;
                u->u_tty.t_outspace = ucom_outspace;
                u->u_tty.t_param = ucom_param;
                u->u_tty.t_softc = u;
                spinlock_init(&u->u_lock, "ucom");
                u->u_unit = unit;
                ucom_units[unit] = u;
                fresh = 1;
        } else {
                /* A new line: its old opens hung up, new ones work. */
                mutex_lock(&u->u_tty.t_lock);
                u->u_tty.t_hungup = 0;
                mutex_unlock(&u->u_tty.t_lock);
        }
        sema_init(&u->u_work, 0, "ucom");
        u->u_kind = kind;
        u->u_dev = ud;
        u->u_in = in;
        u->u_out = out;
        u->u_inmps = inmps;
        u->u_iface = iface;
        u->u_index = index;
        u->u_head = u->u_count = 0;
        u->u_param = 0;
        u->u_gone = 0;
        u->u_threads = 2;
        mutex_unlock(&ucom_lock);

        if (kind == UCOM_FTDI) {
                (void)usb_control(ud, FTDI_OUT, FTDI_RESET, 0, index, NULL, 0);
                (void)usb_control(ud, FTDI_OUT, FTDI_FLOW, 0, index, NULL, 0);
        }
        ucom_set_line(u);
        (void)usb_on_detach(ud, ucom_detach, u);
        if (kthread_create(ucom_rx_thread, u, PRI_KERNEL + 5,
            "ucomrx") == NULL)
                u->u_threads--;
        if (kthread_create(ucom_tx_thread, u, PRI_KERNEL + 5,
            "ucomtx") == NULL)
                u->u_threads--;
        snprintf(name, sizeof(name), "ttyU%d", unit);
        if (fresh && ttydev_register(&u->u_tty, name) < 0)
                printf("%s: no terminal unit\n", usb_name(ud));
        printf("%s: %s, %s\n", name, what, usb_name(ud));
}

/* An interface's first bulk IN and OUT endpoints, from id on. */
static int
ucom_bulk_eps(const uint8_t *id, size_t len, uint8_t *in, uint16_t *inmps,
    uint8_t *out, uint16_t *outmps)
{
        *in = *out = 0;
        for (size_t off = id[0]; off + 2 <= len && id[off] >= 2;
            off += id[off]) {
                const uint8_t *d = id + off;
                uint16_t mps;

                if (d[1] == UDESC_INTERFACE)
                        break;
                if (d[1] != UDESC_ENDPOINT || d[0] < 7 || off + 7 > len ||
                    (d[UED_ATTRIBUTES] & 3) != UE_BULK)
                        continue;
                mps = (uint16_t)(d[UED_MAXPACKET] |
                    (d[UED_MAXPACKET + 1] & 0x07) << 8);
                if ((d[UED_ADDRESS] & UE_DIR_IN) != 0 && *in == 0) {
                        *in = d[UED_ADDRESS];
                        *inmps = mps;
                } else if ((d[UED_ADDRESS] & UE_DIR_IN) == 0 && *out == 0) {
                        *out = d[UED_ADDRESS];
                        *outmps = mps;
                }
        }
        return *in != 0 && *out != 0 ? 0 : -1;
}

/*
 * An ACM communications interface, or an FTDI port's interface. The ACM
 * data interface, which comes after, is found from here and not taken
 * when it is offered.
 */
int
ucom_probe(struct usb_dev *ud, const uint8_t *id, size_t len)
{
        uint8_t in, out;
        uint16_t inmps = 0, outmps = 0;

        if (id[UID_ALTSETTING] != 0)
                return -1;
        if (id[UID_CLASS] == UICLASS_VENDOR &&
            usb_vendor(ud) == FTDI_VENDOR) {
                for (size_t i = 0; i < sizeof(ftdi_devs) /
                    sizeof(ftdi_devs[0]); i++) {
                        if (ftdi_devs[i].product != usb_product(ud))
                                continue;
                        if (ucom_bulk_eps(id, len, &in, &inmps, &out,
                            &outmps) != 0)
                                return -1;
                        ucom_attach(ud, UCOM_FTDI, id[UID_NUMBER],
                            ftdi_devs[i].multi ? id[UID_NUMBER] + 1u : 0,
                            in, inmps, out, outmps, ftdi_devs[i].name);
                        return 0;
                }
                return -1;
        }
        /* Protocol 0xff is RNDIS's, not a serial port. */
        if (id[UID_CLASS] != UICLASS_CDC ||
            id[UID_SUBCLASS] != UISUBCLASS_ACM || id[UID_PROTOCOL] == 0xff)
                return -1;
        {
                int data = -1;

                /* The Union names the data interface; else the next one. */
                for (size_t off = id[0]; off + 3 <= len && id[off] >= 2;
                    off += id[off]) {
                        const uint8_t *d = id + off;

                        if (d[1] == UDESC_INTERFACE)
                                break;
                        if (d[1] == UDESC_CS_INTERFACE && d[2] == UCDC_UNION &&
                            d[0] >= 5 && off + 5 <= len)
                                data = d[4];
                }
                if (data < 0)
                        data = id[UID_NUMBER] + 1;
                for (size_t off = id[0]; off + 9 <= len && id[off] >= 2;
                    off += id[off]) {
                        const uint8_t *d = id + off;

                        if (d[1] != UDESC_INTERFACE || d[0] < 9 ||
                            d[UID_NUMBER] != data ||
                            d[UID_CLASS] != UICLASS_CDC_DATA)
                                continue;
                        if (ucom_bulk_eps(d, len - off, &in, &inmps, &out,
                            &outmps) != 0)
                                continue;       /* another setting has them */
                        if (d[UID_ALTSETTING] != 0 &&
                            usb_control(ud, UT_WRITE | UT_INTERFACE,
                            UR_SET_INTERFACE, d[UID_ALTSETTING], (uint16_t)data,
                            NULL, 0) < 0)
                                return 0;
                        ucom_attach(ud, UCOM_ACM, id[UID_NUMBER], 0, in,
                            inmps, out, outmps, "CDC-ACM");
                        return 0;
                }
        }
        printf("%s: CDC-ACM without its data interface\n", usb_name(ud));
        return 0;
}
