/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-28
 * SPDX-License-Identifier: MIT
 */

/*
 * The eXtensible Host Controller Interface, as far as xhci.c uses it:
 * the capability, operational, port and runtime registers, the TRB
 * types and fields, and the slot and endpoint contexts. Written from the
 * xHCI specification, revision 1.2; the names follow its mnemonics.
 */

#ifndef _DEV_USB_XHCIREG_H_
#define _DEV_USB_XHCIREG_H_

#include <stdint.h>

#define XHCI_PCI_CLASS          0x0c    /* serial bus */
#define XHCI_PCI_SUBCLASS       0x03    /* USB */
#define XHCI_PCI_PROGIF         0x30    /* xHCI */

/* Capability registers. */
#define XHCI_CAPLENGTH          0x00            /* byte */
#define XHCI_HCIVERSION         0x02            /* 16 bits */
#define XHCI_HCSPARAMS1         0x04
#define  XHCI_HCS1_MAXSLOTS(p)  ((p) & 0xff)
#define  XHCI_HCS1_MAXPORTS(p)  (((p) >> 24) & 0xff)
#define XHCI_HCSPARAMS2         0x08
#define  XHCI_HCS2_SPB(p)       ((((p) >> 21) & 0x1f) << 5 | (((p) >> 27) & 0x1f))
#define XHCI_HCCPARAMS1         0x10
#define  XHCI_HCC_AC64          (1u << 0)       /* 64-bit addresses */
#define  XHCI_HCC_CSZ           (1u << 2)       /* 64-byte contexts */
#define  XHCI_HCC_MAXPSA(p)     (((p) >> 12) & 0xf)     /* streams: 2^(n+1) */
#define  XHCI_HCC_XECP(p)       (((p) >> 16) & 0xffff)  /* dwords */
#define XHCI_DBOFF              0x14
#define XHCI_RTSOFF             0x18

/* Extended capabilities. */
#define XHCI_XCAP_ID(v)         ((v) & 0xff)
#define XHCI_XCAP_NEXT(v)       (((v) >> 8) & 0xff)     /* dwords */
#define XHCI_XCAP_LEGACY        1
#define  XHCI_LEGACY_BIOS       (1u << 16)      /* BIOS owns it */
#define  XHCI_LEGACY_OS         (1u << 24)      /* the OS asks for it */
#define XHCI_LEGACY_CTLSTS      4               /* SMI enables, byte offset */

/* Operational registers, from CAPLENGTH. */
#define XHCI_USBCMD             0x00
#define  XHCI_CMD_RS            (1u << 0)
#define  XHCI_CMD_HCRST         (1u << 1)
#define  XHCI_CMD_INTE          (1u << 2)
#define XHCI_USBSTS             0x04
#define  XHCI_STS_HCH           (1u << 0)       /* halted */
#define  XHCI_STS_HSE           (1u << 2)       /* host system error */
#define  XHCI_STS_EINT          (1u << 3)
#define  XHCI_STS_PCD           (1u << 4)
#define  XHCI_STS_CNR           (1u << 11)      /* not ready */
#define XHCI_PAGESIZE           0x08
#define XHCI_DNCTRL             0x14
#define XHCI_CRCR               0x18            /* 64 bits */
#define  XHCI_CRCR_RCS          (1u << 0)
#define XHCI_DCBAAP             0x30            /* 64 bits */
#define XHCI_CONFIG             0x38

/* Port registers, from the operational ones: port n (1 to MaxPorts). */
#define XHCI_PORTSC(n)          (0x400 + 0x10 * ((n) - 1))
#define  XHCI_PS_CCS            (1u << 0)       /* connected */
#define  XHCI_PS_PED            (1u << 1)       /* enabled */
#define  XHCI_PS_PR             (1u << 4)       /* reset */
#define  XHCI_PS_PLS(v)         (((v) >> 5) & 0xf)
#define  XHCI_PS_PP             (1u << 9)       /* power */
#define  XHCI_PS_SPEED(v)       (((v) >> 10) & 0xf)
#define  XHCI_PS_CSC            (1u << 17)
#define  XHCI_PS_PEC            (1u << 18)
#define  XHCI_PS_WRC            (1u << 19)
#define  XHCI_PS_OCC            (1u << 20)
#define  XHCI_PS_PRC            (1u << 21)
#define  XHCI_PS_PLC            (1u << 22)
#define  XHCI_PS_CEC            (1u << 23)
#define  XHCI_PS_CHANGES        (XHCI_PS_CSC | XHCI_PS_PEC | XHCI_PS_WRC | \
                                    XHCI_PS_OCC | XHCI_PS_PRC | XHCI_PS_PLC | \
                                    XHCI_PS_CEC)
/* The bits a write must keep (RW, not RW1C or RW1S): power, and so on. */
#define  XHCI_PS_PRESERVE       (XHCI_PS_PP | (0xfu << 14) | (7u << 25))

/* Port speeds (PORTSC and the slot context). */
#define XHCI_SPEED_FULL         1
#define XHCI_SPEED_LOW          2
#define XHCI_SPEED_HIGH         3
#define XHCI_SPEED_SUPER        4

/* Runtime registers, from RTSOFF: interrupter 0. */
#define XHCI_IMAN               0x20
#define  XHCI_IMAN_IP           (1u << 0)
#define  XHCI_IMAN_IE           (1u << 1)
#define XHCI_IMOD               0x24
#define XHCI_ERSTSZ             0x28
#define XHCI_ERSTBA             0x30            /* 64 bits */
#define XHCI_ERDP               0x38            /* 64 bits */
#define  XHCI_ERDP_EHB          (1u << 3)

/* A transfer request block. */
struct xhci_trb {
        uint64_t        trb_param;
        uint32_t        trb_status;
        uint32_t        trb_control;
};
#define XHCI_TRB_CYCLE          (1u << 0)
#define XHCI_TRB_TC             (1u << 1)       /* link: toggle cycle */
#define XHCI_TRB_ISP            (1u << 2)
#define XHCI_TRB_IOC            (1u << 5)
#define XHCI_TRB_IDT            (1u << 6)
#define XHCI_TRB_TYPE(t)        ((uint32_t)(t) << 10)
#define XHCI_TRB_GETTYPE(c)     (((c) >> 10) & 0x3f)
#define XHCI_TRB_SIA            (1u << 31)      /* isochronous: start ASAP */
#define XHCI_TRB_DIR_IN         (1u << 16)
#define XHCI_TRB_TRT_OUT        (2u << 16)      /* setup: data stage out */
#define XHCI_TRB_TRT_IN         (3u << 16)      /* setup: data stage in */
#define XHCI_TRB_SLOT(s)        ((uint32_t)(s) << 24)
#define XHCI_TRB_GETSLOT(c)     (((c) >> 24) & 0xff)
#define XHCI_TRB_GETEP(c)       (((c) >> 16) & 0x1f)
#define XHCI_TRB_EP(e)          ((uint32_t)(e) << 16)   /* commands */
#define XHCI_TRB_STREAM(s)      ((uint32_t)(s) << 16)   /* Set TR Dequeue */
#define XHCI_TRB_GETCODE(s)     (((s) >> 24) & 0xff)
#define XHCI_TRB_GETLEN(s)      ((s) & 0xffffff)

/* TRB types. */
#define XHCI_TRB_NORMAL         1
#define XHCI_TRB_SETUP          2
#define XHCI_TRB_DATA           3
#define XHCI_TRB_STATUS         4
#define XHCI_TRB_ISOCH          5
#define XHCI_TRB_LINK           6
#define XHCI_TRB_ENABLE_SLOT    9
#define XHCI_TRB_DISABLE_SLOT   10
#define XHCI_TRB_ADDRESS_DEV    11
#define XHCI_TRB_CONFIG_EP      12
#define XHCI_TRB_EVAL_CTX       13
#define XHCI_TRB_RESET_EP       14
#define XHCI_TRB_STOP_EP        15
#define XHCI_TRB_SET_TR_DEQ     16
#define XHCI_TRB_NOOP_CMD       23
#define XHCI_TRB_TRANSFER_EV    32
#define XHCI_TRB_COMMAND_EV     33
#define XHCI_TRB_PORT_EV        34

/* Completion codes. */
#define XHCI_CC_SUCCESS         1
#define XHCI_CC_STALL           6
#define XHCI_CC_SHORT_PACKET    13

/* An event ring segment table entry. */
struct xhci_erst {
        uint64_t        erst_base;
        uint32_t        erst_size;
        uint32_t        erst_rsvd;
};

/* Contexts: dword offsets inside one (of 32 or 64 bytes). */
#define XHCI_SLOT_ROUTE_SPEED   0       /* speed << 20, entries << 27 */
#define XHCI_SLOT_PORT          1       /* root port << 16 */
#define XHCI_SLOT_TT            2       /* TT slot, TT port << 8, TTT << 16 */
#define XHCI_SLOT_HUB           (1u << 26)
#define XHCI_EP_STATE_INTERVAL  0       /* interval << 16 */
#define  XHCI_EP_MAXPSTREAMS(n) ((uint32_t)(n) << 10)   /* 2^(n+1) streams */
#define  XHCI_EP_LSA            (1u << 15)      /* a linear stream array */
#define XHCI_EP_TYPE_MPS        1       /* CErr << 1, type << 3, MPS << 16 */
#define XHCI_EP_DEQ_LO          2       /* the ring, its cycle in bit 0 */
#define XHCI_EP_DEQ_HI          3
#define XHCI_EP_AVG_LEN         4       /* average TRB length, max ESIT */
#define XHCI_SCT_PRIMARY        (1u << 1)       /* a stream context: a ring */
#define XHCI_EP_ISOCH_OUT       1
#define XHCI_EP_ISOCH_IN        5
#define XHCI_EP_BULK_OUT        2       /* endpoint types */
#define XHCI_EP_CONTROL         4
#define XHCI_EP_BULK_IN         6
#define XHCI_EP_INTR_IN         7

#endif /* _DEV_USB_XHCIREG_H_ */
