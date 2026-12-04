/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-29
 * SPDX-License-Identifier: MIT
 */

/*
 * USB mass storage: the bulk-only transport (class 8, subclass 6,
 * protocol 0x50) and the few SCSI block commands a disk needs, written
 * from the USB Mass Storage Class Bulk-Only Transport specification
 * (1.0) and the SCSI Block Commands as T10 describes them.
 *
 * Each command is a 31-byte wrapper (CBW) sent on the bulk OUT
 * endpoint, its data on the IN or OUT endpoint, and a 13-byte status
 * (CSW) read back on IN. A stall in the data stage is cleared and the
 * status read; a stall reading the status is cleared and the status read
 * once more; anything else wrong (a bad status, a phase error, no
 * answer) is the reset recovery the specification gives: a mass storage
 * reset to the interface, then both endpoints cleared. A command that
 * fails is tried three times.
 *
 * Only LUN 0 is used. A disk is "ud" and its unit (ud0), with its GPT
 * partitions as any disk's. Requests are 64 KB at most, one bulk
 * transfer each way. Once the device is unplugged, every request is
 * EIO; its name stays registered, as Belka cannot take a disk away.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/synch.h>
#include <sys/systm.h>

#include "dev/usb/usbvar.h"

#define CBW_SIZE        31
#define CSW_SIZE        13
#define CBW_SIG         0x43425355u     /* "USBC" */
#define CSW_SIG         0x53425355u     /* "USBS" */
#define CBW_DATA_IN     0x80
#define CSW_GOOD        0
#define CSW_FAILED      1
#define CSW_PHASE       2

#define UR_BBB_RESET    0xff            /* class requests */
#define UR_BBB_MAXLUN   0xfe

/* SCSI operation codes. */
#define SCSI_TEST_UNIT_READY    0x00
#define SCSI_REQUEST_SENSE      0x03
#define SCSI_INQUIRY            0x12
#define SCSI_READ_CAPACITY10    0x25
#define SCSI_READ10             0x28
#define SCSI_WRITE10            0x2a
#define SCSI_SYNC_CACHE10       0x35
#define SCSI_READ16             0x88
#define SCSI_WRITE16            0x8a
#define SCSI_SERVICE_IN16       0x9e    /* READ CAPACITY (16): action 0x10 */

/* Sense keys. */
#define SENSE_NOT_READY         0x02
#define SENSE_UNIT_ATTENTION    0x06

#define UMASS_MAXIO     USB_BULK_MAX
#define UMASS_CMD_MS    20000           /* one command, at most */
#define UMASS_TRIES     3

struct umass {
        struct usb_dev  *m_dev;
        struct usb_bulk *m_in;
        struct usb_bulk *m_out;
        uint8_t         m_iface;
        struct mutex    m_cmdlock;         /* one command at a time */
        uint32_t        m_tag;
        uint8_t         m_sense;        /* the last command's sense key */
        uint8_t         *m_cbw;         /* CBW_SIZE */
        uint8_t         *m_csw;         /* CSW_SIZE */
        struct blkdev   m_bd;
};

static void
put32le(uint8_t *p, uint32_t v)
{
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);
        p[3] = (uint8_t)(v >> 24);
}

static uint32_t
get32le(const uint8_t *p)
{
        return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
            (uint32_t)p[3] << 24;
}

static uint32_t
get32be(const uint8_t *p)
{
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
            (uint32_t)p[2] << 8 | p[3];
}

static void
put32be(uint8_t *p, uint32_t v)
{
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
}

/* The reset recovery: the interface reset, then both endpoints. */
static void
umass_reset(struct umass *m)
{
        if (usb_gone(m->m_dev))
                return;
        (void)usb_control(m->m_dev, UT_WRITE | UT_CLASS | UT_INTERFACE,
            UR_BBB_RESET, 0, m->m_iface, NULL, 0);
        (void)usb_bulk_clear(m->m_in);
        (void)usb_bulk_clear(m->m_out);
}

/*
 * One SCSI command (cdb, cdblen bytes) with len bytes of data at buf,
 * in if in. 0 when the device says it went well; EIO else, with the
 * sense key in m_sense if it said why. m_cmdlock is held.
 */
static int
umass_cmd1(struct umass *m, const uint8_t *cdb, size_t cdblen, void *buf,
    size_t len, int in)
{
        uint8_t *cbw = m->m_cbw, *csw = m->m_csw;
        uint32_t tag = ++m->m_tag;
        size_t done;
        int r;

        m->m_sense = 0;
        memset(cbw, 0, CBW_SIZE);
        put32le(cbw, CBW_SIG);
        put32le(cbw + 4, tag);
        put32le(cbw + 8, (uint32_t)len);
        cbw[12] = in ? CBW_DATA_IN : 0;
        cbw[13] = 0;                            /* LUN 0 */
        cbw[14] = (uint8_t)cdblen;
        memcpy(cbw + 15, cdb, cdblen);
        if ((r = usb_bulk_xfer(m->m_out, cbw, CBW_SIZE, &done,
            UMASS_CMD_MS)) != 0 || done != CBW_SIZE)
                goto recover;
        if (len > 0) {
                r = usb_bulk_xfer(in ? m->m_in : m->m_out, buf, len, &done,
                    UMASS_CMD_MS);
                if (r == USB_ERR_STALL)
                        (void)usb_bulk_clear(in ? m->m_in : m->m_out);
                else if (r != 0)
                        goto recover;
        }
        r = usb_bulk_xfer(m->m_in, csw, CSW_SIZE, &done, UMASS_CMD_MS);
        if (r == USB_ERR_STALL) {
                (void)usb_bulk_clear(m->m_in);
                r = usb_bulk_xfer(m->m_in, csw, CSW_SIZE, &done,
                    UMASS_CMD_MS);
        }
        if (r != 0 || done != CSW_SIZE || get32le(csw) != CSW_SIG ||
            get32le(csw + 4) != tag || csw[12] == CSW_PHASE)
                goto recover;
        if (csw[12] != CSW_GOOD)
                return EIO;
        /* Good, but not all the data: as bad, for a disk. */
        return get32le(csw + 8) == 0 ? 0 : EIO;
recover:
        if (r != USB_ERR_GONE)
                umass_reset(m);
        return EIO;
}

/* The sense key of the command that just failed, into m_sense. */
static void
umass_sense(struct umass *m)
{
        uint8_t cdb[6] = { SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0 };
        uint8_t *sense = kmem_zalloc(18, KM_SLEEP);

        if (umass_cmd1(m, cdb, sizeof(cdb), sense, 18, 1) == 0 &&
            (sense[0] & 0x7e) == 0x70)
                m->m_sense = sense[2] & 0x0f;
        else
                m->m_sense = 0;
        kmem_free(sense, 18);
}

/* A command, tried again when it fails, its sense asked for each time. */
static int
umass_cmd(struct umass *m, const uint8_t *cdb, size_t cdblen, void *buf,
    size_t len, int in)
{
        int error = EIO;

        for (int i = 0; i < UMASS_TRIES; i++) {
                if (usb_gone(m->m_dev))
                        return EIO;
                if ((error = umass_cmd1(m, cdb, cdblen, buf, len, in)) == 0)
                        return 0;
                umass_sense(m);
        }
        return error;
}

/* A transfer of n sectors from sector, by READ or WRITE (10) or (16). */
static int
umass_rw(struct blkdev *bd, uint64_t sector, void *buf, size_t n, int in)
{
        struct umass *m = bd->bd_softc;
        uint8_t cdb[16];
        size_t cdblen;
        int error;

        memset(cdb, 0, sizeof(cdb));
        if (sector + n <= 0xffffffffull && n <= 0xffff) {
                cdb[0] = in ? SCSI_READ10 : SCSI_WRITE10;
                put32be(cdb + 2, (uint32_t)sector);
                cdb[7] = (uint8_t)(n >> 8);
                cdb[8] = (uint8_t)n;
                cdblen = 10;
        } else {
                cdb[0] = in ? SCSI_READ16 : SCSI_WRITE16;
                put32be(cdb + 2, (uint32_t)(sector >> 32));
                put32be(cdb + 6, (uint32_t)sector);
                put32be(cdb + 10, (uint32_t)n);
                cdblen = 16;
        }
        mutex_lock(&m->m_cmdlock);
        error = umass_cmd(m, cdb, cdblen, buf, n * bd->bd_secsize, in);
        mutex_unlock(&m->m_cmdlock);
        return error;
}

static int
umass_read(struct blkdev *bd, uint64_t sector, void *buf, size_t n)
{
        return umass_rw(bd, sector, buf, n, 1);
}

static int
umass_write(struct blkdev *bd, uint64_t sector, const void *buf, size_t n)
{
        return umass_rw(bd, sector, (void *)(uintptr_t)buf, n, 0);
}

/* SYNCHRONIZE CACHE; a stick without a cache may refuse it. */
static int
umass_flush(struct blkdev *bd)
{
        struct umass *m = bd->bd_softc;
        uint8_t cdb[10] = { SCSI_SYNC_CACHE10 };
        int error;

        mutex_lock(&m->m_cmdlock);
        error = umass_cmd1(m, cdb, sizeof(cdb), NULL, 0, 0);
        mutex_unlock(&m->m_cmdlock);
        return usb_gone(m->m_dev) ? EIO : error;
}

static const struct blkdev_ops umass_ops = {
        umass_read, umass_write, umass_flush
};

/* The device brought to readiness, and its size read. 0, or -1. */
static int
umass_start(struct umass *m)
{
        uint8_t *buf = kmem_zalloc(64, KM_SLEEP);
        uint8_t inq[6] = { SCSI_INQUIRY, 0, 0, 0, 36, 0 };
        uint8_t tur[6] = { SCSI_TEST_UNIT_READY };
        uint8_t cap10[10] = { SCSI_READ_CAPACITY10 };
        uint8_t cap16[16] = { SCSI_SERVICE_IN16, 0x10 };
        char vendor[9], product[17];
        uint32_t secsize;
        uint64_t last;
        int error, ready = 0;

        mutex_lock(&m->m_cmdlock);
        if ((error = umass_cmd(m, inq, sizeof(inq), buf, 36, 1)) != 0 ||
            (buf[0] & 0x1f) != 0) {
                printf("%s: %s\n", usb_name(m->m_dev), error != 0 ?
                    "no answer to INQUIRY" : "not a disk; passed over");
                goto fail;
        }
        memcpy(vendor, buf + 8, 8);
        memcpy(product, buf + 16, 16);
        vendor[8] = product[16] = '\0';
        for (int i = 7; i >= 0 && vendor[i] == ' '; i--)
                vendor[i] = '\0';
        for (int i = 15; i >= 0 && product[i] == ' '; i--)
                product[i] = '\0';
        /* Not ready at first (spinning up, a medium being found): wait. */
        for (int i = 0; i < 50 && !ready; i++) {
                if (umass_cmd1(m, tur, sizeof(tur), NULL, 0, 0) == 0) {
                        ready = 1;
                        break;
                }
                umass_sense(m);
                if (m->m_sense != SENSE_NOT_READY &&
                    m->m_sense != SENSE_UNIT_ATTENTION && m->m_sense != 0)
                        break;
                delay(HZ / 5);
        }
        if (!ready) {
                printf("%s: %s %s: not ready\n", usb_name(m->m_dev), vendor,
                    product);
                goto fail;
        }
        memset(buf, 0, 64);
        if ((error = umass_cmd(m, cap10, sizeof(cap10), buf, 8, 1)) != 0)
                goto nocap;
        last = get32be(buf);
        secsize = get32be(buf + 4);
        if (last == 0xffffffffu) {
                memset(buf, 0, 64);
                cap16[13] = 32;                 /* allocation length */
                if ((error = umass_cmd(m, cap16, sizeof(cap16), buf, 32,
                    1)) != 0)
                        goto nocap;
                last = (uint64_t)get32be(buf) << 32 | get32be(buf + 4);
                secsize = get32be(buf + 8);
        }
        if (secsize < 512 || secsize > 4096 || (secsize & (secsize - 1)) != 0)
                goto nocap;
        mutex_unlock(&m->m_cmdlock);
        m->m_bd.bd_secsize = secsize;
        m->m_bd.bd_nsectors = last + 1;
        printf("%s: %s %s, %ju sectors of %u bytes (%ju MB)\n",
            usb_name(m->m_dev), vendor, product, (uintmax_t)(last + 1),
            secsize, (uintmax_t)((last + 1) * secsize / (1024 * 1024)));
        kmem_free(buf, 64);
        return 0;
nocap:
        printf("%s: %s %s: no capacity\n", usb_name(m->m_dev), vendor,
            product);
fail:
        mutex_unlock(&m->m_cmdlock);
        kmem_free(buf, 64);
        return -1;
}

/*
 * A bulk-only SCSI interface: its two bulk endpoints opened, the device
 * made ready, and a disk registered for it.
 */
int
umass_probe(struct usb_dev *ud, const uint8_t *id, size_t len)
{
        uint8_t inep = 0, outep = 0, inburst = 0, outburst = 0;
        uint16_t inmps = 0, outmps = 0;
        uint8_t *last = NULL;
        struct umass *m;
        size_t off;

        if (id[UID_CLASS] != UICLASS_MASS ||
            id[UID_SUBCLASS] != UISUBCLASS_SCSI ||
            id[UID_PROTOCOL] != UIPROTO_BBB)
                return -1;
        /* Its endpoints, and the burst each SuperSpeed companion gives. */
        for (off = id[0]; off + 2 <= len && id[off] >= 2; off += id[off]) {
                const uint8_t *d = id + off;

                if (d[1] == UDESC_INTERFACE)
                        break;
                if (d[1] == UDESC_ENDPOINT && d[0] >= 7 && off + 7 <= len &&
                    (d[UED_ATTRIBUTES] & 3) == UE_BULK) {
                        uint16_t mps = (uint16_t)(d[UED_MAXPACKET] |
                            (d[UED_MAXPACKET + 1] & 0x07) << 8);

                        if ((d[UED_ADDRESS] & UE_DIR_IN) != 0) {
                                inep = d[UED_ADDRESS];
                                inmps = mps;
                                last = &inburst;
                        } else {
                                outep = d[UED_ADDRESS];
                                outmps = mps;
                                last = &outburst;
                        }
                } else if (d[1] == UDESC_SS_COMPANION && d[0] >= 3 &&
                    last != NULL) {
                        *last = d[USSC_MAXBURST];
                        last = NULL;
                }
        }
        if (inep == 0 || outep == 0) {
                printf("%s: mass storage without bulk endpoints\n",
                    usb_name(ud));
                return 0;
        }
        m = kmem_zalloc(sizeof(*m), KM_SLEEP);
        m->m_dev = ud;
        m->m_iface = id[UID_NUMBER];
        mutex_init(&m->m_cmdlock, "umass");
        m->m_cbw = kmem_zalloc(CBW_SIZE, KM_SLEEP);
        m->m_csw = kmem_zalloc(CSW_SIZE, KM_SLEEP);
        if ((m->m_in = usb_bulk_open(ud, inep, inmps, inburst)) == NULL ||
            (m->m_out = usb_bulk_open(ud, outep, outmps, outburst)) == NULL) {
                printf("%s: cannot open its bulk endpoints\n", usb_name(ud));
                return 0;               /* what was opened is kept */
        }
        if (umass_start(m) != 0)
                return 0;
        m->m_bd.bd_maxio = UMASS_MAXIO;
        m->m_bd.bd_ops = &umass_ops;
        m->m_bd.bd_softc = m;
        if (blkdev_register(&m->m_bd, "ud") != 0) {
                printf("%s: no room for another disk\n", usb_name(ud));
                return 0;
        }
        printf("%s: %s\n", m->m_bd.bd_name, usb_name(ud));
        blkdev_disk_added(&m->m_bd);
        return 0;
}
