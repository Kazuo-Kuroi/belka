/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-24
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel's gigabit Ethernet controllers of the e1000 family, as far as
 * e1000g.c uses them: register offsets in BAR 0, their bits, and the
 * legacy receive and transmit descriptors. Written from Intel's 8254x
 * and 82574 family datasheets, and the I219's with its chipsets'; the
 * names follow their register mnemonics.
 */

#ifndef _DEV_PCI_E1000REG_H_
#define _DEV_PCI_E1000REG_H_

#include <stdint.h>

#define E1000_VENDOR_INTEL      0x8086
#define E1000_DEV_82540EM       0x100e          /* QEMU's "e1000" */
#define E1000_DEV_82540EM_LOM   0x1015
#define E1000_DEV_82545EM       0x100f          /* VMware's */
#define E1000_DEV_82574L        0x10d3
#define E1000_DEV_82574LA       0x10f6
/* The I219, the LAN of Intel's 100 and 200 series chipsets (the PHY apart). */
#define E1000_DEV_I219_LM       0x156f
#define E1000_DEV_I219_V        0x1570
#define E1000_DEV_I219_LM2      0x15b7
#define E1000_DEV_I219_V2       0x15b8
#define E1000_DEV_I219_LM3      0x15d7
#define E1000_DEV_I219_V3       0x15d8
/* The 82575 and its successors (igb): queues of their own. */
#define E1000_DEV_82575EB       0x10a7
#define E1000_DEV_82575EB_FIBER 0x10a9
#define E1000_DEV_82575GB_QUAD  0x10d6
#define E1000_DEV_82576         0x10c9          /* QEMU's "igb" */
#define E1000_DEV_82576_FIBER   0x10e6
#define E1000_DEV_82576_SERDES  0x10e7
#define E1000_DEV_82576_QUAD    0x10e8
#define E1000_DEV_82576_NS      0x150a
#define E1000_DEV_82576_ET2     0x1526
#define E1000_DEV_I350          0x1521
#define E1000_DEV_I350_FIBER    0x1522
#define E1000_DEV_I350_SERDES   0x1523
#define E1000_DEV_I350_SGMII    0x1524
#define E1000_DEV_I210          0x1533
#define E1000_DEV_I210_FIBER    0x1536
#define E1000_DEV_I210_SERDES   0x1537
#define E1000_DEV_I210_SGMII    0x1538
#define E1000_DEV_I211          0x1539

/* General. */
#define E1000_CTRL              0x0000
#define  E1000_CTRL_FD          (1u << 0)       /* full duplex */
#define  E1000_CTRL_ASDE        (1u << 5)       /* speed from the link */
#define  E1000_CTRL_SLU         (1u << 6)       /* set link up */
#define  E1000_CTRL_FRCSPD      (1u << 11)      /* force speed */
#define  E1000_CTRL_FRCDPLX     (1u << 12)      /* force duplex */
#define  E1000_CTRL_LANPHYPC_OVERRIDE (1u << 16)  /* PCH: drive LANPHYPC */
#define  E1000_CTRL_LANPHYPC_VALUE (1u << 17)
#define  E1000_CTRL_RST         (1u << 26)      /* device reset */
#define  E1000_CTRL_PHY_RST     (1u << 31)      /* PHY reset too */
#define E1000_STATUS            0x0008
#define  E1000_STATUS_FD        (1u << 0)
#define  E1000_STATUS_LU        (1u << 1)       /* link up */
#define  E1000_STATUS_SPEED(s)  (((s) >> 6) & 3)        /* 10, 100, 1000 */
#define  E1000_STATUS_LAN_INIT_DONE (1u << 9)   /* PCH: after a reset */
#define E1000_CTRL_EXT          0x0018
#define  E1000_CTRL_EXT_LPCD    (1u << 2)       /* PCH: LANPHYPC cycle done */
#define  E1000_CTRL_EXT_FORCE_SMBUS (1u << 11)  /* PCH: PHY over SMBus */
#define  E1000_CTRL_EXT_PCH_22  (1u << 22)      /* PCH: set by drivers */
#define  E1000_CTRL_EXT_DRV_LOAD (1u << 28)     /* a driver has it */
#define  E1000_CTRL_EXT_PBA     (1u << 31)      /* MSI-X pending bits */

/* The PHY, through the MAC (MII management). */
#define E1000_MDIC              0x0020
#define  E1000_MDIC_DATA(d)     ((uint32_t)(d) & 0xffff)
#define  E1000_MDIC_REG(r)      ((uint32_t)(r) << 16)
#define  E1000_MDIC_PHY(p)      ((uint32_t)(p) << 21)
#define  E1000_MDIC_OP_WRITE    (1u << 26)
#define  E1000_MDIC_OP_READ     (2u << 26)
#define  E1000_MDIC_READY       (1u << 28)
#define  E1000_MDIC_ERROR       (1u << 30)

/* PCH (I219): ownership, firmware, and the 100 series' settings. */
#define E1000_FEXTNVM7          0x00e4
#define  E1000_FEXTNVM7_SIDE_CLK_UNGATE (1u << 2)
#define  E1000_FEXTNVM7_DISABLE_SMB_PERST (1u << 5)
#define E1000_FEXTNVM6          0x0010
#define  E1000_FEXTNVM6_REQ_PLL_CLK (1u << 8)  /* the PLL clock kept on */
#define E1000_KMRNCTRLSTA       0x0034          /* the MAC-PHY link's registers */
#define  E1000_KMRN_OFFSET(r)   (((uint32_t)(r) << 16) & 0x1f0000u)
#define  E1000_KMRN_REN         (1u << 21)      /* read */
#define E1000_KMRN_K1_CONFIG    0x7
#define  E1000_KMRN_K1_ENABLE   0x0002
#define E1000_EXTCNF_CTRL       0x0f00
#define  E1000_EXTCNF_SWFLAG    (1u << 5)       /* software owns MDIO */
#define E1000_FWSM              0x5b54
#define  E1000_FWSM_RSPCIPHY    (1u << 6)       /* the PHY may be reset */
#define  E1000_FWSM_FW_VALID    (1u << 15)      /* management firmware */
#define E1000_FEXTNVM9          0x5bb4
#define  E1000_FEXTNVM9_IOSFSB_CLKGATE_DIS (1u << 11)
#define  E1000_FEXTNVM9_IOSFSB_CLKREQ_DIS (1u << 12)
#define E1000_FEXTNVM11         0x5bbc
#define  E1000_FEXTNVM11_DISABLE_MULR_FIX (1u << 13)
#define E1000_PCI_DESC_STATUS   0xe4            /* PCI configuration space */
#define  E1000_DESC_FLUSH_REQUIRED (1u << 8)

/* MII registers (IEEE 802.3 clause 22). */
#define MII_BMCR                0
#define  MII_BMCR_ANRESTART     0x0200
#define  MII_BMCR_ISOLATE       0x0400
#define  MII_BMCR_PDOWN         0x0800
#define  MII_BMCR_ANENABLE      0x1000
#define MII_BMSR                1               /* status */
#define MII_PHYID1              2
#define MII_PHYID2              3
#define MII_ANAR                4               /* what we advertise */
#define MII_ANLPAR              5               /* what the partner does */
#define MII_GTCR                9               /* 1000BASE-T control */
#define MII_GTSR                10              /* 1000BASE-T status */

/*
 * The PCH PHYs' registers beyond the standard ones: page 768 and up
 * are at PHY address 1, the page selected by writing page << 5 to
 * register 31 there.
 */
#define PCH_PHY_HIGH_ADDR       1
#define PCH_PHY_PAGE_SELECT     31
#define PCH_PHY_PAGE_SHIFT      5
#define PCH_CV_SMB_CTRL_PAGE    769             /* the PHY's SMBus mode */
#define PCH_CV_SMB_CTRL         23
#define  PCH_CV_SMB_FORCE_SMBUS (1u << 0)
#define PCH_PM_CTRL_PAGE        770             /* its power management */
#define PCH_PM_CTRL             17
#define  PCH_PM_CTRL_K1_ENABLE  (1u << 14)
#define PCH_ULP_CONFIG1_PAGE    779             /* its ultra-low power mode */
#define PCH_ULP_CONFIG1         16
#define  PCH_ULP_START          (1u << 0)       /* apply the settings */
#define  PCH_ULP_IND            (1u << 2)
#define  PCH_ULP_STICKY         (1u << 4)
#define  PCH_ULP_INBAND_EXIT    (1u << 5)
#define  PCH_ULP_WOL_HOST       (1u << 6)
#define  PCH_ULP_RESET_TO_SMBUS (1u << 8)
#define  PCH_ULP_EN_LANPHYPC    (1u << 10)
#define  PCH_ULP_DIS_CLR_STICKY (1u << 11)
#define  PCH_ULP_DIS_SMB_PERST  (1u << 12)
#define PCH_PORT_GEN_CFG_PAGE   769             /* wake-up control */
#define PCH_PORT_GEN_CFG        17
#define  PCH_WUC_ENABLE         (1u << 2)       /* page 800 reachable */
#define  PCH_WUC_HOST_WU        (1u << 4)       /* the PHY wakes the host */
#define  PCH_WUC_ME_WU          (1u << 5)
#define PCH_LPI_GPIO_PAGE       772
#define PCH_LPI_GPIO            18
#define  PCH_LPI_GPIO_AUTO_EN   (1u << 11)
#define PCH_MEMPWR_PAGE         772
#define PCH_MEMPWR              26
#define  PCH_MEMPWR_DIS_SMB_RELEASE (1u << 4)
#define PCH_PLL_GATE_PAGE       772             /* the PLL clock gate delay */
#define PCH_PLL_GATE            28
#define  PCH_PLL_GATE_MASK      0x07ff
#define PCH_CGFREG_PAGE         772
#define PCH_CGFREG              29
#define  PCH_CGFREG_MTA_RESET   (1u << 1)
#define PCH_PTR_GAP_PAGE        776             /* 100 series: buffer gap */
#define PCH_PTR_GAP             20
#define  PCH_PTR_GAP_SHIFT      2
#define  PCH_PTR_GAP_MASK       (0x3ffu << 2)
#define  PCH_PTR_GAP_MIN        0x18
#define  PCH_PTR_GAP_SLOW       0xc023          /* at 10 and 100 Mb/s */
#define PCH_WUC_PAGE            800             /* the wake-up registers */
#define PCH_WUC_ADDRESS         0x11            /* through these two */
#define PCH_WUC_DATA            0x12
#define PCH_PROXY_CTRL          70

/* Interrupts. */
#define E1000_ICR               0x00c0          /* causes; write 1 to clear */
#define E1000_ICS               0x00c8
#define E1000_IMS               0x00d0          /* enable (set) */
#define E1000_IMC               0x00d8          /* disable (clear) */
#define E1000_IVAR              0x00e4          /* causes to MSI-X vectors */
/*
 * Interrupt throttling: the least time between interrupts. ITR (and
 * the 82574's EITR for each MSI-X vector) count 256 ns; the igb parts'
 * EITR counts microseconds in bits 14:2.
 */
#define E1000_ITR               0x00c4
#define E1000_EITR_82574(n)     (0x00e8 + 4 * (n))
#define E1000_EITR_IGB(n)       (0x1680 + 4 * (n))
#define  E1000_ITR_US(us)       ((uint32_t)((us) * 1000 / 256))
#define  E1000_EITR_IGB_US(us)  ((uint32_t)(us) << 2)
#define  E1000_INT_TXDW         (1u << 0)       /* transmit written back */
#define  E1000_INT_LSC          (1u << 2)       /* link status change */
#define  E1000_INT_RXDMT0       (1u << 4)       /* receive ring running low */
#define  E1000_INT_RXO          (1u << 6)       /* receive overrun */
#define  E1000_INT_RXT0         (1u << 7)       /* receive timer */
#define  E1000_INT_RXQ0         (1u << 20)      /* MSI-X: receive queue 0 */
#define  E1000_INT_TXQ0         (1u << 22)      /* MSI-X: transmit queue 0 */
#define  E1000_INT_OTHER        (1u << 24)      /* MSI-X: other causes */
/* IVAR: a 3-bit vector and a valid bit for each cause, and write-backs. */
#define  E1000_IVAR_RXQ0(v)     ((uint32_t)((v) | 8) << 0)
#define  E1000_IVAR_TXQ0(v)     ((uint32_t)((v) | 8) << 8)
#define  E1000_IVAR_OTHER(v)    ((uint32_t)((v) | 8) << 16)
#define  E1000_IVAR_EVERYWB     (1u << 31)

/* Receive. */
#define E1000_RCTL              0x0100
#define  E1000_RCTL_EN          (1u << 1)
#define  E1000_RCTL_UPE         (1u << 3)       /* unicast promiscuous */
#define  E1000_RCTL_MPE         (1u << 4)       /* multicast promiscuous */
#define  E1000_RCTL_BAM         (1u << 15)      /* accept broadcast */
#define  E1000_RCTL_BSIZE_2048  (0u << 16)
#define  E1000_RCTL_SECRC       (1u << 26)      /* strip the CRC */
#define E1000_RDBAL             0x2800
#define E1000_RDBAH             0x2804
#define E1000_RDLEN             0x2808          /* a multiple of 128 */
#define E1000_RDH               0x2810
#define E1000_RDT               0x2818
#define E1000_RDTR              0x2820          /* receive delay, 1.024 us */
#define E1000_RADV              0x282c          /* absolute delay */
#define E1000_RXDCTL            0x2828
#define  E1000_XDCTL_ENABLE     (1u << 25)      /* igb: the queue runs */
#define E1000_SRRCTL            0x280c          /* igb: queue 0's buffers */
#define E1000_IGB_RXQ0          0xc000          /* igb: receive queue 0 */
#define E1000_IGB_TXQ0          0xe000          /* igb: transmit queue 0 */
#define E1000_IGB_PHYADDR       1               /* igb: the internal PHY */
#define  E1000_SRRCTL_BSIZEPKT(kb) ((uint32_t)(kb) & 0x7f) /* in KB */
#define  E1000_SRRCTL_ADV1BUF   (1u << 25)      /* advanced, one buffer */

/* Transmit. */
#define E1000_TCTL              0x0400
#define  E1000_TCTL_EN          (1u << 1)
#define  E1000_TCTL_PSP         (1u << 3)       /* pad short packets */
#define  E1000_TCTL_CT(n)       ((uint32_t)(n) << 4)    /* collision threshold */
#define  E1000_TCTL_COLD(n)     ((uint32_t)(n) << 12)   /* collision distance */
#define E1000_TIPG              0x0410
#define  E1000_TIPG_DEFAULT     (8u | 8u << 10 | 6u << 20)
#define  E1000_TIPG_8254X       (10u | 8u << 10 | 6u << 20)     /* copper */
#define E1000_TDBAL             0x3800
#define E1000_TDBAH             0x3804
#define E1000_TDLEN             0x3808
#define E1000_TDH               0x3810
#define E1000_TDT               0x3818
#define E1000_TIDV              0x3820
#define E1000_TXDCTL            0x3828
#define  E1000_TXDCTL_COUNT     (1u << 22)      /* must be 1 on the 82574 */
#define E1000_TXDCTL1           0x3928
#define E1000_TARC0             0x3840          /* transmit arbitration */
#define E1000_TARC1             0x3940
#define  E1000_TARC0_PCH        (1u << 23 | 1u << 24 | 1u << 26 | 1u << 27)
#define  E1000_TARC0_MULTIQ_3   (3u << 28)      /* 100 series erratum */
#define  E1000_TARC1_PCH        (1u << 24 | 1u << 26 | 1u << 28 | 1u << 30)
#define E1000_IOSFPC            0x0f28          /* PCH: the IOSF bridge */
#define  E1000_IOSFPC_RDMTS_HEX (1u << 16)      /* 100 series erratum */

/* Statistics, cleared when read. */
#define E1000_CRCERRS           0x4000
#define E1000_RXERRC            0x400c
#define E1000_MPC               0x4010          /* missed, the FIFO full */
#define E1000_GPRC              0x4074          /* good received */
#define E1000_BPRC              0x4078          /* broadcasts received */
#define E1000_MPRC              0x407c          /* multicasts received */
#define E1000_GPTC              0x4080          /* good sent */
#define E1000_TPR               0x40d0          /* all received */
#define E1000_TPT               0x40d4          /* all sent */

/* Addresses. */
#define E1000_MTA               0x5200          /* multicast table, 128 */
#define E1000_NMTA              128
#define E1000_NMTA_PCH          32
#define E1000_RXCSUM            0x5000          /* receive checksums */
#define  E1000_RXCSUM_IPOFL     (1u << 8)       /* IPv4 header */
#define  E1000_RXCSUM_TUOFL     (1u << 9)       /* TCP and UDP */
#define E1000_RAL0              0x5400
#define E1000_RAH0              0x5404
#define  E1000_RAH_AV           (1u << 31)      /* address valid */

/* The legacy receive descriptor. */
struct e1000_rxdesc {
        uint64_t        rd_addr;
        uint16_t        rd_len;
        uint16_t        rd_csum;
        uint8_t         rd_status;
        uint8_t         rd_errors;
        uint16_t        rd_special;
};
#define E1000_RXD_DD            0x01            /* descriptor done */
#define E1000_RXD_EOP           0x02            /* end of packet */
#define E1000_RXD_IXSM          0x04            /* no checksum results */
#define E1000_RXD_UDPCS         0x10            /* UDP checksum checked */
#define E1000_RXD_TCPCS         0x20            /* TCP (or UDP) checked */
#define E1000_RXE_TCPE          0x20            /* and found wrong */
#define E1000_RXE_MASK          0x97            /* CE, SE, SEQ, CXE, RXE */

/* The legacy transmit descriptor. */
struct e1000_txdesc {
        uint64_t        td_addr;
        uint16_t        td_len;
        uint8_t         td_cso;
        uint8_t         td_cmd;
        uint8_t         td_status;
        uint8_t         td_css;
        uint16_t        td_special;
};
#define E1000_TXC_EOP           0x01            /* end of packet */
#define E1000_TXC_IFCS          0x02            /* insert the CRC */
#define E1000_TXC_IC            0x04            /* insert a checksum (CSS, CSO) */
#define E1000_TXC_RS            0x08            /* report status */
#define E1000_TXS_DD            0x01

/*
 * The 8254x, 82574 and I219's TCP/IP context descriptor and extended
 * data descriptor (for TSO), by 32-bit word: the context's checksum
 * starts, offsets and ends (IP in word 0, TCP or UDP in word 1), payload
 * length and command (word 2), header length and MSS (word 3); the data
 * descriptor's length, type and command (word 2) and options (word 3,
 * whose low byte is the status the device writes back).
 */
#define E1000_CTX_CSS(start, off, end) \
        ((uint32_t)(start) | (uint32_t)(off) << 8 | (uint32_t)(end) << 16)
#define E1000_CTX_W2(paylen, tucmd) \
        ((uint32_t)(paylen) | (uint32_t)(tucmd) << 24)  /* type 0 */
#define  E1000_TUCMD_TCP        0x01
#define  E1000_TUCMD_IP         0x02            /* IPv4 */
#define  E1000_TUCMD_TSE        0x04
#define  E1000_TUCMD_DEXT       0x20
#define E1000_CTX_W3(hdrlen, mss) \
        ((uint32_t)(hdrlen) << 8 | (uint32_t)(mss) << 16)
#define E1000_DATA_W2(len, dcmd) \
        ((uint32_t)(len) | 1u << 20 | (uint32_t)(dcmd) << 24)   /* type 1 */
#define  E1000_DCMD_EOP         0x01
#define  E1000_DCMD_IFCS        0x02
#define  E1000_DCMD_TSE         0x04
#define  E1000_DCMD_RS          0x08
#define  E1000_DCMD_DEXT        0x20
#define E1000_POPTS_IXSM        (1u << 8)       /* insert the IPv4 checksum */
#define E1000_POPTS_TXSM        (1u << 9)       /* and the TCP one */

/*
 * igb: the advanced context and data descriptors, by word. The context
 * has the MAC and IP header lengths (word 0), the command with type 2
 * (word 2: IPv4, TCP) and the TCP header length and MSS (word 3); the
 * data descriptor its length, type 3 and command (word 2), and in the
 * first of a packet the options and payload length (word 3).
 */
#define E1000_ACTX_LENS(maclen, iplen) \
        ((uint32_t)(iplen) | (uint32_t)(maclen) << 9)
#define E1000_ACTX_CMD(ipv4, tcp) \
        ((ipv4) ? 1u << 10 : 0u) | ((tcp) ? 1u << 11 : 0u) | \
        2u << 20 | 1u << 29
#define E1000_ACTX_MSS(l4len, mss) \
        ((uint32_t)(l4len) << 8 | (uint32_t)(mss) << 16)
#define E1000_ADATA_W2(len, dcmd) \
        ((uint32_t)(len) | 3u << 20 | 1u << 29 | (uint32_t)(dcmd))
#define  E1000_ADCMD_EOP        (1u << 24)
#define  E1000_ADCMD_IFCS       (1u << 25)
#define  E1000_ADCMD_RS         (1u << 27)
#define  E1000_ADCMD_TSE        (1u << 31)
#define E1000_ADATA_W3(popts, paylen) \
        ((uint32_t)(popts) | (uint32_t)(paylen) << 14)

/*
 * igb: the advanced receive descriptor, one buffer. Given to the device
 * as the buffer's address and a zero header address; written back with
 * the status and errors in its third word and the length in its fourth,
 * over the address, which is given again before the descriptor goes back.
 */
struct e1000_adv_rxdesc {
        uint64_t        ar_addr;        /* read: the buffer */
        uint32_t        ar_hdr;         /* read: no header buffer (0) */
        uint32_t        ar_hdrhi;
};
#define E1000_ADV_STATERR(d)    (((volatile uint32_t *)(d))[2])
#define E1000_ADV_LEN(d)        ((((volatile uint32_t *)(d))[3]) & 0xffff)
#define  E1000_ADV_DD           (1u << 0)
#define  E1000_ADV_EOP          (1u << 1)
#define  E1000_ADV_L4I          (1u << 5)       /* TCP or UDP checked */
#define  E1000_ADV_L4E          (1u << 29)      /* and found wrong */
#define  E1000_ADV_RXE          (1u << 31)      /* a frame error */

#endif /* _DEV_PCI_E1000REG_H_ */
