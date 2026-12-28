/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-28
 * SPDX-License-Identifier: MIT
 */

/*
 * USB devices, as a host controller driver (xhci.c) offers them to the
 * class drivers: standard requests and descriptors, and control,
 * interrupt IN, bulk and full-speed isochronous OUT transfers.
 */

#ifndef _DEV_USB_USBVAR_H_
#define _DEV_USB_USBVAR_H_

#include <stddef.h>
#include <stdint.h>

/* bmRequestType. */
#define UT_READ                 0x80
#define UT_WRITE                0x00
#define UT_CLASS                0x20
#define UT_VENDOR               0x40
#define UT_DEVICE               0x00
#define UT_INTERFACE            0x01
#define UT_OTHER                0x03            /* a hub's port */

/* Standard requests. */
#define UR_GET_STATUS           0
#define UR_CLEAR_FEATURE        1
#define UR_SET_FEATURE          3
#define UR_GET_DESCRIPTOR       6
#define UR_SET_CONFIGURATION    9
#define UR_SET_INTERFACE        11

/* Hub class requests, and port features (USB 2.0 11.24; USB 3.2 10.16). */
#define UR_SET_HUB_DEPTH        12
#define UHF_PORT_RESET          4
#define UHF_PORT_POWER          8
#define UHF_C_PORT_CONNECTION   16
#define UHF_C_PORT_ENABLE       17
#define UHF_C_PORT_SUSPEND      18
#define UHF_C_PORT_OVER_CURRENT 19
#define UHF_C_PORT_RESET        20
#define UHF_C_PORT_LINK_STATE   25      /* USB 3 */
#define UHF_C_PORT_CONFIG_ERROR 26      /* USB 3 */
#define UHF_C_BH_PORT_RESET     29      /* USB 3 */

/* wPortStatus, and wPortChange. */
#define UPS_CONNECT             0x0001
#define UPS_ENABLE              0x0002
#define UPS_RESET               0x0010
#define UPS_LOW_SPEED           0x0200  /* USB 2 */
#define UPS_HIGH_SPEED          0x0400  /* USB 2 */
#define UPS_C_CONNECT           0x0001
#define UPS_C_ENABLE            0x0002  /* USB 2 */
#define UPS_C_SUSPEND           0x0004  /* USB 2 */
#define UPS_C_OVERCURRENT       0x0008
#define UPS_C_RESET             0x0010
#define UPS_C_BH_RESET          0x0020  /* USB 3 */
#define UPS_C_LINK_STATE        0x0040  /* USB 3 */
#define UPS_C_CONFIG_ERROR      0x0080  /* USB 3 */

/* HID class requests. */
#define UR_HID_SET_REPORT       0x09
#define UR_HID_SET_IDLE         0x0a
#define UR_HID_SET_PROTOCOL     0x0b

/* Descriptor types. */
#define UDESC_DEVICE            1
#define UDESC_CONFIG            2
#define UDESC_STRING            3
#define UDESC_INTERFACE         4
#define UDESC_ENDPOINT          5
#define UDESC_HUB               0x29
#define UDESC_SS_HUB            0x2a

/* The hub descriptor. */
#define UHD_NPORTS              2
#define UHD_CHARACTERISTICS     3       /* bits 6-5: TT think time */
#define UHD_PWRON2GOOD          5       /* in 2 ms units */

/* The device descriptor (18 bytes), by byte offset. */
#define UDD_MAXPACKET0          7
#define UDD_VENDOR              8
#define UDD_PRODUCT             10
#define UDD_NCONFIGS            17
#define UDD_SIZE                18

/* The configuration descriptor (9 bytes). */
#define UCD_TOTALLEN            2
#define UCD_VALUE               5
#define UCD_SIZE                9

/* The interface descriptor. */
#define UID_NUMBER              2
#define UID_ALTSETTING          3
#define UID_NENDPOINTS          4
#define UID_CLASS               5
#define UID_SUBCLASS            6
#define UID_PROTOCOL            7

/* The endpoint descriptor. */
#define UED_ADDRESS             2               /* bit 7: IN */
#define UED_ATTRIBUTES          3               /* bits 1-0: type */
#define UED_MAXPACKET           4
#define UED_INTERVAL            6
#define UE_DIR_IN               0x80
#define UE_ISOCHRONOUS          1
#define UE_BULK                 2
#define UE_INTERRUPT            3
#define UDESC_SS_COMPANION      0x30    /* SuperSpeed endpoint companion */
#define USSC_MAXBURST           2
#define UF_ENDPOINT_HALT        0
#define UT_ENDPOINT             0x02

/* HID: the class, the boot subclass, the keyboard protocol. */
#define UICLASS_HID             3
#define UICLASS_HUB             9
#define UISUBCLASS_BOOT         1
#define UIPROTO_KEYBOARD        1
#define UIPROTO_MOUSE           2
#define UICLASS_MASS            8
#define UISUBCLASS_SCSI         6       /* transparent SCSI commands */
#define UIPROTO_BBB             0x50    /* bulk-only transport */
#define UIPROTO_UAS             0x62    /* USB Attached SCSI */
#define UICLASS_CDC             2       /* communications */
#define UISUBCLASS_ACM          2       /* abstract control model */
#define UISUBCLASS_ECM          6       /* Ethernet control model */
#define UICLASS_CDC_DATA        0x0a
#define UICLASS_VENDOR          0xff

struct usb_dev;

/*
 * A control transfer on the device's endpoint 0: the setup packet's
 * fields, and len bytes at buf (read if type has UT_READ). Thread
 * context; waited for. The bytes moved, or -1.
 */
int usb_control(struct usb_dev *, uint8_t type, uint8_t request,
    uint16_t value, uint16_t index, void *buf, uint16_t len);

/*
 * Receive from interrupt IN endpoint ep (its address) of maxpacket bytes
 * at most, each interval (the descriptor's bInterval), for good: each
 * transfer's data is given to fn(arg, data, len), from the controller's
 * interrupt thread. 0, or -1.
 */
int usb_intr_open(struct usb_dev *, uint8_t ep, uint16_t maxpacket,
    uint8_t interval, void (*fn)(void *, const uint8_t *, size_t),
    void *arg);

/*
 * A bulk endpoint, IN or OUT by its address ep, of maxpacket bytes, with
 * maxburst more packets in a burst at SuperSpeed (the companion
 * descriptor's; 0 otherwise). NULL if it cannot be configured.
 */
struct usb_bulk;
struct usb_bulk *usb_bulk_open(struct usb_dev *, uint8_t ep,
    uint16_t maxpacket, uint8_t maxburst);

#define USB_BULK_MAX            65536   /* bytes in one transfer, at most */
#define USB_ERR_IO              (-1)
#define USB_ERR_STALL           (-2)    /* the endpoint halted */
#define USB_ERR_TIMEOUT         (-3)
#define USB_ERR_GONE            (-4)    /* the device was unplugged */

/*
 * The same, at SuperSpeed, with bulk streams: its transfers go on stream
 * 1 (a UAS pipe's, for its tag 1). NULL if the controller has none.
 */
struct usb_bulk *usb_bulk_open_stream(struct usb_dev *, uint8_t ep,
    uint16_t maxpacket, uint8_t maxburst);
int usb_superspeed(const struct usb_dev *);

/*
 * One transfer of len bytes (USB_BULK_MAX at most) to or from buf,
 * waited for up to ms milliseconds; *done is the bytes moved. Thread
 * context. 0, or USB_ERR_*. After a stall, usb_bulk_clear before the
 * next; after a timeout, the transfer is cancelled and the endpoint
 * ready again.
 */
int usb_bulk_xfer(struct usb_bulk *, void *buf, size_t len, size_t *done,
    unsigned int ms);

/*
 * The same in two halves, so that transfers on several endpoints can be
 * out at once: usb_bulk_start queues it (0, or USB_ERR_*: then nothing
 * is out), and usb_bulk_finish, which must follow from the same thread,
 * waits for it as usb_bulk_xfer does; buf must last until then.
 */
int usb_bulk_start(struct usb_bulk *, void *buf, size_t len);
int usb_bulk_finish(struct usb_bulk *, size_t *done, unsigned int ms);
/* Whether the transfer out has ended, so usb_bulk_finish will not wait. */
int usb_bulk_done(struct usb_bulk *);

/* A halted endpoint ready again: the controller's side and the device's. */
int usb_bulk_clear(struct usb_bulk *);

/*
 * A full-speed isochronous endpoint with one transaction per 1 ms frame,
 * one OUT and one IN per device. usb_iso_start keeps depth packets of
 * len bytes queued: for OUT, fill(arg, buf, len) gives each one's data,
 * first at the start and then each time one completes; for IN (an
 * endpoint address with UE_DIR_IN), fill(arg, buf, n) is given the n
 * bytes each brought (0 for one lost), up to len. Either is called from
 * the controller's interrupt thread, never two at once, until
 * usb_iso_close, which waits for a fill running to end. The host owns
 * its DMA memory through endpoint removal; after an unplug, close is
 * USB_ERR_GONE and the controller frees it. usb_iso_errors gives how
 * many packets failed, and the last completion code.
 */
struct usb_iso;
struct usb_iso *usb_iso_open(struct usb_dev *, uint8_t, uint16_t);
int usb_iso_start(struct usb_iso *, size_t, unsigned int,
    void (*)(void *, uint8_t *, size_t), void *);
unsigned int usb_iso_errors(struct usb_iso *, uint32_t *);
int usb_iso_close(struct usb_iso *);

/*
 * The device held against its unplug's freeing what the class driver
 * uses (an isochronous stream), from a thread of the driver's own:
 * USB_ERR_GONE if it has been unplugged already. The detach waits for
 * usb_leave, so the driver must not wait for its own detach meanwhile.
 */
int usb_enter(struct usb_dev *);
void usb_leave(struct usb_dev *);
int usb_fullspeed(const struct usb_dev *);

/* Whether the device has been unplugged. */
int usb_gone(const struct usb_dev *);

/*
 * fn(arg) when the device is unplugged: once, from the controller's
 * explore thread (which also runs the probes), after its interrupt pipes'
 * callbacks have stopped for good. Up to USB_MAXDETACH a device: its
 * interfaces' drivers. 0, or -1 if they are taken.
 */
#define USB_MAXDETACH           8
int usb_on_detach(struct usb_dev *, void (*fn)(void *), void *arg);

/* String descriptor index, as ASCII in size bytes: its length, or -1. */
int usb_string(struct usb_dev *, uint8_t index, char *buf, size_t size);

/* Its device descriptor's idVendor and idProduct. */
uint16_t usb_vendor(const struct usb_dev *);
uint16_t usb_product(const struct usb_dev *);

/* The device's name, for messages ("usb0.1": controller and slot). */
const char *usb_name(const struct usb_dev *);

/*
 * The class drivers: offered an interface of a configured device (its
 * descriptor, then the rest of the configuration from there, len
 * bytes). 0 if taken.
 */
int ukbd_probe(struct usb_dev *, const uint8_t *, size_t);
int umass_probe(struct usb_dev *, const uint8_t *, size_t);
int ums_probe(struct usb_dev *, const uint8_t *, size_t);
int ums_count(void);
int ums_selftest(void);
int uhid_probe(struct usb_dev *, const uint8_t *, size_t);
int uhid_count(void);
int uhid_selftest(void);
/* An interface at cfg + off, in the whole configuration (cfg, len). */
int uaudio_probe(struct usb_dev *, const uint8_t *, size_t, size_t);
int ucom_probe(struct usb_dev *, const uint8_t *, size_t);
int uecm_probe(struct usb_dev *, const uint8_t *, size_t);

#endif /* _DEV_USB_USBVAR_H_ */
