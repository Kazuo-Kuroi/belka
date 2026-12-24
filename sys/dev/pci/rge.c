/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-23
 * SPDX-License-Identifier: MIT
 */

/*
 * Realtek's PCI Express gigabit Ethernet controllers of the RTL8168 and
 * RTL8111 family, from the 8168G on: the 8168G, 8168GU, 8168EP, 8168H,
 * 8168FP and 8411B, which are brought up alike. Each is /dev/rgeN, whose
 * streams are the shared Ethernet DLPI provider's (net/dlether.c).
 * Written from Realtek's register layout, with OpenBSD's re(4) and
 * rgephy(4) for the order these parts are brought up in.
 *
 * One receive and one transmit ring, RGE_NDESC descriptors each, every
 * descriptor with a 2048-byte buffer of its own, two to a page. A
 * received frame is copied out and its descriptor given back; a frame
 * to send is copied into the next free slot's buffer, and the device
 * told to look (TPPOLL). A frame larger than a buffer (which would come
 * in pieces) is dropped. The device pads short frames; the CRC it leaves
 * on received ones is taken off.
 *
 * The station address is the one the device loads into IDR at reset.
 * The PHY, inside the controller, is reached through PHYAR: woken, reset
 * and told to negotiate at attach. The link's state is read from
 * PHYSTATUS when the device says it changed.
 *
 * Interrupts are MSI where the system has it (the device told so in
 * CONFIG2), else INTx, perhaps shared. The handler (in the interrupt
 * thread) acknowledges the causes and wakes the device's kernel thread,
 * which drains the receive ring into dlether_input and notes link
 * changes. Transmitted slots are reclaimed as the next frames go out.
 * Group frames come by the 64-bit hash filter, every one while a stream
 * wants all groups; every unicast one too while a stream is promiscuous.
 *
 * With rge_report on the command line, attach prints the chip's
 * registers and the PHY's, and the device's counters and state are
 * printed every RGE_REPORT_TICKS for a while after: for bringing up a
 * part this driver has not met before.
 *
 * Locks: rg_intrlock (a spin lock) covers the causes waiting for the
 * thread; rg_txlock (a spin lock) the transmit ring and RCR, and may be
 * taken with dlether's de_lock held. Neither spin lock is held while
 * the other is taken, nor across dlether_input.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/dlether.h>
#include <sys/errno.h>
#include <sys/intr.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mkdev.h>
#include <sys/param.h>
#include <sys/spinlock.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <machine/atomic.h>
#include <machine/bootinfo.h>
#include <machine/param.h>
#include <machine/vmparam.h>

#include <vm/kva.h>
#include <vm/page.h>

#include "dev/pci/pcireg.h"
#include "dev/pci/pcivar.h"

#define RGE_VENDOR      0x10ec
#define RGE_DEV_8168    0x8168          /* RTL8111/8168/8211/8411 */
#define RGE_DEV_8161    0x8161          /* the same, another ID */

/* Registers, in memory BAR 2 (64-bit). */
#define RGE_IDR0        0x00            /* station address, 6 bytes */
#define RGE_IDR4        0x04
#define RGE_MAR0        0x08            /* the group hash, 8 bytes */
#define RGE_MAR4        0x0c
#define RGE_TNPDS_LO    0x20            /* transmit ring, 256-byte aligned */
#define RGE_TNPDS_HI    0x24
#define RGE_CR          0x37            /* command, 8 bits */
#define  RGE_CR_TE      0x04            /* transmitter on */
#define  RGE_CR_RE      0x08            /* receiver on */
#define  RGE_CR_RST     0x10            /* reset */
#define  RGE_CR_STOPREQ 0x80            /* stop, the queues drained */
#define RGE_TPPOLL      0x38            /* transmit poll, 8 bits */
#define  RGE_TPPOLL_NPQ 0x40            /* the normal queue has frames */
#define RGE_IMR         0x3c            /* interrupts on, 16 bits */
#define RGE_ISR         0x3e            /* their causes; write 1 to clear */
#define  RGE_INT_ROK    0x0001          /* received */
#define  RGE_INT_RER    0x0002          /* receive error */
#define  RGE_INT_TOK    0x0004          /* sent */
#define  RGE_INT_TER    0x0008          /* transmit error */
#define  RGE_INT_RDU    0x0010          /* no receive descriptor free */
#define  RGE_INT_LINK   0x0020          /* the link changed */
#define  RGE_INT_FOVW   0x0040          /* receive FIFO overflow */
#define  RGE_INT_SERR   0x8000          /* system (PCI) error */
#define  RGE_INTERRUPTS (RGE_INT_ROK | RGE_INT_RER | RGE_INT_TOK | \
                         RGE_INT_TER | RGE_INT_RDU | RGE_INT_LINK | \
                         RGE_INT_FOVW | RGE_INT_SERR)
#define RGE_TCR         0x40            /* transmit configuration */
#define  RGE_TCR_HWREV  0x7c800000      /* the chip's revision, read */
#define  RGE_TCR_QEMPTY 0x00000800      /* the transmit queue is empty */
#define  RGE_TCR_CONFIG (0x03000000 | 0x00000700) /* normal IFG, 2 KB DMA */
#define RGE_RCR         0x44            /* receive configuration */
#define  RGE_RCR_AAP    0x00000001      /* every unicast frame */
#define  RGE_RCR_APM    0x00000002      /* the station's */
#define  RGE_RCR_AM     0x00000004      /* groups, by the hash */
#define  RGE_RCR_AB     0x00000008      /* broadcasts */
#define  RGE_RCR_CONFIG (0x0000e000 | 0x00000700 | 0x00001800 | \
                         0x00000800)    /* no FIFO threshold, unlimited
                                           DMA, early-off (v2) */
#define RGE_MPC         0x4c            /* missed frames, 24 bits */
#define RGE_9346CR      0x50            /* configuration write enable */
#define  RGE_9346CR_OFF 0x00
#define  RGE_9346CR_CFG 0xc0            /* CONFIGn and IDR writable */
#define RGE_CONFIG1     0x52
#define  RGE_CONFIG1_DRVLOAD 0x20       /* a driver has it */
#define RGE_CONFIG2     0x53
#define  RGE_CONFIG2_MSI 0x20           /* interrupt by MSI */
#define RGE_PHYAR       0x60            /* the PHY's registers */
#define  RGE_PHYAR_DATA 0x0000ffff
#define  RGE_PHYAR_REG(r) ((uint32_t)(r) << 16)
#define  RGE_PHYAR_FLAG 0x80000000      /* write: set until done;
                                           read: set when done */
#define RGE_PHYSTATUS   0x6c            /* 8 bits */
#define  RGE_PHYS_FDX   0x01
#define  RGE_PHYS_LINK  0x02
#define  RGE_PHYS_10    0x04
#define  RGE_PHYS_100   0x08
#define  RGE_PHYS_1000  0x10
#define RGE_RMS         0xda            /* largest frame received, 16 bits */
#define RGE_CPCR        0xe0            /* C+ command, 16 bits */
#define  RGE_CPCR_TXENB 0x0001          /* descriptor-based transmit */
#define  RGE_CPCR_MRW   0x0008          /* PCI multiple read/write */
#define  RGE_CPCR_MACSTAT_DIS 0x0080    /* descriptor-based receive here */
#define RGE_RDSAR_LO    0xe4            /* receive ring, 256-byte aligned */
#define RGE_RDSAR_HI    0xe8
#define RGE_ETTHR       0xec            /* early transmit threshold */
#define RGE_MISC        0xf0
#define  RGE_MISC_RXDV_GATED 0x00080000 /* receive held back: cleared */
#define RGE_REGSIZE     0x100

/* The chip's revisions this driver brings up, from TCR. */
#define RGE_HWREV_8168G  0x4c000000
#define RGE_HWREV_8168EP 0x50000000
#define RGE_HWREV_8168GU 0x50800000
#define RGE_HWREV_8168H  0x54000000
#define RGE_HWREV_8168FP 0x54800000
#define RGE_HWREV_8411B  0x5c800000

/* The PHY: MII's registers, at the PHY PHYAR reaches. */
#define RGE_MII_BMCR    0
#define  RGE_BMCR_RESET 0x8000
#define  RGE_BMCR_ANEN  0x1000
#define  RGE_BMCR_ANRESTART 0x0200
#define RGE_MII_BMSR    1
#define RGE_MII_PHYID1  2
#define RGE_MII_PHYID2  3
#define RGE_MII_ANAR    4
#define  RGE_ANAR_ALL   0x0de1          /* 10 and 100, half and full,
                                           pause both ways, 802.3 */
#define RGE_MII_GTCR    9
#define  RGE_GTCR_1000  0x0300          /* 1000BASE-T, half and full */
#define RGE_MII_PAGE    0x1f            /* the PHY's register page */
#define RGE_MII_WAKE    0x0e            /* written 0 to wake it */

/* The PCI Express capability's link control, and its power savings. */
#define RGE_PCIE_LCSR   0x10
#define  RGE_LCSR_ASPM  0x0003          /* L0s and L1 */
#define  RGE_LCSR_ECPM  0x0100          /* clock power management */

/* Descriptors: 16 bytes, little-endian, the same for both rings. */
struct rge_desc {
        uint32_t        rd_cmdstat;
        uint32_t        rd_vlan;
        uint32_t        rd_addrlo;
        uint32_t        rd_addrhi;
};
#define RGE_D_OWN       0x80000000      /* the device's */
#define RGE_D_EOR       0x40000000      /* the ring's last */
#define RGE_D_SOF       0x20000000      /* a frame's first */
#define RGE_D_EOF       0x10000000      /* and last */
#define RGE_RXD_ERRSUM  0x00100000      /* receive error */
#define RGE_RXD_LEN     0x00003fff      /* received, with the CRC */
#define RGE_TXD_LEN     0x0000ffff

#define RGE_NDESC       128             /* per ring: 2048 bytes of them */
#define RGE_BUFSZ       2048
#define RGE_PERPAGE     (PAGESIZE / RGE_BUFSZ)
#define RGE_CRCLEN      4
#define RGE_MAXUNITS    8
#define RGE_REPORTS     8
#define RGE_REPORT_TICKS (15 * HZ)

CTASSERT(sizeof(struct rge_desc) == 16);
CTASSERT(RGE_NDESC * sizeof(struct rge_desc) <= PAGESIZE);

static const struct {
        uint32_t        rv_hwrev;
        const char      *rv_name;
} rge_revs[] = {
        { RGE_HWREV_8168G, "RTL8168G/8111G" },
        { RGE_HWREV_8168EP, "RTL8168EP/8111EP" },
        { RGE_HWREV_8168GU, "RTL8168GU/8111GU" },
        { RGE_HWREV_8168H, "RTL8168H/8111H" },
        { RGE_HWREV_8168FP, "RTL8168FP/8111FP" },
        { RGE_HWREV_8411B, "RTL8411B" },
};

struct rge_softc {
        struct dlether  rg_dl;
        struct pci_dev  *rg_pd;
        volatile uint8_t *rg_regs;
        unsigned int    rg_unit;
        const char      *rg_chip;
        uint32_t        rg_hwrev;
        int             rg_msi;         /* else INTx */
        int             rg_link;        /* up, as last told */

        volatile struct rge_desc *rg_rxd, *rg_txd;
        uint8_t         *rg_rxbuf[RGE_NDESC];
        uint8_t         *rg_txbuf[RGE_NDESC];
        unsigned int    rg_rxnext;      /* the thread's */

        struct spinlock rg_txlock;
        unsigned int    rg_txnext;      /* next slot to fill */
        unsigned int    rg_txclean;     /* oldest slot not reclaimed */
        unsigned int    rg_txfree;
        uint32_t        rg_rcr;         /* RCR as last written */
        int             rg_promisc;

        struct spinlock rg_intrlock;
        struct sv       rg_sv;
        uint32_t        rg_causes;      /* from ISR, for the thread */
        int             rg_report_now;  /* one is due (rg_intrlock) */
        void            *rg_ih;
        int             rg_stopping;    /* detaching: the thread is to end */
        struct sema     rg_exited;      /* and has */

        volatile uint64_t rg_nintr;
        uint64_t        rg_missed;
        int             rg_reports;     /* left to print */
        toid_t          rg_report_to;
};

/* The units, by number: a unit's number is free again once it detaches. */
static struct rge_softc *rge_units[RGE_MAXUNITS];

static uint8_t
rge_r8(struct rge_softc *sc, unsigned int reg)
{
        return *(volatile uint8_t *)(sc->rg_regs + reg);
}

static uint16_t
rge_r16(struct rge_softc *sc, unsigned int reg)
{
        return *(volatile uint16_t *)(volatile void *)(sc->rg_regs + reg);
}

static uint32_t
rge_r32(struct rge_softc *sc, unsigned int reg)
{
        return *(volatile uint32_t *)(volatile void *)(sc->rg_regs + reg);
}

static void
rge_w8(struct rge_softc *sc, unsigned int reg, uint8_t v)
{
        *(volatile uint8_t *)(sc->rg_regs + reg) = v;
}

static void
rge_w16(struct rge_softc *sc, unsigned int reg, uint16_t v)
{
        *(volatile uint16_t *)(volatile void *)(sc->rg_regs + reg) = v;
}

static void
rge_w32(struct rge_softc *sc, unsigned int reg, uint32_t v)
{
        *(volatile uint32_t *)(volatile void *)(sc->rg_regs + reg) = v;
}

/* Wait about us microseconds, at attach (which cannot sleep). */
static void
rge_spin(uint64_t us)
{
        uint64_t end = gethrtime() + us * 1000;

        while (gethrtime() < end)
                continue;
}

/* --- The PHY. --- */

/* Read PHY register reg; 0, or -1 after the PHY does not answer. */
static int
rge_phy_read(struct rge_softc *sc, int reg, uint16_t *val)
{
        rge_w32(sc, RGE_PHYAR, RGE_PHYAR_REG(reg));
        for (int i = 0; i < 100; i++) {
                uint32_t v;

                rge_spin(25);
                v = rge_r32(sc, RGE_PHYAR);
                if ((v & RGE_PHYAR_FLAG) != 0) {
                        rge_spin(20);
                        *val = (uint16_t)(v & RGE_PHYAR_DATA);
                        return 0;
                }
        }
        return -1;
}

static int
rge_phy_write(struct rge_softc *sc, int reg, uint16_t val)
{
        rge_w32(sc, RGE_PHYAR, RGE_PHYAR_REG(reg) | val | RGE_PHYAR_FLAG);
        for (int i = 0; i < 100; i++) {
                rge_spin(25);
                if ((rge_r32(sc, RGE_PHYAR) & RGE_PHYAR_FLAG) == 0) {
                        rge_spin(20);
                        return 0;
                }
        }
        return -1;
}

/*
 * Wake the PHY (page 0, and its power-down register cleared), reset it,
 * and have it negotiate every speed it has. 0, or -1 if it does not
 * answer.
 */
static int
rge_phy_init(struct rge_softc *sc)
{
        uint16_t bmcr = RGE_BMCR_RESET;

        if (rge_phy_write(sc, RGE_MII_PAGE, 0) != 0 ||
            rge_phy_write(sc, RGE_MII_WAKE, 0) != 0 ||
            rge_phy_write(sc, RGE_MII_BMCR, RGE_BMCR_RESET) != 0)
                return -1;
        for (int i = 0; i < 100 && (bmcr & RGE_BMCR_RESET) != 0; i++) {
                rge_spin(1000);
                if (rge_phy_read(sc, RGE_MII_BMCR, &bmcr) != 0)
                        return -1;
        }
        if ((bmcr & RGE_BMCR_RESET) != 0)
                return -1;
        if (rge_phy_write(sc, RGE_MII_ANAR, RGE_ANAR_ALL) != 0 ||
            rge_phy_write(sc, RGE_MII_GTCR, RGE_GTCR_1000) != 0 ||
            rge_phy_write(sc, RGE_MII_BMCR, RGE_BMCR_ANEN |
            RGE_BMCR_ANRESTART) != 0)
                return -1;
        return 0;
}

/* --- Frames. --- */

static void
rge_txreclaim(struct rge_softc *sc)
{
        while (sc->rg_txfree < RGE_NDESC) {
                volatile struct rge_desc *td = &sc->rg_txd[sc->rg_txclean];

                if ((td->rd_cmdstat & RGE_D_OWN) != 0)
                        break;
                sc->rg_txclean = (sc->rg_txclean + 1) % RGE_NDESC;
                sc->rg_txfree++;
        }
}

static int
rge_output(struct dlether *de, const uint8_t *frame, size_t len)
{
        struct rge_softc *sc = de->de_softc;
        volatile struct rge_desc *td;
        unsigned int slot;
        uint32_t cmd;
        int s;

        if (len < ETHER_MINFRAME || len > ETHER_MAXFRAME)
                return -1;
        s = spin_lock(&sc->rg_txlock);
        if (sc->rg_txfree == 0)
                rge_txreclaim(sc);
        if (sc->rg_txfree == 0) {
                spin_unlock(&sc->rg_txlock, s);
                return -1;
        }
        slot = sc->rg_txnext;
        memcpy(sc->rg_txbuf[slot], frame, len);
        td = &sc->rg_txd[slot];
        cmd = RGE_D_OWN | RGE_D_SOF | RGE_D_EOF | (uint32_t)len;
        if (slot == RGE_NDESC - 1)
                cmd |= RGE_D_EOR;
        td->rd_vlan = 0;
        /* The buffer, then the descriptor's word that hands it over. */
        membar_producer();
        td->rd_cmdstat = cmd;
        sc->rg_txnext = (slot + 1) % RGE_NDESC;
        sc->rg_txfree--;
        membar_producer();
        rge_w8(sc, RGE_TPPOLL, RGE_TPPOLL_NPQ);
        if (sc->rg_txfree < RGE_NDESC / 4)
                rge_txreclaim(sc);
        spin_unlock(&sc->rg_txlock, s);
        return 0;
}

/* Give receive descriptor i back to the device. */
static void
rge_rxgive(struct rge_softc *sc, unsigned int i)
{
        volatile struct rge_desc *rd = &sc->rg_rxd[i];
        uint32_t cmd = RGE_D_OWN | RGE_BUFSZ;

        if (i == RGE_NDESC - 1)
                cmd |= RGE_D_EOR;
        rd->rd_vlan = 0;
        membar_producer();
        rd->rd_cmdstat = cmd;
}

static void
rge_rxdrain(struct rge_softc *sc)
{
        for (;;) {
                unsigned int i = sc->rg_rxnext;
                uint32_t st = sc->rg_rxd[i].rd_cmdstat;
                unsigned int len = st & RGE_RXD_LEN;

                if ((st & RGE_D_OWN) != 0)
                        break;
                /* The status before the frame the device wrote. */
                membar_consumer();
                if ((st & (RGE_D_SOF | RGE_D_EOF)) ==
                    (RGE_D_SOF | RGE_D_EOF) && (st & RGE_RXD_ERRSUM) == 0 &&
                    len > RGE_CRCLEN + ETHER_HDRLEN && len <= RGE_BUFSZ)
                        dlether_input(&sc->rg_dl, sc->rg_rxbuf[i],
                            len - RGE_CRCLEN);
                else
                        atomic_inc_64_nv(&sc->rg_dl.de_drops);
                rge_rxgive(sc, i);
                sc->rg_rxnext = (i + 1) % RGE_NDESC;
        }
}

/* --- Filters. --- */

/* The big-endian CRC-32 of an address, whose top 6 bits are its hash. */
static uint32_t
rge_crc32_be(const uint8_t *a)
{
        uint32_t crc = 0xffffffffu;

        for (int i = 0; i < ETHER_ADDRLEN; i++) {
                uint8_t b = a[i];

                for (int j = 0; j < 8; j++) {
                        uint32_t carry = ((crc >> 31) ^ b) & 1;

                        crc <<= 1;
                        b >>= 1;
                        if (carry)
                                crc ^= 0x04c11db7u;
                }
        }
        return crc;
}

static uint32_t
rge_swap32(uint32_t v)
{
        return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) |
            (v << 24);
}

/* With rg_txlock held: RCR, from the station's and the streams' wishes. */
static void
rge_setrcr(struct rge_softc *sc, uint32_t hash0, uint32_t hash1, int groups)
{
        uint32_t rcr = RGE_RCR_CONFIG | RGE_RCR_APM | RGE_RCR_AB;

        if (groups)
                rcr |= RGE_RCR_AM;
        if (sc->rg_promisc)
                rcr |= RGE_RCR_AAP;
        /* The PCI Express parts take the hash's two words swapped. */
        rge_w32(sc, RGE_MAR0, rge_swap32(hash1));
        rge_w32(sc, RGE_MAR4, rge_swap32(hash0));
        rge_w32(sc, RGE_RCR, rcr);
        sc->rg_rcr = rcr;
}

static void
rge_multi(struct dlether *de, const uint8_t (*list)[ETHER_ADDRLEN], int n,
    int all)
{
        struct rge_softc *sc = de->de_softc;
        uint32_t hash[2] = { 0, 0 };
        int s;

        if (all) {
                hash[0] = hash[1] = 0xffffffffu;
        } else {
                for (int i = 0; i < n; i++) {
                        unsigned int h = rge_crc32_be(list[i]) >> 26;

                        hash[h >> 5] |= 1u << (h & 31);
                }
        }
        s = spin_lock(&sc->rg_txlock);
        rge_setrcr(sc, hash[0], hash[1], all || n > 0);
        spin_unlock(&sc->rg_txlock, s);
}

static void
rge_promisc(struct dlether *de, int on)
{
        struct rge_softc *sc = de->de_softc;
        int s = spin_lock(&sc->rg_txlock);
        uint32_t rcr = sc->rg_rcr;

        sc->rg_promisc = on;
        if (on)
                rcr |= RGE_RCR_AAP;
        else
                rcr &= ~RGE_RCR_AAP;
        rge_w32(sc, RGE_RCR, rcr);
        sc->rg_rcr = rcr;
        spin_unlock(&sc->rg_txlock, s);
}

/* --- Interrupts, the link, reports. --- */

static int
rge_intr(void *arg)
{
        struct rge_softc *sc = arg;
        uint16_t isr = rge_r16(sc, RGE_ISR);
        int s;

        /* All ones: the device has gone (or is in reset). */
        if (isr == 0xffff || (isr & RGE_INTERRUPTS) == 0)
                return 0;
        rge_w16(sc, RGE_ISR, isr);
        (void)rge_r16(sc, RGE_ISR);     /* deassert a shared INTx now */
        atomic_inc_64_nv(&sc->rg_nintr);
        s = spin_lock(&sc->rg_intrlock);
        sc->rg_causes |= isr;
        sv_signal(&sc->rg_sv);
        spin_unlock(&sc->rg_intrlock, s);
        return 1;
}

static void
rge_linkcheck(struct rge_softc *sc)
{
        uint8_t st = rge_r8(sc, RGE_PHYSTATUS);
        int up = (st & RGE_PHYS_LINK) != 0;

        if (up == sc->rg_link)
                return;
        sc->rg_link = up;
        if (up)
                printf("%s: link up, %u Mb/s, %s duplex\n",
                    sc->rg_dl.de_name, (st & RGE_PHYS_1000) != 0 ? 1000u :
                    (st & RGE_PHYS_100) != 0 ? 100u : 10u,
                    (st & RGE_PHYS_FDX) != 0 ? "full" : "half");
        else
                printf("%s: link down\n", sc->rg_dl.de_name);
}

static void
rge_report_due(void *arg)
{
        struct rge_softc *sc = arg;
        int s = spin_lock(&sc->rg_intrlock);

        sc->rg_report_now = 1;
        sv_signal(&sc->rg_sv);
        spin_unlock(&sc->rg_intrlock, s);
}

static void
rge_report(struct rge_softc *sc)
{
        uint16_t bmsr = 0;

        sc->rg_missed += rge_r32(sc, RGE_MPC) & 0xffffff;
        rge_w32(sc, RGE_MPC, 0);
        (void)rge_phy_read(sc, RGE_MII_BMSR, &bmsr);
        printf("%s: up %ju, down %ju, drops %ju, missed %ju, interrupts "
            "%ju; CR %#x IMR %#x ISR %#x RCR %#x PHYSTATUS %#x BMSR %#x, "
            "rx next %u, tx free %u\n", sc->rg_dl.de_name,
            (uintmax_t)sc->rg_dl.de_ipackets,
            (uintmax_t)sc->rg_dl.de_opackets,
            (uintmax_t)sc->rg_dl.de_drops, (uintmax_t)sc->rg_missed,
            (uintmax_t)sc->rg_nintr, rge_r8(sc, RGE_CR),
            rge_r16(sc, RGE_IMR), rge_r16(sc, RGE_ISR), rge_r32(sc, RGE_RCR),
            rge_r8(sc, RGE_PHYSTATUS), bmsr, sc->rg_rxnext, sc->rg_txfree);
        if (--sc->rg_reports > 0)
                sc->rg_report_to = timeout(rge_report_due, sc,
                    RGE_REPORT_TICKS);
}

static void
rge_thread(void *arg)
{
        struct rge_softc *sc = arg;

        for (;;) {
                uint32_t causes;
                int report, s = spin_lock(&sc->rg_intrlock);

                while (sc->rg_causes == 0 && !sc->rg_report_now &&
                    !sc->rg_stopping) {
                        sv_wait(&sc->rg_sv, &sc->rg_intrlock, s);
                        s = spin_lock(&sc->rg_intrlock);
                }
                if (sc->rg_stopping) {
                        spin_unlock(&sc->rg_intrlock, s);
                        vsema(&sc->rg_exited);
                        kthread_exit();
                }
                causes = sc->rg_causes;
                sc->rg_causes = 0;
                report = sc->rg_report_now;
                sc->rg_report_now = 0;
                spin_unlock(&sc->rg_intrlock, s);

                if ((causes & RGE_INT_LINK) != 0)
                        rge_linkcheck(sc);
                if ((causes & (RGE_INT_RDU | RGE_INT_FOVW)) != 0)
                        atomic_inc_64_nv(&sc->rg_dl.de_drops);
                if ((causes & RGE_INT_SERR) != 0)
                        printf("%s: PCI system error\n", sc->rg_dl.de_name);
                if (report)
                        rge_report(sc);
                rge_rxdrain(sc);
                if ((causes & (RGE_INT_TOK | RGE_INT_TER)) != 0) {
                        s = spin_lock(&sc->rg_txlock);
                        rge_txreclaim(sc);
                        spin_unlock(&sc->rg_txlock, s);
                }
        }
}

/* --- Bringing it up and down. --- */

/* Reset; 0, or -1 if the device does not come out of it in 10 ms. */
static int
rge_reset(struct rge_softc *sc)
{
        rge_w8(sc, RGE_CR, RGE_CR_RST);
        for (int i = 0; i < 1000; i++) {
                rge_spin(10);
                if ((rge_r8(sc, RGE_CR) & RGE_CR_RST) == 0)
                        return 0;
        }
        return -1;
}

/*
 * Stop receiving and sending: accept nothing, ask the device to stop
 * once its transmit queue is empty, and mask and clear its interrupts.
 */
static void
rge_stop(struct rge_softc *sc)
{
        rge_w32(sc, RGE_RCR, rge_r32(sc, RGE_RCR) &
            ~(RGE_RCR_AAP | RGE_RCR_APM | RGE_RCR_AM | RGE_RCR_AB));
        rge_w8(sc, RGE_CR, RGE_CR_STOPREQ | RGE_CR_TE | RGE_CR_RE);
        for (int i = 0; i < 1000; i++) {
                if ((rge_r32(sc, RGE_TCR) & RGE_TCR_QEMPTY) != 0)
                        break;
                rge_spin(100);
        }
        rge_spin(1000);
        rge_w16(sc, RGE_IMR, 0);
        rge_w16(sc, RGE_ISR, 0xffff);
}

/* Allocate a page the device may read and write, and its address. */
static void *
rge_page(struct rge_softc *sc, paddr_t *pa)
{
        struct page *pg = page_alloc(0, PA_ZERO);
        void *va;

        if (pg == NULL)
                return NULL;
        va = page_to_kva(pg);
        *pa = kva_to_phys(va);
        if (pci_dma_load(sc->rg_pd, *pa, PAGESIZE) != 0) {
                page_free(pg, 0);
                return NULL;
        }
        return va;
}

static void
rge_free_page(struct rge_softc *sc, const void *va)
{
        paddr_t pa;

        if (va == NULL)
                return;
        pa = kva_to_phys(va);
        pci_dma_unload(sc->rg_pd, pa, PAGESIZE);
        page_free(pa_to_page(pa), 0);
}

static void
rge_free_rings(struct rge_softc *sc)
{
        rge_free_page(sc, (const void *)(uintptr_t)sc->rg_rxd);
        rge_free_page(sc, (const void *)(uintptr_t)sc->rg_txd);
        for (int i = 0; i < RGE_NDESC; i += RGE_PERPAGE) {
                rge_free_page(sc, sc->rg_rxbuf[i]);
                rge_free_page(sc, sc->rg_txbuf[i]);
        }
}

/* The rings and their buffers; 0, or -1 (what was had is freed). */
static int
rge_rings(struct rge_softc *sc, paddr_t *rxpa, paddr_t *txpa)
{
        paddr_t pa;

        sc->rg_rxd = rge_page(sc, rxpa);
        sc->rg_txd = rge_page(sc, txpa);
        if (sc->rg_rxd == NULL || sc->rg_txd == NULL)
                goto fail;
        for (int i = 0; i < RGE_NDESC; i += RGE_PERPAGE) {
                uint8_t *rx = rge_page(sc, &pa), *tx;

                if (rx == NULL)
                        goto fail;
                sc->rg_rxbuf[i] = rx;
                if ((tx = rge_page(sc, &pa)) == NULL)
                        goto fail;
                sc->rg_txbuf[i] = tx;
                for (unsigned int j = 1; j < RGE_PERPAGE; j++) {
                        sc->rg_rxbuf[i + j] = rx + j * RGE_BUFSZ;
                        sc->rg_txbuf[i + j] = tx + j * RGE_BUFSZ;
                }
        }
        for (int i = 0; i < RGE_NDESC; i++) {
                uint64_t rx = kva_to_phys(sc->rg_rxbuf[i]);
                uint64_t tx = kva_to_phys(sc->rg_txbuf[i]);

                sc->rg_rxd[i].rd_addrlo = (uint32_t)rx;
                sc->rg_rxd[i].rd_addrhi = (uint32_t)(rx >> 32);
                rge_rxgive(sc, i);
                sc->rg_txd[i].rd_addrlo = (uint32_t)tx;
                sc->rg_txd[i].rd_addrhi = (uint32_t)(tx >> 32);
                sc->rg_txd[i].rd_cmdstat = i == RGE_NDESC - 1 ?
                    RGE_D_EOR : 0;
        }
        sc->rg_txfree = RGE_NDESC;
        return 0;

fail:
        rge_free_rings(sc);
        return -1;
}

/* Write the station address back, as it was read at attach. */
static void
rge_setaddr(struct rge_softc *sc)
{
        const uint8_t *a = sc->rg_dl.de_addr;

        rge_w8(sc, RGE_9346CR, RGE_9346CR_CFG);
        rge_w32(sc, RGE_IDR4, (uint32_t)a[4] | (uint32_t)a[5] << 8);
        rge_w32(sc, RGE_IDR0, (uint32_t)a[0] | (uint32_t)a[1] << 8 |
            (uint32_t)a[2] << 16 | (uint32_t)a[3] << 24);
        rge_w8(sc, RGE_9346CR, RGE_9346CR_OFF);
}

/* Turn the PCI Express link's power savings off, as these parts want. */
static void
rge_noaspm(struct pci_dev *pd)
{
        int cap = pci_find_cap(pd, PCI_CAP_PCIE, 0);
        uint32_t lcsr;

        if (cap == 0)
                return;
        lcsr = pci_conf_read(pd, cap + RGE_PCIE_LCSR, 2);
        if ((lcsr & (RGE_LCSR_ASPM | RGE_LCSR_ECPM)) != 0)
                pci_conf_write(pd, cap + RGE_PCIE_LCSR, 2,
                    lcsr & ~(uint32_t)(RGE_LCSR_ASPM | RGE_LCSR_ECPM));
}

static int
rge_match(const struct pci_dev *pd)
{
        return pd->pd_vendor == RGE_VENDOR &&
            (pd->pd_device == RGE_DEV_8168 || pd->pd_device == RGE_DEV_8161);
}

static int
rge_attach(struct pci_dev *pd)
{
        struct rge_softc *sc;
        paddr_t rxpa, txpa;
        unsigned int unit;
        const char *name;
        uint8_t cfg2;
        void *ih;

        for (unit = 0; unit < RGE_MAXUNITS && rge_units[unit] != NULL; unit++)
                continue;
        if (unit == RGE_MAXUNITS) {
                printf("rge: too many devices\n");
                return -1;
        }
        if (pd->pd_bar[2].pb_addr == 0 || pd->pd_bar[2].pb_io) {
                printf("rge %u:%02u.%u: no registers\n", pd->pd_bus,
                    pd->pd_dev, pd->pd_fn);
                return -1;
        }
        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->rg_pd = pd;
        sc->rg_unit = unit;
        snprintf(sc->rg_dl.de_name, sizeof(sc->rg_dl.de_name), "rge%u", unit);
        name = sc->rg_dl.de_name;
        sc->rg_regs = pci_map_bar(pd, 2, 0, RGE_REGSIZE);
        if (sc->rg_regs == NULL) {
                printf("%s: cannot map its registers\n", name);
                kmem_free(sc, sizeof(*sc));
                return -1;
        }
        pci_enable(pd, 0);
        rge_noaspm(pd);

        sc->rg_hwrev = rge_r32(sc, RGE_TCR) & RGE_TCR_HWREV;
        for (size_t i = 0; i < sizeof(rge_revs) / sizeof(rge_revs[0]); i++)
                if (rge_revs[i].rv_hwrev == sc->rg_hwrev)
                        sc->rg_chip = rge_revs[i].rv_name;
        if (sc->rg_chip == NULL) {
                /* An older part, or one newer than this driver knows. */
                printf("%s: Realtek revision %#x, which rge does not drive\n",
                    name, sc->rg_hwrev >> 16);
                goto fail_regs;
        }
        rge_w16(sc, RGE_IMR, 0);
        if (rge_reset(sc) != 0) {
                printf("%s: does not come out of reset\n", name);
                goto fail_regs;
        }
        for (int i = 0; i < ETHER_ADDRLEN; i++)
                sc->rg_dl.de_addr[i] = rge_r8(sc, RGE_IDR0 + i);
        if ((sc->rg_dl.de_addr[0] & 1) != 0 ||
            (sc->rg_dl.de_addr[0] | sc->rg_dl.de_addr[1] |
            sc->rg_dl.de_addr[2] | sc->rg_dl.de_addr[3] |
            sc->rg_dl.de_addr[4] | sc->rg_dl.de_addr[5]) == 0) {
                printf("%s: no station address\n", name);
                goto fail_regs;
        }
        if (rge_rings(sc, &rxpa, &txpa) != 0) {
                printf("%s: cannot give its rings to the device\n", name);
                goto fail_regs;
        }

        spinlock_init(&sc->rg_txlock, "rgetx");
        spinlock_init(&sc->rg_intrlock, "rge");
        sv_init(&sc->rg_sv, "rge");
        sema_init(&sc->rg_exited, 0, "rgeexit");
        rge_w16(sc, RGE_ISR, 0xffff);
        if ((ih = pci_msi_establish(pd, 0, rge_intr, sc, name)) != NULL)
                sc->rg_msi = 1;
        else
                ih = pci_intx_establish(pd, 0, rge_intr, sc, name);
        if (ih == NULL) {
                printf("%s: cannot set up its interrupt\n", name);
                goto fail_rings;
        }
        sc->rg_ih = ih;
        /* The device is told which way it is to interrupt. */
        rge_w8(sc, RGE_9346CR, RGE_9346CR_CFG);
        cfg2 = rge_r8(sc, RGE_CONFIG2);
        rge_w8(sc, RGE_CONFIG2, sc->rg_msi ? cfg2 | RGE_CONFIG2_MSI :
            cfg2 & ~RGE_CONFIG2_MSI);
        rge_w8(sc, RGE_9346CR, RGE_9346CR_OFF);

        if (boot_option("rge_report")) {
                uint16_t id1 = 0, id2 = 0, bmsr = 0;

                (void)rge_phy_read(sc, RGE_MII_PHYID1, &id1);
                (void)rge_phy_read(sc, RGE_MII_PHYID2, &id2);
                (void)rge_phy_read(sc, RGE_MII_BMSR, &bmsr);
                printf("%s: TCR %#x CONFIG1 %#x CONFIG2 %#x MISC %#x "
                    "PHYSTATUS %#x, PHY %04x:%04x BMSR %#x\n", name,
                    rge_r32(sc, RGE_TCR), rge_r8(sc, RGE_CONFIG1),
                    rge_r8(sc, RGE_CONFIG2), rge_r32(sc, RGE_MISC),
                    rge_r8(sc, RGE_PHYSTATUS), id1, id2, bmsr);
        }
        if (rge_phy_init(sc) != 0)
                printf("%s: its PHY does not answer\n", name);

        /*
         * C+ mode first, before the rest: descriptor-based transmit and
         * receive (on these parts the latter is MACSTAT_DIS's).
         */
        rge_w16(sc, RGE_CPCR, RGE_CPCR_TXENB | RGE_CPCR_MRW |
            RGE_CPCR_MACSTAT_DIS);
        rge_setaddr(sc);
        rge_w32(sc, RGE_RDSAR_HI, (uint32_t)((uint64_t)rxpa >> 32));
        rge_w32(sc, RGE_RDSAR_LO, (uint32_t)rxpa);
        rge_w32(sc, RGE_TNPDS_HI, (uint32_t)((uint64_t)txpa >> 32));
        rge_w32(sc, RGE_TNPDS_LO, (uint32_t)txpa);
        /* Receive is held back until this is cleared. */
        rge_w32(sc, RGE_MISC, rge_r32(sc, RGE_MISC) & ~RGE_MISC_RXDV_GATED);
        rge_w32(sc, RGE_TCR, RGE_TCR_CONFIG);
        rge_w8(sc, RGE_ETTHR, 16);
        rge_w32(sc, RGE_RCR, RGE_RCR_CONFIG);
        rge_w8(sc, RGE_CR, RGE_CR_TE | RGE_CR_RE);
        /* Group frames only as streams ask for them (rge_multi). */
        rge_setrcr(sc, 0, 0, 0);
        rge_w32(sc, RGE_MPC, 0);
        rge_w16(sc, RGE_RMS, RGE_BUFSZ);
        rge_w8(sc, RGE_CONFIG1, rge_r8(sc, RGE_CONFIG1) | RGE_CONFIG1_DRVLOAD);

        sc->rg_dl.de_output = rge_output;
        sc->rg_dl.de_promisc = rge_promisc;
        sc->rg_dl.de_multi = rge_multi;
        sc->rg_dl.de_softc = sc;
        if (dlether_register(&sc->rg_dl, DEV_RGE_MAJOR, unit) != 0) {
                printf("%s: cannot register its interface\n", name);
                rge_stop(sc);
                intr_disestablish(ih);
                (void)rge_reset(sc);
                goto fail_rings;
        }
        pd->pd_softc = sc;
        rge_units[unit] = sc;
        (void)kthread_create(rge_thread, sc, PRI_KERNEL + 5, name);
        rge_w16(sc, RGE_ISR, 0xffff);
        rge_w16(sc, RGE_IMR, RGE_INTERRUPTS);
        printf("%s: Realtek %s, %s, address %02x:%02x:%02x:%02x:%02x:%02x\n",
            name, sc->rg_chip, sc->rg_msi ? "MSI" : "INTx",
            sc->rg_dl.de_addr[0], sc->rg_dl.de_addr[1],
            sc->rg_dl.de_addr[2], sc->rg_dl.de_addr[3],
            sc->rg_dl.de_addr[4], sc->rg_dl.de_addr[5]);
        rge_linkcheck(sc);
        if (boot_option("rge_report")) {
                sc->rg_reports = RGE_REPORTS;
                sc->rg_report_to = timeout(rge_report_due, sc,
                    RGE_REPORT_TICKS);
        }
        return 0;

fail_rings:
        rge_free_rings(sc);
fail_regs:
        kva_unmap_phys((void *)(uintptr_t)sc->rg_regs, RGE_REGSIZE);
        kmem_free(sc, sizeof(*sc));
        return -1;
}

static int rge_detach(struct pci_dev *);

const struct pci_driver rge_pci_driver = {
        "rge", rge_match, rge_attach, rge_detach
};

/*
 * Let the device go, for a user claim: EBUSY while a stream has its
 * interface. Otherwise the interface is taken away, the device stopped
 * and its interrupt let go, its thread ended, the device reset (no more
 * DMA), and its rings and buffers taken from it and freed.
 */
static int
rge_detach(struct pci_dev *pd)
{
        struct rge_softc *sc = pd->pd_softc;
        int error, s;

        if (sc == NULL)
                return EBUSY;
        if ((error = dlether_unregister(&sc->rg_dl)) != 0)
                return error;
        rge_stop(sc);
        intr_disestablish(sc->rg_ih);
        if (sc->rg_reports > 0) {
                sc->rg_reports = 0;
                (void)untimeout(sc->rg_report_to);
        }
        s = spin_lock(&sc->rg_intrlock);
        sc->rg_stopping = 1;
        sv_signal(&sc->rg_sv);
        spin_unlock(&sc->rg_intrlock, s);
        psema(&sc->rg_exited);
        rge_w8(sc, RGE_CONFIG1, rge_r8(sc, RGE_CONFIG1) &
            ~RGE_CONFIG1_DRVLOAD);
        (void)rge_reset(sc);
        rge_free_rings(sc);
        kva_unmap_phys((void *)(uintptr_t)sc->rg_regs, RGE_REGSIZE);
        rge_units[sc->rg_unit] = NULL;
        kmem_free(sc, sizeof(*sc));
        return 0;
}
