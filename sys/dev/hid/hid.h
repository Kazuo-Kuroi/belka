/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-15
 * SPDX-License-Identifier: MIT
 */

/*
 * HID report descriptors (HID 1.11, section 6.2.2), parsed into the
 * fields of a device's reports, for any bus that carries HID (USB now,
 * I2C later): hid.c.
 *
 * A field is one value of a variable main item (its own usage), or the
 * slots of an array main item (each slot holding the usage of what is
 * down, out of the item's usages). Its place is in bits from the start
 * of the report's data, after the report ID byte if the device numbers
 * its reports.
 */

#ifndef _DEV_HID_HID_H_
#define _DEV_HID_HID_H_

#include <stddef.h>
#include <stdint.h>

#define HID_MAXFIELDS   192
#define HID_MAXUSAGES   512             /* array items' usages, in all */

/* Main items' kinds. */
#define HID_INPUT       0
#define HID_OUTPUT      1
#define HID_FEATURE     2

/* A main item's data bits. */
#define HID_CONSTANT    0x01
#define HID_VARIABLE    0x02
#define HID_RELATIVE    0x04
#define HID_NULLSTATE   0x40

/* Usage pages, and usages, by HID Usage Tables. */
#define HUP_DESKTOP     0x01
#define HUP_KEYBOARD    0x07
#define HUP_LED         0x08
#define HUP_BUTTON      0x09
#define HUP_CONSUMER    0x0c
#define HUP_DIGITIZER   0x0d
#define HUD_POINTER     0x01
#define HUD_MOUSE       0x02
#define HUD_KEYBOARD    0x06
#define HUD_X           0x30
#define HUD_Y           0x31
#define HUD_WHEEL       0x38
#define HUC_AC_PAN      0x238
#define HUDI_PEN        0x02
#define HUDI_TOUCHSCREEN 0x04
#define HUDI_TOUCHPAD   0x05
#define HUDI_FINGER     0x22
#define HUDI_TIP_PRESSURE 0x30
#define HUDI_IN_RANGE   0x32
#define HUDI_TIP_SWITCH 0x42
#define HUDI_CONTACT_ID 0x51

struct hid_field {
        uint8_t         f_kind;         /* HID_INPUT, ... */
        uint8_t         f_report;       /* its report's ID, or 0 */
        uint8_t         f_flags;        /* the main item's data bits */
        uint8_t         f_size;         /* bits per value, 1 to 32 */
        uint16_t        f_count;        /* values: 1, or an array's slots */
        uint16_t        f_page;         /* a variable's usage */
        uint16_t        f_usage;
        uint16_t        f_ufirst;       /* an array's usages: d_usages[] */
        uint16_t        f_nusages;      /* a list of them, or */
        uint8_t         f_arange;       /* the first and last of a range */
        uint32_t        f_pos;          /* bits from the report's data */
        int32_t         f_lmin, f_lmax; /* logical */
        uint32_t        f_app;          /* its application collection,
                                         * page << 16 | usage */
        uint32_t        f_phys;         /* its innermost collection */
        uint16_t        f_collno;       /* which collection, counted */
};

struct hid_desc {
        struct hid_field d_f[HID_MAXFIELDS];
        unsigned int    d_n;
        uint32_t        d_usages[HID_MAXUSAGES];  /* page << 16 | usage */
        unsigned int    d_nusages;
        int             d_ids;          /* the reports are numbered */
        /* Each input report's length in bytes, ID byte included. */
        uint16_t        d_inlen[256];
};

/*
 * desc's len bytes parsed into d: 0, or -1 if it is malformed or has
 * more than d can hold (what was parsed before is kept, d_n says).
 */
int hid_parse(struct hid_desc *, const uint8_t *, size_t);

/*
 * Value i of field f in report r (len bytes, from the ID byte if the
 * reports are numbered): sign-extended if the field's logical minimum
 * is negative. 0 if the report is too short.
 */
int32_t hid_get(const struct hid_desc *, const struct hid_field *,
    const uint8_t *, size_t, unsigned int);

/* The usage, page << 16 | usage, an array's slot value v stands for; 0. */
uint32_t hid_array_usage(const struct hid_desc *, const struct hid_field *,
    int32_t);

/* Keyboard usages (page 7) as evdev keys; 0: none. */
extern const uint16_t hid_kbd_evkey[256];

int hid_selftest(void);

#endif /* _DEV_HID_HID_H_ */
