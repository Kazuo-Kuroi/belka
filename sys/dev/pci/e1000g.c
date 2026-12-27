/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-24
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel's gigabit Ethernet controllers of the e1000 family
 * (dev/pci/e1000reg.h): the PCI 82540EM (QEMU's "e1000") and 82545EM
 * (VMware's), the PCIe 82574 (QEMU's "e1000e"), and the I219, the LAN in
 * Intel's 100 and 200 series chipsets, whose PHY is a chip of its own on
 * MDIO shared with the chipset's management firmware (pch_reset); and
 * the 82575, 82576 (QEMU's "igb"), I350, I210 and I211, which have
 * queues of their own, of which queue 0 is used (e1k_qreg moves its
 * registers to where these parts have them), receiving into advanced
 * one-buffer descriptors (SRRCTL; e1k_rxdrain reads them) and sending
 * from legacy ones, each
 * queue started by its enable bit (RXDCTL, TXDCTL), on MSI or INTx with
 * the legacy causes; their internal PHY (at MDIO address 1) is told
 * to negotiate the link again, which it may not have finished.
 * Each device is /dev/e1000gN, whose streams are the shared Ethernet
 * DLPI provider's (net/dlether.c). Written from Intel's datasheets.
 *
 * One receive and one transmit ring of legacy descriptors, E1000_NDESC
 * each, every descriptor with a 2048-byte buffer of its own, two to a
 * page (so that no buffer crosses a page and each is physically one
 * piece). A received frame is copied out of its buffer, which goes
 * back on the ring; a frame to send is copied into the next free
 * slot's buffer. The device strips the CRC and pads short frames.
 *
 * Offloads (doc/design/decisions.md, "e1000g and igb offloads"): a TCP
 * checksum IP left partial is finished by the device, after a context
 * descriptor: the TCP/IP context and extended data descriptors, or on
 * igb the advanced ones (QEMU's e1000 and igb do not take the legacy
 * descriptor's CSS and CSO); a UDP one in the driver, since a zero sum
 * must go out as 0xffff. A TSO frame is copied into as many slots as it
 * takes, after its context; the I219 has no TSO here. A frame's slots are
 * reclaimed together once its last is done (e1k_txlast). Received TCP
 * and UDP checksums the device checked (RXCSUM) go up marked so. The
 * pieces of a segment IP cut (MSGO_MORE) are queued and told to the
 * device with one tail write, up to E1K_TXHOLD of them; the thread
 * tells it of any still held when it runs.
 *
 * Interrupts are MSI-X on the 82574, all causes on vector 0 (IVAR), MSI
 * on the I219, and INTx on the 8254x, routed by the ACPI _PRT
 * (pci_intx_establish), the line perhaps shared. The handler (in the
 * interrupt thread) takes the causes from ICR (a read clears them on the
 * 8254x; the 82574 under MSI-X has them written back) and wakes the
 * device's kernel thread (at most 20,000 times a second: ITR, EITR),
 * which drains the receive ring through dlether's receive coalescing
 * (back-to-back TCP segments up as one) and notes link changes.
 * Transmitted slots are reclaimed as the next frames go out.
 * Group frames come as streams enable them (the multicast table), and
 * all of them (MPE) while one is promiscuous for groups; every unicast
 * one too while a stream is promiscuous (UPE). A write that must take
 * effect at once (RCTL, RDT, the table) is followed by a read: QEMU's
 * e1000 batches most register writes.
 *
 * Locks: e1k_intrlock (a spin lock) covers the causes waiting for the
 * thread; e1k_txlock (a spin lock) the transmit ring and RCTL, and may
 * be taken with dlether's de_lock held. Neither spin lock is held while
 * the other is taken, nor across dlether_input.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/dlether.h>
#include <sys/dlpi.h>
#include <sys/errno.h>
#include <sys/intr.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mkdev.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/stream.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <machine/atomic.h>
#include <machine/bootinfo.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <net/net_profile.h>

#include <netinet/in.h>

#include <vm/kva.h>
#include <vm/page.h>

#include "dev/pci/e1000reg.h"
#include "dev/pci/pcivar.h"

#define E1000_NDESC     256             /* per ring: a page of them */
#define E1000_TSO_MAX   65535           /* bytes of IP datagram */
#define E1K_TXHOLD      64              /* frames held for MSGO_MORE */
#define E1000_BUFSZ     2048
#define E1000_MAXUNITS  8
#define E1000_REGSIZE   0x20000         /* BAR 0 */

/* The chips taken, and how they differ. */
struct e1k_chip {
        uint16_t        ec_device;
        const char      *ec_name;
        int             ec_flags;
};
#define E1K_ITR_US      50              /* interrupts at most 20000/s */
#define E1K_82574       0x1             /* MSI-X, IVAR, TXDCTL bit 22 */
#define E1K_PCH         0x2             /* I219: MDIO ownership, MSI */
#define E1K_IGB         0x4             /* 82575 on: queue enables, MSI */

static const struct e1k_chip e1k_chips[] = {
        { E1000_DEV_82540EM, "82540EM", 0 },
        { E1000_DEV_82540EM_LOM, "82540EM", 0 },
        { E1000_DEV_82545EM, "82545EM", 0 },
        { E1000_DEV_82574L, "82574L", E1K_82574 },
        { E1000_DEV_82574LA, "82574LA", E1K_82574 },
        { E1000_DEV_I219_LM, "I219-LM", E1K_PCH },
        { E1000_DEV_I219_V, "I219-V", E1K_PCH },
        { E1000_DEV_I219_LM2, "I219-LM", E1K_PCH },
        { E1000_DEV_I219_V2, "I219-V", E1K_PCH },
        { E1000_DEV_I219_LM3, "I219-LM", E1K_PCH },
        { E1000_DEV_I219_V3, "I219-V", E1K_PCH },
        { E1000_DEV_82575EB, "82575EB", E1K_IGB },
        { E1000_DEV_82575EB_FIBER, "82575EB", E1K_IGB },
        { E1000_DEV_82575GB_QUAD, "82575GB", E1K_IGB },
        { E1000_DEV_82576, "82576", E1K_IGB },
        { E1000_DEV_82576_FIBER, "82576", E1K_IGB },
        { E1000_DEV_82576_SERDES, "82576", E1K_IGB },
        { E1000_DEV_82576_QUAD, "82576", E1K_IGB },
        { E1000_DEV_82576_NS, "82576NS", E1K_IGB },
        { E1000_DEV_82576_ET2, "82576", E1K_IGB },
        { E1000_DEV_I350, "I350", E1K_IGB },
        { E1000_DEV_I350_FIBER, "I350", E1K_IGB },
        { E1000_DEV_I350_SERDES, "I350", E1K_IGB },
        { E1000_DEV_I350_SGMII, "I350", E1K_IGB },
        { E1000_DEV_I210, "I210", E1K_IGB },
        { E1000_DEV_I210_FIBER, "I210", E1K_IGB },
        { E1000_DEV_I210_SERDES, "I210", E1K_IGB },
        { E1000_DEV_I210_SGMII, "I210", E1K_IGB },
        { E1000_DEV_I211, "I211", E1K_IGB },
};

struct e1000g_softc {
        struct dlether  e1k_dl;
        struct pci_dev  *e1k_pd;
        const struct e1k_chip *e1k_chip;
        int             e1k_msix;       /* else INTx */
        int             e1k_msi;
        int             e1k_phy;        /* PCH: the PHY's MDIO address */
        volatile uint8_t *e1k_regs;
        unsigned int    e1k_unit;
        int             e1k_link;       /* up, as last seen */
        uint32_t        e1k_rxall;      /* e1000g_promisc: UPE and MPE kept on */

        volatile struct e1000_rxdesc *e1k_rxd;
        uint8_t         *e1k_rxbuf[E1000_NDESC];
        unsigned int    e1k_rxnext;     /* the next to complete */
        struct dlether_lro e1k_lro;     /* the thread's, as it drains */

        struct spinlock e1k_txlock;
        volatile struct e1000_txdesc *e1k_txd;
        uint8_t         *e1k_txbuf[E1000_NDESC];
        unsigned int    e1k_txnext;     /* the next to fill */
        unsigned int    e1k_txfree;     /* slots free */
        unsigned int    e1k_txclean;    /* the oldest not reclaimed */
        unsigned int    e1k_txheld;     /* queued, not yet told (MSGO_MORE) */
        uint16_t        e1k_txlast[E1000_NDESC];  /* a frame's last slot */

        struct spinlock e1k_intrlock;
        struct sv       e1k_sv;
        uint32_t        e1k_causes;     /* from ICR, for the thread */

        /* For a machine with no serial line: what the device has seen. */
        volatile uint64_t e1k_nintr;
        uint64_t        e1k_st[9];      /* E1000_TPT ... E1000_MPRC */
        int             e1k_reports;    /* left to print */
        int             e1k_report_now; /* one is due (e1k_intrlock) */
        toid_t          e1k_report_to;  /* the callout, while reports are left */
        void            *e1k_ih;        /* its interrupt */
        int             e1k_stopping;   /* detaching: the thread is to end */
        struct sema     e1k_exited;     /* and has */
        volatile uint32_t e1k_trace[2]; /* e1000g_report: frames to show */
};

#define E1K_REPORTS     6

/* igb's advanced receive descriptors take a legacy one's place. */
CTASSERT(sizeof(struct e1000_adv_rxdesc) == sizeof(struct e1000_rxdesc));
#define E1K_REPORT_TICKS (15 * HZ)

/* The units, by number: a unit's number is free again once it detaches. */
static struct e1000g_softc *e1000g_units[E1000_MAXUNITS];

static void e1k_report_due(void *);
static void pch_k1(struct e1000g_softc *, int, uint32_t);
static void pch_report(struct e1000g_softc *);

/*
 * The igb parts' queue 0 is at 0xc000 (receive) and 0xe000 (transmit),
 * its registers at the offsets the older parts' are at from 0x2800 and
 * 0x3800; the older addresses are not answered by every one of them.
 */
static uint32_t
e1k_qreg(const struct e1000g_softc *sc, uint32_t reg)
{
        if ((sc->e1k_chip->ec_flags & E1K_IGB) == 0)
                return reg;
        if (reg >= E1000_RDBAL && reg < E1000_RDBAL + 0x100)
                return reg - E1000_RDBAL + E1000_IGB_RXQ0;
        if (reg >= E1000_TDBAL && reg < E1000_TDBAL + 0x100)
                return reg - E1000_TDBAL + E1000_IGB_TXQ0;
        return reg;
}

static uint32_t
e1k_read(struct e1000g_softc *sc, uint32_t reg)
{
        reg = e1k_qreg(sc, reg);
        return *(volatile uint32_t *)(volatile void *)(sc->e1k_regs + reg);
}

static void
e1k_write(struct e1000g_softc *sc, uint32_t reg, uint32_t v)
{
        reg = e1k_qreg(sc, reg);
        *(volatile uint32_t *)(volatile void *)(sc->e1k_regs + reg) = v;
}

/* Wait about us microseconds, at boot (attach cannot sleep). */
static void
e1k_spin(uint64_t us)
{
        uint64_t end = gethrtime() + us * 1000;

        while (gethrtime() < end)
                continue;
}

#define E1000_PERPAGE   ((int)(PAGESIZE / E1000_BUFSZ))

/* E1000_NDESC buffers of E1000_BUFSZ, two to a page. */
static void
e1k_buffers(struct e1000g_softc *sc, uint8_t **bufs)
{
        for (int i = 0; i < E1000_NDESC; i += E1000_PERPAGE) {
                struct page *pg = page_alloc(0, PA_ZERO);
                uint8_t *va;

                if (pg == NULL)
                        panic("e1000g: out of memory");
                if (pci_dma_load(sc->e1k_pd, page_to_pa(pg), PAGESIZE) != 0)
                        panic("e1000g: cannot give buffers to the device");
                va = page_to_kva(pg);
                for (int j = 0; j < E1000_PERPAGE; j++)
                        bufs[i + j] = va + j * E1000_BUFSZ;
        }
}

/* One page of descriptors, its physical address in *pa. */
static void *
e1k_ring(struct e1000g_softc *sc, paddr_t *pa)
{
        struct page *pg = page_alloc(0, PA_ZERO);
        void *va;

        if (pg == NULL)
                panic("e1000g: out of memory");
        va = page_to_kva(pg);
        *pa = kva_to_phys(va);
        if (pci_dma_load(sc->e1k_pd, *pa, PAGESIZE) != 0)
                panic("e1000g: cannot give a ring to the device");
        return va;
}

/* Hand the queued frames to the device; e1k_txlock held. */
static void
e1k_txkick(struct e1000g_softc *sc)
{
        uint64_t start = NP_START(tx_submit);

        NP_INC(tx_kicks);
        sc->e1k_txheld = 0;
        e1k_write(sc, E1000_TDT, sc->e1k_txnext);
        NP_END(tx_submit, start);
}

/* Reclaim the transmit slots the device is done with; e1k_txlock held. */
static void
e1k_txreclaim(struct e1000g_softc *sc)
{
        /* A frame at a time: only its last slot is written back. */
        while (sc->e1k_txfree < E1000_NDESC) {
                unsigned int last = sc->e1k_txlast[sc->e1k_txclean];
                volatile struct e1000_txdesc *td = &sc->e1k_txd[last];

                if ((td->td_status & E1000_TXS_DD) == 0)
                        break;
                td->td_status = 0;
                sc->e1k_txfree += (last + E1000_NDESC - sc->e1k_txclean) %
                    E1000_NDESC + 1;
                sc->e1k_txclean = (last + 1) % E1000_NDESC;
        }
}

/*
 * With e1000g_report, the first frames each way: their destination,
 * source and type, to show whom the frames that come are addressed to.
 */
static void
e1k_trace(struct e1000g_softc *sc, int rx, const uint8_t *f, size_t len)
{
        uint32_t left = sc->e1k_trace[rx];

        if (left == 0 || len < 14 ||
            (int32_t)atomic_dec_32_nv(&sc->e1k_trace[rx]) < 0)
                return;
        printf("%s: %s %02x:%02x:%02x:%02x:%02x:%02x < "
            "%02x:%02x:%02x:%02x:%02x:%02x type %02x%02x, %zu bytes\n",
            sc->e1k_dl.de_name, rx ? "in " : "out", f[0], f[1], f[2], f[3],
            f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13],
            len);
}

/* A frame out, into the next slot; -1 if the ring is full. */
static int
e1k_output(struct dlether *de, const uint8_t *frame, size_t len)
{
        struct e1000g_softc *sc = de->de_softc;
        volatile struct e1000_txdesc *td;
        unsigned int slot;
        int s;

        if (len > E1000_BUFSZ)
                return -1;
        e1k_trace(sc, 0, frame, len);
        s = spin_lock(&sc->e1k_txlock);
        if (sc->e1k_txfree == 0)
                e1k_txreclaim(sc);
        if (sc->e1k_txfree == 0) {
                spin_unlock(&sc->e1k_txlock, s);
                return -1;
        }
        slot = sc->e1k_txnext;
        memcpy(sc->e1k_txbuf[slot], frame, len);
        td = &sc->e1k_txd[slot];
        td->td_addr = kva_to_phys(sc->e1k_txbuf[slot]);
        td->td_len = (uint16_t)len;
        td->td_cso = 0;
        td->td_css = 0;
        td->td_special = 0;
        td->td_status = 0;
        td->td_cmd = E1000_TXC_EOP | E1000_TXC_IFCS | E1000_TXC_RS;
        sc->e1k_txlast[slot] = (uint16_t)slot;
        sc->e1k_txnext = (slot + 1) % E1000_NDESC;
        sc->e1k_txfree--;
        /* The descriptor before the tail that hands it over. */
        membar_producer();
        e1k_txkick(sc);
        if (sc->e1k_txfree < E1000_NDESC / 4)
                e1k_txreclaim(sc);
        spin_unlock(&sc->e1k_txlock, s);
        return 0;
}

/* What a datagram's first block says of its headers, for offloads. */
struct e1k_hdrs {
        size_t          eh_iphl;        /* IP header */
        size_t          eh_thl;         /* TCP header, or 0 */
        size_t          eh_l4len;       /* IP payload */
        uint8_t         eh_proto;
        int             eh_v6;
};

static int
e1k_parse(const mblk_t *mp, struct e1k_hdrs *h)
{
        const uint8_t *ip = mp->b_rptr;
        size_t have = MBLKL(mp);

        if (have < 20)
                return -1;
        h->eh_v6 = (ip[0] >> 4) == 6;
        h->eh_iphl = h->eh_v6 ? 40 : (size_t)(ip[0] & 0x0f) * 4;
        h->eh_proto = h->eh_v6 ? ip[6] : ip[9];
        h->eh_l4len = h->eh_v6 ? (size_t)(ip[4] << 8 | ip[5]) :
            (size_t)(ip[2] << 8 | ip[3]) - h->eh_iphl;
        h->eh_thl = 0;
        if (h->eh_iphl < 20 || have < h->eh_iphl + 8)
                return -1;
        if (h->eh_proto == IPPROTO_TCP) {
                if (have < h->eh_iphl + 20)
                        return -1;
                h->eh_thl = (size_t)(ip[h->eh_iphl + 12] >> 4) * 4;
                if (h->eh_thl < 20 || have < h->eh_iphl + h->eh_thl)
                        return -1;
        } else if (h->eh_proto != IPPROTO_UDP) {
                return -1;
        }
        return 0;
}

/* The one's complement sum of n bytes, folded, from sum. */
static uint32_t
e1k_sum(const uint8_t *p, size_t n, uint32_t sum)
{
        for (; n > 1; p += 2, n -= 2)
                sum += (uint32_t)(p[0] << 8 | p[1]);
        if (n != 0)
                sum += (uint32_t)p[0] << 8;
        while (sum >> 16 != 0)
                sum = (sum & 0xffff) + (sum >> 16);
        return sum;
}

/*
 * A frame out from a header and chain, len bytes padded: copied into
 * the next free slots, with what the datagram asks the device to do
 * (b_offload). -1 if the ring is too full, or the frame cannot be sent.
 */
static int
e1k_output_msg(struct dlether *de, const uint8_t *header, mblk_t **payload,
    size_t len)
{
        struct e1000g_softc *sc = de->de_softc;
        mblk_t *mp = *payload;
        int igb = (sc->e1k_chip->ec_flags & E1K_IGB) != 0;
        unsigned int off = mp->b_offload, need, slot, first, n, i;
        int tso = (off & MSGO_TSO) != 0, ck = (off & MSGO_CKPART) != 0, ctx;
        size_t dlen = msgdsize(mp), want = dlen < 128 ? dlen : 128;
        size_t hdrlen = 0, pos, left;
        struct e1k_hdrs h = { 0 };
        uint8_t *buf;
        int s;

        if (tso || ck) {
                if (MBLKL(mp) < want && !pullupmsg(mp, (ssize_t)want))
                        return -1;
                if (e1k_parse(mp, &h) != 0)
                        return -1;
                hdrlen = ETHER_HDRLEN + h.eh_iphl + h.eh_thl;
                if (tso && (h.eh_proto != IPPROTO_TCP || !ck ||
                    mp->b_mss == 0 || (de->de_offload & (h.eh_v6 ?
                    DL_OFFLOAD_TSO6 : DL_OFFLOAD_TSO4)) == 0))
                        return -1;
        }
        if (!tso && len > E1000_BUFSZ)
                return -1;
        /* A checksum or TSO: a context descriptor first. */
        ctx = tso || ck;
        need = (unsigned int)((len + E1000_BUFSZ - 1) / E1000_BUFSZ) +
            (ctx ? 1 : 0);
        e1k_trace(sc, 0, header, len);
        s = spin_lock(&sc->e1k_txlock);
        if (sc->e1k_txfree < need)
                e1k_txreclaim(sc);
        if (sc->e1k_txfree < need) {
                if (sc->e1k_txheld != 0)
                        e1k_txkick(sc);
                spin_unlock(&sc->e1k_txlock, s);
                return -1;
        }
        first = (sc->e1k_txnext + (ctx ? 1 : 0)) % E1000_NDESC;

        /* The frame, across the slots' buffers. */
        slot = first;
        buf = sc->e1k_txbuf[slot];
        memcpy(buf, header, ETHER_HDRLEN);
        pos = ETHER_HDRLEN;
        for (const mblk_t *bp = mp; bp != NULL; bp = bp->b_cont) {
                const uint8_t *src = bp->b_rptr;

                for (left = MBLKL(bp); left > 0; ) {
                        size_t chunk = E1000_BUFSZ - pos;

                        if (chunk == 0) {
                                slot = (slot + 1) % E1000_NDESC;
                                buf = sc->e1k_txbuf[slot];
                                pos = 0;
                                continue;
                        }
                        if (chunk > left)
                                chunk = left;
                        memcpy(buf + pos, src, chunk);
                        pos += chunk;
                        src += chunk;
                        left -= chunk;
                }
        }
        if (ETHER_HDRLEN + dlen < len)          /* padded, in one slot */
                memset(buf + pos, 0, len - ETHER_HDRLEN - dlen);

        buf = sc->e1k_txbuf[first];
        if (ck && !tso && h.eh_proto == IPPROTO_UDP) {
                /* UDP: finished here, a zero sum going out as 0xffff. */
                uint8_t *u = buf + ETHER_HDRLEN + h.eh_iphl;
                uint16_t sum = (uint16_t)~e1k_sum(u, h.eh_l4len, 0);

                if (sum == 0)
                        sum = 0xffff;
                u[6] = (uint8_t)(sum >> 8);
                u[7] = (uint8_t)sum;
                ck = 0;
        }
        if (tso) {
                /*
                 * The device wants the pseudo-header's sum without the
                 * length in the TCP checksum, and fills in each segment's
                 * IPv4 length, identifier and header checksum (zeroed).
                 */
                uint8_t *t = buf + ETHER_HDRLEN + h.eh_iphl;
                uint32_t sum = (uint32_t)(t[16] << 8 | t[17]) +
                    (~(uint32_t)h.eh_l4len & 0xffff);

                while (sum >> 16 != 0)
                        sum = (sum & 0xffff) + (sum >> 16);
                t[16] = (uint8_t)(sum >> 8);
                t[17] = (uint8_t)sum;
                if (!h.eh_v6)
                        buf[ETHER_HDRLEN + 10] = buf[ETHER_HDRLEN + 11] = 0;
        }

        n = need - (ctx ? 1 : 0);
        if (ctx) {
                volatile uint32_t *c = (volatile uint32_t *)(volatile void *)
                    &sc->e1k_txd[sc->e1k_txnext];
                size_t l4 = ETHER_HDRLEN + h.eh_iphl;

                if (igb) {
                        c[0] = E1000_ACTX_LENS(ETHER_HDRLEN, h.eh_iphl);
                        c[1] = 0;
                        c[2] = E1000_ACTX_CMD(!h.eh_v6, 1);
                        c[3] = tso ? E1000_ACTX_MSS(h.eh_thl, mp->b_mss) : 0;
                } else {
                        c[0] = h.eh_v6 || !tso ? 0 :
                            E1000_CTX_CSS(ETHER_HDRLEN, ETHER_HDRLEN + 10,
                            l4 - 1);
                        c[1] = E1000_CTX_CSS(l4, l4 + 16, 0);
                        c[2] = E1000_CTX_W2(tso ? len - hdrlen : 0,
                            E1000_TUCMD_TCP | (h.eh_v6 ? 0 : E1000_TUCMD_IP) |
                            (tso ? E1000_TUCMD_TSE : 0) | E1000_TUCMD_DEXT);
                        c[3] = tso ? E1000_CTX_W3(hdrlen, mp->b_mss) : 0;
                }
        }
        for (i = 0, slot = first; i < n; i++, slot = (slot + 1) % E1000_NDESC) {
                volatile struct e1000_txdesc *td = &sc->e1k_txd[slot];
                size_t dl = i + 1 < n ? E1000_BUFSZ :
                    len - (size_t)(n - 1) * E1000_BUFSZ;
                int last = i + 1 == n;

                td->td_addr = kva_to_phys(sc->e1k_txbuf[slot]);
                if (ctx) {
                        volatile uint32_t *w = (volatile uint32_t *)
                            (volatile void *)td;
                        uint32_t popts = E1000_POPTS_TXSM |
                            (tso && !h.eh_v6 ? E1000_POPTS_IXSM : 0);

                        if (igb) {
                                w[2] = E1000_ADATA_W2(dl, E1000_ADCMD_IFCS |
                                    (tso ? E1000_ADCMD_TSE : 0) | (last ?
                                    E1000_ADCMD_EOP | E1000_ADCMD_RS : 0));
                                w[3] = E1000_ADATA_W3(popts, tso ?
                                    len - hdrlen : len);
                        } else {
                                w[2] = E1000_DATA_W2(dl, E1000_DCMD_IFCS |
                                    (tso ? E1000_DCMD_TSE : 0) |
                                    E1000_DCMD_DEXT |
                                    (last ? E1000_DCMD_EOP | E1000_DCMD_RS :
                                    0));
                                w[3] = popts;
                        }
                } else {
                        td->td_len = (uint16_t)dl;
                        td->td_cso = 0;
                        td->td_css = 0;
                        td->td_special = 0;
                        td->td_status = 0;
                        td->td_cmd = E1000_TXC_EOP | E1000_TXC_IFCS |
                            E1000_TXC_RS;
                }
        }
        sc->e1k_txlast[sc->e1k_txnext] = (uint16_t)((first + n - 1) %
            E1000_NDESC);
        sc->e1k_txnext = (first + n) % E1000_NDESC;
        sc->e1k_txfree -= need;
        /*
         * The descriptors before the tail that hands them over. A frame
         * with more to follow waits for them, up to E1K_TXHOLD frames
         * and while the ring has room: each tail write costs a trip to
         * the device, which a virtual one serves on the spot.
         */
        membar_producer();
        if ((off & MSGO_MORE) == 0 || ++sc->e1k_txheld >= E1K_TXHOLD ||
            sc->e1k_txfree < E1000_NDESC / 4)
                e1k_txkick(sc);
        if (sc->e1k_txfree < E1000_NDESC / 4)
                e1k_txreclaim(sc);
        spin_unlock(&sc->e1k_txlock, s);
        return 0;
}

/*
 * The group frames to take (dlether, with de_lock held): those whose
 * address hashes into the multicast table, or all of them (MPE). The
 * hash is 12 bits of the address for the 128-register table, 10 for
 * the PCH parts' 32 (with the receive control's offset field 0).
 */
static void
e1k_multi(struct dlether *de, const uint8_t (*list)[ETHER_ADDRLEN], int n,
    int all)
{
        struct e1000g_softc *sc = de->de_softc;
        int pch = (sc->e1k_chip->ec_flags & E1K_PCH) != 0;
        unsigned int nmta = pch ? E1000_NMTA_PCH : E1000_NMTA;
        uint32_t mta[E1000_NMTA] = { 0 }, rctl;
        int s;

        for (int i = 0; i < n; i++) {
                unsigned int h = pch ?
                    ((list[i][4] >> 6) | ((unsigned int)list[i][5] << 2)) &
                    0x3ff :
                    ((list[i][4] >> 4) | ((unsigned int)list[i][5] << 4)) &
                    0xfff;

                mta[h >> 5] |= 1u << (h & 31);
        }
        s = spin_lock(&sc->e1k_txlock);
        for (unsigned int i = 0; i < nmta; i++)
                e1k_write(sc, E1000_MTA + 4 * i, mta[i]);
        /*
         * RCTL only if MPE changes: QEMU's e1000 holds received frames
         * back for a second after every write to it.
         */
        rctl = e1k_read(sc, E1000_RCTL);
        all = all || (sc->e1k_rxall & E1000_RCTL_MPE) != 0;
        if (((rctl & E1000_RCTL_MPE) != 0) != (all != 0))
                e1k_write(sc, E1000_RCTL, all ? rctl | E1000_RCTL_MPE :
                    rctl & ~E1000_RCTL_MPE);
        (void)e1k_read(sc, E1000_STATUS);       /* now, as for promisc */
        spin_unlock(&sc->e1k_txlock, s);
}

/* Every unicast frame, or only ours (dlether, with de_lock held). */
static void
e1k_promisc(struct dlether *de, int on)
{
        struct e1000g_softc *sc = de->de_softc;
        int s = spin_lock(&sc->e1k_txlock);
        uint32_t rctl = e1k_read(sc, E1000_RCTL);

        if (on || (sc->e1k_rxall & E1000_RCTL_UPE) != 0)
                rctl |= E1000_RCTL_UPE;
        else
                rctl &= ~E1000_RCTL_UPE;
        e1k_write(sc, E1000_RCTL, rctl);
        /*
         * Now: the write may be held back (posted by PCI, or batched by
         * QEMU's e1000 until it must answer an access) until a read.
         */
        (void)e1k_read(sc, E1000_STATUS);
        spin_unlock(&sc->e1k_txlock, s);
}

/* Received frames, to the streams; each buffer back on the ring. */
static void
e1k_rxdrain(struct e1000g_softc *sc)
{
        unsigned int last = E1000_NDESC;

        for (;;) {
                unsigned int i = sc->e1k_rxnext;
                volatile struct e1000_rxdesc *rd = &sc->e1k_rxd[i];
                unsigned int len, offload = 0;
                int good;

                if ((sc->e1k_chip->ec_flags & E1K_IGB) != 0) {
                        uint32_t se = E1000_ADV_STATERR(rd);

                        if ((se & E1000_ADV_DD) == 0)
                                break;
                        membar_consumer();
                        len = E1000_ADV_LEN(rd);
                        good = (se & E1000_ADV_EOP) != 0 &&
                            (se & E1000_ADV_RXE) == 0;
                        if ((se & (E1000_ADV_L4I | E1000_ADV_L4E)) ==
                            E1000_ADV_L4I)
                                offload = MSGO_CKVALID;
                } else {
                        uint8_t status = rd->rd_status;

                        if ((status & E1000_RXD_DD) == 0)
                                break;
                        /* The status before the rest the device wrote. */
                        membar_consumer();
                        len = rd->rd_len;
                        good = (status & E1000_RXD_EOP) != 0 &&
                            (rd->rd_errors & E1000_RXE_MASK) == 0;
                        if ((status & E1000_RXD_IXSM) == 0 &&
                            (status & (E1000_RXD_TCPCS |
                            E1000_RXD_UDPCS)) != 0 &&
                            (rd->rd_errors & E1000_RXE_TCPE) == 0)
                                offload = MSGO_CKVALID;
                }
                if (good && len <= E1000_BUFSZ) {
                        uint64_t start = NP_START(rx_dispatch);

                        NP_INC(rx_completions);
                        e1k_trace(sc, 1, sc->e1k_rxbuf[i], len);
                        dlether_lro_input(&sc->e1k_dl, &sc->e1k_lro,
                            sc->e1k_rxbuf[i], len, offload);
                        NP_END(rx_dispatch, start);
                } else
                        atomic_inc_64_nv(&sc->e1k_dl.de_drops);
                if ((sc->e1k_chip->ec_flags & E1K_IGB) != 0) {
                        volatile struct e1000_adv_rxdesc *ar =
                            (volatile struct e1000_adv_rxdesc *)rd;

                        ar->ar_addr = kva_to_phys(sc->e1k_rxbuf[i]);
                        ar->ar_hdr = 0;
                        ar->ar_hdrhi = 0;
                } else {
                        rd->rd_status = 0;
                        rd->rd_errors = 0;
                }
                last = i;
                sc->e1k_rxnext = (i + 1) % E1000_NDESC;
        }
        /* The buffers held, up; only then are they the device's again. */
        dlether_lro_flush(&sc->e1k_dl, &sc->e1k_lro);
        if (last != E1000_NDESC) {
                uint64_t start = NP_START(rx_refill);

                NP_INC(rx_kicks);
                membar_producer();
                e1k_write(sc, E1000_RDT, last);
                (void)e1k_read(sc, E1000_STATUS);       /* now, as above */
                NP_END(rx_refill, start);
        }
}

static void
e1k_linkcheck(struct e1000g_softc *sc)
{
        uint32_t st = e1k_read(sc, E1000_STATUS);
        int up = (st & E1000_STATUS_LU) != 0;
        static const unsigned int mbps[] = { 10, 100, 1000, 1000 };

        if (up == sc->e1k_link)
                return;
        sc->e1k_link = up;
        if ((sc->e1k_chip->ec_flags & E1K_PCH) != 0)
                pch_k1(sc, up, st);
        if (up)
                printf("%s: link up, %u Mb/s, %s duplex\n",
                    sc->e1k_dl.de_name, mbps[E1000_STATUS_SPEED(st)],
                    (st & E1000_STATUS_FD) != 0 ? "full" : "half");
        else
                printf("%s: link down\n", sc->e1k_dl.de_name);
        if (up && sc->e1k_reports == 0 && boot_option("e1000g_report")) {
                sc->e1k_reports = E1K_REPORTS;
                sc->e1k_report_to = timeout(e1k_report_due, sc,
                    E1K_REPORT_TICKS);
        }
}

/* MSI-X vector 0: the causes, to the thread. */
static int
e1k_intr(void *arg)
{
        struct e1000g_softc *sc = arg;
        uint32_t icr = e1k_read(sc, E1000_ICR);
        int s;

        if (icr == 0)
                return 0;
        atomic_inc_64_nv(&sc->e1k_nintr);
        NP_INC(rx_irqs);
        /* Read, ICR is cleared, but for MSI-X: write its bits back. */
        if (sc->e1k_msix)
                e1k_write(sc, E1000_ICR, icr);
        s = spin_lock(&sc->e1k_intrlock);
        sc->e1k_causes |= icr;
        sv_signal(&sc->e1k_sv);
        spin_unlock(&sc->e1k_intrlock, s);
        return 1;
}

static void
e1k_report_due(void *arg)
{
        struct e1000g_softc *sc = arg;
        int s = spin_lock(&sc->e1k_intrlock);

        sc->e1k_report_now = 1;
        sv_signal(&sc->e1k_sv);
        spin_unlock(&sc->e1k_intrlock, s);
}

/*
 * The device's counters and rings, on the console, every 15 seconds
 * for the first minute and a half after the link comes up, while a
 * lease is being asked for. Frames sent and none received, or received
 * and missed, say which half of the device to look at, on a machine
 * with no serial line. Only with "e1000g_report" on the command line.
 */
static void
e1k_report(struct e1000g_softc *sc)
{
        static const uint32_t regs[9] = { E1000_TPT, E1000_GPTC, E1000_TPR,
            E1000_GPRC, E1000_MPC, E1000_RXERRC, E1000_CRCERRS, E1000_BPRC,
            E1000_MPRC };
        uint64_t *st = sc->e1k_st;

        for (int i = 0; i < 9; i++)
                st[i] += e1k_read(sc, regs[i]);
        printf("%s: sent %ju (good %ju), received %ju (good %ju, missed "
            "%ju, errors %ju, CRC %ju, broadcast %ju, multicast %ju), up %ju, "
            "down %ju, interrupts %ju\n",
            sc->e1k_dl.de_name, (uintmax_t)st[0], (uintmax_t)st[1],
            (uintmax_t)st[2], (uintmax_t)st[3], (uintmax_t)st[4],
            (uintmax_t)st[5], (uintmax_t)st[6], (uintmax_t)st[7],
            (uintmax_t)st[8],
            (uintmax_t)sc->e1k_dl.de_ipackets,
            (uintmax_t)sc->e1k_dl.de_opackets, (uintmax_t)sc->e1k_nintr);
        printf("%s: TDH %u TDT %u RDH %u RDT %u, STATUS %#x CTRL %#x "
            "RCTL %#x TCTL %#x RAL0 %#x RAH0 %#x\n", sc->e1k_dl.de_name,
            e1k_read(sc, E1000_TDH), e1k_read(sc, E1000_TDT),
            e1k_read(sc, E1000_RDH), e1k_read(sc, E1000_RDT),
            e1k_read(sc, E1000_STATUS), e1k_read(sc, E1000_CTRL),
            e1k_read(sc, E1000_RCTL), e1k_read(sc, E1000_TCTL),
            e1k_read(sc, E1000_RAL0), e1k_read(sc, E1000_RAH0));
        if ((sc->e1k_chip->ec_flags & E1K_PCH) != 0)
                pch_report(sc);
        if (--sc->e1k_reports > 0)
                sc->e1k_report_to = timeout(e1k_report_due, sc,
                    E1K_REPORT_TICKS);
}

/* The device's kernel thread. */
static void
e1k_thread(void *arg)
{
        struct e1000g_softc *sc = arg;

        for (;;) {
                uint32_t causes;
                int report, s = spin_lock(&sc->e1k_intrlock);

                while (sc->e1k_causes == 0 && !sc->e1k_report_now &&
                    !sc->e1k_stopping) {
                        sv_wait(&sc->e1k_sv, &sc->e1k_intrlock, s);
                        s = spin_lock(&sc->e1k_intrlock);
                }
                if (sc->e1k_stopping) {
                        spin_unlock(&sc->e1k_intrlock, s);
                        vsema(&sc->e1k_exited);
                        kthread_exit();
                }
                causes = sc->e1k_causes;
                sc->e1k_causes = 0;
                report = sc->e1k_report_now;
                sc->e1k_report_now = 0;
                spin_unlock(&sc->e1k_intrlock, s);
                NP_INC(rx_worker_batches);

                if ((causes & E1000_INT_LSC) != 0)
                        e1k_linkcheck(sc);
                if (report)
                        e1k_report(sc);
                e1k_rxdrain(sc);
                s = spin_lock(&sc->e1k_txlock);
                /* Frames held for a follower that never came. */
                if (sc->e1k_txheld != 0)
                        e1k_txkick(sc);
                if ((causes & (E1000_INT_TXDW | E1000_INT_TXQ0)) != 0)
                        e1k_txreclaim(sc);
                spin_unlock(&sc->e1k_txlock, s);
        }
}

/* Reset, and wait for the device to load its NVM (the address). */
static int
e1k_reset(struct e1000g_softc *sc)
{
        e1k_write(sc, E1000_IMC, 0xffffffff);
        e1k_write(sc, E1000_RCTL, 0);
        e1k_write(sc, E1000_TCTL, 0);
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(10000);
        e1k_write(sc, E1000_CTRL, e1k_read(sc, E1000_CTRL) | E1000_CTRL_RST);
        e1k_spin(20000);
        for (int i = 0; i < 100; i++) {
                if ((e1k_read(sc, E1000_CTRL) & E1000_CTRL_RST) == 0) {
                        e1k_write(sc, E1000_IMC, 0xffffffff);
                        (void)e1k_read(sc, E1000_ICR);
                        return 0;
                }
                e1k_spin(1000);
        }
        return -1;
}

/* --- The I219 (PCH): its PHY, and bringing it up. --- */

/*
 * MDIO ownership, which the chipset's management firmware shares: wait
 * for it to be free, then claim it. 0, or -1 after a second.
 */
static int
pch_acquire(struct e1000g_softc *sc)
{
        for (int i = 0; i < 1000; i++) {
                uint32_t v = e1k_read(sc, E1000_EXTCNF_CTRL);

                if ((v & E1000_EXTCNF_SWFLAG) == 0) {
                        e1k_write(sc, E1000_EXTCNF_CTRL,
                            v | E1000_EXTCNF_SWFLAG);
                        for (int j = 0; j < 1000; j++) {
                                if ((e1k_read(sc, E1000_EXTCNF_CTRL) &
                                    E1000_EXTCNF_SWFLAG) != 0)
                                        return 0;
                                e1k_spin(1000);
                        }
                        return -1;
                }
                e1k_spin(1000);
        }
        return -1;
}

static void
pch_release(struct e1000g_softc *sc)
{
        e1k_write(sc, E1000_EXTCNF_CTRL, e1k_read(sc, E1000_EXTCNF_CTRL) &
            ~E1000_EXTCNF_SWFLAG);
}

/* PHY register reg of the PHY at phy: 0, or -1. MDIO is owned. */
static int
pch_mdic(struct e1000g_softc *sc, int phy, int reg, uint32_t op,
    uint16_t *val)
{
        uint32_t v;

        e1k_write(sc, E1000_MDIC, op | E1000_MDIC_PHY(phy) |
            E1000_MDIC_REG(reg) | (op == E1000_MDIC_OP_WRITE ?
            E1000_MDIC_DATA(*val) : 0));
        for (int i = 0; i < 2000; i++) {
                e1k_spin(50);
                v = e1k_read(sc, E1000_MDIC);
                if ((v & E1000_MDIC_READY) != 0) {
                        if ((v & E1000_MDIC_ERROR) != 0)
                                return -1;
                        if (op == E1000_MDIC_OP_READ)
                                *val = (uint16_t)v;
                        e1k_spin(100);  /* the PHY's rest between accesses */
                        return 0;
                }
        }
        return -1;
}

static int
pch_phy_read(struct e1000g_softc *sc, int reg, uint16_t *val)
{
        return pch_mdic(sc, sc->e1k_phy, reg, E1000_MDIC_OP_READ, val);
}

static int
pch_phy_write(struct e1000g_softc *sc, int reg, uint16_t val)
{
        return pch_mdic(sc, sc->e1k_phy, reg, E1000_MDIC_OP_WRITE, &val);
}

/* Register reg of a PHY page from 768 up: 0, or -1. MDIO is owned. */
static int
pch_phy_high(struct e1000g_softc *sc, int page, int reg, uint32_t op,
    uint16_t *val)
{
        uint16_t sel = (uint16_t)(page << PCH_PHY_PAGE_SHIFT);

        if (pch_mdic(sc, PCH_PHY_HIGH_ADDR, PCH_PHY_PAGE_SELECT,
            E1000_MDIC_OP_WRITE, &sel) != 0)
                return -1;
        return pch_mdic(sc, PCH_PHY_HIGH_ADDR, reg & 31, op, val);
}

/*
 * The PHY taken out of its ultra-low power mode and off SMBus, as the
 * driver must do when no management firmware does: firmware or a
 * previous system may leave the PHY forced to SMBus, where it answers
 * MDIO and keeps its link but passes no frames to the MAC. The MAC's
 * own SMBus setting alone does not bring it back. MDIO is owned.
 */
static void
pch_ulp_off(struct e1000g_softc *sc)
{
        const char *name = sc->e1k_dl.de_name;
        uint16_t smb, ulp, pm;

        if ((e1k_read(sc, E1000_FWSM) & E1000_FWSM_FW_VALID) != 0)
                return;
        if (pch_phy_high(sc, PCH_CV_SMB_CTRL_PAGE, PCH_CV_SMB_CTRL,
            E1000_MDIC_OP_READ, &smb) != 0 ||
            pch_phy_high(sc, PCH_ULP_CONFIG1_PAGE, PCH_ULP_CONFIG1,
            E1000_MDIC_OP_READ, &ulp) != 0) {
                printf("%s: cannot read the PHY's SMBus and ULP settings\n",
                    name);
                return;
        }
        smb &= (uint16_t)~PCH_CV_SMB_FORCE_SMBUS;
        (void)pch_phy_high(sc, PCH_CV_SMB_CTRL_PAGE, PCH_CV_SMB_CTRL,
            E1000_MDIC_OP_WRITE, &smb);
        e1k_write(sc, E1000_CTRL_EXT, e1k_read(sc, E1000_CTRL_EXT) &
            ~E1000_CTRL_EXT_FORCE_SMBUS);
        if (pch_phy_high(sc, PCH_PM_CTRL_PAGE, PCH_PM_CTRL,
            E1000_MDIC_OP_READ, &pm) == 0) {
                pm |= PCH_PM_CTRL_K1_ENABLE;
                (void)pch_phy_high(sc, PCH_PM_CTRL_PAGE, PCH_PM_CTRL,
                    E1000_MDIC_OP_WRITE, &pm);
        }
        ulp &= (uint16_t)~(PCH_ULP_IND | PCH_ULP_STICKY | PCH_ULP_INBAND_EXIT |
            PCH_ULP_WOL_HOST | PCH_ULP_RESET_TO_SMBUS | PCH_ULP_EN_LANPHYPC |
            PCH_ULP_DIS_CLR_STICKY | PCH_ULP_DIS_SMB_PERST);
        (void)pch_phy_high(sc, PCH_ULP_CONFIG1_PAGE, PCH_ULP_CONFIG1,
            E1000_MDIC_OP_WRITE, &ulp);
        ulp |= PCH_ULP_START;                   /* and applied */
        (void)pch_phy_high(sc, PCH_ULP_CONFIG1_PAGE, PCH_ULP_CONFIG1,
            E1000_MDIC_OP_WRITE, &ulp);
        e1k_write(sc, E1000_FEXTNVM7, e1k_read(sc, E1000_FEXTNVM7) &
            ~E1000_FEXTNVM7_DISABLE_SMB_PERST);
        (void)e1k_read(sc, E1000_STATUS);
}

/* A high-page PHY register's bits clr cleared and set set; was, as read. */
static int
pch_phy_rmw(struct e1000g_softc *sc, int page, int reg, uint16_t clr,
    uint16_t set, uint16_t *was)
{
        uint16_t v;

        if (pch_phy_high(sc, page, reg, E1000_MDIC_OP_READ, &v) != 0)
                return -1;
        if (was != NULL)
                *was = v;
        v = (uint16_t)((v & ~clr) | set);
        return pch_phy_high(sc, page, reg, E1000_MDIC_OP_WRITE, &v);
}

/*
 * The PHY's wake-up state undone. A system that shut down or slept with
 * wake-on-LAN, or firmware, can leave the PHY waking the host and
 * filtering for itself: answering MDIO, keeping its link, and passing
 * no frames on. So, as a driver must after a PHY reset and when coming
 * back from sleep: host wake-up off; with no management firmware, also
 * automatic LPI off, the SMBus release kept disabled, the multicast
 * table reset off, and the proxy control (page 800) cleared. MDIO is
 * owned.
 */
static void
pch_wakeup_off(struct e1000g_softc *sc)
{
        uint16_t found = 0xffff, lpi = 0xffff, mem = 0xffff, cgf = 0xffff;
        uint16_t gen, v;

        (void)pch_phy_rmw(sc, PCH_PORT_GEN_CFG_PAGE, PCH_PORT_GEN_CFG,
            PCH_WUC_HOST_WU, 0, &found);
        if ((e1k_read(sc, E1000_FWSM) & E1000_FWSM_FW_VALID) == 0) {
                (void)pch_phy_rmw(sc, PCH_LPI_GPIO_PAGE, PCH_LPI_GPIO,
                    PCH_LPI_GPIO_AUTO_EN, 0, &lpi);
                (void)pch_phy_rmw(sc, PCH_MEMPWR_PAGE, PCH_MEMPWR, 0,
                    PCH_MEMPWR_DIS_SMB_RELEASE, &mem);
                (void)pch_phy_rmw(sc, PCH_CGFREG_PAGE, PCH_CGFREG,
                    PCH_CGFREG_MTA_RESET, 0, &cgf);

                /*
                 * Page 800 is reached with its access enabled in the
                 * wake-up control, and each register through an address
                 * and a data register; the control is put back after.
                 */
                if (pch_phy_high(sc, PCH_PORT_GEN_CFG_PAGE, PCH_PORT_GEN_CFG,
                    E1000_MDIC_OP_READ, &gen) == 0) {
                        uint16_t on = (uint16_t)((gen | PCH_WUC_ENABLE) &
                            ~(PCH_WUC_HOST_WU | PCH_WUC_ME_WU));
                        uint16_t sel = (uint16_t)(PCH_WUC_PAGE <<
                            PCH_PHY_PAGE_SHIFT), reg = PCH_PROXY_CTRL;

                        v = 0;
                        if (pch_phy_high(sc, PCH_PORT_GEN_CFG_PAGE,
                            PCH_PORT_GEN_CFG, E1000_MDIC_OP_WRITE, &on) == 0 &&
                            pch_mdic(sc, PCH_PHY_HIGH_ADDR,
                            PCH_PHY_PAGE_SELECT, E1000_MDIC_OP_WRITE,
                            &sel) == 0 &&
                            pch_mdic(sc, PCH_PHY_HIGH_ADDR, PCH_WUC_ADDRESS,
                            E1000_MDIC_OP_WRITE, &reg) == 0)
                                (void)pch_mdic(sc, PCH_PHY_HIGH_ADDR,
                                    PCH_WUC_DATA, E1000_MDIC_OP_WRITE, &v);
                        (void)pch_phy_high(sc, PCH_PORT_GEN_CFG_PAGE,
                            PCH_PORT_GEN_CFG, E1000_MDIC_OP_WRITE, &gen);
                }
        }
        if (boot_option("e1000g_report"))
                printf("%s: PHY PORT_GEN_CFG %#x LPI_GPIO %#x MEMPWR %#x "
                    "CGFREG %#x as found\n", sc->e1k_dl.de_name, found, lpi,
                    mem, cgf);
}

/*
 * The 100 series PHY's settings for the link's speed, at each link up:
 * its PLL clock gate delay, and the gap its receive buffer keeps
 * between pointers (at least 0x18 at 1000 Mb/s). MDIO is owned.
 */
static void
pch_link_phy(struct e1000g_softc *sc, int gig)
{
        uint16_t v;

        (void)pch_phy_rmw(sc, PCH_PLL_GATE_PAGE, PCH_PLL_GATE,
            PCH_PLL_GATE_MASK, gig ? 0xfa : 0x3e8, NULL);
        if (!gig) {
                v = PCH_PTR_GAP_SLOW;
                (void)pch_phy_high(sc, PCH_PTR_GAP_PAGE, PCH_PTR_GAP,
                    E1000_MDIC_OP_WRITE, &v);
        } else if (pch_phy_high(sc, PCH_PTR_GAP_PAGE, PCH_PTR_GAP,
            E1000_MDIC_OP_READ, &v) == 0 &&
            ((v & PCH_PTR_GAP_MASK) >> PCH_PTR_GAP_SHIFT) < PCH_PTR_GAP_MIN) {
                v = (uint16_t)((v & ~PCH_PTR_GAP_MASK) |
                    PCH_PTR_GAP_MIN << PCH_PTR_GAP_SHIFT);
                (void)pch_phy_high(sc, PCH_PTR_GAP_PAGE, PCH_PTR_GAP,
                    E1000_MDIC_OP_WRITE, &v);
        }
}

/*
 * For e1000g_report: what the PHY negotiated (its control and status,
 * both sides' abilities, 1000BASE-T's), and the MAC registers that say
 * who owns the PHY and how the MAC reaches it.
 */
static void
pch_report(struct e1000g_softc *sc)
{
        static const int regs[] = { MII_BMCR, MII_BMSR, MII_ANAR, MII_ANLPAR,
            MII_GTCR, MII_GTSR };
        uint16_t v[sizeof(regs) / sizeof(regs[0])];
        uint16_t smb = 0xffff, ulp = 0xffff;
        uint16_t gen = 0xffff, gap = 0xffff, gate = 0xffff;
        int got = 0;
        uint32_t k1 = 0xffffffff;

        if (pch_acquire(sc) == 0) {
                for (got = 0; got < (int)(sizeof(regs) / sizeof(regs[0]));
                    got++)
                        if (pch_phy_read(sc, regs[got], &v[got]) != 0)
                                break;
                /* The MAC-PHY link's K1 setting, as pch_k1 reads it. */
                e1k_write(sc, E1000_KMRNCTRLSTA,
                    E1000_KMRN_OFFSET(E1000_KMRN_K1_CONFIG) | E1000_KMRN_REN);
                (void)e1k_read(sc, E1000_STATUS);
                e1k_spin(2);
                k1 = e1k_read(sc, E1000_KMRNCTRLSTA) & 0xffff;
                (void)pch_phy_high(sc, PCH_CV_SMB_CTRL_PAGE, PCH_CV_SMB_CTRL,
                    E1000_MDIC_OP_READ, &smb);
                (void)pch_phy_high(sc, PCH_ULP_CONFIG1_PAGE, PCH_ULP_CONFIG1,
                    E1000_MDIC_OP_READ, &ulp);
                (void)pch_phy_high(sc, PCH_PORT_GEN_CFG_PAGE, PCH_PORT_GEN_CFG,
                    E1000_MDIC_OP_READ, &gen);
                (void)pch_phy_high(sc, PCH_PTR_GAP_PAGE, PCH_PTR_GAP,
                    E1000_MDIC_OP_READ, &gap);
                (void)pch_phy_high(sc, PCH_PLL_GATE_PAGE, PCH_PLL_GATE,
                    E1000_MDIC_OP_READ, &gate);
                pch_release(sc);
        }
        if (got == (int)(sizeof(regs) / sizeof(regs[0])))
                printf("%s: PHY BMCR %#x BMSR %#x ANAR %#x ANLPAR %#x "
                    "GTCR %#x GTSR %#x\n", sc->e1k_dl.de_name, v[0], v[1],
                    v[2], v[3], v[4], v[5]);
        else
                printf("%s: PHY unreadable (%d registers read)\n",
                    sc->e1k_dl.de_name, got);
        printf("%s: CTRL_EXT %#x FWSM %#x EXTCNF_CTRL %#x FEXTNVM6 %#x "
            "K1_CONFIG %#x CV_SMB_CTRL %#x ULP_CONFIG1 %#x\n",
            sc->e1k_dl.de_name,
            e1k_read(sc, E1000_CTRL_EXT), e1k_read(sc, E1000_FWSM),
            e1k_read(sc, E1000_EXTCNF_CTRL), e1k_read(sc, E1000_FEXTNVM6),
            k1, smb, ulp);
        printf("%s: PHY PORT_GEN_CFG %#x PTR_GAP %#x PLL_GATE %#x\n",
            sc->e1k_dl.de_name, gen, gap, gate);
}

/*
 * Whether the PHY answers, at address 1 or 2 (boards differ); found,
 * e1k_phy says where. Its identifier into *id. MDIO is owned.
 */
static int
pch_phy_found(struct e1000g_softc *sc, uint32_t *id)
{
        for (int phy = 1; phy <= 2; phy++) {
                uint16_t hi, lo;

                if (pch_mdic(sc, phy, MII_PHYID1, E1000_MDIC_OP_READ,
                    &hi) == 0 && pch_mdic(sc, phy, MII_PHYID2,
                    E1000_MDIC_OP_READ, &lo) == 0 && hi != 0 &&
                    hi != 0xffff) {
                        sc->e1k_phy = phy;
                        *id = (uint32_t)hi << 16 | lo;
                        return 1;
                }
        }
        return 0;
}

/*
 * The PHY made to answer: the MAC's link to it taken off SMBus, and if
 * that is not enough, its power cycled through the LANPHYPC pin, which
 * also wakes it from its lowest power state. MDIO is owned.
 */
static int
pch_phy_wake(struct e1000g_softc *sc, uint32_t *id)
{
        uint32_t ctrl;

        if (pch_phy_found(sc, id))
                return 0;
        e1k_write(sc, E1000_CTRL_EXT, e1k_read(sc, E1000_CTRL_EXT) &
            ~E1000_CTRL_EXT_FORCE_SMBUS);
        e1k_spin(50000);
        if (pch_phy_found(sc, id))
                return 0;
        ctrl = e1k_read(sc, E1000_CTRL);
        e1k_write(sc, E1000_CTRL, (ctrl | E1000_CTRL_LANPHYPC_OVERRIDE) &
            ~E1000_CTRL_LANPHYPC_VALUE);
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(1000);
        e1k_write(sc, E1000_CTRL, ctrl & ~(E1000_CTRL_LANPHYPC_OVERRIDE |
            E1000_CTRL_LANPHYPC_VALUE));
        for (int i = 0; i < 20; i++) {
                if ((e1k_read(sc, E1000_CTRL_EXT) & E1000_CTRL_EXT_LPCD) != 0)
                        break;
                e1k_spin(1000);
        }
        e1k_spin(30000);
        return pch_phy_found(sc, id) ? 0 : -1;
}

/* The 100 series chipset's clock gating settings for its LAN. */
static void
pch_clocks(struct e1000g_softc *sc)
{
        e1k_write(sc, E1000_FEXTNVM7, e1k_read(sc, E1000_FEXTNVM7) |
            E1000_FEXTNVM7_SIDE_CLK_UNGATE);
        e1k_write(sc, E1000_FEXTNVM9, e1k_read(sc, E1000_FEXTNVM9) |
            E1000_FEXTNVM9_IOSFSB_CLKGATE_DIS |
            E1000_FEXTNVM9_IOSFSB_CLKREQ_DIS);
        e1k_write(sc, E1000_FEXTNVM11, e1k_read(sc, E1000_FEXTNVM11) |
            E1000_FEXTNVM11_DISABLE_MULR_FIX);
}

/*
 * At 1000 Mb/s, the MAC's link to the PHY may go into its low-power
 * state (K1) and stop the PLL's clock, and then nothing more arrives:
 * frames go out, none come in. So at each change of the link, the
 * clock is kept on at 1000 Mb/s (K1 off while it is set), and let go
 * otherwise.
 */
static void
pch_k1(struct e1000g_softc *sc, int up, uint32_t st)
{
        uint32_t fext = e1k_read(sc, E1000_FEXTNVM6), k1;

        if (!up || E1000_STATUS_SPEED(st) < 2) {
                e1k_write(sc, E1000_FEXTNVM6,
                    fext & ~E1000_FEXTNVM6_REQ_PLL_CLK);
                if (up && pch_acquire(sc) == 0) {
                        pch_link_phy(sc, 0);
                        pch_release(sc);
                }
                return;
        }
        if (pch_acquire(sc) != 0) {
                printf("%s: the firmware keeps the PHY; K1 left as it is\n",
                    sc->e1k_dl.de_name);
                return;
        }
        pch_link_phy(sc, 1);
        e1k_write(sc, E1000_KMRNCTRLSTA,
            E1000_KMRN_OFFSET(E1000_KMRN_K1_CONFIG) | E1000_KMRN_REN);
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(2);
        k1 = e1k_read(sc, E1000_KMRNCTRLSTA) & 0xffff;
        e1k_write(sc, E1000_KMRNCTRLSTA,
            E1000_KMRN_OFFSET(E1000_KMRN_K1_CONFIG) |
            (k1 & ~E1000_KMRN_K1_ENABLE));
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(10);
        e1k_write(sc, E1000_FEXTNVM6, fext | E1000_FEXTNVM6_REQ_PLL_CLK);
        e1k_write(sc, E1000_KMRNCTRLSTA,
            E1000_KMRN_OFFSET(E1000_KMRN_K1_CONFIG) | k1);
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(2);
        pch_release(sc);
}

/*
 * Rings the firmware left in use must be emptied before the device is
 * reset, or it can hang (the chipset says so in PCI configuration
 * space). The transmit ring gets one dummy frame, sent from a ring of
 * our own; the receive ring is enabled for a moment with its fetch
 * thresholds lowered.
 */
static void
pch_flush(struct e1000g_softc *sc)
{
        uint32_t st = pci_conf_read(sc->e1k_pd, E1000_PCI_DESC_STATUS, 4);
        volatile struct e1000_txdesc *td;
        uint8_t *buf;
        paddr_t pa;

        if ((st & E1000_DESC_FLUSH_REQUIRED) == 0)
                return;
        printf("%s: flushing the rings the firmware left\n",
            sc->e1k_dl.de_name);
        td = e1k_ring(sc, &pa);
        buf = page_to_kva(page_alloc(0, PA_ZERO | PA_DMA32));
        if (pci_dma_load(sc->e1k_pd, kva_to_phys(buf), PAGESIZE) != 0)
                panic("e1000g: cannot give the flush buffer to the device");
        td[0].td_addr = kva_to_phys(buf);
        td[0].td_len = 512;
        td[0].td_cmd = E1000_TXC_IFCS;
        e1k_write(sc, E1000_TDBAL, (uint32_t)pa);
        e1k_write(sc, E1000_TDBAH, (uint32_t)(pa >> 32));
        e1k_write(sc, E1000_TDLEN, E1000_NDESC * sizeof(*td));
        e1k_write(sc, E1000_TDH, 0);
        e1k_write(sc, E1000_TDT, 0);
        e1k_write(sc, E1000_TCTL, e1k_read(sc, E1000_TCTL) | E1000_TCTL_EN);
        e1k_write(sc, E1000_TDT, 1);
        e1k_spin(250);
        st = pci_conf_read(sc->e1k_pd, E1000_PCI_DESC_STATUS, 4);
        if ((st & E1000_DESC_FLUSH_REQUIRED) == 0)
                return;
        e1k_write(sc, E1000_RCTL, e1k_read(sc, E1000_RCTL) & ~E1000_RCTL_EN);
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(150);
        /* Prefetch 31, host 1, in descriptors, not cache lines. */
        e1k_write(sc, E1000_RXDCTL, (e1k_read(sc, E1000_RXDCTL) &
            0xffffc000u) | 0x1f | 1u << 8 | 1u << 24);
        e1k_write(sc, E1000_RCTL, e1k_read(sc, E1000_RCTL) | E1000_RCTL_EN);
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(150);
        e1k_write(sc, E1000_RCTL, e1k_read(sc, E1000_RCTL) & ~E1000_RCTL_EN);
}

/*
 * The I219 reset and brought up: its PHY woken, the MAC (and the PHY,
 * if the firmware allows) reset, the PHY woken again and set to
 * negotiate. Each step that fails is said, for whoever reads the
 * console of a machine Belka has not run on before. 0, or -1.
 */
static int
pch_reset(struct e1000g_softc *sc)
{
        const char *name = sc->e1k_dl.de_name;
        uint32_t fwsm = e1k_read(sc, E1000_FWSM), id = 0, ctrl;
        uint16_t bmcr;
        int done = 0;

        pch_clocks(sc);
        pch_flush(sc);
        if (pch_acquire(sc) != 0)
                printf("%s: the firmware keeps the PHY (FWSM %#x)\n", name,
                    fwsm);
        if (pch_phy_wake(sc, &id) != 0)
                printf("%s: the PHY does not answer before reset\n", name);
        pch_release(sc);

        e1k_write(sc, E1000_IMC, 0xffffffff);
        e1k_write(sc, E1000_RCTL, 0);
        e1k_write(sc, E1000_TCTL, E1000_TCTL_PSP);
        (void)e1k_read(sc, E1000_STATUS);
        e1k_spin(10000);
        (void)pch_acquire(sc);
        ctrl = e1k_read(sc, E1000_CTRL) | E1000_CTRL_RST;
        if ((fwsm & E1000_FWSM_RSPCIPHY) != 0)
                ctrl |= E1000_CTRL_PHY_RST;
        e1k_write(sc, E1000_CTRL, ctrl);
        e1k_spin(20000);
        for (int i = 0; i < 150; i++) {
                if ((e1k_read(sc, E1000_STATUS) &
                    E1000_STATUS_LAN_INIT_DONE) != 0) {
                        done = 1;
                        break;
                }
                e1k_spin(1000);
        }
        if (!done)
                printf("%s: no LAN_INIT_DONE after reset\n", name);
        e1k_write(sc, E1000_STATUS, e1k_read(sc, E1000_STATUS) &
            ~E1000_STATUS_LAN_INIT_DONE);
        e1k_spin(10000);
        e1k_write(sc, E1000_IMC, 0xffffffff);
        (void)e1k_read(sc, E1000_ICR);
        pch_clocks(sc);
        e1k_write(sc, E1000_CTRL_EXT, (e1k_read(sc, E1000_CTRL_EXT) &
            ~E1000_CTRL_EXT_FORCE_SMBUS) | E1000_CTRL_EXT_DRV_LOAD);

        /* The reset cleared MDIO ownership; claim it again for the PHY. */
        if (pch_acquire(sc) != 0)
                printf("%s: the firmware keeps the PHY after reset\n", name);
        if (pch_phy_wake(sc, &id) != 0) {
                printf("%s: the PHY does not answer (FWSM %#x, CTRL_EXT "
                    "%#x)\n", name, fwsm, e1k_read(sc, E1000_CTRL_EXT));
                pch_release(sc);
                return -1;
        }
        pch_ulp_off(sc);
        pch_wakeup_off(sc);
        if (pch_phy_read(sc, MII_BMCR, &bmcr) == 0)
                (void)pch_phy_write(sc, MII_BMCR, (uint16_t)((bmcr &
                    ~(MII_BMCR_PDOWN | MII_BMCR_ISOLATE)) |
                    MII_BMCR_ANENABLE | MII_BMCR_ANRESTART));
        pch_release(sc);
        printf("%s: PHY %08x at %d, management firmware %s\n", name, id,
            sc->e1k_phy, (fwsm & E1000_FWSM_FW_VALID) != 0 ? "present" :
            "absent");
        return 0;
}

/*
 * igb: have the internal PHY negotiate the link again, powered up and
 * not isolated. Out of reset it may not have finished doing so, and the
 * link then stays down.
 */
static void
e1k_igb_phy(struct e1000g_softc *sc)
{
        e1k_write(sc, E1000_MDIC, E1000_MDIC_REG(MII_BMCR) |
            E1000_MDIC_PHY(E1000_IGB_PHYADDR) | E1000_MDIC_OP_WRITE |
            E1000_MDIC_DATA(MII_BMCR_ANENABLE | MII_BMCR_ANRESTART));
        for (int i = 0; i < 100; i++) {
                uint32_t v = e1k_read(sc, E1000_MDIC);

                if ((v & E1000_MDIC_READY) != 0) {
                        if ((v & E1000_MDIC_ERROR) != 0)
                                break;
                        return;
                }
                e1k_spin(100);
        }
        printf("%s: its PHY does not answer\n", sc->e1k_dl.de_name);
}

/* igb: start a queue (RXDCTL or TXDCTL), and wait until it says so. */
static void
e1k_qenable(struct e1000g_softc *sc, uint32_t reg)
{
        e1k_write(sc, reg, e1k_read(sc, reg) | E1000_XDCTL_ENABLE);
        for (int i = 0; i < 100; i++) {
                if ((e1k_read(sc, reg) & E1000_XDCTL_ENABLE) != 0)
                        return;
                e1k_spin(100);
        }
        printf("%s: queue %s would not start\n", sc->e1k_dl.de_name,
            reg == E1000_RXDCTL ? "rx" : "tx");
}

static void
e1k_rxinit(struct e1000g_softc *sc)
{
        paddr_t pa;

        sc->e1k_rxd = e1k_ring(sc, &pa);
        e1k_buffers(sc, sc->e1k_rxbuf);
        for (int i = 0; i < E1000_NDESC; i++)
                sc->e1k_rxd[i].rd_addr = kva_to_phys(sc->e1k_rxbuf[i]);
        e1k_write(sc, E1000_RDBAL, (uint32_t)pa);
        e1k_write(sc, E1000_RDBAH, (uint32_t)(pa >> 32));
        e1k_write(sc, E1000_RDLEN,
            E1000_NDESC * sizeof(struct e1000_rxdesc));
        e1k_write(sc, E1000_RDH, 0);
        if ((sc->e1k_chip->ec_flags & E1K_IGB) != 0) {
                /* 2 KB buffers, advanced descriptors; the queue started. */
                e1k_write(sc, E1000_SRRCTL, E1000_SRRCTL_BSIZEPKT(2) |
                    E1000_SRRCTL_ADV1BUF);
                e1k_qenable(sc, E1000_RXDCTL);
        }
        /* Every descriptor but one: head == tail would mean none. */
        e1k_write(sc, E1000_RDT, E1000_NDESC - 1);
        if ((sc->e1k_chip->ec_flags & E1K_IGB) == 0) {
                e1k_write(sc, E1000_RDTR, 0);
                e1k_write(sc, E1000_RADV, 0);
        }
        /* TCP and UDP checksums checked, and said so. */
        e1k_write(sc, E1000_RXCSUM, E1000_RXCSUM_IPOFL | E1000_RXCSUM_TUOFL);
        /* Group frames only as streams ask for them (e1k_multi). */
        e1k_write(sc, E1000_RCTL, sc->e1k_rxall | E1000_RCTL_EN |
            E1000_RCTL_BAM | E1000_RCTL_BSIZE_2048 | E1000_RCTL_SECRC);
}

static void
e1k_txinit(struct e1000g_softc *sc)
{
        paddr_t pa;

        spinlock_init(&sc->e1k_txlock, "e1000gtx");
        sc->e1k_txd = e1k_ring(sc, &pa);
        e1k_buffers(sc, sc->e1k_txbuf);
        sc->e1k_txfree = E1000_NDESC;
        e1k_write(sc, E1000_TDBAL, (uint32_t)pa);
        e1k_write(sc, E1000_TDBAH, (uint32_t)(pa >> 32));
        e1k_write(sc, E1000_TDLEN,
            E1000_NDESC * sizeof(struct e1000_txdesc));
        e1k_write(sc, E1000_TDH, 0);
        e1k_write(sc, E1000_TDT, 0);
        if ((sc->e1k_chip->ec_flags & E1K_IGB) == 0)
                e1k_write(sc, E1000_TIDV, 0);
        if ((sc->e1k_chip->ec_flags & E1K_IGB) != 0) {
                e1k_write(sc, E1000_TIPG, E1000_TIPG_DEFAULT);
                e1k_qenable(sc, E1000_TXDCTL);
        } else if ((sc->e1k_chip->ec_flags & (E1K_82574 | E1K_PCH)) != 0) {
                e1k_write(sc, E1000_TXDCTL,
                    e1k_read(sc, E1000_TXDCTL) | E1000_TXDCTL_COUNT);
                e1k_write(sc, E1000_TIPG, E1000_TIPG_DEFAULT);
        } else {
                e1k_write(sc, E1000_TIPG, E1000_TIPG_8254X);
        }
        if ((sc->e1k_chip->ec_flags & E1K_PCH) != 0) {
                /*
                 * The settings the ICH and PCH want in their second
                 * queue and transmit arbitration, and two errata of the
                 * 100 series (Skylake), which can otherwise corrupt or
                 * hold back what the device moves.
                 */
                e1k_write(sc, E1000_TXDCTL1,
                    e1k_read(sc, E1000_TXDCTL1) | E1000_TXDCTL_COUNT);
                e1k_write(sc, E1000_TARC0, e1k_read(sc, E1000_TARC0) |
                    E1000_TARC0_PCH | E1000_TARC0_MULTIQ_3);
                e1k_write(sc, E1000_TARC1, e1k_read(sc, E1000_TARC1) |
                    E1000_TARC1_PCH);
                e1k_write(sc, E1000_IOSFPC, e1k_read(sc, E1000_IOSFPC) |
                    E1000_IOSFPC_RDMTS_HEX);
                e1k_write(sc, E1000_CTRL_EXT, e1k_read(sc, E1000_CTRL_EXT) |
                    E1000_CTRL_EXT_PCH_22);
        }
        e1k_write(sc, E1000_TCTL, E1000_TCTL_EN | E1000_TCTL_PSP |
            E1000_TCTL_CT(0x0f) | E1000_TCTL_COLD(0x3f));
}

static const struct e1k_chip *
e1k_chip(const struct pci_dev *pd)
{
        if (pd->pd_vendor != E1000_VENDOR_INTEL)
                return NULL;
        for (size_t i = 0; i < sizeof(e1k_chips) / sizeof(e1k_chips[0]); i++)
                if (e1k_chips[i].ec_device == pd->pd_device)
                        return &e1k_chips[i];
        return NULL;
}

static int
e1000g_match(const struct pci_dev *pd)
{
        return e1k_chip(pd) != NULL;
}

static int
e1000g_attach(struct pci_dev *pd)
{
        struct e1000g_softc *sc;
        uint32_t ral, rah;
        const char *name;
        void *ih;

        unsigned int unit;

        for (unit = 0; unit < E1000_MAXUNITS && e1000g_units[unit] != NULL;
            unit++)
                continue;
        if (unit == E1000_MAXUNITS) {
                printf("e1000g: too many devices\n");
                return -1;
        }
        if (pd->pd_bar[0].pb_addr == 0 || pd->pd_bar[0].pb_io) {
                printf("e1000g %u:%02u.%u: no registers\n",
                    pd->pd_bus, pd->pd_dev, pd->pd_fn);
                return -1;
        }
        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->e1k_pd = pd;
        sc->e1k_chip = e1k_chip(pd);
        sc->e1k_unit = unit;
        snprintf(sc->e1k_dl.de_name, sizeof(sc->e1k_dl.de_name), "e1000g%u",
            sc->e1k_unit);
        name = sc->e1k_dl.de_name;
        sc->e1k_regs = pci_map_bar(pd, 0, 0, E1000_REGSIZE);
        if (sc->e1k_regs == NULL) {
                printf("%s: cannot map its registers\n", name);
                kmem_free(sc, sizeof(*sc));
                return -1;
        }
        pci_enable(pd, 0);
        if ((sc->e1k_chip->ec_flags & E1K_PCH) != 0 ? pch_reset(sc) != 0 :
            e1k_reset(sc) != 0) {
                printf("%s: does not come out of reset\n", name);
                kmem_free(sc, sizeof(*sc));
                return -1;
        }

        /* The station address, as the device loaded it from its NVM. */
        ral = e1k_read(sc, E1000_RAL0);
        rah = e1k_read(sc, E1000_RAH0);
        /*
         * The I219's comes from the chipset's flash at reset, but its valid
         * bit may not; an address that is not all zeroes or a group's is
         * taken, and marked valid.
         */
        if ((rah & E1000_RAH_AV) == 0 &&
            (sc->e1k_chip->ec_flags & E1K_PCH) != 0 &&
            (ral != 0 || (rah & 0xffff) != 0) && (ral & 1) == 0) {
                rah |= E1000_RAH_AV;
                e1k_write(sc, E1000_RAH0, rah);
        }
        if ((rah & E1000_RAH_AV) == 0) {
                printf("%s: no station address\n", name);
                kmem_free(sc, sizeof(*sc));
                return -1;
        }
        if (boot_option("e1000g_report"))
                sc->e1k_trace[0] = sc->e1k_trace[1] = 12;
        /*
         * Written back whole: the address, valid, and RAH's other fields
         * (address select, pool) zero, so the filter matches it as the
         * destination of a frame and nothing else. The I219 receives no
         * unicast frame for its own address as it comes out of reset.
         */
        e1k_write(sc, E1000_RAL0, ral);
        e1k_write(sc, E1000_RAH0, (rah & 0xffff) | E1000_RAH_AV);
        (void)e1k_read(sc, E1000_STATUS);
        for (int i = 0; i < 4; i++)
                sc->e1k_dl.de_addr[i] = (uint8_t)(ral >> (8 * i));
        sc->e1k_dl.de_addr[4] = (uint8_t)rah;
        sc->e1k_dl.de_addr[5] = (uint8_t)(rah >> 8);
        sc->e1k_dl.de_output = e1k_output;
        sc->e1k_dl.de_output_msg = e1k_output_msg;
        /* TSO where it has been tried: not the I219, nor IPv6 on 8254x. */
        sc->e1k_dl.de_offload = DL_OFFLOAD_CSUM4 | DL_OFFLOAD_CSUM6;
        if ((sc->e1k_chip->ec_flags & E1K_PCH) == 0)
                sc->e1k_dl.de_offload |= DL_OFFLOAD_TSO4;
        if ((sc->e1k_chip->ec_flags & (E1K_82574 | E1K_IGB)) != 0)
                sc->e1k_dl.de_offload |= DL_OFFLOAD_TSO6;
        sc->e1k_dl.de_tso_max = E1000_TSO_MAX;
        sc->e1k_dl.de_promisc = e1k_promisc;
        sc->e1k_dl.de_multi = e1k_multi;
        sc->e1k_dl.de_softc = sc;
        for (int i = 0; i < ((sc->e1k_chip->ec_flags & E1K_PCH) != 0 ?
            E1000_NMTA_PCH : E1000_NMTA); i++)
                e1k_write(sc, E1000_MTA + 4 * i, 0);

        spinlock_init(&sc->e1k_intrlock, "e1000g");
        sv_init(&sc->e1k_sv, "e1000g");
        sema_init(&sc->e1k_exited, 0, "e1000gexit");
        /*
         * The 82574 by MSI-X, every cause on vector 0; the I219 and the
         * igb parts by MSI (their MSI-X has registers of its own); the
         * 8254x, or any without, by INTx.
         */
        if ((sc->e1k_chip->ec_flags & E1K_IGB) == 0 &&
            pci_msix_count(pd) > 0) {
                sc->e1k_msix = 1;
                ih = pci_msix_establish(pd, 0, 0, e1k_intr, sc, name);
        } else if ((sc->e1k_chip->ec_flags & (E1K_PCH | E1K_IGB)) != 0 &&
            (ih = pci_msi_establish(pd, 0, e1k_intr, sc, name)) != NULL) {
                sc->e1k_msi = 1;
        } else {
                ih = pci_intx_establish(pd, 0, e1k_intr, sc, name);
        }
        if (ih == NULL) {
                printf("%s: cannot set up its interrupt\n", name);
                kmem_free(sc, sizeof(*sc));
                return -1;
        }
        sc->e1k_ih = ih;
        if ((sc->e1k_chip->ec_flags & E1K_82574) != 0) {
                e1k_write(sc, E1000_IVAR, E1000_IVAR_RXQ0(0) |
                    E1000_IVAR_TXQ0(0) | E1000_IVAR_OTHER(0) |
                    E1000_IVAR_EVERYWB);
                e1k_write(sc, E1000_CTRL_EXT,
                    e1k_read(sc, E1000_CTRL_EXT) | E1000_CTRL_EXT_PBA);
        }

        /*
         * At most one interrupt in E1K_ITR_US: a burst of frames is
         * drained by one wakeup, not one each, and each interrupt's
         * register accesses are shared by the burst.
         */
        if ((sc->e1k_chip->ec_flags & E1K_IGB) != 0) {
                e1k_write(sc, E1000_EITR_IGB(0),
                    E1000_EITR_IGB_US(E1K_ITR_US));
        } else {
                e1k_write(sc, E1000_ITR, E1000_ITR_US(E1K_ITR_US));
                if ((sc->e1k_chip->ec_flags & E1K_82574) != 0)
                        e1k_write(sc, E1000_EITR_82574(0),
                            E1000_ITR_US(E1K_ITR_US));
        }

        /* For bring-up: rule out the address filters. */
        if (boot_option("e1000g_promisc"))
                sc->e1k_rxall = E1000_RCTL_UPE | E1000_RCTL_MPE;
        e1k_txinit(sc);
        e1k_rxinit(sc);
        e1k_write(sc, E1000_CTRL, (e1k_read(sc, E1000_CTRL) |
            E1000_CTRL_SLU | E1000_CTRL_ASDE) &
            ~(E1000_CTRL_FRCSPD | E1000_CTRL_FRCDPLX));
        if ((sc->e1k_chip->ec_flags & E1K_IGB) != 0)
                e1k_igb_phy(sc);

        if (dlether_register(&sc->e1k_dl, DEV_E1000G_MAJOR,
            sc->e1k_unit) != 0)
                return -1;
        pd->pd_softc = sc;
        e1000g_units[unit] = sc;
        (void)kthread_create(e1k_thread, sc, PRI_KERNEL + 5, name);
        e1k_write(sc, E1000_IMS, E1000_INT_TXDW | E1000_INT_LSC |
            E1000_INT_RXDMT0 | E1000_INT_RXO | E1000_INT_RXT0 |
            ((sc->e1k_chip->ec_flags & E1K_82574) != 0 ?
            E1000_INT_RXQ0 | E1000_INT_TXQ0 | E1000_INT_OTHER : 0));
        printf("%s: Intel %s, %s, address %02x:%02x:%02x:%02x:%02x:%02x\n",
            name, sc->e1k_chip->ec_name, sc->e1k_msix ? "MSI-X" :
            sc->e1k_msi ? "MSI" : "INTx",
            sc->e1k_dl.de_addr[0], sc->e1k_dl.de_addr[1],
            sc->e1k_dl.de_addr[2], sc->e1k_dl.de_addr[3],
            sc->e1k_dl.de_addr[4], sc->e1k_dl.de_addr[5]);
        e1k_linkcheck(sc);
        return 0;
}

static int e1000g_detach(struct pci_dev *);

const struct pci_driver e1000g_pci_driver = {
        "e1000g", e1000g_match, e1000g_attach, e1000g_detach
};

/* Free a ring or a set of buffers: unloaded from the IOMMU, then freed. */
static void
e1k_free_page(struct e1000g_softc *sc, const void *va)
{
        paddr_t pa = kva_to_phys(va);

        pci_dma_unload(sc->e1k_pd, pa, PAGESIZE);
        page_free(pa_to_page(pa), 0);
}

/*
 * Let the device go, for a user claim: EBUSY while a stream has its
 * interface (a plumbed IP among them). Otherwise its interface is taken
 * away, its interrupts masked and its receiver and transmitter stopped,
 * its interrupt let go, its thread stopped, the device reset (no more
 * DMA), and its rings and buffers taken from it and freed; its unit
 * number is free again.
 */
static int
e1000g_detach(struct pci_dev *pd)
{
        struct e1000g_softc *sc = pd->pd_softc;
        int error, s;

        if (sc == NULL)
                return EBUSY;
        if ((error = dlether_unregister(&sc->e1k_dl)) != 0)
                return error;
        e1k_write(sc, E1000_IMC, 0xffffffff);
        e1k_write(sc, E1000_RCTL, 0);
        e1k_write(sc, E1000_TCTL, 0);
        (void)e1k_read(sc, E1000_STATUS);
        intr_disestablish(sc->e1k_ih);
        if (sc->e1k_reports > 0) {
                sc->e1k_reports = 0;
                (void)untimeout(sc->e1k_report_to);
        }
        s = spin_lock(&sc->e1k_intrlock);
        sc->e1k_stopping = 1;
        sv_signal(&sc->e1k_sv);
        spin_unlock(&sc->e1k_intrlock, s);
        psema(&sc->e1k_exited);
        if ((sc->e1k_chip->ec_flags & E1K_PCH) != 0)
                (void)pch_reset(sc);
        else
                (void)e1k_reset(sc);
        e1k_free_page(sc, (const void *)(uintptr_t)sc->e1k_rxd);
        e1k_free_page(sc, (const void *)(uintptr_t)sc->e1k_txd);
        for (int i = 0; i < E1000_NDESC; i += E1000_PERPAGE) {
                e1k_free_page(sc, sc->e1k_rxbuf[i]);
                e1k_free_page(sc, sc->e1k_txbuf[i]);
        }
        kva_unmap_phys((void *)(uintptr_t)sc->e1k_regs, E1000_REGSIZE);
        e1000g_units[sc->e1k_unit] = NULL;
        kmem_free(sc, sizeof(*sc));
        return 0;
}
