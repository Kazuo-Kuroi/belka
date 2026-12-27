/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-24
 * SPDX-License-Identifier: MIT
 */

/*
 * USB Ethernet by the communications class's Ethernet control model
 * (CDC-ECM), written from the USB Class Definitions for Communications
 * Devices (1.2) and its ECM subclass (1.2): an Ethernet interface for
 * the shared DLPI provider (net/dlether.c), /dev/uecm0 and on.
 *
 * The device is a communications interface (class 2, subclass 6) whose
 * Ethernet Networking descriptor names the string holding its station
 * address, and a data interface (its Union's) whose setting 0 has no
 * endpoints and setting 1 a bulk endpoint each way; selecting setting 1
 * starts it. Each bulk transfer is one frame, without its frame check
 * sequence; one whose length is a whole number of packets is followed by
 * a zero-length one, so the device sees where it ends. The packet filter
 * (a class request) takes the station's frames, broadcasts and every
 * group (the provider filters groups), and every frame when a stream is
 * promiscuous. The interrupt endpoint's notifications give the link.
 *
 * A kernel thread reads frames into a ring of buffers and gives them to
 * dlether's receive coalescing (back-to-back TCP segments go up as
 * one), letting go of what it holds whenever the next frame has not
 * already come (usb_bulk_done); another sends what
 * de_output queued (it may not wait, so frames go into a ring of
 * slots) and sets the filter when it changes. When the device is
 * unplugged its interface goes, unless a stream still has it open: then
 * it stays, dropping what is sent, until the next ECM device plugged in
 * takes it over with that device's address.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/dlether.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mkdev.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include <machine/atomic.h>

#include "dev/usb/usbvar.h"

#define UECM_MAX        4               /* units */
#define UECM_TXSLOTS    64              /* frames waiting to be sent */
#define UECM_FRAME      1536            /* a slot, and the receive buffer */
#define UECM_RXLEN      2048            /* read at once: one frame */
#define UECM_RXRING     48              /* buffers, more than LRO holds */
#define UECM_RX_MS      250             /* a read waited for, then again */
#define UECM_TX_MS      2000

#define UDESC_CS_INTERFACE      0x24
#define UCDC_UNION              6
#define UCDC_ETHERNET           0x0f    /* iMACAddress at byte 3 */
#define UR_SET_PACKET_FILTER    0x43
#define UECM_PF_PROMISC         0x01
#define UECM_PF_ALLMULTI        0x02
#define UECM_PF_DIRECTED        0x04
#define UECM_PF_BROADCAST       0x08
#define UCDC_N_NETWORK          0x00    /* NetworkConnection; wValue 1: up */

struct uecm {
        struct dlether  e_dl;
        int             e_unit;
        int             e_registered;
        struct usb_dev  *e_dev;
        struct usb_bulk *e_in, *e_out;
        uint16_t        e_outmps;
        uint8_t         e_ctliface;
        volatile int    e_gone;
        volatile int    e_threads;
        volatile int    e_promisc;
        volatile int    e_filter;       /* to be set again */
        int             e_link;         /* as last said: -1, not yet */
        struct sema     e_work;
        struct spinlock e_lock;         /* the slots */
        unsigned int    e_head, e_count;
        uint16_t        e_len[UECM_TXSLOTS];
        uint8_t         e_slot[UECM_TXSLOTS][UECM_FRAME];
        uint8_t         e_tx[UECM_FRAME];
        uint8_t         e_rx[UECM_RXRING][UECM_RXLEN];
        struct dlether_lro e_lro;       /* the receive thread's */
};

static struct uecm *uecm_units[UECM_MAX];
static struct mutex uecm_lock;
static int uecm_ready;

/* A frame to send, queued; from any context but an interrupt. */
static int
uecm_output(struct dlether *de, const uint8_t *frame, size_t len)
{
        struct uecm *e = de->de_softc;
        int s, error = 0;

        if (len > UECM_FRAME || e->e_gone)
                return -1;
        s = spin_lock(&e->e_lock);
        if (e->e_count == UECM_TXSLOTS) {
                error = -1;
        } else {
                unsigned int i = (e->e_head + e->e_count) % UECM_TXSLOTS;

                memcpy(e->e_slot[i], frame, len);
                e->e_len[i] = (uint16_t)len;
                e->e_count++;
        }
        spin_unlock(&e->e_lock, s);
        if (error == 0)
                vsema(&e->e_work);
        return error;
}

/* de_lock is held: the thread sets the filter. */
static void
uecm_promisc(struct dlether *de, int on)
{
        struct uecm *e = de->de_softc;

        e->e_promisc = on;
        e->e_filter = 1;
        vsema(&e->e_work);
}

static void
uecm_set_filter(struct uecm *e)
{
        uint16_t pf = UECM_PF_DIRECTED | UECM_PF_BROADCAST | UECM_PF_ALLMULTI;

        if (e->e_promisc)
                pf |= UECM_PF_PROMISC;
        (void)usb_control(e->e_dev, UT_WRITE | UT_CLASS | UT_INTERFACE,
            UR_SET_PACKET_FILTER, pf, e->e_ctliface, NULL, 0);
}

static void
uecm_exit(struct uecm *e)
{
        mutex_lock(&uecm_lock);
        e->e_threads--;
        mutex_unlock(&uecm_lock);
        kthread_exit();
}

/*
 * Frames in, each into the next buffer of the ring. Coalescing holds at
 * most DLETHER_LRO_SEGS of them, the latest, so the buffer read into is
 * never one it holds; it lets go before any wait for a frame.
 */
static void
uecm_rx_thread(void *arg)
{
        struct uecm *e = arg;
        unsigned int next = 0;

        while (!e->e_gone) {
                uint8_t *buf = e->e_rx[next];
                size_t done;
                int r;

                if ((r = usb_bulk_start(e->e_in, buf, UECM_RXLEN)) == 0) {
                        if (e->e_lro.lr_n != 0 && !usb_bulk_done(e->e_in))
                                dlether_lro_flush(&e->e_dl, &e->e_lro);
                        r = usb_bulk_finish(e->e_in, &done, UECM_RX_MS);
                }
                if (r != 0 || done == 0)
                        dlether_lro_flush(&e->e_dl, &e->e_lro);
                if (r == USB_ERR_GONE)
                        break;
                if (r == USB_ERR_STALL) {
                        (void)usb_bulk_clear(e->e_in);
                        continue;
                }
                if (r != 0 || done == 0)
                        continue;
                if (done < ETHER_HDRLEN || done > ETHER_MAXFRAME + 4) {
                        atomic_inc_64_nv(&e->e_dl.de_drops);
                        continue;
                }
                dlether_lro_input(&e->e_dl, &e->e_lro, buf, done, 0);
                next = (next + 1) % UECM_RXRING;
        }
        dlether_lro_flush(&e->e_dl, &e->e_lro);
        uecm_exit(e);
}

static void
uecm_tx_thread(void *arg)
{
        struct uecm *e = arg;

        for (;;) {
                size_t len, done;
                int s, r;

                psema(&e->e_work);
                if (e->e_gone)
                        break;
                if (e->e_filter) {
                        e->e_filter = 0;
                        uecm_set_filter(e);
                }
                for (;;) {
                        s = spin_lock(&e->e_lock);
                        if (e->e_count == 0) {
                                spin_unlock(&e->e_lock, s);
                                break;
                        }
                        len = e->e_len[e->e_head];
                        memcpy(e->e_tx, e->e_slot[e->e_head], len);
                        e->e_head = (e->e_head + 1) % UECM_TXSLOTS;
                        e->e_count--;
                        spin_unlock(&e->e_lock, s);
                        r = usb_bulk_xfer(e->e_out, e->e_tx, len, &done,
                            UECM_TX_MS);
                        /* A whole number of packets: a short one ends it. */
                        if (r == 0 && e->e_outmps != 0 &&
                            len % e->e_outmps == 0)
                                r = usb_bulk_xfer(e->e_out, e->e_tx, 0,
                                    &done, UECM_TX_MS);
                        if (r == USB_ERR_GONE)
                                goto out;
                        if (r == USB_ERR_STALL)
                                (void)usb_bulk_clear(e->e_out);
                        if (r != 0)
                                atomic_inc_64_nv(&e->e_dl.de_drops);
                }
        }
out:
        uecm_exit(e);
}

/*
 * The interrupt endpoint's notifications: the link, when it changes
 * (some devices say it again at every interval).
 */
static void
uecm_notify(void *arg, const uint8_t *data, size_t len)
{
        struct uecm *e = arg;
        int up;

        if (len < 8 || data[0] != (UT_READ | UT_CLASS | UT_INTERFACE) ||
            data[1] != UCDC_N_NETWORK)
                return;
        up = data[2] != 0;
        if (up == e->e_link)
                return;
        e->e_link = up;
        printf("%s: link %s\n", e->e_dl.de_name, up ? "up" : "down");
}

static void
uecm_detach(void *arg)
{
        struct uecm *e = arg;

        e->e_gone = 1;
        vsema(&e->e_work);
        mutex_lock(&uecm_lock);
        if (e->e_registered && dlether_unregister(&e->e_dl) == 0)
                e->e_registered = 0;
        mutex_unlock(&uecm_lock);
        printf("%s: disconnected%s\n", e->e_dl.de_name,
            e->e_registered ? "; kept while it is open" : "");
}

/* "a1b2c3d4e5f6" as an address; 0, or -1. */
static int
uecm_hexaddr(const char *s, uint8_t *addr)
{
        for (int i = 0; i < 2 * ETHER_ADDRLEN; i++) {
                int c = s[i], v;

                if (c >= '0' && c <= '9')
                        v = c - '0';
                else if (c >= 'a' && c <= 'f')
                        v = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F')
                        v = c - 'A' + 10;
                else
                        return -1;
                if ((i & 1) == 0)
                        addr[i / 2] = (uint8_t)(v << 4);
                else
                        addr[i / 2] |= (uint8_t)v;
        }
        return s[2 * ETHER_ADDRLEN] == '\0' ? 0 : -1;
}

/*
 * An ECM communications interface. Its data interface, which comes
 * after, is found from here and not taken when it is offered.
 */
int
uecm_probe(struct usb_dev *ud, const uint8_t *id, size_t len)
{
        int data = -1, macstr = -1, unit = -1, fresh = 0;
        uint8_t inep = 0, outep = 0, intrep = 0, intrival = 0;
        uint16_t inmps = 0, outmps = 0, intrmps = 0;
        uint8_t addr[ETHER_ADDRLEN];
        const uint8_t *alt = NULL;
        struct usb_bulk *in, *out;
        char str[32];
        struct uecm *e;

        if (id[UID_CLASS] != UICLASS_CDC ||
            id[UID_SUBCLASS] != UISUBCLASS_ECM || id[UID_ALTSETTING] != 0)
                return -1;
        for (size_t off = id[0]; off + 3 <= len && id[off] >= 2;
            off += id[off]) {
                const uint8_t *d = id + off;

                if (d[1] == UDESC_INTERFACE)
                        break;
                if (d[1] == UDESC_CS_INTERFACE && d[2] == UCDC_UNION &&
                    d[0] >= 5 && off + 5 <= len)
                        data = d[4];
                else if (d[1] == UDESC_CS_INTERFACE && d[2] == UCDC_ETHERNET &&
                    d[0] >= 13 && off + 13 <= len)
                        macstr = d[3];
                else if (d[1] == UDESC_ENDPOINT && d[0] >= 7 &&
                    off + 7 <= len && (d[UED_ATTRIBUTES] & 3) == UE_INTERRUPT &&
                    (d[UED_ADDRESS] & UE_DIR_IN) != 0) {
                        intrep = d[UED_ADDRESS];
                        intrmps = (uint16_t)(d[UED_MAXPACKET] |
                            (d[UED_MAXPACKET + 1] & 0x07) << 8);
                        intrival = d[UED_INTERVAL];
                }
        }
        if (data < 0)
                data = id[UID_NUMBER] + 1;
        /* The data interface's setting with the bulk endpoints. */
        for (size_t off = id[0]; off + 9 <= len && id[off] >= 2 &&
            alt == NULL; off += id[off]) {
                const uint8_t *d = id + off;

                if (d[1] != UDESC_INTERFACE || d[0] < 9 ||
                    d[UID_NUMBER] != data || d[UID_CLASS] != UICLASS_CDC_DATA)
                        continue;
                inep = outep = 0;
                for (size_t o = off + d[0]; o + 2 <= len && id[o] >= 2;
                    o += id[o]) {
                        const uint8_t *p = id + o;

                        if (p[1] == UDESC_INTERFACE)
                                break;
                        if (p[1] != UDESC_ENDPOINT || p[0] < 7 ||
                            o + 7 > len || (p[UED_ATTRIBUTES] & 3) != UE_BULK)
                                continue;
                        if ((p[UED_ADDRESS] & UE_DIR_IN) != 0) {
                                inep = p[UED_ADDRESS];
                                inmps = (uint16_t)(p[UED_MAXPACKET] |
                                    (p[UED_MAXPACKET + 1] & 0x07) << 8);
                        } else {
                                outep = p[UED_ADDRESS];
                                outmps = (uint16_t)(p[UED_MAXPACKET] |
                                    (p[UED_MAXPACKET + 1] & 0x07) << 8);
                        }
                }
                if (inep != 0 && outep != 0)
                        alt = d;
        }
        if (alt == NULL || macstr <= 0 ||
            usb_string(ud, (uint8_t)macstr, str, sizeof(str)) < 0 ||
            uecm_hexaddr(str, addr) != 0) {
                printf("%s: CDC-ECM without %s\n", usb_name(ud),
                    alt == NULL ? "its data interface" : "an address");
                return 0;
        }
        if (usb_control(ud, UT_WRITE | UT_INTERFACE, UR_SET_INTERFACE,
            alt[UID_ALTSETTING], (uint16_t)data, NULL, 0) < 0 ||
            (in = usb_bulk_open(ud, inep, inmps, 0)) == NULL ||
            (out = usb_bulk_open(ud, outep, outmps, 0)) == NULL) {
                printf("%s: cannot start its data interface\n", usb_name(ud));
                return 0;
        }

        if (!uecm_ready) {
                mutex_init(&uecm_lock, "uecm");
                uecm_ready = 1;
        }
        mutex_lock(&uecm_lock);
        for (int i = 0; i < UECM_MAX; i++) {
                if (uecm_units[i] == NULL) {
                        if (unit < 0)
                                unit = i;
                } else if (uecm_units[i]->e_gone &&
                    uecm_units[i]->e_threads == 0) {
                        unit = i;
                        break;
                }
        }
        if (unit < 0) {
                mutex_unlock(&uecm_lock);
                printf("%s: no room for another interface\n", usb_name(ud));
                return 0;
        }
        if ((e = uecm_units[unit]) == NULL) {
                e = kmem_zalloc(sizeof(*e), KM_SLEEP);
                spinlock_init(&e->e_lock, "uecm");
                e->e_unit = unit;
                snprintf(e->e_dl.de_name, sizeof(e->e_dl.de_name), "uecm%d",
                    unit);
                e->e_dl.de_output = uecm_output;
                e->e_dl.de_promisc = uecm_promisc;
                e->e_dl.de_softc = e;
                uecm_units[unit] = e;
        }
        fresh = !e->e_registered;
        sema_init(&e->e_work, 0, "uecm");
        e->e_dev = ud;
        e->e_in = in;
        e->e_out = out;
        e->e_outmps = outmps;
        e->e_ctliface = id[UID_NUMBER];
        e->e_head = e->e_count = 0;
        e->e_filter = 0;
        e->e_link = -1;
        memcpy(e->e_dl.de_addr, addr, ETHER_ADDRLEN);
        e->e_threads = 2;
        e->e_gone = 0;
        if (fresh) {
                if (dlether_register(&e->e_dl, DEV_UECM_MAJOR,
                    (unsigned int)unit) != 0) {
                        e->e_gone = 1;
                        e->e_threads = 0;
                        mutex_unlock(&uecm_lock);
                        printf("%s: cannot register %s\n", usb_name(ud),
                            e->e_dl.de_name);
                        return 0;
                }
                e->e_registered = 1;
        }
        mutex_unlock(&uecm_lock);

        uecm_set_filter(e);
        (void)usb_on_detach(ud, uecm_detach, e);
        if (intrep != 0)
                (void)usb_intr_open(ud, intrep, intrmps, intrival,
                    uecm_notify, e);
        if (kthread_create(uecm_rx_thread, e, PRI_KERNEL + 5,
            "uecmrx") == NULL)
                e->e_threads--;
        if (kthread_create(uecm_tx_thread, e, PRI_KERNEL + 5,
            "uecmtx") == NULL)
                e->e_threads--;
        printf("%s: CDC-ECM, %s, address %02x:%02x:%02x:%02x:%02x:%02x\n",
            e->e_dl.de_name, usb_name(ud), addr[0], addr[1], addr[2],
            addr[3], addr[4], addr[5]);
        return 0;
}
