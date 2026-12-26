/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * Self-tests for PCI and the block drivers (virtio, NVMe, AHCI), against
 * copies of the test disk that tools/mkdisk.c writes: sector n begins
 * with n (64-bit little endian) and "BELKADSK", followed by
 * (n * 7 + offset) mod 256. Writes go only to the scratch area at the
 * end of the disk.
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/blkdev.h>
#include <sys/cred.h>
#include <sys/buf.h>
#include <sys/evdev.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/fbcons.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mkdev.h>
#include <sys/param.h>
#include <sys/random.h>
#include <sys/siphash.h>
#include <sys/stat.h>
#include <sys/strsubr.h>
#include <sys/synch.h>
#include <sys/systm.h>
#include <sys/vfs.h>

#include <machine/atomic.h>

#include <vm/hat.h>
#include <vm/kva.h>
#include <vm/page.h>
#include <vm/pvn.h>

#include "dev/audio/audio.h"
#include "dev/ic/pckbdvar.h"
#include "dev/usb/ukbdvar.h"
#include "dev/usb/usbvar.h"
#include "dev/pci/pcivar.h"
#include "fs/xfs/xfs.h"

#define DISK_SECTORS    16384
#define SCRATCH_FIRST   16000           /* tests may write from here */
#define SECSIZE         512

int selftest_dev(void);

static int failures;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("selftest: %s:%d: %s\n",                 \
                            __FILE__, __LINE__, #expr);                 \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* Nonzero if buf holds nsec sectors of the pattern from sector first. */
static int
pattern_ok(const unsigned char *buf, uint64_t first, size_t nsec)
{
        for (size_t s = 0; s < nsec; s++) {
                const unsigned char *p = buf + s * SECSIZE;
                uint64_t n = first + s, got = 0;

                for (int i = 0; i < 8; i++)
                        got |= (uint64_t)p[i] << (8 * i);
                if (got != n || memcmp(p + 8, "BELKADSK", 8) != 0)
                        return 0;
                for (int i = 16; i < SECSIZE; i++) {
                        if (p[i] != (unsigned char)((n * 7 + (uint64_t)i) &
                            0xff))
                                return 0;
                }
        }
        return 1;
}

static void
test_pci(void)
{
        struct pci_dev *pd = pci_device(0);
        /* A modern-only (0x1042) or transitional (0x1001) block device. */
        struct pci_dev *vd = pci_find(0x1af4, 0x1042, 0);
        int membar = -1;

        CHECK(pci_ndevices() >= 2);
        CHECK(pd != NULL && pd->pd_class == PCI_CLASS_BRIDGE &&
            pd->pd_subclass == PCI_SUBCLASS_BRIDGE_HOST);
        if (vd == NULL)
                vd = pci_find(0x1af4, 0x1001, 0);
        CHECK(vd != NULL);
        if (vd == NULL)
                return;
        CHECK(vd->pd_driver != NULL);
        for (int i = 0; i < PCI_NBARS; i++) {
                if (vd->pd_bar[i].pb_addr != 0 && !vd->pd_bar[i].pb_io &&
                    vd->pd_bar[i].pb_size >= 0x4000)
                        membar = i;
        }
        CHECK(membar >= 0);
        CHECK(pci_msix_count(vd) >= 2);
        CHECK(pci_find_cap(vd, PCI_CAP_VENDOR, 0) != 0);
        CHECK(pci_find_cap(vd, 0x7f, 0) == 0);
}

static struct blkdev *disk;     /* the one under test */

/* A buffer whose pages are not physically adjacent. */
static void
test_scattered_buffer(void)
{
        struct page *pp[3];
        vaddr_t va = kva_alloc(3, KM_SLEEP);
        unsigned char *buf = (unsigned char *)(uintptr_t)va + 100;

        for (int i = 0; i < 3; i++)
                pp[i] = page_alloc(0, PA_ZERO);
        /*
         * Whatever order the allocator gave them in, map them so that the
         * second page does not follow the first in physical memory.
         */
        if (page_to_pa(pp[1]) == page_to_pa(pp[0]) + PAGESIZE) {
                struct page *t = pp[1];

                pp[1] = pp[2];
                pp[2] = t;
        }
        for (int i = 0; i < 3; i++)
                (void)hat_kenter(va + (vaddr_t)i * PAGESIZE,
                    page_to_pa(pp[i]), HAT_WRITE);
        CHECK(page_to_pa(pp[1]) != page_to_pa(pp[0]) + PAGESIZE);
        CHECK(blkdev_read(disk, 1234, buf, 8) == 0);
        CHECK(pattern_ok(buf, 1234, 8));
        hat_kremove(va, 3);
        kva_free(va, 3);
        for (int i = 0; i < 3; i++)
                page_free(pp[i], 0);
}

static void
test_large_block_read(struct blkdev *bd, uint64_t sector, uint64_t disk_sector)
{
        size_t count = blkdev_read_maxio(bd) / SECSIZE + 1;
        size_t bytes = count * SECSIZE + 100;
        unsigned char *buf = kmem_alloc(bytes, KM_SLEEP);

        /* The first request reaches the read limit in an unaligned buffer. */
        CHECK(blkdev_read(bd, sector, buf + 100, count) == 0);
        CHECK(pattern_ok(buf + 100, disk_sector, count));
        kmem_free(buf, bytes);
}

/*
 * blkdev_strategy: transfers started together and ended by b_iodone
 * (from the biodone thread), one split into pieces of the disk's limit,
 * and one out of range ended at once with ENXIO.
 */
#define ASYNC_N         24

static volatile uint32_t async_left;
static struct sema async_all;

static void
async_iodone(struct buf *bp)
{
        if (atomic_add_32_nv(&async_left, -1) == 0)
                vsema(&async_all);
        (void)bp;
}

static void
test_async_io(void)
{
        struct buf *bp[ASYNC_N], big;
        size_t nbig = 2 * blkdev_read_maxio(disk) / SECSIZE + 3;
        unsigned char *data = kmem_alloc(ASYNC_N * 8 * SECSIZE, KM_SLEEP);
        unsigned char *bdata = kmem_alloc(nbig * SECSIZE + 7, KM_SLEEP);

        sema_init(&async_all, 0, "asynctest");
        async_left = ASYNC_N;
        for (int i = 0; i < ASYNC_N; i++) {
                bp[i] = getrbuf(KM_SLEEP);
                bp[i]->b_dev = disk;
                bp[i]->b_blkno = (daddr_t)(300 * i + 7);
                bp[i]->b_data = data + (size_t)i * 8 * SECSIZE;
                bp[i]->b_bcount = 8 * SECSIZE;
                bp[i]->b_ioflags = BIO_READ;
                bp[i]->b_iodone = async_iodone;
        }
        for (int i = 0; i < ASYNC_N; i++)
                blkdev_strategy(bp[i]);
        psema(&async_all);
        for (int i = 0; i < ASYNC_N; i++) {
                CHECK((bp[i]->b_ioflags & BIO_DONE) != 0 &&
                    bp[i]->b_error == 0);
                CHECK(pattern_ok(bp[i]->b_data, 300 * (uint64_t)i + 7, 8));
                freerbuf(bp[i]);
        }

        /* Larger than the read limit twice over, at an odd address. */
        bioinit(&big);
        big.b_dev = disk;
        big.b_blkno = 1001;
        big.b_data = bdata + 7;
        big.b_bcount = nbig * SECSIZE;
        big.b_ioflags = BIO_READ;
        blkdev_strategy(&big);
        CHECK(biowait(&big) == 0 && big.b_resid == 0);
        CHECK(pattern_ok(bdata + 7, 1001, nbig));

        bioinit(&big);
        big.b_dev = disk;
        big.b_blkno = DISK_SECTORS - 1;
        big.b_data = bdata;
        big.b_bcount = 2 * SECSIZE;
        big.b_ioflags = BIO_READ;
        blkdev_strategy(&big);
        CHECK(biowait(&big) == ENXIO && big.b_resid == 2 * SECSIZE);
        kmem_free(data, ASYNC_N * 8 * SECSIZE);
        kmem_free(bdata, nbig * SECSIZE + 7);
}

static void
test_block_io(const char *name)
{
        unsigned char *big = kmem_alloc(200 * SECSIZE, KM_SLEEP);
        unsigned char *w = kmem_alloc(16 * SECSIZE, KM_SLEEP);
        unsigned char one[SECSIZE];
        uint64_t seed = lbolt;

        disk = blkdev_lookup(name);
        CHECK(disk != NULL);
        if (disk == NULL) {
                printf("selftest: no disk %s\n", name);
                goto out;
        }
        CHECK(disk->bd_secsize == SECSIZE &&
            disk->bd_nsectors == DISK_SECTORS);
        CHECK(blkdev_lookup("vd9") == NULL);

        for (uint64_t s = 0; s < 32; s++) {
                CHECK(blkdev_read(disk, s, one, 1) == 0);
                CHECK(pattern_ok(one, s, 1));
        }
        CHECK(blkdev_read(disk, 4000, big, 128) == 0);
        CHECK(pattern_ok(big, 4000, 128));
        CHECK(blkdev_read(disk, 8100, big, 200) == 0);
        CHECK(pattern_ok(big, 8100, 200));
        test_scattered_buffer();
        test_async_io();
        if (strcmp(name, "vd0") == 0)
                test_large_block_read(disk, 6000, 6000);

        /* Out of range. */
        CHECK(blkdev_read(disk, DISK_SECTORS, one, 1) == ENXIO);
        CHECK(blkdev_read(disk, DISK_SECTORS - 2, big, 4) == ENXIO);

        /* Write, read back, flush. */
        for (int i = 0; i < 16 * SECSIZE; i++)
                w[i] = (unsigned char)((uint64_t)i * 13 + seed);
        CHECK(blkdev_write(disk, SCRATCH_FIRST + 100, w, 16) == 0);
        memset(big, 0, 16 * SECSIZE);
        CHECK(blkdev_read(disk, SCRATCH_FIRST + 100, big, 16) == 0);
        CHECK(memcmp(big, w, 16 * SECSIZE) == 0);
        CHECK(blkdev_flush(disk) == 0);
out:
        kmem_free(big, 200 * SECSIZE);
        kmem_free(w, 16 * SECSIZE);
}


/*
 * GPT partitions (kern/subr_gpt.c), on vd3, the test disk with
 * a table written in by tools/mkgpt.c (Makefile, GPT_PARTS): entries 1,
 * 2 and 4, so vd3p1, vd3p2 and vd3p4 and no vd3p3; each partition's
 * sectors are the disk's from its start, in range only; a write to a
 * partition lands in the disk's sector. With the primary header, or
 * then the primary entries, broken, the table is read from the backup;
 * mended, from the primary again.
 */
static void
test_partitions(void)
{
        struct blkdev *d = blkdev_lookup("vd3"), *p1 = blkdev_lookup("vd3p1"),
            *p2 = blkdev_lookup("vd3p2"), *p4 = blkdev_lookup("vd3p4");
        unsigned char *buf = kmem_alloc(4 * SECSIZE, KM_SLEEP);
        unsigned char *w = kmem_alloc(SECSIZE, KM_SLEEP);
        unsigned char *save = kmem_alloc(2 * SECSIZE, KM_SLEEP);
        int backup = -1;

        CHECK(d != NULL && p1 != NULL && p2 != NULL && p4 != NULL);
        CHECK(blkdev_lookup("vd3p3") == NULL);
        if (d == NULL || p1 == NULL || p2 == NULL || p4 == NULL)
                goto out;
        CHECK(p1->bd_parent == d && p1->bd_start == 2048 &&
            p1->bd_nsectors == 2048 && p1->bd_secsize == SECSIZE);
        CHECK(blkdev_read_maxio(p1) == blkdev_read_maxio(d) &&
            p1->bd_maxio == d->bd_maxio);
        CHECK(p2->bd_start == 4096 && p2->bd_nsectors == 8192);
        CHECK(p4->bd_start == 12288 && p4->bd_nsectors == 16000 - 12288 + 1);

        static const struct blkdev_ops no_flush_ops = { 0 };
        struct blkdev no_flush = { .bd_ops = &no_flush_ops };

        CHECK(blkdev_flush(&no_flush) == EOPNOTSUPP);
        CHECK(blkdev_claim(p1, BLKDEV_IN_USE) == 0);
        CHECK(blkdev_claim(d, BLKDEV_RAW_WRITE) == EBUSY);
        CHECK(blkdev_claim(p1, BLKDEV_IN_USE) == EBUSY);
        CHECK(blkdev_claim(p2, BLKDEV_IN_USE) == 0);
        blkdev_unclaim(p2, BLKDEV_IN_USE);
        CHECK(blkdev_claim(d, BLKDEV_RAW_READ) == 0);
        CHECK(blkdev_claim(d, BLKDEV_RAW_READ) == 0);
        blkdev_unclaim(p1, BLKDEV_IN_USE);
        CHECK(blkdev_claim(p1, BLKDEV_EXCLUSIVE) == EBUSY);
        blkdev_unclaim(d, BLKDEV_RAW_READ);
        CHECK(blkdev_claim(p1, BLKDEV_EXCLUSIVE) == EBUSY);
        blkdev_unclaim(d, BLKDEV_RAW_READ);
        CHECK(blkdev_claim(p1, BLKDEV_EXCLUSIVE) == 0);
        CHECK(blkdev_claim(d, BLKDEV_RAW_READ) == EBUSY);
        CHECK(blkdev_gpt_probe(d, &backup) == -1);
        blkdev_unclaim(p1, BLKDEV_EXCLUSIVE);
        CHECK(blkdev_claim(d, BLKDEV_RAW_WRITE) == 0);
        CHECK(blkdev_claim(p1, BLKDEV_IN_USE) == EBUSY);
        blkdev_unclaim(d, BLKDEV_RAW_WRITE);

        CHECK(blkdev_read(p1, 0, buf, 4) == 0 && pattern_ok(buf, 2048, 4));
        test_large_block_read(p1, 0, 2048);
        CHECK(blkdev_read(p2, 100, buf, 1) == 0 && pattern_ok(buf, 4196, 1));
        CHECK(blkdev_read(p2, 8190, buf, 2) == 0 &&
            pattern_ok(buf, 4096 + 8190, 2));
        CHECK(blkdev_read(p2, 8191, buf, 2) == ENXIO);
        CHECK(blkdev_read(p1, 2048, buf, 1) == ENXIO);

        /* A write to the partition, read back through the disk. */
        for (int i = 0; i < SECSIZE; i++)
                w[i] = (unsigned char)(i * 5 + 1);
        CHECK(blkdev_write(p4, 3000, w, 1) == 0);
        CHECK(blkdev_read(d, 12288 + 3000, buf, 1) == 0 &&
            memcmp(buf, w, SECSIZE) == 0);
        CHECK(blkdev_flush(p4) == 0);

        /* The backup table, when the primary header or entries are bad. */
        CHECK(blkdev_gpt_probe(d, &backup) == 3 && backup == 0);
        CHECK(blkdev_read(d, 1, save, 2) == 0);
        memset(buf, 0, SECSIZE);
        CHECK(blkdev_write(d, 1, buf, 1) == 0);
        CHECK(blkdev_gpt_probe(d, &backup) == 3 && backup == 1);
        CHECK(blkdev_write(d, 1, save, 1) == 0);
        memcpy(buf, save + SECSIZE, SECSIZE);
        buf[0] ^= 0xff;                 /* the first entry's type */
        CHECK(blkdev_write(d, 2, buf, 1) == 0);
        CHECK(blkdev_gpt_probe(d, &backup) == 3 && backup == 1);
        CHECK(blkdev_write(d, 2, save + SECSIZE, 1) == 0);
        CHECK(blkdev_gpt_probe(d, &backup) == 3 && backup == 0);
        CHECK(blkdev_gpt_probe(blkdev_lookup("vd0"), &backup) == -1);
out:
        kmem_free(buf, 4 * SECSIZE);
        kmem_free(w, SECSIZE);
        kmem_free(save, 2 * SECSIZE);
}

/*
 * USB: the self-test boot's xHCI controller has a keyboard on a root
 * port, one on a hub on another, and one on a hub on that hub, and a
 * mouse on a root port and a tablet on the first hub. All are found as
 * the controller attaches; the wait is in case they are not. Each is an
 * input event device too, saying what it sends: the tablet an absolute
 * X. The mouse and the tablet are both uhid's (the report protocol):
 * ums takes only a boot mouse whose report descriptor uhid refuses.
 *
 * Then the mouse is unplugged, with a reader open: make test's
 * tools/qemu-test.sh sees the line asking and sends QEMU's monitor
 * device_del. The reader learns at once (a hang-up), and the mouse's
 * unit is free; its evdev is freed when the reader closes. Only USB's
 * devices are counted: the boot has virtio and PS/2 ones too.
 */
static void
test_usb(void)
{
        struct evdev *ev, *mouse = NULL;
        struct evdev_client *c;
        struct pollhead *ph;
        unsigned int mice = 0, kbds = 0, mu = 0;
        short rev = 0;

        for (int i = 0; i < 50 && (ukbd_count() < 3 || uhid_count() < 2);
            i++)
                delay(HZ / 10);
        CHECK(ukbd_count() == 3);
        CHECK(ums_count() == 0);
        CHECK(uhid_count() == 2);       /* the mouse and the tablet */
        for (unsigned int i = 0; i < EVDEV_MAX; i++) {
                if ((ev = evdev_unit(i)) == NULL)
                        continue;       /* units are reused: gaps */
                if ((ev->ev_keys[BTN_LEFT / 8] >> (BTN_LEFT % 8) & 1) != 0 &&
                    (ev->ev_rels[REL_X / 8] >> (REL_X % 8) & 1) != 0 &&
                    ev->ev_id.bustype == BUS_USB) {
                        mice++;
                        mouse = ev;
                        mu = i;
                } else if ((ev->ev_keys[KEY_A / 8] >> (KEY_A % 8) & 1) != 0 &&
                    ev->ev_id.bustype == BUS_USB)
                        kbds++;
        }
        CHECK(mice == 1);
        CHECK(kbds == 3);
        for (unsigned int i = 0; i < EVDEV_MAX; i++)
                if ((ev = evdev_unit(i)) != NULL &&
                    ev->ev_id.bustype == BUS_USB &&
                    (ev->ev_abss[ABS_X / 8] >> (ABS_X % 8) & 1) != 0 &&
                    ev->ev_abs[ABS_X].maximum > 0)
                        mice++;
        CHECK(mice == 2);               /* and the tablet, absolute */

        if (mouse == NULL)
                return;
        if ((ev = evdev_hold(mu)) != mouse) {
                if (ev != NULL)
                        evdev_rele(ev);
                return;
        }
        c = evdev_attach(mouse);
        evdev_rele(mouse);
        printf("selftest: usb: unplug the mouse (device_del usbmouse)\n");
        for (int i = 0; i < 100 && evdev_unit(mu) == mouse; i++)
                delay(HZ / 10);
        CHECK(evdev_unit(mu) != mouse);
        (void)evdev_poll(c, POLLIN, &rev, &ph);
        CHECK(rev == (POLLERR | POLLHUP));
        evdev_detach(c);                /* the mouse freed */
}

/*
 * The USB audio device unplugged while it plays: QEMU's usb-audio, its
 * unit opened and started here, then taken away (QEMU_MONITOR). The
 * open sees it go; the stream was the controller's to free; the close
 * frees the rest.
 */
static void
test_usb_audio(void)
{
        struct audio_device *dev = NULL;
        struct audio_params ap = { { AUDIO_S16LE, 48000, 2 }, 480, 4 };
        struct audio_pos pos;
        struct pollhead *ph;
        unsigned int unit = AUDIO_MAX;
        short rev;

        for (unsigned int i = 0; i < AUDIO_MAX; i++)
                if ((dev = audio_unit(i)) != NULL &&
                    strcmp(dev->au_name, "uaudio") == 0)
                        unit = i;
        CHECK(unit < AUDIO_MAX);
        if (unit == AUDIO_MAX || audio_open(unit, &dev) != 0)
                return;
        CHECK(audio_setparams(dev, &ap) == 0 && audio_start(dev) == 0);
        delay(HZ / 10);
        CHECK(audio_getpos(dev, &pos) == 0 && pos.ap_frames > 0);
        printf("selftest: usb: unplug the audio device "
            "(device_del usbaudio)\n");
        for (int i = 0; i < 100 && audio_unit(unit) == dev; i++)
                delay(HZ / 10);
        CHECK(audio_unit(unit) == NULL);
        (void)audio_poll(dev, POLLOUT, &rev, &ph);
        CHECK(rev == POLLHUP);
        CHECK(audio_getpos(dev, &pos) == ENODEV &&
            audio_start(dev) == ENODEV);
        audio_close(dev);               /* the device freed */
}

/* CRC-32 (libkern/crc32.c): the check value, and in two pieces. */
static void
test_crc32(void)
{
        static const char nine[] = "123456789";

        CHECK(crc32(0, nine, 9) == 0xcbf43926u);
        CHECK(crc32(crc32(0, nine, 4), nine + 4, 5) == 0xcbf43926u);
        CHECK(crc32(0, nine, 0) == 0);
}


/*
 * Recovery from a lost completion (blkdev_lose), on the NVMe and AHCI
 * disks, with the timeout cut to a second: the read times out and the
 * driver resets the controller or the port; the next read works.
 */
static void
test_recovery(const char *name)
{
        struct blkdev *bd = blkdev_lookup(name);
        unsigned char *buf = kmem_alloc(SECSIZE, KM_SLEEP);
        long saved = blkdev_timeout;
        uint64_t start = lbolt;

        CHECK(bd != NULL);
        if (bd == NULL)
                goto out;
        blkdev_timeout = HZ;
        atomic_store_32(&blkdev_lose, 1);
        CHECK(blkdev_read(bd, 10, buf, 1) == ETIMEDOUT);
        CHECK(atomic_load_32(&blkdev_lose) == 0);
        CHECK(lbolt - start >= HZ);
        CHECK(blkdev_read(bd, 11, buf, 1) == 0 && pattern_ok(buf, 11, 1));
        CHECK(blkdev_read(bd, 4000, buf, 1) == 0 && pattern_ok(buf, 4000, 1));
        blkdev_timeout = saved;
out:
        kmem_free(buf, SECSIZE);
}

/*
 * Lost completions among ASYNC_N transfers in flight (blkdev_strategy),
 * with the timeout cut to a second: one in a first half, then three in a
 * second half started half a second later. The first times out
 * (ETIMEDOUT) and its reset fails the three still waiting (EIO); the
 * rest end with their data, and every transfer ends once. The disk
 * works afterwards.
 */
static void
test_recovery_busy(const char *name)
{
        struct blkdev *bd = blkdev_lookup(name);
        struct buf *bp[ASYNC_N];
        unsigned char *data = kmem_alloc(ASYNC_N * 8 * SECSIZE, KM_SLEEP);
        long saved = blkdev_timeout;
        int timedout = 0, ok = 0, failed = 0;

        CHECK(bd != NULL);
        if (bd == NULL)
                goto out;
        blkdev_timeout = HZ;
        sema_init(&async_all, 0, "asynctest");
        async_left = ASYNC_N;
        for (int i = 0; i < ASYNC_N; i++) {
                bp[i] = getrbuf(KM_SLEEP);
                bp[i]->b_dev = bd;
                bp[i]->b_blkno = (daddr_t)(211 * i + 5);
                bp[i]->b_data = data + (size_t)i * 8 * SECSIZE;
                bp[i]->b_bcount = 8 * SECSIZE;
                bp[i]->b_ioflags = BIO_READ;
                bp[i]->b_iodone = async_iodone;
        }
        atomic_store_32(&blkdev_lose, 1);
        for (int i = 0; i < ASYNC_N / 2; i++)
                blkdev_strategy(bp[i]);
        delay(HZ / 2);
        atomic_store_32(&blkdev_lose, 3);
        for (int i = ASYNC_N / 2; i < ASYNC_N; i++)
                blkdev_strategy(bp[i]);
        psema(&async_all);
        CHECK(atomic_load_32(&blkdev_lose) == 0);
        for (int i = 0; i < ASYNC_N; i++) {
                CHECK((bp[i]->b_ioflags & BIO_DONE) != 0);
                if (bp[i]->b_error == ETIMEDOUT)
                        timedout++;
                else if (bp[i]->b_error == EIO)
                        failed++;
                else if (bp[i]->b_error == 0 &&
                    pattern_ok(bp[i]->b_data, 211 * (uint64_t)i + 5, 8))
                        ok++;
                freerbuf(bp[i]);
        }
        CHECK(timedout == 1 && failed == 3 && ok == ASYNC_N - 4);
        CHECK(async_left == 0);
        blkdev_timeout = saved;
        CHECK(blkdev_read(bd, 11, data, 1) == 0 && pattern_ok(data, 11, 1));
        CHECK(blkdev_flush(bd) == 0);
        printf("selftest: %s: 4 lost completions among %d: %d timed out, "
            "%d failed, %d done\n", name, ASYNC_N, timedout, failed, ok);
out:
        blkdev_timeout = saved;
        kmem_free(data, ASYNC_N * 8 * SECSIZE);
}

/*
 * A queued command that fails among ASYNC_N in flight, on AHCI with NCQ:
 * one of the second half is sent past the end of the disk
 * (blkdev_badlba). It alone fails (EIO), the rest end with their data,
 * the disk is not reset (NCQ error recovery), and it works afterwards.
 */
static void
test_ncq_error(const char *name)
{
        struct blkdev *bd = blkdev_lookup(name);
        struct buf *bp[ASYNC_N];
        unsigned char *data = kmem_alloc(ASYNC_N * 8 * SECSIZE, KM_SLEEP);
        uint32_t resets;
        int ok = 0, failed = 0;

        CHECK(bd != NULL);
        if (bd == NULL)
                goto out;
        resets = bd->bd_resets;
        sema_init(&async_all, 0, "asynctest");
        async_left = ASYNC_N;
        for (int i = 0; i < ASYNC_N; i++) {
                bp[i] = getrbuf(KM_SLEEP);
                bp[i]->b_dev = bd;
                bp[i]->b_blkno = (daddr_t)(211 * i + 5);
                bp[i]->b_data = data + (size_t)i * 8 * SECSIZE;
                bp[i]->b_bcount = 8 * SECSIZE;
                bp[i]->b_ioflags = BIO_READ;
                bp[i]->b_iodone = async_iodone;
        }
        for (int i = 0; i < ASYNC_N; i++) {
                if (i == ASYNC_N / 2)
                        atomic_store_32(&blkdev_badlba, 1);
                blkdev_strategy(bp[i]);
        }
        psema(&async_all);
        CHECK(atomic_load_32(&blkdev_badlba) == 0);
        for (int i = 0; i < ASYNC_N; i++) {
                CHECK((bp[i]->b_ioflags & BIO_DONE) != 0);
                if (bp[i]->b_error == EIO)
                        failed++;
                else if (bp[i]->b_error == 0 &&
                    pattern_ok(bp[i]->b_data, 211 * (uint64_t)i + 5, 8))
                        ok++;
                freerbuf(bp[i]);
        }
        CHECK(failed == 1 && ok == ASYNC_N - 1);
        CHECK(bd->bd_resets == resets);
        CHECK(async_left == 0);
        CHECK(blkdev_read(bd, 11, data, 1) == 0 && pattern_ok(data, 11, 1));
        CHECK(blkdev_flush(bd) == 0);
        printf("selftest: %s: a queued command failed among %d: %d failed, "
            "%d done, %u resets\n", name, ASYNC_N, failed, ok,
            bd->bd_resets - resets);
out:
        kmem_free(data, ASYNC_N * 8 * SECSIZE);
}

/* Several threads reading at once, from different sectors. */
#define READERS         8
#define READS           100

static struct sema readers_done;
static volatile uint32_t read_errors, reads_done;

static void
reader_thread(void *arg)
{
        uint32_t seed = (uint32_t)(uintptr_t)arg * 2654435761u + 1u;
        unsigned char *buf = kmem_alloc(16 * SECSIZE, KM_SLEEP);

        for (int i = 0; i < READS; i++) {
                uint64_t sector;
                size_t n;

                seed = seed * 1103515245u + 12345u;
                n = 1 + (seed >> 8) % 16;
                seed = seed * 1103515245u + 12345u;
                sector = (seed >> 8) % (SCRATCH_FIRST - 16);
                if (blkdev_read(disk, sector, buf, n) != 0 ||
                    !pattern_ok(buf, sector, n))
                        atomic_inc_32_nv(&read_errors);
                atomic_inc_32_nv(&reads_done);
        }
        kmem_free(buf, 16 * SECSIZE);
        vsema(&readers_done);
}

static void
test_concurrent_reads(void)
{
        uint64_t start = lbolt;

        if (disk == NULL)
                return;
        sema_init(&readers_done, 0, "readers");
        read_errors = reads_done = 0;
        for (uintptr_t i = 0; i < READERS; i++)
                (void)kthread_create(reader_thread, (void *)i, PRI_KERNEL,
                    "reader");
        /* Flushes meanwhile: on AHCI, each waits for the queue to drain. */
        for (int i = 0; i < 20; i++)
                CHECK(blkdev_flush(disk) == 0);
        for (int i = 0; i < READERS; i++)
                psema(&readers_done);
        CHECK(reads_done == READERS * READS);
        CHECK(read_errors == 0);
        printf("selftest: %s: %u concurrent reads in %ju ticks, %u bad\n",
            disk->bd_name, reads_done, (uintmax_t)(lbolt - start), read_errors);
}

/* The random numbers: the cipher is right, and no two draws alike. */
static void
test_random(void)
{
        uint8_t a[64], b[64], z[64];

        memset(z, 0, sizeof(z));
        CHECK(rnd_selftest());
        rnd_get(a, sizeof(a));
        rnd_add("selftest", 8);
        rnd_get(b, sizeof(b));
        CHECK(memcmp(a, b, sizeof(a)) != 0 && memcmp(a, z, sizeof(a)) != 0 &&
            memcmp(b, z, sizeof(b)) != 0);
        rnd_get(a, sizeof(a));
        CHECK(memcmp(a, b, sizeof(a)) != 0);
}

/*
 * SipHash-2-4: the paper's vector (key 00..0f, message 00..0e), and the
 * empty message at each length below a word.
 */
static void
test_siphash(void)
{
        uint8_t key[SIPHASH_KEYLEN], msg[15];

        for (int i = 0; i < 16; i++)
                key[i] = (uint8_t)i;
        for (int i = 0; i < 15; i++)
                msg[i] = (uint8_t)i;
        CHECK(siphash24(key, msg, 15) == 0xa129ca6149be45e5ULL);
        CHECK(siphash24(key, msg, 0) == 0x726fdb47dd0e0e31ULL);
        CHECK(siphash24(key, msg, 8) == 0x93f5f5799a932462ULL);
}

#define RECOVERY_BLOCKS 16
#define RECOVERY_LAST_AG 12
#define RECOVERY_MULTI_BLOCKS (RECOVERY_BLOCKS + RECOVERY_LAST_AG)
#define RECOVERY_LOG_FIRST 4
#define RECOVERY_LOG_BLOCKS 4
#define RECOVERY_HOME 10
#define RECOVERY_WINDOW_BLOCKS 12

static struct {
        unsigned char volatile_data[RECOVERY_MULTI_BLOCKS * XFS_BLOCK_SIZE];
        unsigned char durable[RECOVERY_MULTI_BLOCKS * XFS_BLOCK_SIZE];
        unsigned char *large, *large_durable;
        size_t large_size;
        unsigned window_fsb;
        int track;             /* flushes copy only what was written since the last */
        unsigned ndirty;       /* ranges in dirty, or more than fit */
        size_t dirty[32][2];
        unsigned char *touched; /* per 4 KiB block of large: written since cleared */
        uint64_t steps[8];      /* byte offsets, or UINT64_MAX for flush */
        size_t step_bytes[8];   /* byte counts for write steps */
        unsigned fail, step;
        int trace_reads;
        uint64_t fail_read;
        unsigned reads;
        size_t first_read_bytes;
} recovery_disk;

static uint64_t
recovery_test_backed_sector(struct blkdev *bd, uint64_t sector, size_t n, size_t sectors)
{
        if (recovery_disk.window_fsb != 0) {
                unsigned step = XFS_BLOCK_SIZE / bd->bd_secsize;
                uint64_t first = (uint64_t)recovery_disk.window_fsb * step;
                unsigned length = RECOVERY_WINDOW_BLOCKS * step;

                if (sector >= first && sector - first < length) {
                        if (n > length - (sector - first))
                                return UINT64_MAX;
                        return sectors - length + sector - first;
                }
        }
        return sector;
}

static int
recovery_test_read(struct blkdev *bd, uint64_t sector, void *buf, size_t n)
{
        const unsigned char *media = recovery_disk.large != NULL ?
            recovery_disk.large : recovery_disk.volatile_data;
        const size_t bytes = recovery_disk.large != NULL ?
            recovery_disk.large_size : sizeof(recovery_disk.volatile_data);
        const size_t sectors = bytes / bd->bd_secsize;

        sector = recovery_test_backed_sector(bd, sector, n, sectors);
        if (sector >= sectors || n > sectors - sector)
                return EIO;
        memcpy(buf, media + sector * bd->bd_secsize, n * bd->bd_secsize);
        if (recovery_disk.trace_reads) {
                if (recovery_disk.reads++ == 0)
                        recovery_disk.first_read_bytes = n * bd->bd_secsize;
                if (recovery_disk.fail_read >= sector &&
                    recovery_disk.fail_read - sector < n)
                        return EIO;
        }
        return 0;
}

static int
recovery_test_step(uint64_t step)
{
        if (recovery_disk.step < sizeof(recovery_disk.steps) / sizeof(recovery_disk.steps[0]))
                recovery_disk.steps[recovery_disk.step] = step;
        return ++recovery_disk.step == recovery_disk.fail ? EIO : 0;
}

static int
recovery_test_write(struct blkdev *bd, uint64_t sector, const void *buf, size_t n)
{
        unsigned char *media = recovery_disk.large != NULL ?
            recovery_disk.large : recovery_disk.volatile_data;
        const size_t bytes = recovery_disk.large != NULL ?
            recovery_disk.large_size : sizeof(recovery_disk.volatile_data);
        const size_t sectors = bytes / bd->bd_secsize;
        uint64_t backed = recovery_test_backed_sector(bd, sector, n, sectors);

        if (backed >= sectors || n > sectors - backed)
                return EIO;
        uint64_t offset = sector * bd->bd_secsize;
        unsigned step = recovery_disk.step;
        int error = recovery_test_step(offset);

        if (step < sizeof(recovery_disk.step_bytes) / sizeof(recovery_disk.step_bytes[0]))
                recovery_disk.step_bytes[step] = n * bd->bd_secsize;

        if (error == 0)
                memcpy(media + backed * bd->bd_secsize, buf, n * bd->bd_secsize);
        if (error == 0 && recovery_disk.touched != NULL && recovery_disk.large != NULL)
                for (uint64_t b = backed * bd->bd_secsize / XFS_BLOCK_SIZE;
                    b <= ((backed + n) * bd->bd_secsize - 1) / XFS_BLOCK_SIZE; b++)
                        recovery_disk.touched[b] = 1;
        if (error == 0 && recovery_disk.track &&
            recovery_disk.ndirty < sizeof(recovery_disk.dirty) / sizeof(recovery_disk.dirty[0])) {
                recovery_disk.dirty[recovery_disk.ndirty][0] = backed * bd->bd_secsize;
                recovery_disk.dirty[recovery_disk.ndirty][1] = n * bd->bd_secsize;
        }
        if (error == 0 && recovery_disk.track)
                recovery_disk.ndirty++;
        return error;
}

static int
recovery_test_flush(struct blkdev *bd __unused)
{
        int error = recovery_test_step(UINT64_MAX);

        if (error == 0 && recovery_disk.large != NULL && recovery_disk.track &&
            recovery_disk.ndirty <= sizeof(recovery_disk.dirty) / sizeof(recovery_disk.dirty[0])) {
                for (unsigned i = 0; i < recovery_disk.ndirty; i++)
                        memcpy(recovery_disk.large_durable + recovery_disk.dirty[i][0],
                            recovery_disk.large + recovery_disk.dirty[i][0],
                            recovery_disk.dirty[i][1]);
        } else if (error == 0 && recovery_disk.large != NULL)
                memcpy(recovery_disk.large_durable, recovery_disk.large, recovery_disk.large_size);
        else if (error == 0)
                memcpy(recovery_disk.durable, recovery_disk.volatile_data,
                    sizeof(recovery_disk.durable));
        if (error == 0)
                recovery_disk.ndirty = 0;
        return error;
}

static void
recovery_test_be32(unsigned char *p, uint32_t value)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (unsigned char)(value >> (24 - 8 * i));
}

static void
recovery_test_be64(unsigned char *p, uint64_t value)
{
        recovery_test_be32(p, (uint32_t)(value >> 32));
        recovery_test_be32(p + 4, (uint32_t)value);
}

/*
 * The size of every buffer a record's payload is built in, by
 * recovery_test_op and its callers, which do not check: the largest,
 * a buffer item of two chunks and another of one, is 532 bytes, and
 * overran 512 into the caller's frame. recovery_test_record_sized
 * checks each payload's length against it.
 */
#define RECOVERY_PAYLOAD        1024

static unsigned char *
recovery_test_op(unsigned char *p, uint32_t tid, unsigned flags,
    const void *bytes, unsigned length)
{
        recovery_test_be32(p, tid);
        recovery_test_be32(p + 4, length);
        p[8] = XFS_LOG_TRANS;
        p[9] = (unsigned char)flags;
        if (length != 0)
                memcpy(p + 12, bytes, length);
        return p + 12 + length;
}

static const unsigned char recovery_test_checkpoint[16] = {
        'N', 'A', 'R', 'T', XFS_CHECKPOINT, 0, 0, 0, 0, 0, 0, 0, 2
};

static const unsigned char recovery_test_item[] = {
        XFS_LI_BUF & 255, XFS_LI_BUF >> 8, 2, 0
};

static void
recovery_test_record_sized(unsigned char *log, unsigned ss, unsigned ring, unsigned size,
    uint64_t lsn, uint64_t tail, uint32_t previous, const unsigned char *data,
    size_t length, unsigned ops)
{
        /* The record's payload was built in a RECOVERY_PAYLOAD buffer. */
        CHECK(length <= RECOVERY_PAYLOAD);
        unsigned char record[XFS_BLOCK_SIZE];
        unsigned slot = (uint32_t)lsn;
        unsigned headers = (size + 32767) / 32768;
        int count = xfs_log_encode_clean(record, sizeof(record),
            recovery_disk.volatile_data + 32, ss, ring, size, lsn, tail);

        CHECK(count > 0);
        if (count < 0)
                return;
        recovery_test_be32(record + 36, previous);
        recovery_test_be32(record + 40, ops);
        memcpy(record + 44, data, 4);
        memcpy(record + headers * XFS_LOG_BASIC, data, length);
        recovery_test_be32(record + headers * XFS_LOG_BASIC,
            (uint32_t)(lsn >> 32) + (slot + headers >= ring));
        /* The synthetic transaction payload uses V4's optional zero checksum. */
        memset(record + 32, 0, 4);
        for (int i = 0; i < count; i++)
                memcpy(log + ((slot + i) % ring) * XFS_LOG_BASIC,
                    record + i * XFS_LOG_BASIC, XFS_LOG_BASIC);
}

static void
recovery_test_record(unsigned char *log, unsigned ss, uint64_t lsn,
    uint64_t tail, uint32_t previous, const unsigned char *data,
    size_t length, unsigned ops)
{
        unsigned ring = RECOVERY_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

        recovery_test_record_sized(log, ss, ring, 32768, lsn, tail, previous, data, length, ops);
}

static void
recovery_test_image(unsigned ss, int full, int wrap)
{
        unsigned char *sb = recovery_disk.volatile_data;
        unsigned char *agi = sb + 2 * ss;
        unsigned char *log = sb + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        unsigned ring = RECOVERY_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        unsigned slot = ss == 512 ? ring - (wrap ? 3 : 5) : ring - 16;
        uint64_t lsn = (UINT64_C(1) << 32) | slot;
        unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, *p = payload;

        memset(sb, 0, sizeof(recovery_disk.volatile_data));
        memcpy(sb, "XFSB", 4);
        recovery_test_be32(sb + 4, XFS_BLOCK_SIZE);
        recovery_test_be32(sb + 12, RECOVERY_BLOCKS);
        recovery_test_be32(sb + 52, RECOVERY_LOG_FIRST);
        recovery_test_be32(sb + 60, 128);
        recovery_test_be32(sb + 84, RECOVERY_BLOCKS);
        recovery_test_be32(sb + 88, 1);
        recovery_test_be32(sb + 96, RECOVERY_LOG_BLOCKS);
        recovery_test_be32(sb + 100, ((XFS_V4_DIRV2 | XFS_V4_LOGV2 |
            XFS_V4_NLINK | 4) << 16) | ss);
        recovery_test_be32(sb + 104, (256u << 16) | 16);
        recovery_test_be32(sb + 132, 64);
        sb[120] = 12;
        sb[121] = ss == 512 ? 9 : 12;
        sb[122] = 8;
        sb[123] = sb[124] = 4;
        recovery_test_be32(agi, XFS_AGI_MAGIC);
        recovery_test_be32(agi + 4, 1);
        recovery_test_be32(agi + 12, RECOVERY_BLOCKS);
        recovery_test_be32(agi + 16, 64);
        memset(agi + XFS_AGI_UNLINK, 0xff, XFS_AGI_BUCKETS * 4);
        for (unsigned i = 0; i < slot; i++)
                recovery_test_be32(log + i * XFS_LOG_BASIC, 1);
        p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
        p = recovery_test_op(p, 1, 0, recovery_test_checkpoint, 16);
        p = recovery_test_op(p, 1, 0, recovery_test_item, 4);
        p = recovery_test_op(p, 1, 0, "redoitem", 8);
        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        recovery_test_record(log, ss, lsn, full ? UINT64_C(1) << 32 : lsn,
            UINT32_MAX, payload, (size_t)(p - payload), 5);
        memcpy(recovery_disk.durable, sb, sizeof(recovery_disk.durable));
        recovery_disk.step = 0;
}

struct recovery_test_visits {
        unsigned count;
        int fail;
};

static int
recovery_test_visit(void *arg, uint32_t tid, const struct xfs_log_region *r)
{
        struct recovery_test_visits *visits = arg;

        visits->count++;
        if (tid != 1 || r == NULL || r->length != sizeof(recovery_test_item) ||
            memcmp(r->bytes, recovery_test_item, sizeof(recovery_test_item)) != 0 ||
            r->next == NULL || r->next->length != 8 || r->next->next != NULL ||
            memcmp(r->next->bytes, "redoitem", 8) != 0)
                return EINVAL;
        return visits->fail;
}

static void
test_xfs_log_walk(struct xfs_mount *xm)
{
        unsigned char *log = recovery_disk.volatile_data + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        unsigned ring = RECOVERY_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        uint64_t tail = (UINT64_C(1) << 32) | (ring - 1);
        uint64_t last = (UINT64_C(2) << 32) | 1;

        for (unsigned fault = 0; fault < 5; fault++) {
                unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, *p = payload;
                struct recovery_test_visits visits = { 0, fault == 4 ? ENOMEM : 0 };
                struct xfs_recovery *r;

                recovery_test_image(512, 0, 1);
                memset(log, 0, ring * XFS_LOG_BASIC);
                for (unsigned i = 3; i < ring; i++)
                        recovery_test_be32(log + i * XFS_LOG_BASIC, 1);

                p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
                p = recovery_test_op(p, 1, 0, recovery_test_checkpoint, 16);
                p = recovery_test_op(p, 1, 0, recovery_test_item, 4);
                p = recovery_test_op(p, 1, XFS_LOG_CONTINUE, "redo", 4);
                recovery_test_record(log, 512, tail, tail, UINT32_MAX,
                    payload, (size_t)(p - payload), 4);

                memset(payload, 0, sizeof(payload));
                p = recovery_test_op(payload, 2, XFS_LOG_START, NULL, 0);
                p = recovery_test_op(p, 1, fault == 3 ? 0 :
                    XFS_LOG_RESUME | XFS_LOG_END, "item", 4);
                p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
                recovery_test_record(log, 512, last, tail,
                    fault == 1 ? ring - 2 : ring - 1, payload, (size_t)(p - payload), 3);
                if (fault == 2)
                        log[(ring - 1) * XFS_LOG_BASIC + 32] = 1;

                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_walk(r, recovery_test_visit, &visits) ==
                    (fault == 0 ? 0 : fault == 4 ? ENOMEM : EIO));
                CHECK(visits.count == (fault == 0 || fault == 4 ? 1u : 0u));
                if (fault != 0)
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                CHECK(recovery_disk.step == 0);
                xfs_recovery_end(r);
        }
}

/* Stamp one device sector of the journal as if a writer had flushed it. */
static void
recovery_test_stray(unsigned char *log, unsigned block, unsigned ss, uint32_t cycle)
{
        for (unsigned i = 0; i < ss / XFS_LOG_BASIC; i++)
                recovery_test_be32(log + (block + i) * XFS_LOG_BASIC, cycle);
}

/*
 * A writer flushes a record body before its header, so a crash can leave
 * new-cycle sectors past the head. The strict scan refuses them; the
 * tolerant one finds the same head when they lie within one record's span
 * after it, wrapped or not, and refuses a stray in the header's slot or
 * beyond that span. Recovery restamps what it accepted before it writes.
 */
static void
test_xfs_unpublished_head(struct xfs_mount *xm)
{
        unsigned char *log = recovery_disk.volatile_data + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        const unsigned ring = RECOVERY_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        const unsigned sizes[] = { 512, 4096 };
        const unsigned secsize = xm->dev->bd_secsize;
        const uint64_t sectors = xm->dev->bd_nsectors;

        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                const unsigned ss = sizes[i], step = ss / XFS_LOG_BASIC;
                /* The image's record ends here, in the first lap. */
                const unsigned head = ss == 512 ? ring - 1 : ring - 8;
                struct xfs_recovery *r0 = NULL;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = RECOVERY_BLOCKS * XFS_BLOCK_SIZE / ss;
                for (unsigned scenario = 0; scenario < 6; scenario++) {
                        struct xfs_recovery *r;
                        int good = scenario < 3;

                        recovery_test_image(ss, 0, 1);
                        switch (scenario) {
                        case 0:         /* nothing past the head */
                                break;
                        case 1:         /* a body wrapped to the start of the ring */
                                recovery_test_stray(log, 0, ss, 2);
                                if (ss == 512)
                                        recovery_test_stray(log, 2, ss, 2);
                                break;
                        case 2:         /* the last sector the span allows */
                                recovery_test_stray(log, 16 - step - (ring - head), ss, 2);
                                break;
                        case 3:         /* the header's own slot */
                                recovery_test_stray(log, head, ss, 1);
                                break;
                        case 4:         /* just past the span */
                                recovery_test_stray(log, 16 - (ring - head), ss, 2);
                                break;
                        case 5:         /* a cycle no writer has reached */
                                recovery_test_stray(log, 0, ss, 3);
                                break;
                        }
                        memcpy(recovery_disk.durable, recovery_disk.volatile_data,
                            sizeof(recovery_disk.durable));
                        CHECK(xfs_recovery_begin(xm, &r) == (scenario == 0 ? 0 : EIO));
                        if (r != NULL)
                                xfs_recovery_end(r);
                        recovery_disk.step = 0;
                        CHECK(xfs_recovery_begin_unpublished(xm, &r) == (good ? 0 : EIO));
                        CHECK(xfs_clean_log(xm) == EIO);
                        if (r == NULL) {
                                CHECK(recovery_disk.step == 0);
                                continue;
                        }
                        CHECK(r->head == ring + head && r->marker_first == head / step);
                        /* Begin restamped the leftovers, so the strict scan now agrees. */
                        CHECK((recovery_disk.step == 0) == (scenario == 0));
                        xfs_recovery_end(r);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r != NULL) {
                                CHECK(r->head == ring + head);
                                xfs_recovery_end(r);
                        }
                }

                /* After a clean record the same leftovers keep the journal clean. */
                const unsigned slot = head - (ss == 512 ? 2 : 8);
                const uint64_t lsn = (UINT64_C(1) << 32) | slot;

                recovery_test_image(ss, 0, 1);
                CHECK(xfs_log_encode_clean(log + slot * XFS_LOG_BASIC,
                    (ring - slot) * XFS_LOG_BASIC, recovery_disk.volatile_data + 32, ss,
                    ring, 32768, lsn, lsn) == (int)(head - slot));
                CHECK(xfs_clean_log(xm) == 0);
                recovery_test_stray(log, 0, ss, 2);
                CHECK(xfs_clean_log(xm) == 0);
                /* A writer's open restamps them before its first record. */
                CHECK(xfs_log_open(xm) == 0);
                if (xm->log != NULL)
                        (void)xfs_log_close(xm, 0);
                CHECK(xfs_be32(log) == 1);
                CHECK(xfs_recovery_begin(xm, &r0) == EALREADY);
                if (r0 != NULL)
                        xfs_recovery_end(r0);
                recovery_test_stray(log, ring - step, ss, 1);
                CHECK(xfs_clean_log(xm) == EIO);
        }
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        recovery_disk.step = 0;
}

static unsigned char *
recovery_test_buffer(unsigned char *p, unsigned vectors, unsigned flags,
    unsigned sectors, unsigned block, unsigned map)
{
        unsigned char format[24] = {
                XFS_LI_BUF & 255, XFS_LI_BUF >> 8, (unsigned char)vectors
        };

        format[4] = (unsigned char)flags;
        format[5] = (unsigned char)(flags >> 8);
        format[6] = (unsigned char)sectors;
        format[8] = (unsigned char)block;
        format[16] = 1;
        for (unsigned i = 0; i < 4; i++)
                format[20 + i] = (unsigned char)(map >> (8 * i));
        return recovery_test_op(p, 1, 0, format, sizeof(format));
}

static void
recovery_test_buffers_image(unsigned fault)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, bytes[2 * XFS_BUF_CHUNK];
        unsigned char header[sizeof(recovery_test_checkpoint)];
        uint64_t tail = UINT64_C(1) << 32;
        const unsigned home = RECOVERY_HOME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

        recovery_test_image(512, 0, 1);
        memset(log, 0, RECOVERY_LOG_BLOCKS * XFS_BLOCK_SIZE);
        memset(media + RECOVERY_HOME * XFS_BLOCK_SIZE, 'h', 2 * XFS_LOG_BASIC);
        memcpy(header, recovery_test_checkpoint, sizeof(header));

        for (unsigned phase = 0; phase < 3; phase++) {
                unsigned char *p = payload;
                unsigned ops;

                memset(payload, 0, sizeof(payload));
                p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
                header[12] = phase == 0 ? 3 : phase == 1 ? 3 : 4;
                p = recovery_test_op(p, 1, 0, header, sizeof(header));

                if (phase == 0) {
                        p = recovery_test_buffer(p, 3, 0, 2, home, 0x81);
                        memset(bytes, 'A', sizeof(bytes));
                        p = recovery_test_op(p, 1, 0, bytes, XFS_BUF_CHUNK);
                        p = recovery_test_op(p, 1, 0, bytes, XFS_BUF_CHUNK);
                        ops = 6;
                } else if (phase == 1) {
                        p = recovery_test_buffer(p, 1, XFS_BLF_CANCEL, 2, home, 0);
                        p = recovery_test_buffer(p, 2, 0, 2, home, 1);
                        memset(bytes, 'C', sizeof(bytes));
                        p = recovery_test_op(p, 1, 0, bytes, XFS_BUF_CHUNK);
                        ops = 6;
                } else {
                        unsigned flags = fault == 1 ? XFS_BLF_INODE_BUF : 0;
                        unsigned block = fault == 2 ? RECOVERY_LOG_FIRST * 8 : home;

                        p = recovery_test_buffer(p, 2, flags, 2, block, fault == 3 ? 5 : 4);
                        memset(bytes, 'R', sizeof(bytes));
                        p = recovery_test_op(p, 1, 0, bytes,
                            fault == 3 ? sizeof(bytes) : XFS_BUF_CHUNK);
                        p = recovery_test_buffer(p, 2, 0, 1, home + 1, 2);
                        memset(bytes, 'S', sizeof(bytes));
                        p = recovery_test_op(p, 1, 0, bytes, XFS_BUF_CHUNK);
                        ops = 7;
                }
                p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
                recovery_test_record(log, 512, tail | (phase * 2), tail,
                    phase == 0 ? UINT32_MAX : (phase - 1) * 2,
                    payload, (size_t)(p - payload), ops);
        }
        memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
}

static void
test_xfs_buffer_replay(struct xfs_mount *xm)
{
        const unsigned home = RECOVERY_HOME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

        for (unsigned fault = 0; fault < 4; fault++) {
                struct xfs_recovery *r;
                struct xfs_replay_buffers *plan;

                recovery_test_buffers_image(fault);
                recovery_disk.fail = 0;
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_stage_buffers(r, &plan) ==
                    (fault == 0 ? 0 : EIO));
                CHECK(recovery_disk.step == 0);
                if (plan != NULL) {
                        size_t count;
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(plan, &count);

                        CHECK(count == 2);
                        if (count == 2) {
                                const unsigned char *a = writes[0].data;
                                const unsigned char *b = writes[1].data;

                                CHECK(writes[0].sector == home && writes[1].sector == home + 1);
                                CHECK(writes[0].sectors == 1 && writes[1].sectors == 1);
                                for (unsigned i = 0; i < XFS_LOG_BASIC; i++) {
                                        CHECK(a[i] == (i / XFS_BUF_CHUNK == 2 ? 'R' : 'h'));
                                        CHECK(b[i] == (i / XFS_BUF_CHUNK == 1 ? 'S' : 'h'));
                                }
                                CHECK(recovery_disk.durable[home * XFS_LOG_BASIC + 256] == 'h');
                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(recovery_disk.durable[home * XFS_LOG_BASIC + 256] == 'R');
                                CHECK(xfs_clean_log(xm) == 0);
                        }
                        xfs_recovery_free_buffers(plan);
                } else {
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        CHECK(recovery_disk.step == 0);
                }
                xfs_recovery_end(r);
        }
}

static void
recovery_test_le32(unsigned char *p, uint32_t value)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (unsigned char)(value >> (8 * i));
}

static void
recovery_test_inode_image(unsigned scenario)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        const unsigned home = RECOVERY_HOME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        uint64_t tail = UINT64_C(1) << 32;
        unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, *p = payload;
        unsigned char checkpoint[sizeof(recovery_test_checkpoint)];
        unsigned char inode_format[56] = { 0 }, core[XFS_DINODE_CORE] = { 0 };
        unsigned char bytes[XFS_BUF_CHUNK] = { 0 }, fork[40] = { 0 };
        static const unsigned char short_attr[12] = {
                0, 9, 1, 0, 1, 1, 0, 'n', 'v'
        };
        int btree = scenario == 0, local = scenario == 5;

        recovery_test_image(512, 0, 1);
        memset(log, 0, RECOVERY_LOG_BLOCKS * XFS_BLOCK_SIZE);
        memcpy(checkpoint, recovery_test_checkpoint, sizeof(checkpoint));
        checkpoint[12] = local ? 8 : 7;
        p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
        p = recovery_test_op(p, 1, 0, checkpoint, sizeof(checkpoint));
        p = recovery_test_buffer(p, 2, XFS_BLF_INODE_BUF, 1, home, 1);
        recovery_test_be32(bytes + XFS_DINODE_CORE, scenario == 3 ? home * 2 : home * 2 + 2);
        p = recovery_test_op(p, 1, 0, bytes, sizeof(bytes));

        recovery_test_le32(inode_format, XFS_LI_INODE | ((local ? 4u : 3u) << 16));
        recovery_test_le32(inode_format + 4, XFS_ILOG_CORE |
            (local ? XFS_ILOG_DDATA | XFS_ILOG_ADATA :
                btree ? XFS_ILOG_DBROOT : XFS_ILOG_DEXT));
        recovery_test_le32(inode_format + 8, ((local ? 6u : btree ? 40u : 16u) << 16) | (local ? 9u : 0));
        recovery_test_le32(inode_format + 16, home * 2 + (scenario == 4));
        recovery_test_le32(inode_format + 40, home);
        recovery_test_le32(inode_format + 48, 1);
        p = recovery_test_op(p, 1, 0, inode_format, sizeof(inode_format));
        recovery_test_record(log, 512, tail, tail, UINT32_MAX,
            payload, (size_t)(p - payload), 5);

        memset(payload, 0, sizeof(payload));
        recovery_test_le32(core, XFS_INODE_MAGIC | ((local ? 0120777u : 0100644u) << 16));
        core[4] = 2;
        core[5] = local ? XFS_LOCAL : btree ? XFS_BTREE : XFS_EXTENTS;
        core[30] = 9;
        recovery_test_le32(core + 56, local ? 6 : XFS_BLOCK_SIZE);
        recovery_test_le32(core + 64, local ? 0 : btree ? 2 : 1);
        recovery_test_le32(core + 76, local ? 0 : 1);
        if (local) {
                core[82] = 15;
                core[83] = XFS_LOCAL;
        }
        p = recovery_test_op(payload, 1, 0, core, sizeof(core));
        if (local) {
                memcpy(fork, "target", 6);
        } else if (btree) {
                memcpy(fork, "BMAP", 4);
                recovery_test_be32(fork + 4, (1u << 16) | 1);
                memset(fork + 8, 0xff, 16);
                recovery_test_be32(fork + 36, 11);
        } else {
                recovery_test_be32(fork + 12, (11u << 21) | 1);
        }
        p = recovery_test_op(p, 1, 0, fork, local ? 8 : btree ? 40 : 16);
        if (local)
                p = recovery_test_op(p, 1, 0, short_attr, sizeof(short_attr));
        p = recovery_test_buffer(p, 2, XFS_BLFT_DINO << XFS_BLFT_SHIFT, 1, home, 1);
        memset(bytes, 0, sizeof(bytes));
        recovery_test_be32(bytes, (XFS_INODE_MAGIC << 16) | 0100600u);
        bytes[4] = 2;
        bytes[5] = XFS_EXTENTS;
        bytes[31] = scenario == 2 ? 10 : 0;
        recovery_test_be32(bytes + XFS_DINODE_CORE, UINT32_MAX);
        p = recovery_test_op(p, 1, 0, bytes, sizeof(bytes));
        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        recovery_test_record(log, 512, tail | 2, tail, 0,
            payload, (size_t)(p - payload), local ? 6 : 5);
        memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
}

static void
test_xfs_inode_replay(struct xfs_mount *xm)
{
        const unsigned home = RECOVERY_HOME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);

        for (unsigned scenario = 0; scenario < 6; scenario++) {
                struct xfs_recovery *r;
                struct xfs_replay_buffers *plan;

                recovery_test_inode_image(scenario);
                recovery_disk.fail = 0;
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_stage_buffers(r, &plan) == (scenario < 3 || scenario == 5 ? 0 : EIO));
                CHECK(recovery_disk.step == 0);
                if (plan != NULL) {
                        size_t count;
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(plan, &count);

                        CHECK(count == 1);
                        if (count == 1) {
                                const unsigned char *inode = writes[0].data;

                                CHECK(writes[0].sector == home && writes[0].sectors == 1);
                                CHECK(xfs_be16(inode + 2) == (scenario == 2 ? 0100600 : scenario == 5 ? 0120777 : 0100644));
                                CHECK(xfs_be16(inode + 30) == (scenario == 2 ? 10 : 0));
                                CHECK(xfs_be32(inode + XFS_DINODE_CORE) == home * 2 + 2);
                                CHECK(inode[5] == (scenario == 0 ? XFS_BTREE : scenario == 5 ? XFS_LOCAL : XFS_EXTENTS));
                                if (scenario == 0) {
                                        CHECK(xfs_be32(inode + 100) == ((1u << 16) | 1));
                                        CHECK(xfs_be64(inode + 176) == 11);
                                }
                                if (scenario == 1)
                                        CHECK(xfs_be32(inode + 112) == ((11u << 21) | 1));
                                if (scenario == 5) {
                                        CHECK(memcmp(inode + 100, "target", 6) == 0);
                                        CHECK(inode[227] == 'n' && inode[228] == 'v');
                                }
                        }
                        xfs_recovery_free_buffers(plan);
                } else {
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        CHECK(recovery_disk.step == 0);
                }
                xfs_recovery_end(r);
        }
}

static void
recovery_test_agf(unsigned char *agf)
{
        recovery_test_be32(agf, 0x58414746u);
        recovery_test_be32(agf + 4, 1);
        recovery_test_be32(agf + 12, RECOVERY_BLOCKS);
        recovery_test_be32(agf + 16, 1);
        recovery_test_be32(agf + 20, 2);
        recovery_test_be32(agf + 28, 1);
        recovery_test_be32(agf + 32, 1);
        recovery_test_be32(agf + 48, 1);
        recovery_test_be32(agf + 52, 4);
        recovery_test_be32(agf + 56, 2);
}

static void
recovery_test_other_agf(unsigned char *agf)
{
        recovery_test_be32(agf, 0x58414746u);
        recovery_test_be32(agf + 4, 1);
        recovery_test_be32(agf + 8, 1);
        recovery_test_be32(agf + 12, RECOVERY_LAST_AG);
        recovery_test_be32(agf + 28, 2);
        recovery_test_be32(agf + 32, 2);
        recovery_test_be32(agf + 48, 1);
        recovery_test_be32(agf + 52, 3);
        recovery_test_be32(agf + 56, 2);
        recovery_test_be32(agf + 60, 2);
}

static void
recovery_test_other_agi(unsigned char *agi)
{
        recovery_test_be32(agi, XFS_AGI_MAGIC);
        recovery_test_be32(agi + 4, 1);
        recovery_test_be32(agi + 8, 1);
        recovery_test_be32(agi + 12, RECOVERY_LAST_AG);
        recovery_test_be32(agi + 16, 32);
        recovery_test_be32(agi + 28, 7);
}

static void
recovery_test_lazy_image(void)
{
        unsigned char *sb = recovery_disk.volatile_data;
        unsigned char *ag1 = sb + RECOVERY_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *agf = ag1 + XFS_LOG_BASIC, *agi = agf + XFS_LOG_BASIC;

        sb[100] |= XFS_V4_MOREBITS >> 8;
        recovery_test_be32(sb + 204, XFS_V4_LAZYSB);
        recovery_test_be32(sb + 12, RECOVERY_MULTI_BLOCKS);
        recovery_test_be32(sb + 88, 2);
        recovery_test_be32(sb + 140, 1);
        recovery_test_other_agf(agf);
        recovery_test_other_agi(agi);
        memset(agi + XFS_AGI_UNLINK, 0xff, XFS_AGI_BUCKETS * 4);
        recovery_test_be32(agf + 52, 2);
        recovery_test_be32(agi + 28, 3);
}

#define RECOVERY_ORPHAN (RECOVERY_HOME * 16 + 1)

static unsigned char *
recovery_test_inode_core(unsigned char *media, unsigned ino, uint32_t next)
{
        unsigned char *inode = media + ino * 256;

        recovery_test_be32(inode, XFS_INODE_MAGIC << 16 | S_IFREG | 0600);
        inode[4] = 2;
        inode[5] = XFS_EXTENTS;
        recovery_test_be32(inode + XFS_DINODE_CORE, next);
        return inode;
}

static void
recovery_test_inode_tree(unsigned char *tree, unsigned records)
{
        recovery_test_be32(tree, XFS_IBT_MAGIC);
        recovery_test_be32(tree + 4, records);
        recovery_test_be32(tree + 8, UINT32_MAX);
        recovery_test_be32(tree + 12, UINT32_MAX);
}

static void
recovery_test_inode_record(unsigned char *record, uint32_t first, unsigned free, uint64_t bitmap)
{
        recovery_test_be32(record, first);
        recovery_test_be32(record + 4, free);
        recovery_test_be64(record + 8, bitmap);
}

static void
recovery_test_intent_image(const char *records, unsigned start, int orphan_at_home,
    int corrupt_agi)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        unsigned char *agi = media + 2 * XFS_LOG_BASIC;
        const uint64_t tail = (UINT64_C(1) << 32) | start;

        recovery_test_image(512, 0, 1);
        memset(log, 0, RECOVERY_LOG_BLOCKS * XFS_BLOCK_SIZE);
        for (unsigned i = 0; i < start; i++)
                recovery_test_be32(log + i * XFS_LOG_BASIC, 1);
        unsigned orphan_bucket = XFS_AGI_UNLINK + (RECOVERY_ORPHAN % XFS_AGI_BUCKETS) * 4;
        int has_orphan = orphan_at_home;

        for (const char *p = records; *p != '\0'; p++)
                has_orphan |= *p == 'w';
        if (has_orphan) {
                unsigned char *ibt = media + 9 * XFS_BLOCK_SIZE;

                recovery_test_be32(agi + 20, 9);
                recovery_test_be32(agi + 24, 1);
                recovery_test_be32(agi + 28, 62);
                recovery_test_be32(media + 60, RECOVERY_ORPHAN - 1);
                recovery_test_be32(media + 140, 62);
                recovery_test_inode_tree(ibt, 1);
                recovery_test_inode_record(ibt + 16, RECOVERY_ORPHAN - 1, 62, UINT64_MAX - 3);
                recovery_test_inode_core(media, RECOVERY_ORPHAN, UINT32_MAX);
                if (orphan_at_home)
                        recovery_test_be32(agi + orphan_bucket, RECOVERY_ORPHAN);
        }
        if (corrupt_agi)
                agi[0] = 0;
        for (unsigned rec = 0; records[rec] != '\0'; rec++) {
                unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, *p = payload;
                unsigned char header[sizeof(recovery_test_checkpoint)];
                unsigned char bytes[XFS_BUF_CHUNK];
                char kind = records[rec];
                int buffer = kind == 'a' || kind == 'c' || kind == 'w' ||
                    kind == 'f' || kind == 'n' || kind == 'H';
                unsigned operations = buffer ? 5 : kind == 'u' ? 3 : 4;

                memcpy(header, recovery_test_checkpoint, sizeof(header));
                header[12] = buffer ? 2 : 1;
                p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
                p = recovery_test_op(p, 1, 0, header, sizeof(header));
                if (kind == 'a' || kind == 'f' || kind == 'n') {
                        unsigned block = kind == 'a' ? 1 : RECOVERY_BLOCKS *
                            (XFS_BLOCK_SIZE / XFS_LOG_BASIC) + (kind == 'f' ? 1 : 2);

                        p = recovery_test_buffer(p, 2, 0, 1, block, 1);
                        memset(bytes, 0, sizeof(bytes));
                        if (kind == 'a')
                                recovery_test_agf(bytes);
                        else if (kind == 'f')
                                recovery_test_other_agf(bytes);
                        else {
                                recovery_test_other_agi(bytes);
                                memset(bytes + XFS_AGI_UNLINK, 0xff,
                                    sizeof(bytes) - XFS_AGI_UNLINK);
                        }
                        p = recovery_test_op(p, 1, 0, bytes, sizeof(bytes));
                } else if (kind == 'H') {
                        p = recovery_test_buffer(p, 2, XFS_BLFT_BTREE << XFS_BLFT_SHIFT,
                            8, 12 * 8, 1u << 31);
                        memset(bytes, 0x6e, sizeof(bytes));
                        p = recovery_test_op(p, 1, 0, bytes, sizeof(bytes));
                } else if (buffer) {
                        p = recovery_test_buffer(p, 2, 0, 1, 2, 2);
                        memset(bytes, 0xff, sizeof(bytes));
                        if (kind == 'w')
                                recovery_test_be32(bytes + orphan_bucket - XFS_BUF_CHUNK, RECOVERY_ORPHAN);
                        p = recovery_test_op(p, 1, 0, bytes, sizeof(bytes));
                } else {
                        int done = kind == 'd' || kind == 'x' || kind == 'm';
                        unsigned type = done ? XFS_LI_EFD : XFS_LI_EFI;
                        unsigned id = kind == 'x' || kind == 'j' || kind == 'o' ||
                            kind == 'k' || kind == 'z' || kind == 't' ? 9 : 7;
                        unsigned fsb = RECOVERY_HOME;
                        unsigned count = kind == 'p' || kind == 'b' || kind == 'y' || kind == 'C' ? 2 : 1;
                        unsigned stride = count == 2 || done ? 12 : 16;

                        memset(bytes, 0, sizeof(bytes));
                        recovery_test_le32(bytes, type | (1u << 16));
                        recovery_test_le32(bytes + 4, count);
                        recovery_test_le32(bytes + 8, id);
                        recovery_test_le32(bytes + 12, 0x12345678);
                        switch (kind) {
                        case 'C': fsb = 13; break;
                        case 'D': fsb = 1999; break;
                        case 'g': fsb = RECOVERY_LOG_FIRST; break;
                        case 'j': fsb = 12; break;
                        case 'k': fsb = 11; break;
                        case 'l': fsb = 23; break;
                        case 'q': fsb = 12; break;
                        case 's': fsb = 19; break;
                        case 'v': fsb = 21; break;
                        case 'p':
                        case 't': fsb = 13; break;
                        case 'y':
                        case 'z': fsb = RECOVERY_BLOCKS + 4; break;
                        }
                        recovery_test_le32(bytes + 16, fsb);
                        recovery_test_le32(bytes + 24, kind == 's' ? 2 : 1);
                        if (count == 2) {
                                recovery_test_le32(bytes + 28, kind == 'C' ? 15 : kind == 'b' ? 17 : RECOVERY_HOME);
                                recovery_test_le32(bytes + 36, 1);
                        }
                        p = recovery_test_op(p, 1, 0, bytes,
                            kind == 'm' ? 24 : 16 + count * stride);
                }
                if (kind != 'u')
                        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
                recovery_test_record(log, 512, tail + rec * 2, tail,
                    rec == 0 ? UINT32_MAX : start + (rec - 1) * 2,
                    payload, (size_t)(p - payload), operations);
        }
        memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
}

static void
test_xfs_deferred_replay(struct xfs_mount *xm)
{
        static const struct {
                const char *records;
                int result, orphan_at_home, corrupt_agi;
        } scenarios[] = {
                { "id", 0, 0, 0 },             /* Match a 64-bit EFI to a 32-bit EFD. */
                { "i", EOPNOTSUPP, 0, 0 },     /* No completion. */
                { "ii", EIO, 0, 0 },           /* Duplicate active intent. */
                { "d", 0, 0, 0 },              /* Completion for a pre-tail intent. */
                { "idid", 0, 0, 0 },           /* Reuse an ID after completion. */
                { "ix", EOPNOTSUPP, 0, 0 },    /* Wrong completion ID. */
                { "gd", EIO, 0, 0 },           /* Intent overlaps the journal. */
                { "im", EIO, 0, 0 },           /* Truncated EFD. */
                { "u", 0, 0, 0 },              /* Uncommitted intent is discarded. */
                { "idw", EOPNOTSUPP, 0, 0 },   /* Redo adds an orphan. */
                { "idc", 0, 1, 0 },            /* Redo clears an old orphan. */
                { "d", EOPNOTSUPP, 1, 0 },     /* Orphan remains after redo. */
                { "d", EIO, 0, 1 },            /* AGI is corrupt. */
        };

        for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
                struct xfs_recovery *r;
                struct xfs_replay_buffers *plan;

                recovery_test_intent_image(scenarios[i].records, 0,
                    scenarios[i].orphan_at_home, scenarios[i].corrupt_agi);
                recovery_disk.fail = 0;
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_stage_buffers(r, &plan) == scenarios[i].result);
                CHECK(recovery_disk.step == 0);
                if (plan != NULL) {
                        size_t count;
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(plan, &count);

                        CHECK(count == (scenarios[i].orphan_at_home ? 1u : 0u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        xfs_recovery_free_buffers(plan);
                } else {
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        CHECK(recovery_disk.step == 0);
                }
                xfs_recovery_end(r);
        }
}

enum recovery_unlinked_case {
        RECOVERY_UNLINKED_VALID,
        RECOVERY_UNLINKED_CYCLE,
        RECOVERY_UNLINKED_BUCKET,
        RECOVERY_UNLINKED_FREE,
        RECOVERY_UNLINKED_LINKED,
        RECOVERY_UNLINKED_RANGE,
        RECOVERY_UNLINKED_INTERNAL,
        RECOVERY_UNLINKED_BITMAP,
        RECOVERY_UNLINKED_STAGED_USED,
        RECOVERY_UNLINKED_STAGED_FREE,
        RECOVERY_UNLINKED_COUNT
};

static void
recovery_test_unlinked_image(unsigned ss, enum recovery_unlinked_case kind,
    unsigned log_first, unsigned log_blocks)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agi = media + 2 * ss;
        const unsigned ibt = 16, first = 129, second = 193;
        unsigned char *tree = media + ibt * XFS_BLOCK_SIZE;
        unsigned char *log = media + log_first * XFS_BLOCK_SIZE;
        const uint64_t lsn = UINT64_C(1) << 32;
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = log_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                .size = 32768, .alignment = ss
        };
        unsigned char efd[28] = { 0 }, format[24];
        struct xfs_log_vector vectors[2] = { { efd, sizeof(efd) } };
        size_t count = 1;

        recovery_test_image(ss, 0, 1);
        memset(log, 0, log_blocks * XFS_BLOCK_SIZE);
        recovery_test_be32(media + 12, RECOVERY_MULTI_BLOCKS);
        recovery_test_be32(media + 52, log_first);
        recovery_test_be32(media + 84, RECOVERY_MULTI_BLOCKS);
        recovery_test_be32(media + 96, log_blocks);
        media[124] = 5;
        recovery_test_be32(media + 132, 128);
        recovery_test_be32(media + 140, 125);
        recovery_test_be32(agi + 12, RECOVERY_MULTI_BLOCKS);
        recovery_test_be32(agi + 16, 128);
        recovery_test_be32(agi + 20, ibt);
        recovery_test_be32(agi + 24, 1);
        recovery_test_be32(agi + 28, 125);
        recovery_test_be32(agi + XFS_AGI_UNLINK + 4, first);
        recovery_test_inode_tree(tree, 2);
        recovery_test_inode_record(tree + 16, first - 1, 62, UINT64_MAX - 3);
        recovery_test_inode_record(tree + 32, second - 1, 63, UINT64_MAX - 2);
        for (unsigned i = first - 1; i < second - 1 + 64; i++) {
                unsigned char *free_inode = recovery_test_inode_core(media, i, UINT32_MAX);

                free_inode[2] = free_inode[3] = 0;
        }
        recovery_test_inode_core(media, first, second);
        unsigned char *inode = recovery_test_inode_core(media, second, UINT32_MAX);

        switch (kind) {
        case RECOVERY_UNLINKED_CYCLE:
                recovery_test_be32(inode + XFS_DINODE_CORE, first);
                break;
        case RECOVERY_UNLINKED_BUCKET:
                recovery_test_be32(media + first * 256 + XFS_DINODE_CORE, second + 1);
                break;
        case RECOVERY_UNLINKED_RANGE:
                recovery_test_be32(media + first * 256 + XFS_DINODE_CORE, RECOVERY_MULTI_BLOCKS * 16 + 1);
                break;
        case RECOVERY_UNLINKED_INTERNAL:
                recovery_test_be32(media + 60, second);
                break;
        case RECOVERY_UNLINKED_COUNT:
                recovery_test_be32(agi + 28, 127);
                break;
        case RECOVERY_UNLINKED_LINKED:
                recovery_test_be32(inode + 16, 1);
                break;
        case RECOVERY_UNLINKED_FREE:
        case RECOVERY_UNLINKED_STAGED_FREE:
                recovery_test_inode_record(tree + 32, second - 1, 64, UINT64_MAX);
                break;
        case RECOVERY_UNLINKED_BITMAP:
                recovery_test_be32(tree + 36, 62);
                break;
        case RECOVERY_UNLINKED_STAGED_USED:
        case RECOVERY_UNLINKED_VALID:
                break;
        }
        if (kind == RECOVERY_UNLINKED_STAGED_USED || kind == RECOVERY_UNLINKED_STAGED_FREE) {
                int len = xfs_log_encode_full_buffer(format, sizeof(format),
                    ibt * (XFS_BLOCK_SIZE / XFS_LOG_BASIC), XFS_BLOCK_SIZE / XFS_LOG_BASIC,
                    XFS_BLFT_BTREE);

                CHECK(len > 0);
                if (len < 0)
                        return;
                vectors[0] = (struct xfs_log_vector){ format, (size_t)len };
                vectors[1] = (struct xfs_log_vector){ tree, XFS_BLOCK_SIZE };
                count = 2;
        }
        recovery_test_le32(efd, XFS_LI_EFD | (1u << 16));
        recovery_test_le32(efd + 4, 1);
        recovery_test_le32(efd + 8, 7);
        recovery_test_le32(efd + 16, RECOVERY_HOME);
        recovery_test_le32(efd + 24, 1);
        CHECK(xfs_log_encode_checkpoint(log, log_blocks * XFS_BLOCK_SIZE,
            &emit, 1, vectors, count) > 0);
        if (kind == RECOVERY_UNLINKED_STAGED_USED)
                recovery_test_inode_record(tree + 32, second - 1, 64, UINT64_MAX);
        if (kind == RECOVERY_UNLINKED_STAGED_FREE)
                recovery_test_inode_record(tree + 32, second - 1, 63, UINT64_MAX - 2);
        memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
}

static void
test_xfs_unlinked_validation(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };

        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                xm->dev->bd_secsize = sizes[i];
                xm->dev->bd_nsectors = RECOVERY_MULTI_BLOCKS * XFS_BLOCK_SIZE / sizes[i];
                for (unsigned kind = RECOVERY_UNLINKED_VALID; kind <= RECOVERY_UNLINKED_COUNT; kind++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_buffers *plan = NULL;
                        int expected = kind == RECOVERY_UNLINKED_VALID ||
                            kind == RECOVERY_UNLINKED_STAGED_USED ? EOPNOTSUPP : EIO;

                        recovery_test_unlinked_image(sizes[i], kind, RECOVERY_LOG_FIRST,
                            RECOVERY_LOG_BLOCKS);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        CHECK(xfs_recovery_stage_buffers(r, &plan) == expected);
                        CHECK(plan == NULL);
                        if (plan != NULL)
                                xfs_recovery_free_buffers(plan);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        CHECK(recovery_disk.step == 0);
                        CHECK(memcmp(recovery_disk.durable, recovery_disk.volatile_data,
                            sizeof(recovery_disk.durable)) == 0);
                        xfs_recovery_end(r);
                }
        }
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
}

static int
rebuild_orphans(struct xfs_recovery *r, void *arg,
    const struct xfs_log_vector **vectors, size_t *count)
{
        return xfs_recovery_prepare_orphans(r, arg, vectors, count);
}

static void
recovery_test_short_attr(unsigned char *attr)
{
        const unsigned char entry[] = { 0, 9, 1, 0, 1, 1, 0, 'a', '!' };

        memcpy(attr, entry, sizeof(entry));
}

static void
recovery_test_orphan_reclaim_image(unsigned ss, int lazy, unsigned variant)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agi = media + 2 * ss;
        unsigned char *tree = media + 16 * XFS_BLOCK_SIZE;
        unsigned char *first = media + 129 * 256, *second = media + 193 * 256;

        recovery_test_unlinked_image(ss, RECOVERY_UNLINKED_VALID, 18, 10);
        if (variant != 4) {
                unsigned char *keeper = recovery_test_inode_core(media, 194, UINT32_MAX);

                recovery_test_be32(keeper + 16, 1);
                recovery_test_inode_record(tree + 32, 192, 62, UINT64_MAX - 6);
                recovery_test_be32(agi + 28, 124);
        }
        if (lazy) {
                media[100] |= XFS_V4_MOREBITS >> 8;
                recovery_test_be32(media + 204, XFS_V4_LAZYSB);
                recovery_test_agf(media + ss);
                recovery_test_be32(media + ss + 12, RECOVERY_MULTI_BLOCKS);
                recovery_test_be32(media + 140, 1);
        } else {
                recovery_test_be32(media + 140, xfs_be32(agi + 28));
        }
        recovery_test_be32(media + 148, 5);
        first[30] = first[31] = 0xff;
        second[31] = 17;
        recovery_test_be32(first + 92, 42);
        recovery_test_be32(second + 92, 43);
        if (variant == 3) {
                second[82] = 8;
                second[83] = XFS_LOCAL;
                recovery_test_short_attr(second + XFS_INODE_CORE + 64);
        }
        if (variant == 5)
                recovery_test_be32(agi + XFS_AGI_UNLINK + 4, UINT32_MAX);
        memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
}

static void
test_xfs_orphan_reclaim(struct xfs_mount *xm)
{
        unsigned char *media = recovery_disk.volatile_data;
        const unsigned char *tree = media + 16 * XFS_BLOCK_SIZE;
        const unsigned char *first = media + 129 * 256, *second = media + 193 * 256;
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };

        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i], header_step = 0;
                const unsigned char *agi = media + 2 * ss;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = RECOVERY_MULTI_BLOCKS * XFS_BLOCK_SIZE / ss;
                for (unsigned n = 0; n < 6; n++) {
                        int lazy = n == 1, retry = n == 2;
                        int expected = n == 5 ? ENOENT : n == 4 ? EIO : 0;
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_orphans *plan = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        size_t count;

                        recovery_test_orphan_reclaim_image(ss, lazy, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &plan, &vectors, &count);

                        CHECK(error == expected);
                        CHECK(recovery_disk.step == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        if (expected != 0) {
                                CHECK(plan == NULL && vectors == NULL && count == 0);
                                CHECK(memcmp(recovery_disk.durable, media, sizeof(recovery_disk.durable)) == 0);
                                goto done;
                        }
                        if (error != 0)
                                goto done;
                        CHECK(count == (lazy ? 8u : 10u));
                        if (retry) {
                                CHECK(header_step != 0);
                                recovery_disk.fail = header_step;
                        }
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == (retry ? EIO : 0));
                        CHECK(xfs_recovery_write(r, NULL, 0) == (retry ? EALREADY : EINVAL));
                        CHECK(xfs_be32(recovery_disk.durable + 2 * ss + XFS_AGI_UNLINK + 4) == 129);
                        if (n == 0 && error == 0)
                                header_step = recovery_disk.step - 1;
                        xfs_recovery_end(r);
                        r = NULL;
                        xfs_recovery_free_orphan_plan(plan);
                        plan = NULL;
                        memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                        recovery_disk.fail = recovery_disk.step = 0;
                        if (retry)
                                CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_orphans, &plan, &r) == 0);
                        else
                                CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                goto done;
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be32(agi + 16) == 128 && xfs_be32(agi + 28) == 126);
                                CHECK(xfs_be64(media + 128) == 128 && xfs_be64(media + 136) == 126);
                                CHECK(xfs_be32(tree + 20) == 63 && xfs_be64(tree + 24) == UINT64_MAX - 1);
                                CHECK(xfs_be32(tree + 36) == 63 && xfs_be64(tree + 40) == UINT64_MAX - 4);
                                CHECK(xfs_be16(first + 2) == 0 && xfs_be16(second + 2) == 0);
                                CHECK(xfs_be16(first + 30) == 0 && xfs_be16(second + 30) == 18);
                                CHECK(xfs_be32(first + 92) == 43 && xfs_be32(second + 92) == 44);
                                CHECK(xfs_be32(first + XFS_DINODE_CORE) == UINT32_MAX);
                                CHECK(xfs_be32(second + XFS_DINODE_CORE) == UINT32_MAX);
                                CHECK(xfs_be32(media + 194 * 256 + 16) == 1);
                                if (n == 3)
                                        CHECK(second[82] == 0 && second[83] == XFS_EXTENTS);
                                xfs_recovery_free_buffers(redo);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        xfs_recovery_free_orphan_plan(plan);
                        recovery_disk.fail = 0;
                }
        }
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
}

#define RECOVERY_MIXED_BLOCKS 64
#define RECOVERY_MIXED_LOG 24
#define RECOVERY_MIXED_BNO 20
#define RECOVERY_MIXED_CNT 21

static void
recovery_test_mixed_reclaim_image(unsigned ss, int lazy, unsigned log_blocks, unsigned variant)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + ss, *agi = agf + ss;
        unsigned char *log = media + RECOVERY_MIXED_LOG * XFS_BLOCK_SIZE;
        const uint64_t lsn = UINT64_C(1) << 32;
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = log_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                .size = 32768, .alignment = ss
        };
        unsigned char efi[32] = { 0 }, format[56] = { 0 }, core[XFS_DINODE_CORE] = { 0 };
        const struct xfs_log_vector vectors[] = {
                { efi, sizeof(efi) }, { format, sizeof(format) }, { core, sizeof(core) }
        };

        recovery_test_orphan_reclaim_image(ss, lazy, 0);
        memset(media, 0, recovery_disk.large_size);
        memcpy(media, recovery_disk.volatile_data, sizeof(recovery_disk.volatile_data));
        recovery_test_be32(media + 12, RECOVERY_MIXED_BLOCKS);
        recovery_test_be32(media + 52, RECOVERY_MIXED_LOG);
        recovery_test_be32(media + 84, RECOVERY_MIXED_BLOCKS);
        recovery_test_be32(media + 96, log_blocks);
        media[124] = 6;
        recovery_test_be32(media + 148, 4);
        recovery_test_agf(agf);
        recovery_test_be32(agf + 12, RECOVERY_MIXED_BLOCKS);
        recovery_test_be32(agf + 16, RECOVERY_MIXED_BNO);
        recovery_test_be32(agf + 20, RECOVERY_MIXED_CNT);
        recovery_test_be32(agf + 44, ss / 4 - 1);
        recovery_test_be32(agf + 48, 0);
        recovery_test_be32(agi + 12, RECOVERY_MIXED_BLOCKS);
        for (unsigned i = 0; i < 2; i++) {
                unsigned char *leaf = media + (RECOVERY_MIXED_BNO + i) * XFS_BLOCK_SIZE;

                memset(leaf, 0, XFS_BLOCK_SIZE);
                memcpy(leaf, i == 0 ? "ABTB" : "ABTC", 4);
                recovery_test_be32(leaf + 4, 3);
                memset(leaf + 8, 0xff, 8);
                recovery_test_be64(leaf + 16, UINT64_C(50) << 32 | 1);
                recovery_test_be64(leaf + 24, UINT64_C(52) << 32 | 1);
                recovery_test_be64(leaf + 32, UINT64_C(56) << 32 | 2);
        }
        if (variant == 4)
                recovery_test_be32(media + 193 * 256 + 16, 1);
        recovery_test_le32(efi, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(efi + 4, 1);
        recovery_test_le32(efi + 8, 7);
        recovery_test_le32(efi + 16, variant == 6 ? 8 : 51);
        recovery_test_le32(efi + 24, 1);
        if (variant == 7 || variant == 8) {
                const unsigned ino = 193, fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
                unsigned char *inode = media + ino * 256;

                /* Home still describes the extent that the logged truncate detached. */
                inode[2] = S_IFDIR >> 8;
                recovery_test_be64(inode + 56, XFS_BLOCK_SIZE);
                recovery_test_be64(inode + 64, 1);
                recovery_test_be32(inode + 76, 1);
                recovery_test_be64(inode + XFS_INODE_CORE + 8, (UINT64_C(51) << 21) | 1);
                recovery_test_le32(format, XFS_LI_INODE | (2u << 16));
                recovery_test_le32(format + 4, XFS_ILOG_CORE);
                recovery_test_le32(format + 16, ino);
                recovery_test_le32(format + 40, (ino / 16) * fs_step);
                recovery_test_le32(format + 48, fs_step);
                recovery_test_le32(format + 52, (ino % 16) * 256);
                recovery_test_le32(core, XFS_INODE_MAGIC | ((S_IFDIR | 0700u) << 16));
                core[4] = 2;
                core[5] = XFS_EXTENTS;
                recovery_test_le32(core + 16, variant == 8 ? 1 : 0);
                recovery_test_le32(core + 28, (uint32_t)xfs_be16(inode + 30) << 16);
                recovery_test_le32(core + 92, xfs_be32(inode + 92));
        }
        CHECK(xfs_log_encode_checkpoint(log, log_blocks * XFS_BLOCK_SIZE,
            &emit, 1, vectors, variant == 7 || variant == 8 ? 3 : 1) > 0);
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
test_xfs_mixed_reclaim(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i], header_step = 0;
                const unsigned char *agi = media + 2 * ss;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < 9; n++) {
                        int lazy = n == 1 || n == 7, retry = n == 3;
                        int corrupt = n == 4 || n == 6 || n == 8;
                        int short_log = n == 5;
                        unsigned ring = short_log ? (ss == 512 ? 5 : 8) : 20;
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        size_t count;

                        recovery_test_mixed_reclaim_image(ss, lazy, ring, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        CHECK(xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count) ==
                            (n == 8 ? EIO : EOPNOTSUPP));
                        int error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);

                        CHECK(error == (corrupt ? EIO : 0));
                        CHECK(recovery_disk.step == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        if (corrupt) {
                                CHECK(extent == NULL);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        if (error != 0)
                                goto done;
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        xfs_recovery_free_extent_plan(extent);
                        extent = NULL;
                        if (error != 0)
                                goto done;
                        if (n == 2 || n == 7) {
                                xfs_recovery_end(r);
                                r = NULL;
                                memcpy(media, durable, bytes);
                                CHECK(xfs_recovery_begin(xm, &r) == 0);
                                if (r == NULL)
                                        goto done;
                        }
                        unsigned before = recovery_disk.step;

                        CHECK(xfs_recovery_stage_buffers(r, &redo) == EOPNOTSUPP);
                        CHECK(redo == NULL);
                        error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);
                        CHECK(error == 0);
                        CHECK(recovery_disk.step == before);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        if (error != 0)
                                goto done;
                        if (retry) {
                                CHECK(header_step != 0);
                                recovery_disk.fail = before + header_step;
                        }
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == (retry ? EIO : short_log ? ENOSPC : 0));
                        CHECK(xfs_be32(durable + ss + 52) == 4);
                        CHECK(xfs_be32(durable + 2 * ss + XFS_AGI_UNLINK + 4) == 129);
                        CHECK(xfs_recovery_write(r, NULL, 0) == (retry ? EALREADY : EINVAL));
                        if (short_log) {
                                CHECK(recovery_disk.step == before);
                                goto done;
                        }
                        if (n == 0 && error == 0)
                                header_step = recovery_disk.step - before - 1;
                        xfs_recovery_free_orphan_plan(orphan);
                        orphan = NULL;
                        if (retry) {
                                xfs_recovery_end(r);
                                r = NULL;
                                memcpy(media, durable, bytes);
                                recovery_disk.fail = recovery_disk.step = 0;
                                CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_orphans, &orphan, &r) == 0);
                                if (r == NULL)
                                        goto done;
                        }
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                                const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
                                const unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be32(agi + 28) == 126);
                                CHECK(xfs_be64(media + 136) == 126 && xfs_be64(media + 144) == 5);
                                CHECK(xfs_be32(media + ss + 52) == 5 && xfs_be32(media + ss + 56) == 3);
                                CHECK(xfs_be32(bno + 4) == 2 && xfs_be32(cnt + 4) == 2);
                                CHECK(xfs_be64(bno + 16) == (UINT64_C(50) << 32 | 3));
                                CHECK(xfs_be64(cnt + 24) == (UINT64_C(50) << 32 | 3));
                                CHECK(xfs_be16(media + 129 * 256 + 2) == 0);
                                CHECK(xfs_be16(media + 193 * 256 + 2) == 0);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                        recovery_disk.fail = 0;
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_mixed_done(unsigned ss, const unsigned char *media)
{
        const unsigned char *agi = media + 2 * ss;
        const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
        const unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;

        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
        CHECK(xfs_be32(agi + 28) == 126);
        CHECK(xfs_be32(media + ss + 52) == 5 && xfs_be32(media + ss + 56) == 3);
        CHECK(xfs_be32(bno + 4) == 2 && xfs_be32(cnt + 4) == 2);
        CHECK(xfs_be64(bno + 16) == (UINT64_C(50) << 32 | 3));
        CHECK(xfs_be64(cnt + 24) == (UINT64_C(50) << 32 | 3));
        CHECK(xfs_be16(media + 129 * 256 + 2) == 0);
        CHECK(xfs_be16(media + 193 * 256 + 2) == 0);
}

/*
 * The mount-time driver over the same image: it completes the free, then
 * the reclaim, then writes home. A crash at any write leaves a journal that
 * a second run finishes; a corrupt image is refused untouched.
 */
static void
test_xfs_recover_driver(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i], total = 0;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (int lazy = 0; lazy < 2; lazy++) {
                        recovery_test_mixed_reclaim_image(ss, lazy, 20, lazy ? 7 : 0);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_clean_log(xm) == EIO);
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(memcmp(media, durable, bytes) == 0);
                        recovery_test_mixed_done(ss, media);
                        if (lazy)
                                CHECK(xfs_be64(media + 136) == 126 && xfs_be64(media + 144) == 5);
                        else
                                total = recovery_disk.step;
                        /* A clean journal needs nothing. */
                        recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(recovery_disk.step == 0);
                }
                CHECK(total > 4);
                /* A body that a writer flushed but never published, past the head. */
                recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
                unsigned char *log = media + RECOVERY_MIXED_LOG * XFS_BLOCK_SIZE;
                unsigned head = 0, step = ss / XFS_LOG_BASIC;

                while (xfs_log_stamp(log + head * XFS_LOG_BASIC) != 0)
                        head++;
                recovery_test_stray(log, head + step, ss, 1);
                recovery_test_stray(log, head + 3 * step, ss, 1);
                memcpy(durable, media, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_clean_log(xm) == EIO);
                CHECK(xfs_recover(xm) == 0);
                CHECK(xfs_clean_log(xm) == 0);
                recovery_test_mixed_done(ss, media);
                for (unsigned fail = 1; fail <= total; fail++) {
                        recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        CHECK(xfs_recover(xm) == EIO);
                        memcpy(media, durable, bytes);
                        recovery_disk.fail = recovery_disk.step = 0;
                        if (xfs_recover(xm) != 0) {
                                printf("selftest: recover after a crash at write %u failed\n", fail);
                                CHECK(0);
                                continue;
                        }
                        CHECK(xfs_clean_log(xm) == 0);
                        recovery_test_mixed_done(ss, media);
                }
                recovery_test_mixed_reclaim_image(ss, 0, 20, 4);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_recover(xm) == EIO);
                CHECK(recovery_disk.step == 0);
                CHECK(memcmp(media, durable, bytes) == 0);
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * The live committer on stock and native images: an attribute change
 * through the live journal and unmount's clean record, with a crash at
 * every write. Recovery then leaves either the old or the new inode, and
 * the new one at every crash point after the first that kept it.
 */
static void
test_xfs_live_commit(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096, 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);
        const unsigned char *inode = media + 194 * 256;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                const int native = i >= 2;
                const uint64_t atime = native ? UINT64_C(0x3b9aca0000000005) :
                    (uint64_t)(uint32_t)INT32_MIN << 32;
                const uint64_t mtime = native ? UINT64_MAX : (uint64_t)INT32_MAX << 32 | 5;
                unsigned ss = sizes[i], total = 0;
                int seen_new = 0;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
                media[101] |= XFS_V4_ALIGN;
                memcpy(durable, media, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_recover(xm) == 0);
                if (native) {
                        unsigned char *log = media + RECOVERY_MIXED_LOG * XFS_BLOCK_SIZE;

                        recovery_test_be32(media, XFS_SB_BELKA);
                        /* The live test inodes start at the native epoch. */
                        memset(media + 128 * 256 + 32, 0, 24);
                        memset(media + 194 * 256 + 32, 0, 24);
                        memset(log, 0, 20 * XFS_BLOCK_SIZE);
                        CHECK(xfs_log_encode_native_clean(log, XFS_BLOCK_SIZE, media + 32, ss,
                            20 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC), 32768) > 0);
                }
                memcpy(base, media, bytes);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        struct xfs_inode *ip = NULL;
                        struct vattr va;
                        int error, set, fresh;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        CHECK(xfs_read_inode(xm, 194, &ip) == 0);
                        if (ip == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        memset(&va, 0, sizeof(va));
                        va.va_mask = AT_MODE | AT_UID | AT_ATIME | AT_MTIME;
                        va.va_mode = 0640;
                        va.va_uid = 1234;
                        va.va_atime.tv_sec = native ? INT64_C(2147483648) : INT32_MIN;
                        va.va_atime.tv_nsec = native ? 5 : 0;
                        va.va_mtime.tv_sec = native ? INT64_C(16299260425) : INT32_MAX;
                        va.va_mtime.tv_nsec = native ? 709551615 : 5;
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        if (fail == 0) {
                                struct vattr outside = va;
                                off_t old_size = ip->attr.va_size;

                                /* Overflow must be refused before a requested truncation. */
                                outside.va_mask |= AT_SIZE;
                                outside.va_size = 0;
                                outside.va_atime.tv_sec = (time_t)INT32_MIN - 1;
                                CHECK(xfs_setattr_inode(ip, &outside) == EOVERFLOW);
                                outside.va_atime = va.va_atime;
                                if (native) {
                                        outside.va_mtime = va.va_mtime;
                                        outside.va_mtime.tv_nsec++;
                                } else {
                                        outside.va_mtime.tv_sec = (time_t)INT32_MAX + 1;
                                }
                                CHECK(xfs_setattr_inode(ip, &outside) == EOVERFLOW);
                                CHECK(recovery_disk.step == 0 && ip->attr.va_size == old_size);
                                CHECK(memcmp(inode, base + 194 * 256, 256) == 0);
                        }
                        error = set = xfs_setattr_inode(ip, &va);
                        if (set == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        /* A failed change leaves the cached attributes alone. */
                        CHECK(ip->attr.va_mode == (set == 0 ? 0640 : 0600));
                        xfs_free_inode(ip);
                        if (fail == 0) {
                                CHECK(error == 0);
                                total = recovery_disk.step;
                                CHECK(total >= 6);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be16(inode + 2) == (S_IFREG | 0640));
                                CHECK(xfs_be32(inode + 8) == 1234);
                                CHECK(xfs_be64(inode + 32) == atime);
                                CHECK(xfs_be64(inode + 40) == mtime);
                                CHECK(xfs_be32(inode + 48) != 0);
                                /* Only the core changed, and the next commit opens cleanly. */
                                CHECK(memcmp(inode + XFS_DINODE_CORE, base + 194 * 256 +
                                    XFS_DINODE_CORE, 256 - XFS_DINODE_CORE) == 0);
                                CHECK(xfs_log_open(xm) == 0);
                                if (xm->log != NULL)
                                        CHECK(xfs_log_close(xm, 1) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                continue;
                        }
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        fresh = xfs_be16(inode + 2) == (S_IFREG | 0640) &&
                            xfs_be32(inode + 8) == 1234 &&
                            xfs_be64(inode + 32) == atime && xfs_be64(inode + 40) == mtime;
                        if (fresh && native) {
                                ip = NULL;
                                CHECK(xfs_read_inode(xm, 194, &ip) == 0);
                                if (ip != NULL) {
                                        CHECK(ip->attr.va_atime.tv_sec == va.va_atime.tv_sec &&
                                            ip->attr.va_atime.tv_nsec == va.va_atime.tv_nsec);
                                        CHECK(ip->attr.va_mtime.tv_sec == va.va_mtime.tv_sec &&
                                            ip->attr.va_mtime.tv_nsec == va.va_mtime.tv_nsec);
                                        xfs_free_inode(ip);
                                }
                        }
                        CHECK(fresh || (xfs_be16(inode + 2) == (S_IFREG | 0600) &&
                            xfs_be32(inode + 8) == xfs_be32(base + 194 * 256 + 8) &&
                            xfs_be64(inode + 32) == xfs_be64(base + 194 * 256 + 32) &&
                            xfs_be64(inode + 40) == xfs_be64(base + 194 * 256 + 40)));
                        CHECK(fresh || !seen_new);
                        seen_new |= fresh;
                        recovery_test_mixed_done(ss, media);
                }
                CHECK(seen_new);
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_extent_record(unsigned char *p, uint64_t logical, uint64_t fsb,
    uint32_t count, unsigned unwritten)
{
        recovery_test_be64(p, (uint64_t)unwritten << 63 | logical << 9 | fsb >> 43);
        recovery_test_be64(p + 8, fsb << 21 | count);
}

static void
recovery_test_orphan_extent_image(unsigned ss, int lazy, unsigned variant)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *first = media + 129 * 256, *second = media + 193 * 256;
        unsigned char *log = media + RECOVERY_MIXED_LOG * XFS_BLOCK_SIZE;
        unsigned log_blocks = variant == 6 ? (ss == 512 ? 5 : 8) : 20;
        const uint64_t lsn = UINT64_C(1) << 32;
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = log_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                .size = 32768, .alignment = ss
        };
        unsigned char efd[28] = { 0 };
        const struct xfs_log_vector vector = { efd, sizeof(efd) };

        recovery_test_mixed_reclaim_image(ss, lazy, log_blocks, 0);
        memset(log, 0, log_blocks * XFS_BLOCK_SIZE);
        recovery_test_le32(efd, XFS_LI_EFD | (1u << 16));
        recovery_test_le32(efd + 4, 1);
        recovery_test_le32(efd + 8, 7);
        recovery_test_le32(efd + 16, 51);
        recovery_test_le32(efd + 24, 1);
        CHECK(xfs_log_encode_checkpoint(log, log_blocks * XFS_BLOCK_SIZE, &emit, 1, &vector, 1) > 0);
        recovery_test_be64(first + 56, 10 * XFS_BLOCK_SIZE);
        recovery_test_be64(first + 64, variant == 7 ? 3 : 4);
        recovery_test_be32(first + 76, 2);
        recovery_test_extent_record(first + XFS_INODE_CORE, 0, 48, 2, 0);
        recovery_test_extent_record(first + XFS_INODE_CORE + 16, variant == 8 ? 1 : 8, 53, 2, 1);
        recovery_test_be64(second + 56, XFS_BLOCK_SIZE);
        recovery_test_be64(second + 64, 1);
        recovery_test_be32(second + 76, 1);
        unsigned target = variant == 3 ? 48 : variant == 4 ? 56 : variant == 5 ? 12 : 58;

        recovery_test_extent_record(second + XFS_INODE_CORE, 0, target, 1, 0);
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
recovery_test_bmap_header(unsigned char *p, unsigned level, unsigned count,
    uint64_t left, uint64_t right)
{
        memcpy(p, "BMAP", 4);
        recovery_test_be32(p + 4, level << 16 | count);
        recovery_test_be64(p + 8, left);
        recovery_test_be64(p + 16, right);
}

struct recovery_test_buf_map {
        unsigned agb, blocks;
};

static void
recovery_test_log_buffers(unsigned ss, const struct recovery_test_buf_map *maps,
    unsigned count, unsigned type)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *log = media + RECOVERY_MIXED_LOG * XFS_BLOCK_SIZE;
        const uint32_t blocks = xfs_be32(media + 96);
        const uint64_t lsn = UINT64_C(1) << 32;
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                .size = 32768, .alignment = ss
        };
        unsigned char formats[2][XFS_BUF_FORMAT_BYTES(XFS_BUF_MAX_BYTES)];
        struct xfs_log_vector vectors[4];

        for (unsigned i = 0; i < count; i++) {
                const unsigned step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
                int len = xfs_log_encode_full_buffer(formats[i], sizeof(formats[i]),
                    maps[i].agb * step, maps[i].blocks * step, type);

                CHECK(len > 0);
                if (len <= 0)
                        return;
                vectors[2 * i] = (struct xfs_log_vector){ formats[i], (size_t)len };
                vectors[2 * i + 1] = (struct xfs_log_vector){ media + maps[i].agb * XFS_BLOCK_SIZE,
                    maps[i].blocks * XFS_BLOCK_SIZE };
        }
        memset(log, 0, blocks * XFS_BLOCK_SIZE);
        CHECK(xfs_log_encode_checkpoint(log, blocks * XFS_BLOCK_SIZE,
            &emit, 1, vectors, 2 * count) > 0);
        for (unsigned i = 0; i < count; i++)
                memset(media + maps[i].agb * XFS_BLOCK_SIZE, 0, maps[i].blocks * XFS_BLOCK_SIZE);
}

static void
recovery_test_log_block(unsigned ss, unsigned agb, unsigned type)
{
        const struct recovery_test_buf_map map = { agb, 1 };

        recovery_test_log_buffers(ss, &map, 1, type);
}

static void
recovery_test_orphan_bmap_image(unsigned ss, int lazy, unsigned variant)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *inode = media + 129 * 256;
        unsigned char *fork = inode + XFS_INODE_CORE;
        unsigned char *node = media + 45 * XFS_BLOCK_SIZE;
        unsigned char *leaf = media + 46 * XFS_BLOCK_SIZE;
        unsigned char *last = media + 47 * XFS_BLOCK_SIZE;
        const unsigned fork_max = (256 - XFS_INODE_CORE - 4) / 16;
        const unsigned block_max = (XFS_BLOCK_SIZE - 24) / 16;
        int single = variant == 13;
        uint64_t next_key = variant == 8 ? 1 : 8;

        inode[5] = XFS_BTREE;
        recovery_test_be32(inode + 68, variant == 7 || single ? 6 : 7);
        memset(fork, 0, 256 - XFS_INODE_CORE);
        recovery_test_be32(fork, single ? 0x00010002 : 0x00020001);
        recovery_test_be64(fork + 4, variant == 9 ? 1 : 0);
        recovery_test_be64(fork + 4 + 8 * fork_max, single ? 46 : 45);
        if (single) {
                recovery_test_be64(fork + 12, next_key);
                recovery_test_be64(fork + 12 + 8 * fork_max, 47);
        } else {
                recovery_test_bmap_header(node, 1, 2, UINT64_MAX, UINT64_MAX);
                recovery_test_be64(node + 32, next_key);
                recovery_test_be64(node + 24 + 8 * block_max, 46);
                recovery_test_be64(node + 32 + 8 * block_max, 47);
        }
        recovery_test_bmap_header(leaf, 0, 1, UINT64_MAX, 47);
        recovery_test_bmap_header(last, variant == 12 ? 1 : 0, 1,
            variant == 10 ? UINT64_MAX : 46, UINT64_MAX);
        recovery_test_extent_record(leaf + 24, 0, 48, 2, 0);
        recovery_test_extent_record(last + 24, next_key, 53, 2, 1);
        if (variant == 11)
                recovery_test_extent_record(media + 193 * 256 + XFS_INODE_CORE, 0, 45, 1, 0);

        if (lazy)
                recovery_test_log_block(ss, 46, XFS_BLFT_BTREE);
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
test_xfs_orphan_extent_reclaim(struct xfs_mount *xm, int bmap)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        const unsigned char *first = media + 129 * 256, *second = media + 193 * 256;
        const struct xfs_log_free_extent ranges[] = {
                { 45, 1 }, { 46, 1 }, { 48, 2 }, { 47, 1 }, { 53, 2 }, { 58, 1 }
        };
        const struct xfs_log_free_extent inline_ranges[] = { { 48, 2 }, { 53, 2 }, { 58, 1 } };

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i], header_step = 0;
                const unsigned char *agi = media + 2 * ss;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < (bmap ? 14u : 9u); n++) {
                        int lazy = n == 1, retry = n == 2, single = n == 13;
                        int expected = n == 6 ? ENOSPC : n >= 3 && !single ? EIO : 0;
                        unsigned mapping_blocks = bmap ? 3 - single : 0;
                        unsigned nextents = 3 + mapping_blocks;
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        struct xfs_log_extent_item intent;
                        size_t count;

                        recovery_test_orphan_extent_image(ss, lazy, n);
                        if (bmap)
                                recovery_test_orphan_bmap_image(ss, lazy, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);

                        CHECK(error == expected);
                        CHECK(recovery_disk.step == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        if (expected != 0) {
                                CHECK(orphan == NULL && vectors == NULL && count == 0);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        if (error != 0)
                                goto done;
                        CHECK(count == (lazy ? 9u : 11u) + mapping_blocks);
                        if (count == 0)
                                goto done;
                        CHECK(xfs_le16(vectors[count - 1].bytes) == XFS_LI_EFI);
                        error = xfs_log_extent_decode(vectors[count - 1].bytes,
                            vectors[count - 1].length, &intent);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        CHECK(intent.count == nextents && intent.stride == 16);
                        if (intent.count != nextents || intent.stride != 16)
                                goto done;
                        for (unsigned j = 0; j < nextents; j++) {
                                const struct xfs_log_free_extent *range = bmap ?
                                    &ranges[j + single] : &inline_ranges[j];
                                const unsigned char *entry = intent.extents + 16 * j;

                                CHECK(xfs_le64(entry) == range->fsb && xfs_le32(entry + 8) == range->blocks);
                        }
                        if (retry) {
                                CHECK(header_step != 0);
                                recovery_disk.fail = header_step;
                        }
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == (retry ? EIO : 0));
                        CHECK(xfs_be32(durable + 2 * ss + XFS_AGI_UNLINK + 4) == 129);
                        CHECK(xfs_be32(durable + ss + 52) == 4);
                        if (n == 0 && error == 0)
                                header_step = recovery_disk.step - 1;
                        xfs_recovery_free_orphan_plan(orphan);
                        orphan = NULL;
                        if (lazy || retry) {
                                xfs_recovery_end(r);
                                r = NULL;
                                memcpy(media, durable, bytes);
                                recovery_disk.fail = recovery_disk.step = 0;
                                if (retry)
                                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_orphans, &orphan, &r) == 0);
                                else
                                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                                if (r == NULL)
                                        goto done;
                        }
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == EOPNOTSUPP);
                        CHECK(redo == NULL);
                        error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);
                        CHECK(error == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        if (error != 0)
                                goto done;
                        CHECK(xfs_recovery_publish_checkpoint(r, vectors, count) == 0);
                        CHECK(xfs_be32(durable + ss + 52) == 4);
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                                const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
                                const unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be32(agi + 28) == 126);
                                unsigned first_block = bmap ? 45 + single : 48;
                                uint64_t initial = (uint64_t)first_block << 32 | (3 + mapping_blocks);

                                CHECK(xfs_be64(media + 136) == 126);
                                CHECK(xfs_be64(media + 144) == 9 + mapping_blocks);
                                CHECK(xfs_be32(media + ss + 52) == 9 + mapping_blocks);
                                CHECK(xfs_be32(media + ss + 56) == 3 + mapping_blocks);
                                CHECK(xfs_be32(bno + 4) == 3 && xfs_be32(cnt + 4) == 3);
                                CHECK(xfs_be64(bno + 16) == initial);
                                CHECK(xfs_be64(bno + 24) == (UINT64_C(52) << 32 | 3));
                                CHECK(xfs_be64(bno + 32) == (UINT64_C(56) << 32 | 3));
                                if (bmap) {
                                        CHECK(xfs_be64(cnt + 32) == initial);
                                        CHECK(memcmp(cnt + 16, bno + 24, 16) == 0);
                                        if (lazy)
                                                CHECK(xfs_be32(media + 46 * XFS_BLOCK_SIZE) == 0);
                                } else {
                                        CHECK(memcmp(bno + 16, cnt + 16, 24) == 0);
                                }
                                CHECK(first[5] == XFS_EXTENTS);
                                CHECK(xfs_be16(first + 2) == 0 && xfs_be16(second + 2) == 0);
                                CHECK(xfs_be64(first + 56) == 0 && xfs_be64(second + 56) == 0);
                                CHECK(xfs_be64(first + 64) == 0 && xfs_be32(first + 76) == 0);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                        recovery_disk.fail = 0;
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_orphan_attr_image(unsigned ss, unsigned variant)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *inode = media + 129 * 256;
        unsigned char *data = inode + XFS_INODE_CORE, *attr = data + 64;
        int lazy = variant == 1;
        uint32_t blocks = 4;

        recovery_test_orphan_extent_image(ss, lazy, 0);
        if (variant == 1) {
                unsigned old_max = (256 - XFS_INODE_CORE - 4) / 16;
                unsigned new_max = (64 - 4) / 16;

                recovery_test_orphan_bmap_image(ss, lazy, 0);
                recovery_test_be64(data + 4 + 8 * new_max,
                    xfs_be64(data + 4 + 8 * old_max));
                memset(attr, 0, 256 - XFS_INODE_CORE - 64);
                blocks += 3;
        }
        inode[82] = 8;
        switch (variant) {
        case 0:
        case 4:
        case 6:
        case 8:
        case 9:
                inode[83] = XFS_LOCAL;
                recovery_test_short_attr(attr);
                if (variant == 4)
                        attr[5] = 3;
                if (variant == 6)
                        inode[82] = 20;
                if (variant == 8)
                        inode[82] = 2;
                if (variant == 9)
                        attr[7] = 0;
                break;
        case 1:
        case 5:
                inode[83] = XFS_EXTENTS;
                inode[81] = 1;
                recovery_test_extent_record(attr, 0, 59, 1, variant == 5);
                blocks++;
                break;
        case 2:
        case 3:
        case 7: {
                unsigned char *leaf = media + 60 * XFS_BLOCK_SIZE;
                unsigned max = (256 - XFS_INODE_CORE - 64 - 4) / 16;

                inode[83] = XFS_BTREE;
                inode[81] = variant == 7 ? 2 : 1;
                recovery_test_be32(attr, 0x00010001);
                recovery_test_be64(attr + 4 + max * 8, 60);
                recovery_test_bmap_header(leaf, 0, 1, UINT64_MAX, UINT64_MAX);
                recovery_test_extent_record(leaf + 24, 0, variant == 3 ? 48 : 59, 1, 0);
                if (variant == 2)
                        recovery_test_log_block(ss, 60, XFS_BLFT_BTREE);
                blocks += 2;
                break;
        }
        }
        recovery_test_be32(inode + 68, blocks);
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
test_xfs_orphan_attr_reclaim(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i];

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < 10; n++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        struct xfs_log_extent_item intent;
                        size_t count;

                        recovery_test_orphan_attr_image(ss, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);

                        CHECK(error == (n < 3 ? 0 : EIO));
                        CHECK(recovery_disk.step == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        if (n >= 3) {
                                CHECK(orphan == NULL && vectors == NULL && count == 0);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        if (error != 0)
                                goto done;
                        CHECK(count == (n == 0 ? 11u : 12u));
                        if (count == 0)
                                goto done;
                        error = xfs_log_extent_decode(vectors[count - 1].bytes,
                            vectors[count - 1].length, &intent);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        CHECK(intent.count == (n == 0 ? 3u : n == 1 ? 7u : 5u));
                        CHECK(xfs_recovery_publish_checkpoint(r, vectors, count) == 0);
                        CHECK(xfs_be32(durable + ss + 52) == 4);
                        CHECK(durable[129 * 256 + 82] == 8);
                        xfs_recovery_free_orphan_plan(orphan);
                        orphan = NULL;
                        if (n == 2) {
                                xfs_recovery_end(r);
                                r = NULL;
                                memcpy(media, durable, bytes);
                                CHECK(xfs_recovery_begin(xm, &r) == 0);
                                if (r == NULL)
                                        goto done;
                        }
                        error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        CHECK(xfs_recovery_publish_checkpoint(r, vectors, count) == 0);
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                                const unsigned char *inode = media + 129 * 256;
                                const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
                                const unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;
                                uint64_t first = n == 1 ? (UINT64_C(45) << 32 | 6) :
                                    (UINT64_C(48) << 32 | 3);
                                uint64_t last = UINT64_C(56) << 32 | (3 + n);
                                unsigned gained = n == 0 ? 5 : n == 1 ? 9 : 7;

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be32(media + 2 * ss + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be64(media + 136) == 126 && xfs_be64(media + 144) == 4 + gained);
                                CHECK(xfs_be32(media + ss + 52) == 4 + gained);
                                CHECK(xfs_be64(bno + 16) == first);
                                CHECK(xfs_be64(bno + 24) == (UINT64_C(52) << 32 | 3));
                                CHECK(xfs_be64(bno + 32) == last);
                                if (n == 1) {
                                        CHECK(xfs_be64(cnt + 16) == xfs_be64(bno + 24));
                                        CHECK(xfs_be64(cnt + 24) == last && xfs_be64(cnt + 32) == first);
                                } else {
                                        CHECK(memcmp(cnt + 16, bno + 16, 24) == 0);
                                }
                                CHECK(xfs_be16(inode + 2) == 0 && xfs_be64(inode + 64) == 0);
                                CHECK(xfs_be16(inode + 80) == 0 && inode[82] == 0 && inode[83] == XFS_EXTENTS);
                                if (n == 2)
                                        CHECK(xfs_be32(media + 60 * XFS_BLOCK_SIZE) == 0);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_orphan_symlink_image(unsigned ss, unsigned variant)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *first = media + 129 * 256, *second = media + 193 * 256;
        unsigned char *local = first + XFS_INODE_CORE;
        unsigned char *remote = second + XFS_INODE_CORE;
        unsigned char *target = media + 58 * XFS_BLOCK_SIZE;

        recovery_test_orphan_extent_image(ss, variant == 2, 0);
        first[2] = second[2] = S_IFLNK >> 8;
        first[5] = XFS_LOCAL;
        first[82] = 8;
        first[83] = XFS_LOCAL;
        recovery_test_short_attr(local + 64);
        recovery_test_be64(first + 56, variant == 3 ? 65 : 5);
        recovery_test_be64(first + 64, 0);
        recovery_test_be32(first + 76, variant == 4 ? 1 : 0);
        memcpy(local, "a/b/c", 5);
        if (variant == 0) {
                second[5] = XFS_LOCAL;
                recovery_test_be64(second + 56, 5);
                recovery_test_be64(second + 64, 0);
                recovery_test_be32(second + 76, 0);
                memcpy(remote, "a/b/c", 5);
        } else {
                recovery_test_be64(second + 56, variant == 5 ? XFS_SYMLINK_MAX + 1 : 200);
                recovery_test_be64(second + 64, 2);
                second[81] = 1;
                second[82] = 8;
                second[83] = XFS_EXTENTS;
                recovery_test_extent_record(remote, 0, 58, 1, variant == 6);
                recovery_test_extent_record(remote + 64, 0, variant == 8 ? 58 : 59, 1, 0);
                memset(target, 'x', 200);
                if (variant == 7)
                        target[1] = 0;
                if (variant == 2)
                        recovery_test_log_block(ss, 58, 0);
        }
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
test_xfs_orphan_symlink_reclaim(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i];

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < 9; n++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        size_t count;

                        recovery_test_orphan_symlink_image(ss, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);

                        CHECK(error == (n < 3 ? 0 : EIO));
                        CHECK(recovery_disk.step == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        if (n >= 3) {
                                CHECK(orphan == NULL && vectors == NULL && count == 0);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        if (error != 0)
                                goto done;
                        CHECK(count == (n == 1 ? 12u : 10u));
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        CHECK(xfs_be32(durable + ss + 52) == 4);
                        CHECK((xfs_be16(durable + 193 * 256 + 2) & S_IFMT) == S_IFLNK);
                        if (n == 2) {
                                xfs_recovery_end(r);
                                r = NULL;
                                memcpy(media, durable, bytes);
                                CHECK(xfs_recovery_begin(xm, &r) == 0);
                                if (r == NULL)
                                        goto done;
                        }
                        if (n != 0) {
                                CHECK(xfs_recovery_stage_buffers(r, &redo) == EOPNOTSUPP);
                                CHECK(redo == NULL);
                                error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);
                                CHECK(error == 0);
                                if (error != 0)
                                        goto done;
                                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                                CHECK(error == 0);
                                if (error != 0)
                                        goto done;
                        }
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                                const unsigned char *first = media + 129 * 256, *second = media + 193 * 256;
                                const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
                                const unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;
                                unsigned free_blocks = n == 0 ? 4 : 6;
                                uint64_t last = UINT64_C(56) << 32 | (n == 0 ? 2 : 4);

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be32(media + 2 * ss + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be64(media + 136) == 126 && xfs_be64(media + 144) == free_blocks);
                                CHECK(xfs_be32(media + ss + 52) == free_blocks);
                                CHECK(xfs_be64(bno + 32) == last && xfs_be64(cnt + 32) == last);
                                CHECK(xfs_be16(first + 2) == 0 && xfs_be16(second + 2) == 0);
                                CHECK(xfs_be64(first + 56) == 5 && xfs_be64(second + 56) == (n == 0 ? 5u : 0u));
                                CHECK(xfs_be64(second + 64) == 0 && xfs_be16(second + 80) == 0);
                                CHECK(first[82] == 0 && second[82] == 0);
                                if (n == 2)
                                        CHECK(xfs_be32(media + 58 * XFS_BLOCK_SIZE) == 0);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_orphan_dir_image(unsigned ss, unsigned scenario)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *first = media + 129 * 256, *second = media + 193 * 256;
        unsigned char *local = first + XFS_INODE_CORE;
        unsigned shift = scenario == 10 ? 1 : scenario == 12 ? 4 :
            scenario >= 11 && scenario < 16 ? 2 : 0;
        unsigned size = XFS_BLOCK_SIZE << shift;
        unsigned end = size - 8 - 3 * 8;
        unsigned agb = scenario == 12 ? 44 : 58;
        int fragmented = shift == 2;
        unsigned char *block = fragmented ? kmem_zalloc(size, KM_SLEEP) : media + agb * XFS_BLOCK_SIZE;

        recovery_test_orphan_extent_image(ss, scenario == 2, 0);
        first[2] = second[2] = S_IFDIR >> 8;
        first[5] = XFS_LOCAL;
        first[82] = 8;
        first[83] = XFS_LOCAL;
        recovery_test_short_attr(local + 64);
        recovery_test_be64(first + 56, 6);
        recovery_test_be64(first + 64, 0);
        recovery_test_be32(first + 76, 0);
        local[0] = scenario == 3;
        local[1] = 0;
        recovery_test_be32(local + 2, scenario == 4 ? 129 : 128);
        if (scenario == 0) {
                second[5] = XFS_LOCAL;
                recovery_test_be64(second + 56, 6);
                recovery_test_be64(second + 64, 0);
                recovery_test_be32(second + 76, 0);
                memcpy(second + XFS_INODE_CORE, local, 6);
        } else if (scenario >= 21) {
                /*
                 * Leaf format (21, 23, 24): data blocks 58 and 59, LEAF1 block 45.
                 * Node format (22): data block 58, node 44 over LEAFN blocks 45
                 * and 46, free index 47.
                 */
                const uint64_t leaf_lbn = XFS_DIR_SPACE / XFS_BLOCK_SIZE;
                unsigned char *data = media + 58 * XFS_BLOCK_SIZE;
                unsigned char *index = media + 45 * XFS_BLOCK_SIZE;
                int node = scenario == 22;

                second[5] = XFS_EXTENTS;
                recovery_test_be64(second + 56, (node ? 1 : 2) * XFS_BLOCK_SIZE);
                recovery_test_be64(second + 64, node ? 5 : 3);
                recovery_test_be32(second + 76, node ? 3 : 2);
                recovery_test_extent_record(second + XFS_INODE_CORE, 0, 58, node ? 1 : 2, 0);
                recovery_test_extent_record(second + XFS_INODE_CORE + 16, leaf_lbn,
                    node ? 44 : 45, node ? 3 : 1, 0);
                if (node)
                        recovery_test_extent_record(second + XFS_INODE_CORE + 32, 2 * leaf_lbn, 47, 1, 0);
                if (scenario == 25) {
                        /* The same two records, in a B+tree leaf (block 55) under the inode root. */
                        unsigned char *fork = second + XFS_INODE_CORE;
                        unsigned char *bmap = media + 55 * XFS_BLOCK_SIZE;
                        const unsigned max = (256 - XFS_INODE_CORE - 4) / 16;

                        memset(bmap, 0, XFS_BLOCK_SIZE);
                        recovery_test_bmap_header(bmap, 0, 2, UINT64_MAX, UINT64_MAX);
                        memcpy(bmap + 24, fork, 32);
                        memset(fork, 0, 256 - XFS_INODE_CORE);
                        recovery_test_be32(fork, 1u << 16 | 1);
                        recovery_test_be64(fork + 4, 0);
                        recovery_test_be64(fork + 4 + max * 8, 55);
                        second[5] = XFS_BTREE;
                        recovery_test_be64(second + 64, 4);
                }
                memset(media + 44 * XFS_BLOCK_SIZE, 0, 4 * XFS_BLOCK_SIZE);
                memset(data, 0, 2 * XFS_BLOCK_SIZE);
                recovery_test_be32(data, 0x58443244);
                recovery_test_be64(data + 16, 193);
                data[24] = 1;
                data[25] = '.';
                data[31] = 16;
                recovery_test_be64(data + 32, 128);
                data[40] = 2;
                data[41] = data[42] = '.';
                data[47] = 32;
                recovery_test_be32(data + 48, (UINT32_C(0xffff) << 16) | (XFS_BLOCK_SIZE - 48));
                data[XFS_BLOCK_SIZE - 1] = 48;
                if (!node) {
                        unsigned char *empty = data + XFS_BLOCK_SIZE;
                        unsigned at = 16;

                        recovery_test_be32(empty, 0x58443244);
                        if (scenario == 23) {
                                /* A name left in a later data block. */
                                recovery_test_be64(empty + 16, 200);
                                empty[24] = 1;
                                empty[25] = 'x';
                                empty[31] = 16;
                                at = 32;
                        }
                        recovery_test_be32(empty + at, (UINT32_C(0xffff) << 16) | (XFS_BLOCK_SIZE - at));
                        recovery_test_be32(empty + XFS_BLOCK_SIZE - 4, at);
                        recovery_test_be32(index + 8, 0xd2f1u << 16);
                        recovery_test_be32(index + 12, 2u << 16 | (scenario == 24));
                        recovery_test_be32(index + 16, '.');
                        recovery_test_be32(index + 20, 2);
                        recovery_test_be32(index + 24, ('.' << 7) ^ '.');
                        recovery_test_be32(index + 28, 4);
                        recovery_test_be32(index + XFS_BLOCK_SIZE - 4, 2);
                } else {
                        unsigned char *root = media + 44 * XFS_BLOCK_SIZE;

                        recovery_test_be32(root + 8, 0xfebeu << 16);
                        recovery_test_be32(root + 12, 2u << 16 | 1);
                        recovery_test_be32(root + 16, '.');
                        recovery_test_be32(root + 20, (uint32_t)leaf_lbn + 1);
                        recovery_test_be32(root + 24, ('.' << 7) ^ '.');
                        recovery_test_be32(root + 28, (uint32_t)leaf_lbn + 2);
                        for (unsigned i = 0; i < 2; i++) {
                                unsigned char *leaf = index + i * XFS_BLOCK_SIZE;

                                recovery_test_be32(leaf, i == 0 ? 2 + (uint32_t)leaf_lbn : 0);
                                recovery_test_be32(leaf + 4, i == 0 ? 0 : 1 + (uint32_t)leaf_lbn);
                                recovery_test_be32(leaf + 8, 0xd2ffu << 16);
                                recovery_test_be32(leaf + 12, 1u << 16);
                                recovery_test_be32(leaf + 16, i == 0 ? '.' : ('.' << 7) ^ '.');
                                recovery_test_be32(leaf + 20, i == 0 ? 2 : 4);
                        }
                        recovery_test_be32(media + 47 * XFS_BLOCK_SIZE, 0x58443246);
                }
        } else if (scenario == 16 || scenario == 18 || scenario == 19) {
                second[5] = scenario == 18 ? XFS_LOCAL : XFS_EXTENTS;
                recovery_test_be64(second + 56, 0);
                recovery_test_be64(second + 64, scenario == 18 ? 0 : 1);
                recovery_test_be32(second + 76, 0);
                if (scenario == 16) {
                        second[81] = 1;
                        second[82] = 8;
                        second[83] = XFS_EXTENTS;
                        recovery_test_extent_record(second + XFS_INODE_CORE + 64, 0, 58, 1, 0);
                }
        } else {
                media[192] = shift;
                recovery_test_be64(second + 56, scenario >= 17 ? 0 : scenario == 9 ? 2 * size : size);
                recovery_test_be64(second + 64, 1u << shift);
                recovery_test_extent_record(second + XFS_INODE_CORE, 0, agb,
                    fragmented ? 2 : 1u << shift, 0);
                recovery_test_be32(block, scenario == 20 ? 0x58443244 : 0x58443242);
                recovery_test_be32(block + 4, (48u << 16) | (end - 48));
                recovery_test_be64(block + 16, 193);
                block[24] = 1;
                block[25] = '.';
                block[31] = 16;
                recovery_test_be64(block + 32, scenario == 8 ? 1024 : 128);
                block[40] = 2;
                block[41] = block[42] = '.';
                block[47] = scenario == 5 ? 24 : 32;
                recovery_test_be32(block + 48, (UINT32_C(0xffff) << 16) | (end - 48));
                block[end - 1] = 48;
                recovery_test_be32(block + end, '.');
                recovery_test_be32(block + end + 4, 2);
                recovery_test_be32(block + end + 8, scenario == 7 ? '.' : (('.' << 7) ^ '.'));
                recovery_test_be32(block + end + 12, scenario == 7 ? 2 : 4);
                recovery_test_be32(block + end + 24, 3);
                recovery_test_be32(block + end + 28, scenario == 6 ? 0 : 1);
                if (scenario == 2) {
                        recovery_test_be32(media + 204, XFS_V4_LAZYSB | XFS_V4_FTYPE);
                        block[26] = block[43] = 2;
                        recovery_test_log_block(ss, 58, 0);
                }
                if (scenario == 17)
                        recovery_test_log_block(ss, 58, 0);
                if (scenario == 10) {
                        const struct recovery_test_buf_map map = { agb, 2 };

                        recovery_test_log_buffers(ss, &map, 1, 0);
                }
                if (fragmented) {
                        const struct recovery_test_buf_map maps[] = { { agb, 2 }, { 45, 2 } };
                        unsigned logical = scenario == 13 ? 3 : 2;
                        unsigned length = scenario == 14 ? 1 : 2;

                        recovery_test_be32(second + 76, 2);
                        recovery_test_extent_record(second + XFS_INODE_CORE + 16, logical,
                            scenario == 15 ? agb + 1 : 45, length, 0);
                        memcpy(media + agb * XFS_BLOCK_SIZE, block, 2 * XFS_BLOCK_SIZE);
                        memcpy(media + 45 * XFS_BLOCK_SIZE, block + 2 * XFS_BLOCK_SIZE, 2 * XFS_BLOCK_SIZE);
                        kmem_free(block, size);
                        if (scenario == 11)
                                recovery_test_log_buffers(ss, maps, 2, 0);
                }
                if (scenario == 12) {
                        unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
                        unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;

                        recovery_test_be64(bno + 16, UINT64_C(22) << 32 | 1);
                        recovery_test_be64(bno + 24, UINT64_C(60) << 32 | 2);
                        recovery_test_be64(bno + 32, UINT64_C(63) << 32 | 1);
                        recovery_test_be64(cnt + 16, xfs_be64(bno + 16));
                        recovery_test_be64(cnt + 24, xfs_be64(bno + 32));
                        recovery_test_be64(cnt + 32, xfs_be64(bno + 24));
                }
        }
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
test_xfs_orphan_dir_reclaim(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i];

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < 26; n++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        size_t count;
                        int valid = n < 3 || (n >= 10 && n <= 12) || n == 16 || n == 17 || n == 21 || n == 22 || n == 25;
                        int expected = valid ? 0 : EIO;

                        recovery_test_orphan_dir_image(ss, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);

                        CHECK(error == expected);
                        CHECK(recovery_disk.step == 0);
                        if (expected != 0) {
                                CHECK(orphan == NULL && vectors == NULL && count == 0);
                                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        if (error != 0)
                                goto done;
                        if ((n >= 10 && n <= 12) || n == 21 || n == 22 || n == 25) {
                                unsigned cancellations = 0;
                                unsigned size = n == 12 ? 16 * XFS_BLOCK_SIZE : n >= 21 ? XFS_BLOCK_SIZE : 2 * XFS_BLOCK_SIZE;

                                for (size_t j = 0; j < count; j++) {
                                        const unsigned char *p = vectors[j].bytes;

                                        if (vectors[j].length == XFS_BUF_FORMAT_BYTES(size) &&
                                            xfs_le16(p) == XFS_LI_BUF && xfs_le16(p + 4) == XFS_BLF_CANCEL) {
                                                CHECK(xfs_le16(p + 6) == size / XFS_LOG_BASIC);
                                                cancellations++;
                                        }
                                }
                                CHECK(cancellations == (n == 11 ? 2u : n == 21 ? 3u : n == 22 ? 5u : n == 25 ? 4u : 1u));
                        }
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        if (n == 2 || n == 10 || n == 11 || n == 17) {
                                xfs_recovery_end(r);
                                r = NULL;
                                memcpy(media, durable, bytes);
                                CHECK(xfs_recovery_begin(xm, &r) == 0);
                                if (r == NULL)
                                        goto done;
                        }
                        if (n != 0) {
                                CHECK(xfs_recovery_stage_buffers(r, &redo) == EOPNOTSUPP && redo == NULL);
                                error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);
                                CHECK(error == 0);
                                if (error != 0)
                                        goto done;
                                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                                CHECK(error == 0);
                                if (error != 0)
                                        goto done;
                        }
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                                const unsigned char *first = media + 129 * 256, *second = media + 193 * 256;
                                unsigned gained = n == 10 ? 2 : n == 11 ? 4 : n == 12 ? 16 : n == 21 ? 3 : n == 22 ? 5 : n == 25 ? 4 : n != 0;

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be32(media + 2 * ss + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be64(media + 136) == 126 && xfs_be64(media + 144) == 4 + gained);
                                CHECK(xfs_be32(media + ss + 52) == 4 + gained);
                                CHECK(xfs_be16(first + 2) == 0 && xfs_be64(first + 56) == 6 && first[82] == 0);
                                CHECK(xfs_be16(second + 2) == 0 && xfs_be64(second + 64) == 0);
                                CHECK(xfs_be64(second + 56) == (n == 0 ? 6u : 0u));
                                if (n == 2 || n == 10 || n == 11 || n == 17)
                                        CHECK(xfs_be32(media + 58 * XFS_BLOCK_SIZE) == 0);
                                if (n == 11)
                                        CHECK(xfs_be32(media + 47 * XFS_BLOCK_SIZE - 8) == 0);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_log_special(unsigned char *media, unsigned ss, unsigned ino, unsigned mode,
    unsigned forkoff, int log_dev)
{
        unsigned char *inode = media + ino * 256;
        unsigned char *log = media + xfs_be32(media + 52) * XFS_BLOCK_SIZE;
        const uint32_t blocks = xfs_be32(media + 96);
        const uint64_t lsn = UINT64_C(1) << 32;
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                .size = 32768, .alignment = ss
        };
        unsigned char format[56] = { 0 }, core[XFS_DINODE_CORE] = { 0 }, attr[12] = { 0 };
        const struct xfs_log_vector vectors[] = {
                { format, sizeof(format) }, { core, sizeof(core) }, { attr, sizeof(attr) }
        };

        recovery_test_le32(format, XFS_LI_INODE | (3u << 16));
        recovery_test_le32(format + 4, XFS_ILOG_CORE | XFS_ILOG_ADATA | (log_dev ? XFS_ILOG_DEV : 0));
        recovery_test_le32(format + 8, 9);
        recovery_test_le32(format + 16, ino);
        recovery_test_le32(format + 24, 0x01234567);
        recovery_test_le32(format + 40, (ino / 16) * (XFS_BLOCK_SIZE / XFS_LOG_BASIC));
        recovery_test_le32(format + 48, XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        recovery_test_le32(format + 52, (ino % 16) * 256);
        recovery_test_le32(core, XFS_INODE_MAGIC | (mode << 16));
        core[4] = 2;
        core[5] = mode == S_IFREG ? XFS_EXTENTS : XFS_DEV;
        recovery_test_le32(core + 16, xfs_be32(inode + 16));
        recovery_test_le32(core + 28, (uint32_t)xfs_be16(inode + 30) << 16);
        recovery_test_le32(core + 92, xfs_be32(inode + 92));
        core[82] = forkoff;
        core[83] = XFS_LOCAL;
        recovery_test_short_attr(attr);
        memset(log, 0, blocks * XFS_BLOCK_SIZE);
        CHECK(xfs_log_encode_checkpoint(log, blocks * XFS_BLOCK_SIZE,
            &emit, 1, vectors, 3) > 0);
}

static void
test_xfs_special_inode_replay(struct xfs_mount *xm)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *inode = media + RECOVERY_HOME * XFS_BLOCK_SIZE;

        for (unsigned n = 0; n < 4; n++) {
                struct xfs_recovery *r = NULL;
                struct xfs_replay_buffers *redo = NULL;

                recovery_test_image(512, 0, 0);
                recovery_test_inode_core(media, RECOVERY_HOME * 16, UINT32_MAX);
                recovery_test_be32(inode + XFS_INODE_CORE, 0x00aabbcc);
                recovery_test_log_special(media, 512, RECOVERY_HOME * 16,
                    n == 2 ? S_IFREG : S_IFCHR, n == 3 ? 2 : 1, n != 1);
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == (n < 2 ? 0 : EIO));
                CHECK(recovery_disk.step == 0);
                if (redo != NULL) {
                        size_t count;
                        const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == 1);
                        if (count == 1) {
                                const unsigned char *staged = writes[0].data;

                                CHECK(staged[5] == XFS_DEV && xfs_be16(staged + 2) == S_IFCHR);
                                CHECK(xfs_be32(staged + XFS_INODE_CORE) == (n == 0 ? 0x01234567u : 0x00aabbccu));
                                CHECK(staged[82] == 1 && staged[XFS_INODE_CORE + 15] == 'a');
                        }
                        xfs_recovery_free_buffers(redo);
                } else {
                        CHECK(n >= 2 && xfs_recovery_write(r, NULL, 0) == EINVAL);
                }
                CHECK(memcmp(media, recovery_disk.durable, sizeof(recovery_disk.durable)) == 0);
                xfs_recovery_end(r);
        }
}

static void
test_xfs_special_orphan_reclaim(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *first = media + 129 * 256, *second = media + 193 * 256;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i];

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < 6; n++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        size_t count;

                        recovery_test_orphan_extent_image(ss, n == 1, 0);
                        first[2] = (n == 0 ? S_IFREG : n == 1 ? S_IFIFO : S_IFCHR) >> 8;
                        second[2] = (n == 1 ? S_IFSOCK : S_IFBLK) >> 8;
                        first[5] = n == 0 || n == 2 ? XFS_EXTENTS : XFS_DEV;
                        second[5] = XFS_DEV;
                        recovery_test_be64(first + 56, n == 3 ? 1 : 0);
                        recovery_test_be64(first + 64, n == 4 ? 1 : 0);
                        recovery_test_be32(first + 76, n == 4 ? 1 : 0);
                        recovery_test_be32(first + XFS_INODE_CORE, 0);
                        recovery_test_be64(second + 56, 0);
                        recovery_test_be64(second + 64, n == 1 ? 1 : 0);
                        recovery_test_be32(second + 76, 0);
                        recovery_test_be32(second + XFS_INODE_CORE, n == 1 ? 0 : 0x07654321);
                        if (n == 0)
                                recovery_test_log_special(media, ss, 129, S_IFCHR, 1, 1);
                        if (n == 1 || n == 5) {
                                second[82] = n == 5 ? 2 : 1;
                                second[83] = XFS_EXTENTS;
                                second[81] = n == 1;
                                recovery_test_extent_record(second + XFS_INODE_CORE + 8, 0, 58, 1, 0);
                        }
                        memcpy(durable, media, bytes);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);

                        CHECK(error == (n < 2 ? 0 : EIO));
                        CHECK(recovery_disk.step == 0);
                        if (error != 0 || n >= 2) {
                                CHECK(orphan == NULL && vectors == NULL && count == 0);
                                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        if (n == 1) {
                                CHECK(xfs_recovery_stage_buffers(r, &redo) == EOPNOTSUPP && redo == NULL);
                                error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);
                                CHECK(error == 0);
                                if (error != 0)
                                        goto done;
                                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                                CHECK(error == 0);
                                if (error != 0)
                                        goto done;
                        }
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be32(media + 2 * ss + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be64(media + 136) == 126 && xfs_be64(media + 144) == 4 + n);
                                CHECK(xfs_be16(first + 2) == 0 && xfs_be16(second + 2) == 0);
                                CHECK(first[5] == XFS_EXTENTS && second[5] == XFS_EXTENTS);
                                CHECK(xfs_be64(second + 64) == 0 && second[81] == 0 && second[82] == 0);
                                if (n == 0)
                                        CHECK(xfs_be32(first + XFS_INODE_CORE) == 0x01234567u);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_free_inode_items(unsigned ss, unsigned scenario)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *log = media + RECOVERY_MIXED_LOG * XFS_BLOCK_SIZE;
        const unsigned log_blocks = 20, fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint64_t lsn = UINT64_C(1) << 32;
        struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = log_blocks * fs_step, .size = 32768, .alignment = ss
        };
        unsigned char buf[3][24], formats[2][56] = { { 0 } };
        unsigned char cores[2][XFS_DINODE_CORE] = { { 0 } }, link[XFS_BUF_CHUNK] = { 0 };
        unsigned char *agi = kmem_alloc(2 * XFS_BLOCK_SIZE, KM_SLEEP);
        unsigned char *tree = agi + XFS_BLOCK_SIZE;
        const struct xfs_log_vector vectors[] = {
                { formats[0], sizeof(formats[0]) }, { cores[0], sizeof(cores[0]) },
                { formats[1], sizeof(formats[1]) }, { cores[1], sizeof(cores[1]) },
                { buf[0], sizeof(buf[0]) }, { agi, ss },
                { buf[1], sizeof(buf[1]) }, { tree, XFS_BLOCK_SIZE },
                { buf[2], sizeof(buf[2]) }, { link, sizeof(link) }
        };

        recovery_test_mixed_reclaim_image(ss, 1, log_blocks, 0);
        unsigned char *first = media + 129 * 256;

        first[2] = S_IFDIR >> 8;
        first[5] = XFS_LOCAL;
        recovery_test_be64(first + 56, 6);
        recovery_test_be32(first + XFS_INODE_CORE + 2, 128);
        memcpy(agi, media + 2 * ss, ss);
        memcpy(tree, media + 16 * XFS_BLOCK_SIZE, XFS_BLOCK_SIZE);
        recovery_test_be32(agi + 28, scenario == 1 ? 125 : 126);
        if (scenario != 2)
                recovery_test_be32(agi + XFS_AGI_UNLINK + 4, UINT32_MAX);
        recovery_test_inode_record(tree + 16, 128, scenario == 1 ? 62 : 63,
            scenario == 1 ? UINT64_MAX - 3 : UINT64_MAX - 1);
        recovery_test_inode_record(tree + 32, 192, 63, UINT64_MAX - 4);
        CHECK(xfs_log_encode_full_buffer(buf[0], sizeof(buf[0]), 2 * ss / XFS_LOG_BASIC,
            ss / XFS_LOG_BASIC, XFS_BLFT_AGI) == (int)sizeof(buf[0]));
        CHECK(xfs_log_encode_full_buffer(buf[1], sizeof(buf[1]), 16 * fs_step,
            fs_step, XFS_BLFT_BTREE) == (int)sizeof(buf[1]));
        CHECK(xfs_log_encode_full_buffer(buf[2], sizeof(buf[2]), 8 * fs_step,
            fs_step, 0) == (int)sizeof(buf[2]));
        recovery_test_le32(buf[2] + 4, (fs_step << 16) | XFS_BLF_INODE_BUF);
        recovery_test_le32(buf[2] + 20, 1u << (256 / XFS_BUF_CHUNK));
        recovery_test_be32(link + XFS_DINODE_CORE, UINT32_MAX);

        for (unsigned i = 0; i < 2; i++) {
                unsigned ino = i == 0 ? 129 : 193;

                recovery_test_le32(formats[i], XFS_LI_INODE | (2u << 16));
                recovery_test_le32(formats[i] + 4, XFS_ILOG_CORE);
                recovery_test_le32(formats[i] + 16, ino);
                recovery_test_le32(formats[i] + 40, ino / 16 * fs_step);
                recovery_test_le32(formats[i] + 48, fs_step);
                recovery_test_le32(formats[i] + 52, 256);
                recovery_test_le32(cores[i], XFS_INODE_MAGIC);
                cores[i][4] = 2;
                cores[i][5] = XFS_EXTENTS;
                cores[i][83] = XFS_EXTENTS;
                recovery_test_le32(cores[i] + 28, (uint32_t)xfs_be16(media + ino * 256 + 30) << 16);
                recovery_test_le32(cores[i] + 56, i == 0 ? 6 : 0);
                recovery_test_le32(cores[i] + 64, scenario == 4 && i == 0 ? 1 : 0);
                recovery_test_le32(cores[i] + 92, 43 + i);
        }
        memset(log, 0, log_blocks * XFS_BLOCK_SIZE);
        int len = xfs_log_encode_checkpoint(log, log_blocks * XFS_BLOCK_SIZE, &emit, 1,
            vectors, scenario == 3 ? 8 : 10);

        CHECK(len > 0);
        if (len > 0 && scenario == 5) {
                const struct xfs_log_vector reuse[] = {
                        vectors[0], vectors[1], vectors[4], vectors[5], vectors[6], vectors[7]
                };
                unsigned used = (unsigned)len * XFS_LOG_BASIC;

                emit.previous = lsn;
                emit.lsn = lsn | (unsigned)len;
                recovery_test_le32(cores[0], XFS_INODE_MAGIC | ((S_IFREG | 0600u) << 16));
                recovery_test_le32(cores[0] + 16, 1);
                recovery_test_le32(cores[0] + 56, 0);
                recovery_test_be32(agi + 28, 125);
                recovery_test_inode_record(tree + 16, 128, 62, UINT64_MAX - 3);
                CHECK(xfs_log_encode_checkpoint(log + used, log_blocks * XFS_BLOCK_SIZE - used,
                    &emit, 2, reuse, sizeof(reuse) / sizeof(reuse[0])) > 0);
        }
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
        kmem_free(agi, 2 * XFS_BLOCK_SIZE);
}

static void
test_xfs_logged_inode_free(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i];

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < 6; n++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        int valid = n == 0 || n == 5;

                        recovery_test_free_inode_items(ss, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == (valid ? 0 : EIO));
                        CHECK(recovery_disk.step == 0);
                        CHECK(memcmp(media, durable, bytes) == 0);
                        if (redo != NULL && valid) {
                                size_t count;
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be16(media + 129 * 256 + 2) == (n == 5 ? S_IFREG | 0600 : 0));
                                CHECK(xfs_be64(media + 129 * 256 + 56) == (n == 5 ? 0u : 6u));
                                CHECK(xfs_be32(media + 129 * 256 + 92) == 43);
                                CHECK(xfs_be32(media + 129 * 256 + XFS_DINODE_CORE) == UINT32_MAX);
                                CHECK(xfs_be16(media + 193 * 256 + 2) == 0);
                                CHECK(xfs_be32(media + 193 * 256 + 92) == 44);
                                CHECK(xfs_be64(media + 136) == (n == 5 ? 125u : 126u));
                                CHECK(xfs_be32(media + 2 * ss + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                        } else {
                                CHECK(redo == NULL && !valid);
                                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        }
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_end(r);
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_log_retired_cluster(unsigned ss)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *log = media + RECOVERY_MIXED_LOG * XFS_BLOCK_SIZE;
        unsigned char *cluster = media + 12 * XFS_BLOCK_SIZE;
        const unsigned fs_step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
        const uint32_t blocks = xfs_be32(media + 96);
        const uint64_t lsn = UINT64_C(1) << 32;
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = blocks * fs_step, .size = 32768, .alignment = ss
        };
        unsigned char buf[XFS_BUF_FORMAT_BYTES(2 * XFS_BLOCK_SIZE)], links[24];
        unsigned char format[56] = { 0 }, core[XFS_DINODE_CORE] = { 0 }, link[XFS_BUF_CHUNK] = { 0 };
        const struct xfs_log_vector vectors[] = {
                { buf, sizeof(buf) }, { cluster, 2 * XFS_BLOCK_SIZE },
                { format, sizeof(format) }, { core, sizeof(core) },
                { links, sizeof(links) }, { link, sizeof(link) }
        };

        CHECK(xfs_log_encode_full_buffer(buf, sizeof(buf), 12 * fs_step, 2 * fs_step,
            XFS_BLFT_DINO) == (int)sizeof(buf));
        CHECK(xfs_log_encode_full_buffer(links, sizeof(links), 12 * fs_step, fs_step,
            0) == (int)sizeof(links));
        recovery_test_le32(links + 4, (fs_step << 16) | XFS_BLF_INODE_BUF);
        recovery_test_le32(links + 20, 1u << (256 / XFS_BUF_CHUNK));
        recovery_test_be32(link + XFS_DINODE_CORE, UINT32_MAX);
        recovery_test_le32(format, XFS_LI_INODE | (2u << 16));
        recovery_test_le32(format + 4, XFS_ILOG_CORE);
        recovery_test_le32(format + 16, 193);
        recovery_test_le32(format + 40, 12 * fs_step);
        recovery_test_le32(format + 48, fs_step);
        recovery_test_le32(format + 52, 256);
        recovery_test_le32(core, XFS_INODE_MAGIC | ((S_IFREG | 0600u) << 16));
        core[4] = 2;
        core[5] = XFS_EXTENTS;
        recovery_test_le32(core + 28, 17u << 16);
        recovery_test_le32(core + 92, 49);
        memset(log, 0, blocks * XFS_BLOCK_SIZE);
        CHECK(xfs_log_encode_checkpoint(log, blocks * XFS_BLOCK_SIZE, &emit, 1,
            vectors, sizeof(vectors) / sizeof(vectors[0])) > 0);
        memset(cluster, 0, 2 * XFS_BLOCK_SIZE);
}

static void
recovery_test_retire_chunk_image(unsigned ss, unsigned scenario)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agi = media + 2 * ss, *tree = media + 16 * XFS_BLOCK_SIZE;
        unsigned char *first = media + 129 * 256, *last = media + 193 * 256;

        recovery_test_orphan_extent_image(ss, scenario == 1, 0);
        if (scenario == 6) {
                recovery_test_inode_record(tree + 16, 128, 63, UINT64_MAX - 2);
                recovery_test_be32(media + 60, 194);
        } else {
                recovery_test_inode_record(tree + 32, 192, 63, UINT64_MAX - 2);
                last[256 + 2] = last[256 + 3] = 0;
                recovery_test_be32(last + 256 + 16, 0);
        }
        recovery_test_be32(agi + 28, scenario == 2 ? 124 : 125);
        if (scenario != 1)
                recovery_test_be32(media + 140, 125);
        recovery_test_be64(first + 56, 0);
        recovery_test_be64(first + 64, 0);
        recovery_test_be32(first + 76, 0);
        if (scenario != 1) {
                recovery_test_be64(last + 56, 0);
                recovery_test_be64(last + 64, 0);
                recovery_test_be32(last + 76, 0);
        }
        if (scenario == 3)
                recovery_test_be32(media + 68, 194);
        if (scenario == 4)
                recovery_test_log_block(ss, 12, XFS_BLFT_DINO);
        if (scenario == 5) {
                recovery_test_extent_record(last + XFS_INODE_CORE, 0, 12, 1, 0);
                recovery_test_be64(last + 64, 1);
                recovery_test_be32(last + 76, 1);
        }
        if (scenario == 7)
                recovery_test_log_retired_cluster(ss);
        if (scenario == 8) {
                const struct recovery_test_buf_map map = { 11, 2 };

                recovery_test_log_buffers(ss, &map, 1, 0);
        }
        if (scenario >= 9) {
                const unsigned members[] = { 193, scenario == 10 ? 211u : 194u, 235 };
                const unsigned fsbs[] = { 48, 54, 58 };
                unsigned count = scenario == 10 ? 3 : 2;
                uint64_t bitmap = UINT64_MAX;

                for (unsigned i = 0; i < count; i++) {
                        unsigned ino = members[i];
                        unsigned char *inode = recovery_test_inode_core(media, ino, UINT32_MAX);

                        bitmap &= ~(UINT64_C(1) << (ino - 192));
                        if (i != 0)
                                recovery_test_be32(agi + XFS_AGI_UNLINK + 4 * (ino % XFS_AGI_BUCKETS), ino);
                        recovery_test_be32(inode + 16, scenario == 11 && i == 1 ? 1 : 0);
                        recovery_test_be64(inode + 56, XFS_BLOCK_SIZE);
                        recovery_test_be64(inode + 64, 1);
                        recovery_test_be32(inode + 76, 1);
                        recovery_test_extent_record(inode + XFS_INODE_CORE, 0, fsbs[i], 1, 0);
                }
                recovery_test_inode_record(tree + 32, 192, 64 - count, bitmap);
                recovery_test_be32(agi + 28, 126 - count);
                recovery_test_be32(media + 140, 126 - count);
                if (scenario == 10)
                        recovery_test_log_block(ss, 12, XFS_BLFT_DINO);
        }
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
test_xfs_retire_orphan_chunk(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i];

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                for (unsigned n = 0; n < 12; n++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        size_t count;
                        int valid = n < 2 || n == 4 || n == 6 || n == 7 || n == 9 || n == 10;

                        recovery_test_retire_chunk_image(ss, n);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);

                        CHECK(error == (valid ? 0 : n == 8 ? EOPNOTSUPP : EIO));
                        CHECK(recovery_disk.step == 0);
                        if (error != 0 || !valid) {
                                CHECK(orphan == NULL && vectors == NULL && count == 0);
                                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        if (n == 4 || n == 7 || n == 10) {
                                const unsigned step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;
                                unsigned single = 0, double_block = 0;

                                for (size_t j = 0; j < count; j++) {
                                        const unsigned char *p = vectors[j].bytes;

                                        if (vectors[j].length < 20 || xfs_le16(p) != XFS_LI_BUF ||
                                            xfs_le16(p + 4) != XFS_BLF_CANCEL)
                                                continue;
                                        CHECK(xfs_le64(p + 8) == 12 * step);
                                        single += xfs_le16(p + 6) == step;
                                        double_block += xfs_le16(p + 6) == 2 * step;
                                }
                                CHECK(single == 1 && double_block == (n == 7));
                        }
                        if (n == 9 || n == 10) {
                                const unsigned step = XFS_BLOCK_SIZE / XFS_LOG_BASIC;

                                for (size_t j = 0; j < count; j++) {
                                        const unsigned char *p = vectors[j].bytes;

                                        if (vectors[j].length < 20 || xfs_le16(p) != XFS_LI_BUF ||
                                            xfs_le16(p + 4) != (XFS_BLFT_DINO << XFS_BLFT_SHIFT))
                                                continue;
                                        CHECK(xfs_le64(p + 8) + xfs_le16(p + 6) <= 12 * step ||
                                            xfs_le64(p + 8) >= 16 * step);
                                }
                        }
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        xfs_recovery_end(r);
                        r = NULL;
                        memcpy(media, durable, bytes);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                goto done;
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == EOPNOTSUPP && redo == NULL);
                        error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                                const unsigned char *agi = media + 2 * ss;
                                const unsigned char *tree = media + 16 * XFS_BLOCK_SIZE;
                                const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
                                unsigned gained = n == 9 ? 2 : n == 10 ? 3 : n == 1;

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(xfs_be64(media + 128) == 64 && xfs_be64(media + 136) == 63);
                                CHECK(xfs_be64(media + 144) == 8 + gained);
                                CHECK(xfs_be32(agi + 16) == 64 && xfs_be32(agi + 28) == 63);
                                CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                CHECK(xfs_be16(tree + 6) == 1 && xfs_be32(tree + 16) == (n == 6 ? 192u : 128u));
                                CHECK(xfs_be32(tree + 20) == 63 && xfs_be64(tree + 32) == 0);
                                CHECK(xfs_be64(bno + 16) == ((n == 6 ? UINT64_C(8) : UINT64_C(12)) << 32 | 4));
                                CHECK((xfs_be16(media + 129 * 256 + 2) == 0) == (n != 6));
                                CHECK((xfs_be16(media + 193 * 256 + 2) == 0) ==
                                    (n == 4 || n == 6 || n == 7 || n == 10));
                                if (n == 4 || n == 7 || n == 10)
                                        CHECK(xfs_be16(media + 12 * XFS_BLOCK_SIZE) == 0);
                                if (n == 7)
                                        CHECK(xfs_be16(media + 13 * XFS_BLOCK_SIZE) == 0);
                                if (n == 9) {
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 8) == UINT32_MAX);
                                        CHECK(xfs_be16(media + 194 * 256 + 2) != 0);
                                }
                                if (n == 10) {
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4 * 19) == UINT32_MAX);
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4 * 43) == UINT32_MAX);
                                        CHECK(xfs_be16(media + 211 * 256 + 2) != 0);
                                        CHECK(xfs_be16(media + 235 * 256 + 2) != 0);
                                }
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_test_nonroot_chunk_image(unsigned ss, unsigned scenario, unsigned blocks)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agi = media + 2 * ss;
        unsigned char *root = media + 16 * XFS_BLOCK_SIZE;
        unsigned char *left = root + XFS_BLOCK_SIZE, *right = left + XFS_BLOCK_SIZE;
        unsigned char *third = right + XFS_BLOCK_SIZE;
        unsigned first = 568 * 16, target = scenario >= 7 ? 192 : first + (scenario == 1 ? 64 : 0);
        unsigned left_count = scenario == 2 || scenario >= 7 ? 127 : 128;
        unsigned right_count = scenario == 2 || scenario == 6 || scenario == 8 ? 127 : 128;
        unsigned children = scenario == 8 ? 3 : 2;
        unsigned total = (left_count + right_count + (children == 3 ? 127 : 0)) * 64;
        unsigned used = scenario == 2 || scenario == 6 ? 4 : 2;
        unsigned moved = (scenario == 2 ? 572 : 564) * 16;
        int lazy = scenario == 1 || scenario >= 7;

        recovery_test_orphan_extent_image(ss, lazy, 0);
        recovery_test_be32(media + 12, blocks);
        recovery_test_be32(media + 84, blocks);
        recovery_test_be32(media + 132, total);
        if (!lazy)
                recovery_test_be32(media + 140, total - used);
        media[124] = 11;
        recovery_test_be32(media + ss + 12, blocks);
        recovery_test_be32(agi + 12, blocks);
        recovery_test_be32(agi + 16, total);
        recovery_test_be32(agi + 24, 2);
        recovery_test_be32(agi + 28, total - used - (scenario == 5));
        recovery_test_be32(agi + XFS_AGI_UNLINK + 4, target + 1);
        recovery_test_inode_tree(root, children);
        root[5] = 1;
        recovery_test_be32(root + 16, 128);
        recovery_test_be32(root + 20, scenario == 4 ? first - 64 : first);
        recovery_test_be32(root + 16 + ((XFS_BLOCK_SIZE - 16) / 8) * 4, 17);
        recovery_test_be32(root + 20 + ((XFS_BLOCK_SIZE - 16) / 8) * 4, 18);
        recovery_test_inode_tree(left, left_count);
        recovery_test_inode_tree(right, right_count);
        recovery_test_be32(left + 12, 18);
        recovery_test_be32(right + 8, scenario == 3 ? 16 : 17);
        if (children == 3) {
                recovery_test_be32(root + 24, 1088 * 16);
                recovery_test_be32(root + 24 + ((XFS_BLOCK_SIZE - 16) / 8) * 4, 19);
                recovery_test_inode_tree(third, 127);
                recovery_test_be32(right + 12, 19);
                recovery_test_be32(third + 8, 18);
                for (unsigned i = 0; i < 127; i++)
                        recovery_test_inode_record(third + 16 + i * 16, (1088 + i * 4) * 16,
                            64, UINT64_MAX);
        }
        for (unsigned i = 0; i < left_count; i++) {
                unsigned start = i < 2 ? 128 + i * 64 : (64 + (i - 2) * 4) * 16;
                uint64_t allocated = i == 0 ? 1 : start == target ? 2 :
                    scenario == 6 && start == moved ? 12 : 0;

                recovery_test_inode_record(left + 16 + i * 16, start,
                    allocated == 12 ? 62 : allocated != 0 ? 63 : 64, UINT64_MAX ^ allocated);
        }
        for (unsigned i = 0; i < right_count; i++) {
                unsigned start = first + i * 64;
                uint64_t allocated = start == target ? 2 : scenario == 2 && start == moved ? 12 : 0;

                recovery_test_inode_record(right + 16 + i * 16, start,
                    allocated == 12 ? 62 : allocated != 0 ? 63 : 64, UINT64_MAX ^ allocated);
        }
        memset(media + target * 256, 0, XFS_BLOCK_SIZE);
        for (unsigned i = 0; i < 16; i++) {
                unsigned char *inode = recovery_test_inode_core(media, target + i, UINT32_MAX);

                if (i != 1)
                        inode[2] = inode[3] = 0;
        }
        if (scenario == 2 || scenario == 6) {
                recovery_test_be32(agi + XFS_AGI_UNLINK + 8, moved + 2);
                for (unsigned i = 0; i < 16; i++) {
                        unsigned char *inode = recovery_test_inode_core(media, moved + i, UINT32_MAX);

                        if (i != 2 && i != 3)
                                inode[2] = inode[3] = 0;
                        if (i == 3)
                                recovery_test_be32(inode + 16, 1);
                }
        }
        if (scenario == 2) {
                const struct recovery_test_buf_map maps[] = { { 16, 1 }, { 18, 1 } };

                recovery_test_log_buffers(ss, maps, 2, XFS_BLFT_BTREE);
        }
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
recovery_test_deep_chunk_image(unsigned ss, unsigned scenario, unsigned blocks)
{
        unsigned char *media = recovery_disk.large, *agi = media + 2 * ss;
        unsigned char *root = media + 16 * XFS_BLOCK_SIZE;
        const unsigned node_max = (XFS_BLOCK_SIZE - 16) / 8;
        const unsigned children = node_max / 2;
        const unsigned counts[] = { children + (scenario == 15), children + (scenario == 16 || scenario == 17) };
        const unsigned leaves = counts[0] + counts[1];
        const int borrow = scenario == 13 || scenario == 14;
        const int cross = borrow || scenario == 16;
        const int from_right = scenario == 13 || scenario == 16;
        const unsigned target_leaf = from_right ? children - 1 : scenario == 14 ? children : scenario == 10;
        const unsigned donor_leaf = from_right ? children : children - 1;
        const unsigned target_fsb = 1024 + target_leaf * 512 + (from_right ? 126 * 4 : 0);
        const unsigned moved_fsb = 1024 + donor_leaf * 512 + (scenario == 14 ? 127 * 4 : 0);
        const unsigned target = target_fsb * 16, moved = moved_fsb * 16;
        const int expanded = scenario != 11 && scenario < 15;
        const unsigned total = (leaves * 127 + expanded) * 64;
        const unsigned used = cross ? 4 : 2;
        int lazy = scenario == 10 || scenario == 14 || scenario == 16;

        recovery_test_orphan_extent_image(ss, lazy, 0);
        recovery_test_be32(media + 12, blocks);
        recovery_test_be32(media + 60, 1028 * 16);
        recovery_test_be32(media + 84, blocks);
        recovery_test_be32(media + 132, total);
        if (!lazy)
                recovery_test_be32(media + 140, total - used);
        media[124] = 19;
        recovery_test_be32(media + ss + 12, blocks);
        recovery_test_be32(agi + 12, blocks);
        recovery_test_be32(agi + 16, total);
        recovery_test_be32(agi + 24, 3);
        recovery_test_be32(agi + 28, total - used);
        recovery_test_be32(agi + XFS_AGI_UNLINK + 4, target + 1);
        recovery_test_inode_tree(root, 2);
        root[5] = 2;
        for (unsigned i = 0; i < 2; i++) {
                unsigned char *node = root + (i + 1) * XFS_BLOCK_SIZE;
                unsigned base = i * counts[0];

                recovery_test_be32(root + 16 + i * 4, (1024 + base * 512) * 16);
                recovery_test_be32(root + 16 + (node_max + i) * 4, 17 + i);
                recovery_test_inode_tree(node, counts[i]);
                node[5] = 1;
                recovery_test_be32(node + 8, i == 0 ? UINT32_MAX : 17);
                recovery_test_be32(node + 12, i == 0 ? 18 : UINT32_MAX);
                for (unsigned j = 0; j < counts[i]; j++) {
                        unsigned index = base + j, agb = 100 + index;
                        unsigned first = (1024 + index * 512) * 16;
                        unsigned count = expanded && index == (borrow ? donor_leaf : target_leaf) ? 128 : 127;
                        unsigned char *leaf = media + agb * XFS_BLOCK_SIZE;

                        recovery_test_be32(node + 16 + j * 4, first);
                        recovery_test_be32(node + 16 + (node_max + j) * 4, agb);
                        recovery_test_inode_tree(leaf, count);
                        recovery_test_be32(leaf + 8, index == 0 ? UINT32_MAX : agb - 1);
                        recovery_test_be32(leaf + 12, index + 1 == leaves ? UINT32_MAX : agb + 1);
                        if (scenario == 12 && index == children)
                                recovery_test_be32(leaf + 8, UINT32_MAX);
                        for (unsigned k = 0; k < count; k++) {
                                unsigned start = first + k * 64;
                                uint64_t allocated = start == target ? 2 : start == 1028 * 16 ? 1 :
                                    cross && start == moved ? 12 : 0;

                                recovery_test_inode_record(leaf + 16 + k * 16, start,
                                    allocated == 12 ? 62 : allocated != 0 ? 63 : 64, UINT64_MAX ^ allocated);
                        }
                }
        }
        unsigned char *target_home;

        if (cross) {
                unsigned char *window = media + recovery_disk.large_size - RECOVERY_WINDOW_BLOCKS * XFS_BLOCK_SIZE;

                recovery_disk.window_fsb = target_fsb < moved_fsb ? target_fsb : moved_fsb;
                target_home = window + (target_fsb - recovery_disk.window_fsb) * XFS_BLOCK_SIZE;
                unsigned char *moved_home = window + (moved_fsb - recovery_disk.window_fsb) * XFS_BLOCK_SIZE;

                recovery_test_be32(agi + XFS_AGI_UNLINK + 8, moved + 2);
                for (unsigned i = 0; i < 16; i++) {
                        unsigned char *inode = recovery_test_inode_core(moved_home, i, UINT32_MAX);

                        if (i != 2 && i != 3)
                                inode[2] = inode[3] = 0;
                        if (i == 3)
                                recovery_test_be32(inode + 16, 1);
                }
        } else {
                target_home = media + target_fsb * XFS_BLOCK_SIZE;
        }
        for (unsigned i = 0; i < 16; i++) {
                unsigned char *inode = recovery_test_inode_core(target_home, i, UINT32_MAX);

                if (i != 1)
                        inode[2] = inode[3] = 0;
        }
        if (scenario == 16)
                recovery_test_log_block(ss, 355, XFS_BLFT_BTREE);
        memcpy(recovery_disk.large_durable, media, recovery_disk.large_size);
}

static void
test_xfs_retire_nonroot_chunk(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const unsigned blocks = 1600;
        const size_t bytes = (size_t)blocks * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i];

                xm->dev->bd_secsize = ss;
                for (unsigned n = 0; n < 18; n++) {
                        struct xfs_recovery *r = NULL;
                        struct xfs_replay_orphans *orphan = NULL;
                        struct xfs_replay_free *extent = NULL;
                        struct xfs_replay_buffers *redo = NULL;
                        const struct xfs_log_vector *vectors;
                        size_t count;
                        int valid = n < 3 || (n >= 6 && n <= 11) || n >= 13;

                        recovery_disk.window_fsb = 0;
                        if (n >= 9) {
                                /* Only the backed prefix contains blocks that recovery reads or writes. */
                                xm->dev->bd_nsectors = UINT64_C(264000) * XFS_BLOCK_SIZE / ss;
                                recovery_test_deep_chunk_image(ss, n, 264000);
                        } else {
                                xm->dev->bd_nsectors = bytes / ss;
                                recovery_test_nonroot_chunk_image(ss, n, blocks);
                        }
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        int error = xfs_recovery_prepare_orphans(r, &orphan, &vectors, &count);

                        CHECK(error == (valid ? 0 : EIO));
                        CHECK(recovery_disk.step == 0);
                        if (!valid) {
                                CHECK(orphan == NULL && vectors == NULL && count == 0);
                                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                                CHECK(memcmp(media, durable, bytes) == 0);
                                goto done;
                        }
                        if (error != 0)
                                goto done;
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        xfs_recovery_end(r);
                        r = NULL;
                        memcpy(media, durable, bytes);
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                goto done;
                        error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                        CHECK(error == 0);
                        if (error != 0)
                                goto done;
                        CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                        if (redo != NULL) {
                                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                                const unsigned char *agi = media + 2 * ss;
                                const unsigned char *root = media + 16 * XFS_BLOCK_SIZE;
                                const unsigned char *left = media + 17 * XFS_BLOCK_SIZE;
                                const unsigned char *right = media + 18 * XFS_BLOCK_SIZE;
                                const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
                                unsigned parent_key = (n == 1 ? 568 : n == 6 ? 564 : 572) * 16;
                                unsigned total = (n == 2 ? 253 : n == 8 ? 380 : n >= 6 ? 254 : 255) * 64;
                                unsigned avail = total - (n == 2 || n == 6 ? 2 : 1);
                                uint64_t freed = n == 1 ? 572 : n >= 7 ? 12 : 568;

                                CHECK(xfs_recovery_write(r, writes, count) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                if (n == 11 || n == 17) {
                                        /*
                                         * Leaves 100 and 101 merge, so parent 17 falls below
                                         * its minimum: it merges with parent 18 and the root
                                         * gives way (11), or borrows 18's first child (17).
                                         */
                                        const unsigned node_max = (XFS_BLOCK_SIZE - 16) / 8;
                                        const unsigned char *leaf = media + 100 * XFS_BLOCK_SIZE;
                                        const unsigned char *next = media + 102 * XFS_BLOCK_SIZE;
                                        const unsigned char *lower = media + 17 * XFS_BLOCK_SIZE;
                                        const unsigned char *upper = media + 18 * XFS_BLOCK_SIZE;
                                        const unsigned char *keys = lower + 16, *ptrs = keys + node_max * 4;
                                        const uint64_t inodes = ((n == 11 ? UINT64_C(510) : 511) * 127 - 1) * 64;

                                        CHECK(xfs_be16(leaf + 6) == 253 && xfs_be32(leaf + 12) == 102);
                                        CHECK(xfs_be32(next + 8) == 100);
                                        CHECK(xfs_be32(keys) == 1028 * 16 && xfs_be32(ptrs) == 100);
                                        CHECK(xfs_be32(keys + 4) == 2048 * 16 && xfs_be32(ptrs + 4) == 102);
                                        CHECK(xfs_be32(keys + 254 * 4) == 131584 * 16 && xfs_be32(ptrs + 254 * 4) == 355);
                                        CHECK(xfs_be16(lower + 4) == 1 && xfs_be32(lower + 8) == UINT32_MAX);
                                        if (n == 11) {
                                                CHECK(xfs_be32(agi + 24) == 2 && xfs_be32(agi + 20) == 17);
                                                CHECK(xfs_be16(lower + 6) == 509 && xfs_be32(lower + 12) == UINT32_MAX);
                                                CHECK(xfs_be32(keys + 508 * 4) == 261632 * 16);
                                                CHECK(xfs_be32(ptrs + 508 * 4) == 609);
                                                CHECK(xfs_be64(media + 144) == 11);
                                                CHECK(xfs_be64(bno + 16) == (UINT64_C(16) << 32 | 1));
                                                CHECK(xfs_be64(bno + 24) == (UINT64_C(18) << 32 | 1));
                                                CHECK(xfs_be64(bno + 56) == (UINT64_C(101) << 32 | 1));
                                                CHECK(xfs_be64(bno + 64) == (UINT64_C(1024) << 32 | 4));
                                        } else {
                                                CHECK(xfs_be32(agi + 24) == 3 && xfs_be32(agi + 20) == 16);
                                                CHECK(xfs_be16(lower + 6) == 255 && xfs_be32(lower + 12) == 18);
                                                CHECK(xfs_be16(upper + 6) == 255 && xfs_be32(upper + 8) == 17);
                                                CHECK(xfs_be32(upper + 16) == 132096 * 16);
                                                CHECK(xfs_be32(upper + 16 + node_max * 4) == 356);
                                                CHECK(xfs_be32(root + 20) == 132096 * 16);
                                                CHECK(xfs_be64(media + 144) == 9);
                                                CHECK(xfs_be64(bno + 40) == (UINT64_C(101) << 32 | 1));
                                                CHECK(xfs_be64(bno + 48) == (UINT64_C(1024) << 32 | 4));
                                        }
                                        CHECK(xfs_be64(media + 128) == inodes && xfs_be64(media + 136) == inodes - 1);
                                        CHECK(xfs_be32(agi + 16) == inodes && xfs_be32(agi + 28) == inodes - 1);
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                        goto done;
                                }
                                if (n >= 15) {
                                        unsigned retired = n == 15 ? 101 : 355;
                                        unsigned agb = n == 15 ? 1024 : 131576;
                                        unsigned parent_agb = n == 15 ? 17 : 18;
                                        unsigned merged_agb = retired - 1;
                                        const unsigned char *leaf = media + merged_agb * XFS_BLOCK_SIZE;
                                        const unsigned char *next = media + (retired + 1) * XFS_BLOCK_SIZE;
                                        const unsigned char *parent = media + parent_agb * XFS_BLOCK_SIZE;
                                        const uint64_t inodes = (UINT64_C(511) * 127 - 1) * 64;
                                        unsigned key = (n == 15 ? 1028 : 132096) * 16;
                                        unsigned offset = n == 15 ? 16 : 20;

                                        CHECK(xfs_be16(leaf + 6) == 253 && xfs_be16(parent + 6) == 255);
                                        CHECK(xfs_be32(leaf + 12) == retired + 1 && xfs_be32(next + 8) == merged_agb);
                                        CHECK(xfs_be32(root + offset) == key && xfs_be32(parent + 16) == key);
                                        CHECK(xfs_be32(parent + 16 + ((XFS_BLOCK_SIZE - 16) / 8 + (n == 15)) * 4) == retired + 1);
                                        CHECK(xfs_be32(agi + 24) == 3 && xfs_be32(agi + 20) == 16);
                                        CHECK(xfs_be64(media + 128) == inodes);
                                        CHECK(xfs_be64(media + 136) == inodes - (n == 15 ? 1 : 2));
                                        CHECK(xfs_be64(media + 144) == 9);
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                        CHECK(xfs_be64(bno + 40) == ((uint64_t)retired << 32 | 1));
                                        CHECK(xfs_be64(bno + 48) == ((uint64_t)agb << 32 | 4));
                                        if (n == 16) {
                                                const unsigned char *moved = leaf + 16 + 126 * 16;
                                                const unsigned char *window = media + bytes - RECOVERY_WINDOW_BLOCKS * XFS_BLOCK_SIZE;

                                                CHECK(xfs_be32(media + retired * XFS_BLOCK_SIZE) == 0);
                                                CHECK(xfs_be32(moved) == 131584 * 16 && xfs_be64(moved + 8) == UINT64_MAX - 8);
                                                CHECK(xfs_be16(window + 8 * XFS_BLOCK_SIZE + 2 * 256 + 2) == 0);
                                                CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 8) == UINT32_MAX);
                                        }
                                        goto done;
                                }
                                if (n >= 13) {
                                        const unsigned char *lower = media + 354 * XFS_BLOCK_SIZE;
                                        const unsigned char *upper = media + 355 * XFS_BLOCK_SIZE;
                                        const unsigned char *node = media + 18 * XFS_BLOCK_SIZE;
                                        unsigned key = (n == 13 ? 131588 : 131580) * 16;
                                        uint64_t agb = n == 13 ? 131576 : 131584;
                                        const uint64_t inodes = UINT64_C(510) * 127 * 64;
                                        const unsigned char *moved = n == 13 ? lower + 16 + 126 * 16 : upper + 16;
                                        const unsigned char *window = media + bytes - RECOVERY_WINDOW_BLOCKS * XFS_BLOCK_SIZE;

                                        CHECK(xfs_be16(lower + 6) == 127 && xfs_be16(upper + 6) == 127);
                                        CHECK(xfs_be32(lower + 12) == 355 && xfs_be32(upper + 8) == 354);
                                        CHECK(xfs_be32(root + 20) == key && xfs_be32(node + 16) == key);
                                        CHECK(xfs_be32(upper + 16) == key);
                                        CHECK(xfs_be32(moved) == (n == 13 ? 131584 : 131580) * 16);
                                        CHECK(xfs_be32(moved + 4) == 63 && xfs_be64(moved + 8) == UINT64_MAX - 8);
                                        CHECK(xfs_be16(window + (n == 13 ? 8 : 0) * XFS_BLOCK_SIZE + 2 * 256 + 2) == 0);
                                        CHECK(xfs_be64(media + 128) == inodes && xfs_be64(media + 136) == inodes - 2);
                                        CHECK(xfs_be64(media + 144) == 8 && xfs_be32(agi + 28) == inodes - 2);
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 8) == UINT32_MAX);
                                        CHECK(xfs_be64(bno + 40) == (agb << 32 | 4));
                                        goto done;
                                }
                                if (n >= 9) {
                                        unsigned index = n == 9 ? 0 : 1;
                                        unsigned agb = 1024 + index * 512;
                                        unsigned key = (agb + 4) * 16;
                                        const unsigned char *leaf = media + (100 + index) * XFS_BLOCK_SIZE;
                                        const unsigned char *node = media + 17 * XFS_BLOCK_SIZE;
                                        const uint64_t inodes = UINT64_C(510) * 127 * 64;

                                        CHECK(xfs_be32(agi + 24) == 3 && xfs_be32(agi + 20) == 16);
                                        CHECK(xfs_be64(media + 128) == inodes && xfs_be64(media + 136) == inodes - 1);
                                        CHECK(xfs_be64(media + 144) == 8 && xfs_be32(agi + 28) == inodes - 1);
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                        CHECK(xfs_be16(leaf + 6) == 127 && xfs_be32(leaf + 16) == key);
                                        CHECK(xfs_be32(node + 16 + index * 4) == key);
                                        CHECK(xfs_be32(root + 16) == (n == 9 ? key : 1024 * 16));
                                        CHECK(xfs_be64(bno + 40) == ((uint64_t)agb << 32 | 4));
                                        goto done;
                                }
                                CHECK(xfs_be64(media + 128) == total && xfs_be64(media + 136) == avail);
                                CHECK(xfs_be64(media + 144) == (n == 2 ? 10u : n == 8 ? 9u : 8u));
                                CHECK(xfs_be32(agi + 28) == avail);
                                CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 4) == UINT32_MAX);
                                if (n == 2 || n == 8) {
                                        CHECK(xfs_be16(left + 6) == 253);
                                        CHECK(xfs_be32(left + 8) == UINT32_MAX);
                                        CHECK(xfs_be32(left + 12) == (n == 2 ? UINT32_MAX : 19u));
                                        CHECK(xfs_be32(left + 16 + 126 * 16) == (n == 2 ? 560 : 568) * 16);
                                        if (n == 2) {
                                                CHECK(xfs_be32(agi + 20) == 17 && xfs_be32(agi + 24) == 1);
                                                CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 8) == UINT32_MAX);
                                                CHECK(xfs_be32(left + 16 + 127 * 16) == 572 * 16);
                                                CHECK(xfs_be64(left + 24 + 127 * 16) == UINT64_MAX - 8);
                                                CHECK(xfs_be32(root) == 0 && xfs_be32(right) == 0);
                                                CHECK(xfs_be64(bno + 16) == (UINT64_C(16) << 32 | 1));
                                                CHECK(xfs_be64(bno + 24) == (UINT64_C(18) << 32 | 1));
                                                CHECK(xfs_be64(bno + 56) == (freed << 32 | 4));
                                        } else {
                                                CHECK(xfs_be32(agi + 20) == 16 && xfs_be32(agi + 24) == 2);
                                                CHECK(xfs_be16(root + 6) == 2 && xfs_be32(root + 20) == 1088 * 16);
                                                CHECK(xfs_be32(root + 20 + ((XFS_BLOCK_SIZE - 16) / 8) * 4) == 19);
                                                CHECK(xfs_be32(media + 19 * XFS_BLOCK_SIZE + 8) == 17);
                                                CHECK(xfs_be64(bno + 16) == (freed << 32 | 4));
                                                CHECK(xfs_be64(bno + 24) == (UINT64_C(18) << 32 | 1));
                                        }
                                        goto done;
                                }
                                CHECK(xfs_be16(root + 6) == 2 && xfs_be32(root + 16) == 128);
                                CHECK(xfs_be32(root + 20) == parent_key);
                                CHECK(xfs_be16(left + 6) == (n >= 6 ? 127 : 128));
                                CHECK(xfs_be16(right + 6) == 127 && xfs_be32(right + 16) == parent_key);
                                CHECK(xfs_be32(right + 32) == (n == 6 ? 572 : 576) * 16);
                                CHECK(xfs_be64(bno + (n == 7 ? 16 : 40)) == (freed << 32 | 4));
                                if (n == 6) {
                                        CHECK(xfs_be32(agi + XFS_AGI_UNLINK + 8) == UINT32_MAX);
                                        CHECK(xfs_be32(right + 20) == 63 && xfs_be64(right + 24) == UINT64_MAX - 8);
                                        CHECK(xfs_be16(media + (564 * 16 + 2) * 256 + 2) == 0);
                                }
                                if (n == 7)
                                        CHECK(xfs_be32(left + 16 + 126 * 16) == 568 * 16);
                        }
done:
                        if (r != NULL)
                                xfs_recovery_end(r);
                        if (redo != NULL)
                                xfs_recovery_free_buffers(redo);
                        xfs_recovery_free_extent_plan(extent);
                        xfs_recovery_free_orphan_plan(orphan);
                }
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.window_fsb = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_root_free_image(const char *records)
{
        unsigned char *sb = recovery_disk.volatile_data;
        unsigned char *agf = sb + XFS_LOG_BASIC;

        recovery_test_intent_image(records, 0, 0, 0);
        recovery_test_be32(sb + 148, 5);
        recovery_test_agf(agf);
        if (records[0] == 'a')
                recovery_test_be32(agf + 52, 3);
        recovery_test_be32(sb + 2 * XFS_LOG_BASIC + 20, 3);
        recovery_test_be32(sb + 3 * XFS_LOG_BASIC, 8);
        for (unsigned i = 1; i <= 2; i++) {
                unsigned char *leaf = sb + i * XFS_BLOCK_SIZE;

                memcpy(leaf, i == 1 ? "ABTB" : "ABTC", 4);
                recovery_test_be32(leaf + 4, 3);
                memset(leaf + 8, 0xff, 8);
                recovery_test_be32(leaf + 16, 9);
                recovery_test_be32(leaf + 20, 1);
                recovery_test_be32(leaf + 24, 11);
                recovery_test_be32(leaf + 28, 1);
                recovery_test_be32(leaf + 32, 14);
                recovery_test_be32(leaf + 36, 2);
        }
}

static int
rebuild_root_free(struct xfs_recovery *r, void *arg,
    const struct xfs_log_vector **vectors, size_t *count)
{
        return xfs_recovery_prepare_free(r, arg, vectors, count);
}

static void
test_xfs_root_free(struct xfs_mount *xm)
{
        unsigned char *media = recovery_disk.volatile_data;
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned header_step = 0;

        for (unsigned scenario = 0; scenario < 7; scenario++) {
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *extent = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;
                int expected = 0;
                int lazy = scenario >= 5, restart = scenario == 1 || scenario == 6;

                recovery_root_free_image(lazy ? "afni" : scenario < 2 ? "ai" : "i");
                if (lazy) {
                        xm->dev->bd_nsectors = RECOVERY_MULTI_BLOCKS *
                            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
                        recovery_test_lazy_image();
                }
                if (scenario == 2) {
                        recovery_test_be32(media + 2 * XFS_BLOCK_SIZE + 16, 10);
                        expected = EIO;
                } else if (scenario == 3) {
                        recovery_test_be32(media + 3 * XFS_LOG_BASIC, RECOVERY_HOME);
                        expected = EIO;
                } else if (scenario == 4) {
                        recovery_test_be32(media + XFS_LOG_BASIC + 28, 2);
                        expected = EIO;
                }
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || expected != 0)
                        goto done;
                CHECK(count == (lazy ? 7u : 9u));
                if (restart) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (restart ? EIO : 0));
                CHECK(xfs_be64(recovery_disk.durable + 144) == 5);
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 52) == 3);
                if (!restart && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_free_extent_plan(extent);
                extent = NULL;
                xfs_recovery_end(r);
                r = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (restart)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free,
                            &extent, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == (lazy ? 20u : 18u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be64(media + 128) == (lazy ? 96u : 64u));
                        CHECK(xfs_be64(media + 136) == (lazy ? 7u : 0u));
                        CHECK(xfs_be64(media + 144) == (lazy ? 12u : 6u));
                        CHECK(xfs_be32(media + XFS_LOG_BASIC + 52) == 5);
                        CHECK(xfs_be32(media + XFS_LOG_BASIC + 56) == 3);
                        CHECK(xfs_be32(media + 3 * XFS_LOG_BASIC) == 8);
                        CHECK(xfs_be16(media + XFS_BLOCK_SIZE + 6) == 2);
                        CHECK(xfs_be64(media + XFS_BLOCK_SIZE + 16) == (UINT64_C(9) << 32 | 3));
                        CHECK(xfs_be64(media + XFS_BLOCK_SIZE + 24) == (UINT64_C(14) << 32 | 2));
                        CHECK(xfs_be16(media + 2 * XFS_BLOCK_SIZE + 6) == 2);
                        CHECK(xfs_be64(media + 2 * XFS_BLOCK_SIZE + 16) == (UINT64_C(14) << 32 | 2));
                        CHECK(xfs_be64(media + 2 * XFS_BLOCK_SIZE + 24) == (UINT64_C(9) << 32 | 3));
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(extent);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

static int
recovery_count_checkpoint(void *arg, uint32_t tid __unused,
    const struct xfs_log_region *region)
{
        unsigned *visits = arg;

        (*visits)++;
        return region == NULL ? EIO : 0;
}

/* The mock stores the log and metadata sectors. High blocks are free ranges only. */
static void
recovery_full_root_image(void)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned count = (XFS_BLOCK_SIZE - 16) / 8;

        recovery_test_be32(media + 12, 2048);
        recovery_test_be32(media + 84, 2048);
        media[124] = 11;
        recovery_test_be32(media + 148, count + 1);
        recovery_test_be32(agf + 12, 2048);
        recovery_test_be32(agf + 52, count);
        recovery_test_be32(agf + 56, 1);
        recovery_test_be32(media + 2 * XFS_LOG_BASIC + 12, 2048);
        for (unsigned block = 1; block <= 2; block++) {
                unsigned char *leaf = media + block * XFS_BLOCK_SIZE;

                recovery_test_be32(leaf + 4, count);
                for (unsigned i = 0; i < count; i++) {
                        recovery_test_be32(leaf + 16 + i * 8, 16 + i * 2);
                        recovery_test_be32(leaf + 20 + i * 8, 1);
                }
        }
}

static void
test_xfs_free_batch(struct xfs_mount *xm)
{
        static const struct {
                const char *records;
                int error;
        } tests[] = {
                { "apj", 0 },           /* Packed two-extent EFI and a second ID. */
                { "apj", 0 },           /* Restart after the checkpoint body flush. */
                { "po", EIO },          /* Overlap between pending intents. */
                { "pk", EIO },          /* Overlap with existing free space. */
                { "pz", EOPNOTSUPP },   /* The second group has a deeper tree. */
                { "b", 0 },             /* One insertion and one bridge in a full leaf. */
        };
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned header_step = 0;

        for (unsigned n = 0; n < sizeof(tests) / sizeof(tests[0]); n++) {
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *extent = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_root_free_image(tests[n].records);
                if (n == 4) {
                        xm->dev->bd_nsectors = RECOVERY_MULTI_BLOCKS *
                            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
                        recovery_test_lazy_image();
                        recovery_test_be32(media + RECOVERY_BLOCKS * XFS_BLOCK_SIZE +
                            XFS_LOG_BASIC + 28, 4);
                } else if (n >= 5) {
                        xm->dev->bd_nsectors = 2048 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
                        recovery_full_root_image();
                }
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);

                CHECK(error == tests[n].error);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || tests[n].error != 0)
                        goto done;
                CHECK(count == (n == 5 ? 9u : 10u));
                unsigned completions = 0;

                for (size_t i = 8; i < count; i++) {
                        struct xfs_log_extent_item efd;

                        error = xfs_log_extent_decode(vectors[i].bytes, vectors[i].length, &efd);
                        CHECK(error == 0);
                        if (error != 0)
                                break;
                        CHECK(xfs_le16(vectors[i].bytes) == XFS_LI_EFD);
                        CHECK(efd.stride == 16);
                        if (efd.id == UINT64_C(0x1234567800000007)) {
                                CHECK(efd.count == 2);
                                if (efd.count == 2) {
                                        CHECK(xfs_le64(efd.extents) == (n == 5 ? 10u : 13u));
                                        CHECK(xfs_le64(efd.extents + 16) == (n == 5 ? 17u : 10u));
                                        CHECK(xfs_le32(efd.extents + 8) == 1);
                                        CHECK(xfs_le32(efd.extents + 24) == 1);
                                }
                                completions |= 1;
                        } else {
                                CHECK(efd.id == UINT64_C(0x1234567800000009));
                                CHECK(efd.count == 1 && xfs_le64(efd.extents) == 12);
                                completions |= 2;
                        }
                }
                CHECK(completions == (n == 5 ? 1u : 3u));
                if (n == 1)
                        recovery_disk.fail = header_step;
                CHECK(xfs_recovery_publish_checkpoint(r, vectors, count) == (n == 1 ? EIO : 0));
                if (n == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(extent);
                extent = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 1)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free,
                            &extent, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be64(media + 144) == (n == 5 ? 513u : 8u));
                        CHECK(xfs_be32(media + XFS_LOG_BASIC + 52) == (n == 5 ? 512u : 7u));
                        CHECK(xfs_be32(media + XFS_LOG_BASIC + 56) == (n == 5 ? 3u : 7u));
                        CHECK(xfs_be16(media + XFS_BLOCK_SIZE + 6) == (n == 5 ? 510u : 1u));
                        CHECK(xfs_be16(media + 2 * XFS_BLOCK_SIZE + 6) == (n == 5 ? 510u : 1u));
                        if (n == 5)
                                CHECK(xfs_be64(media + XFS_BLOCK_SIZE + 24) ==
                                    (UINT64_C(16) << 32 | 3));
                        else
                                CHECK(xfs_be64(media + XFS_BLOCK_SIZE + 16) ==
                                    (UINT64_C(9) << 32 | 7));
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(extent);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

static void
recovery_split_image(int lazy, const char *records)
{
        unsigned char *sb = recovery_disk.volatile_data;
        unsigned char *agf = sb + XFS_LOG_BASIC;
        unsigned char *agfl = sb + 3 * XFS_LOG_BASIC;
        unsigned slots = XFS_LOG_BASIC / 4;

        recovery_root_free_image(records);
        recovery_full_root_image();
        recovery_test_be32(sb + 96, 8);
        recovery_test_be32(sb + 148, lazy ? 100 : 514);
        if (lazy) {
                sb[100] |= XFS_V4_MOREBITS >> 8;
                recovery_test_be32(sb + 204, XFS_V4_LAZYSB);
        }
        recovery_test_be32(agf + 40, slots - 2);
        recovery_test_be32(agf + 44, 1);
        recovery_test_be32(agf + 48, 4);
        for (unsigned i = 0; i < 4; i++)
                recovery_test_be32(agfl + ((slots - 2 + i) % slots) * 4, 12 + i);
        for (unsigned block = 1; block <= 2; block++) {
                unsigned char *leaf = sb + block * XFS_BLOCK_SIZE;
                unsigned count = xfs_be16(leaf + 6);

                for (unsigned i = 0; i < count; i++)
                        recovery_test_be32(leaf + 16 + i * 8, 22 + i * 2);
        }
}

static void
check_recovery_split_tree(const unsigned char *media, unsigned tree)
{
        const unsigned char *root = media + tree * XFS_BLOCK_SIZE;
        unsigned lblock = 12 + (tree - 1) * 2, rblock = lblock + 1;
        const unsigned char *left = media + lblock * XFS_BLOCK_SIZE;
        const unsigned char *right = media + rblock * XFS_BLOCK_SIZE;
        uint32_t magic = tree == 1 ? 0x41425442u : 0x41425443u;

        CHECK(xfs_be32(root) == magic && xfs_be32(root + 4) == 0x00010002);
        CHECK(xfs_be32(root + 8) == UINT32_MAX && xfs_be32(root + 12) == UINT32_MAX);
        CHECK(xfs_be32(root + 2736) == lblock && xfs_be32(root + 2740) == rblock);
        CHECK(xfs_be32(left) == magic && xfs_be32(left + 4) == 255);
        CHECK(xfs_be32(right) == magic && xfs_be32(right + 4) == 256);
        CHECK(xfs_be32(left + 8) == UINT32_MAX && xfs_be32(left + 12) == rblock);
        CHECK(xfs_be32(right + 8) == lblock && xfs_be32(right + 12) == UINT32_MAX);
        CHECK(xfs_be64(root + 16) == xfs_be64(left + 16));
        CHECK(xfs_be64(root + 24) == xfs_be64(right + 16));
        for (unsigned i = 0; i < 511; i++) {
                const unsigned char *record = i < 255 ? left + 16 + i * 8 :
                    right + 16 + (i - 255) * 8;
                int added = tree == 1 ? i == 0 : i == 510;
                uint32_t start = added ? 19 : 22 + (i - (tree == 1)) * 2;

                CHECK(xfs_be32(record) == start);
                CHECK(xfs_be32(record + 4) == (added ? 2u : 1u));
        }
}

static void
test_xfs_free_root_split(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned header_step = 0;

        xm->dev->bd_nsectors = 2048 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 5; n++) {
                int lazy = n == 1 || n == 2;
                int expected = n == 4 ? EIO : n >= 3 ? ENOSPC : 0;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *extent = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_split_image(lazy, "s");
                if (n == 3) {
                        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;

                        recovery_test_be32(log + 320, 16384);
                } else if (n == 4) {
                        recovery_test_be32(agfl + 4, 22);
                }
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || expected != 0)
                        goto done;
                CHECK(count == (lazy ? 15u : 17u));
                if (n == 2) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (n == 2 ? EIO : 0));
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 48) == 4);
                CHECK(xfs_be32(recovery_disk.durable + 12 * XFS_BLOCK_SIZE) == 0);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_free_extent_plan(extent);
                extent = NULL;
                xfs_recovery_end(r);
                r = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 2)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free,
                            &extent, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == 50);
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        check_recovery_split_tree(media, 1);
                        check_recovery_split_tree(media, 2);
                        CHECK(xfs_be64(media + 144) == 516);
                        CHECK(xfs_be32(agf + 16) == 1 && xfs_be32(agf + 20) == 2);
                        CHECK(xfs_be32(agf + 28) == 2 && xfs_be32(agf + 32) == 2);
                        CHECK(xfs_be32(agf + 40) == 2 && xfs_be32(agf + 44) == 1);
                        CHECK(xfs_be32(agf + 48) == 0 && xfs_be32(agf + 52) == 512);
                        CHECK(xfs_be32(agf + 56) == 2 && xfs_be32(agf + 60) == 4);
                        CHECK(xfs_be32(agfl) == 14 && xfs_be32(agfl + 4) == 15);
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(extent);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

static void
recovery_two_level_image(int lazy, const char *records, int uneven)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned count = uneven ? 765 : 510;

        recovery_split_image(lazy, records);
        recovery_test_be32(agf + 28, 2);
        recovery_test_be32(agf + 32, 2);
        recovery_test_be32(agf + 40, 2);
        recovery_test_be32(agf + 48, 0);
        recovery_test_be32(agf + 52, count);
        recovery_test_be32(agf + 60, uneven ? 5 : 4);
        for (unsigned i = 0; i < 2; i++) {
                unsigned char *root = media + (i + 1) * XFS_BLOCK_SIZE;
                unsigned leaves = i == 1 && uneven ? 3 : 2;
                unsigned left = 12 + i * 2, used = 0;

                memset(root + 16, 0, XFS_BLOCK_SIZE - 16);
                recovery_test_be32(root + 4, (1u << 16) | leaves);
                for (unsigned j = 0; j < leaves; j++) {
                        unsigned block = left + j;
                        unsigned nr = (count - used) / (leaves - j);
                        unsigned char *leaf = media + block * XFS_BLOCK_SIZE;

                        memcpy(leaf, root, 4);
                        recovery_test_be32(leaf + 4, nr);
                        recovery_test_be32(leaf + 8, j == 0 ? UINT32_MAX : block - 1);
                        recovery_test_be32(leaf + 12, j + 1 == leaves ? UINT32_MAX : block + 1);
                        for (unsigned k = 0; k < nr; k++, used++) {
                                recovery_test_be32(leaf + 16 + k * 8, 22 + used * 2);
                                recovery_test_be32(leaf + 20 + k * 8, 1);
                        }
                        memcpy(root + 16 + j * 8, leaf + 16, 8);
                        recovery_test_be32(root + 2736 + j * 4, block);
                }
                if (i == 0)
                        recovery_test_be32(root + 20, 2); /* Only the BNO start is a key. */
        }
}

static void
test_xfs_free_two_level(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned header_step = 0;

        xm->dev->bd_nsectors = 2048 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 8; n++) {
                int uneven = n == 7;
                int lazy = n == 1 || n == 2 || uneven;
                int expected = n >= 3 && !uneven ? EIO : 0;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *extent = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_two_level_image(lazy, n == 5 ? "q" : "s", uneven);
                if (n == 3)
                        recovery_test_be32(media + XFS_BLOCK_SIZE + 24, 99);
                else if (n == 4)
                        recovery_test_be32(media + 15 * XFS_BLOCK_SIZE + 8, 12);
                else if (n == 6)
                        recovery_test_be32(media + 15 * XFS_BLOCK_SIZE + 24, 7);
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || expected != 0)
                        goto done;
                CHECK(count == (lazy && !uneven ? 15u : 17u));
                if (n == 2) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (n == 2 ? EIO : 0));
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 52) ==
                    (uneven ? 765u : 510u));
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_free_extent_plan(extent);
                extent = NULL;
                xfs_recovery_end(r);
                r = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 2)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free,
                            &extent, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == (uneven ? 58u : 50u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        if (uneven) {
                                const unsigned char *bno = media + XFS_BLOCK_SIZE;
                                const unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;
                                const unsigned char *last = media + 16 * XFS_BLOCK_SIZE;

                                CHECK(xfs_be32(bno + 4) == 0x00010002);
                                CHECK(xfs_be32(cnt + 4) == 0x00010003);
                                CHECK(xfs_be32(cnt + 2744) == 16);
                                CHECK(xfs_be16(last + 6) == 256);
                                CHECK(xfs_be64(last + 16 + 255 * 8) == (UINT64_C(19) << 32 | 2));
                                CHECK(xfs_be64(media + 144) == 772);
                        } else {
                                check_recovery_split_tree(media, 1);
                                check_recovery_split_tree(media, 2);
                                CHECK(xfs_be64(media + 144) == 516);
                        }
                        CHECK(xfs_be32(agf + 40) == 2 && xfs_be32(agf + 44) == 1);
                        CHECK(xfs_be32(agf + 48) == 0 && xfs_be32(agf + 60) == (uneven ? 5u : 4u));
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(extent);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

static void
recovery_mixed_depth_image(int lazy, const char *records, unsigned shallow)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned char *root = media + shallow * XFS_BLOCK_SIZE;
        unsigned child = 12 + (shallow - 1) * 2;
        const unsigned char *left = media + child * XFS_BLOCK_SIZE;
        const unsigned char *right = left + XFS_BLOCK_SIZE;

        recovery_two_level_image(lazy, records, 0);
        recovery_test_be32(root + 4, 510);
        memcpy(root + 16, left + 16, 255 * 8);
        memcpy(root + 16 + 255 * 8, right + 16, 255 * 8);
        recovery_test_be32(agf + 28 + (shallow - 1) * 4, 1);
        recovery_test_be32(agf + 40, 127);
        recovery_test_be32(agf + 44, 0);
        recovery_test_be32(agf + 48, 2);
        recovery_test_be32(agf + 60, 2);
        recovery_test_be32(agfl + 127 * 4, child);
        recovery_test_be32(agfl, child + 1);
}

static void
test_xfs_free_mixed_depth(struct xfs_mount *xm)
{
        static const struct {
                const char *records;
                unsigned shallow;
                int lazy, restart, error;
        } cases[] = {
                { "v", 1, 0, 0, 0 },
                { "v", 2, 1, 0, 0 },
                { "s", 1, 0, 0, 0 },
                { "s", 2, 1, 0, 0 },
                { "s", 2, 1, 1, 0 },
                { "l", 1, 0, 0, 0 },
                { "l", 2, 1, 0, 0 },
                { "v", 2, 0, 0, EIO },
        };
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned header_step = 0;

        xm->dev->bd_nsectors = 2048 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
                const unsigned shallow = cases[n].shallow;
                int grow = cases[n].records[0] == 's', collapse = cases[n].records[0] == 'l';
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_mixed_depth_image(cases[n].lazy, cases[n].records, shallow);
                if (cases[n].error == EIO)
                        recovery_test_be32(media + 2 * XFS_BLOCK_SIZE + 16, 20);
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == cases[n].error);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || cases[n].error != 0)
                        goto done;
                CHECK(count == (grow ? 17u : 13u) - (cases[n].lazy ? 2u : 0u));
                if (cases[n].restart) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (cases[n].restart ? EIO : 0));
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 48) == 2);
                if (grow && cases[n].lazy && !cases[n].restart && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (cases[n].restart)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == (grow ? 50u : collapse ? 19u : 34u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be64(media + 144) == (grow ? 516u : 515u));
                        CHECK(xfs_be32(agf + 52) == (grow ? 512u : 511u));
                        CHECK(xfs_be32(agf + 56) == (collapse ? 3u : 2u));
                        CHECK(xfs_be32(agf + 28) == (grow || (!collapse && shallow == 2) ? 2u : 1u));
                        CHECK(xfs_be32(agf + 32) == (grow || (!collapse && shallow == 1) ? 2u : 1u));
                        CHECK(xfs_be32(agf + 48) == (grow ? 0u : collapse ? 4u : 2u));
                        CHECK(xfs_be32(agf + 60) == (grow ? 4u : collapse ? 0u : 2u));
                        if (grow) {
                                check_recovery_split_tree(media, 1);
                                check_recovery_split_tree(media, 2);
                        } else if (collapse) {
                                CHECK(xfs_be32(agfl + 4) == (shallow == 1 ? 14u : 12u));
                                CHECK(xfs_be32(agfl + 8) == (shallow == 1 ? 15u : 13u));
                                CHECK(xfs_be32(media + XFS_BLOCK_SIZE + 4) == 509);
                                CHECK(xfs_be32(media + 2 * XFS_BLOCK_SIZE + 4) == 509);
                        } else {
                                CHECK(xfs_be32(media + shallow * XFS_BLOCK_SIZE + 4) == 510);
                                CHECK(xfs_be32(media + (3 - shallow) * XFS_BLOCK_SIZE + 4) ==
                                    0x00010002);
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

static void
test_xfs_resplit_after_collapse(struct xfs_mount *xm)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, efi[48] = { 0 };
        unsigned char header[sizeof(recovery_test_checkpoint)];
        unsigned char *p = payload;
        const uint64_t tail = UINT64_C(1) << 32;
        struct xfs_recovery *r = NULL;
        struct xfs_replay_free *plan = NULL;
        struct xfs_replay_buffers *redo = NULL;
        const struct xfs_log_vector *vectors;
        size_t count;

        memset(log, 0, 8 * XFS_BLOCK_SIZE);
        memcpy(header, recovery_test_checkpoint, sizeof(header));
        header[12] = 1;
        recovery_test_le32(efi, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(efi + 4, 2);
        recovery_test_le32(efi + 8, 9);
        recovery_test_le32(efi + 16, 17);
        recovery_test_le32(efi + 24, 1);
        recovery_test_le32(efi + 32, 19);
        recovery_test_le32(efi + 40, 1);
        p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
        p = recovery_test_op(p, 1, 0, header, sizeof(header));
        p = recovery_test_op(p, 1, 0, efi, sizeof(efi));
        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        recovery_test_record_sized(log, 512, 8 * 8, 32768, tail, tail, UINT32_MAX,
            payload, (size_t)(p - payload), 4);
        memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
        recovery_disk.step = 0;
        CHECK(xfs_recovery_begin(xm, &r) == 0);
        if (r == NULL)
                return;
        int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

        CHECK(error == 0);
        if (error == 0) {
                CHECK(count == 17);
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == 0);
        }
        if (error == 0)
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
        if (redo != NULL) {
                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                const unsigned char *bno = media + XFS_BLOCK_SIZE;
                const unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;

                CHECK(xfs_recovery_write(r, writes, count) == 0);
                CHECK(xfs_clean_log(xm) == 0);
                CHECK(xfs_be32(agf + 28) == 2 && xfs_be32(agf + 32) == 2);
                CHECK(xfs_be32(agf + 40) == 2 && xfs_be32(agf + 48) == 0);
                CHECK(xfs_be32(agf + 52) == 513 && xfs_be32(agf + 60) == 4);
                CHECK(xfs_be64(media + 144) == 517);
                CHECK(xfs_be32(bno + 2736) == 12 && xfs_be32(bno + 2740) == 13);
                CHECK(xfs_be32(cnt + 2736) == 14 && xfs_be32(cnt + 2740) == 15);
                CHECK(xfs_be64(bno + 16) == (UINT64_C(17) << 32 | 1));
                xfs_recovery_free_buffers(redo);
        }
        xfs_recovery_free_extent_plan(plan);
        xfs_recovery_end(r);
}

static void
test_xfs_collapse_roots(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned header_step = 0;

        xm->dev->bd_nsectors = 2048 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 5; n++) {
                int lazy = n == 1 || n == 2, no_space = n == 3, at_capacity = n == 4;
                int resplit = 0;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_two_level_image(lazy, at_capacity ? "v" : "Hl", 0);
                recovery_test_be32(agf + 40, 126);
                recovery_test_be32(agf + 44, 125);
                if (no_space) {
                        recovery_test_be32(agf + 40, 0);
                        recovery_test_be32(agf + 44, 125);
                        recovery_test_be32(agf + 48, 126);
                        for (unsigned i = 0; i < 126; i++)
                                recovery_test_be32(agfl + i * 4, 1500 + i);
                }
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == (no_space ? ENOSPC : 0));
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || no_space)
                        goto done;
                CHECK(count == (at_capacity ? 17u : lazy ? 13u : 15u));
                if (n == 2) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (n == 2 ? EIO : 0));
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 28) == 2);
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 48) == 0);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                xfs_recovery_end(r);
                r = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 2)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);
                        const unsigned char *bno = media + XFS_BLOCK_SIZE;
                        const unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;

                        CHECK(count == (at_capacity ? 50u : 19u));
                        error = xfs_recovery_write(r, writes, count);
                        CHECK(error == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be64(media + 144) == 515);
                        CHECK(xfs_be32(agf + 52) == 511);
                        if (at_capacity) {
                                CHECK(xfs_be32(agf + 28) == 2 && xfs_be32(agf + 32) == 2);
                                CHECK(xfs_be32(agf + 48) == 0 && xfs_be32(agf + 60) == 4);
                        } else {
                                CHECK(xfs_be32(agf + 28) == 1 && xfs_be32(agf + 32) == 1);
                                CHECK(xfs_be32(agf + 40) == 126 && xfs_be32(agf + 44) == 1);
                                CHECK(xfs_be32(agf + 48) == 4 && xfs_be32(agf + 60) == 0);
                                CHECK(xfs_be32(agf + 56) == 3);
                                CHECK(xfs_be32(bno + 4) == 509 && xfs_be32(cnt + 4) == 509);
                                CHECK(xfs_be64(bno + 8) == UINT64_MAX);
                                CHECK(xfs_be64(cnt + 8) == UINT64_MAX);
                                CHECK(xfs_be64(bno + 16) == (UINT64_C(22) << 32 | 3));
                                CHECK(xfs_be64(cnt + 16 + 508 * 8) == (UINT64_C(22) << 32 | 3));
                                CHECK(xfs_be32(agfl + 126 * 4) == 12);
                                CHECK(xfs_be32(agfl + 127 * 4) == 13);
                                CHECK(xfs_be32(agfl) == 14 && xfs_be32(agfl + 4) == 15);
                                CHECK(media[13 * XFS_BLOCK_SIZE - 1] == 0);
                                resplit = n == 0 && error == 0;
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
                if (resplit)
                        test_xfs_resplit_after_collapse(xm);
        }
        xm->dev->bd_nsectors = sectors;
}

static void
recovery_resize_leaves_image(int shrink, int no_space)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        unsigned leaves = shrink ? 3 : 2, per_leaf = shrink ? 255 : 510;
        const uint64_t tail = UINT64_C(1) << 32;
        const unsigned ring = 12 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, item[XFS_BUF_CHUNK];
        unsigned char header[sizeof(recovery_test_checkpoint)];
        unsigned char *p = payload;
        unsigned start = 0;

        recovery_root_free_image("i");
        memset(log, 0, 12 * XFS_BLOCK_SIZE);
        recovery_test_be32(media + 12, 4096);
        recovery_test_be32(media + 84, 4096);
        recovery_test_be32(media + 96, 12);
        media[124] = 12;
        recovery_test_be32(media + 148, shrink ? 100 : 1026);
        if (shrink) {
                media[100] |= XFS_V4_MOREBITS >> 8;
                recovery_test_be32(media + 204, XFS_V4_LAZYSB);
        }
        recovery_test_be32(agf + 12, 4096);
        recovery_test_be32(agf + 28, 2);
        recovery_test_be32(agf + 32, 2);
        recovery_test_be32(agf + 40, shrink ? 126 : 127);
        recovery_test_be32(agf + 44, shrink ? 126 : 0);
        recovery_test_be32(agf + 48, shrink ? 1 : 2);
        recovery_test_be32(agf + 52, leaves * per_leaf);
        recovery_test_be32(agf + 56, 1);
        recovery_test_be32(agf + 60, 2 * leaves);
        recovery_test_be32(media + 2 * XFS_LOG_BASIC + 12, 4096);
        recovery_test_be32(agfl + (shrink ? 126 : 127) * 4, 24);
        recovery_test_be32(agfl, 25);
        if (no_space) {
                recovery_test_be32(agf + 40, 0);
                recovery_test_be32(agf + 44, 127);
                recovery_test_be32(agf + 48, 128);
                for (unsigned i = 0; i < 128; i++)
                        recovery_test_be32(agfl + i * 4, 3000 + i);
        }

        for (unsigned i = 0; i < 2; i++) {
                unsigned char *root = media + (i + 1) * XFS_BLOCK_SIZE;

                recovery_test_be32(root + 4, (1u << 16) | leaves);
                memset(root + 16, 0, XFS_BLOCK_SIZE - 16);
                for (unsigned j = 0; j < leaves; j++) {
                        unsigned block = 16 + i * leaves + j;
                        unsigned char *leaf = media + block * XFS_BLOCK_SIZE;

                        memcpy(leaf, root, 4);
                        recovery_test_be32(leaf + 4, per_leaf);
                        recovery_test_be32(leaf + 8, j == 0 ? UINT32_MAX : block - 1);
                        recovery_test_be32(leaf + 12, j + 1 == leaves ? UINT32_MAX : block + 1);
                        for (unsigned k = 0; k < per_leaf; k++) {
                                recovery_test_be32(leaf + 16 + k * 8, 32 + (j * per_leaf + k) * 2);
                                recovery_test_be32(leaf + 20 + k * 8, 1);
                        }
                        memcpy(root + 16 + j * 8, leaf + 16, 8);
                        recovery_test_be32(root + 2736 + j * 4, block);
                }
        }

        memcpy(header, recovery_test_checkpoint, sizeof(header));
        if (shrink) {
                /* An earlier checkpoint logged the final chunk of a leaf that retires. */
                header[12] = 2;
                p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
                p = recovery_test_op(p, 1, 0, header, sizeof(header));
                p = recovery_test_buffer(p, 2, XFS_BLFT_BTREE << XFS_BLFT_SHIFT, 8,
                    18 * 8, 1u << 31);
                memset(item, 0x6e, sizeof(item));
                p = recovery_test_op(p, 1, 0, item, sizeof(item));
                p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
                recovery_test_record_sized(log, 512, ring, 65536, tail, tail, UINT32_MAX,
                    payload, (size_t)(p - payload), 5);
                start = 3;
                memset(payload, 0, sizeof(payload));
        }
        header[12] = 1;
        p = recovery_test_op(payload, 1, XFS_LOG_START, NULL, 0);
        p = recovery_test_op(p, 1, 0, header, sizeof(header));
        memset(item, 0, sizeof(item));
        recovery_test_le32(item, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(item + 4, 1);
        recovery_test_le32(item + 8, 7);
        recovery_test_le32(item + 16, shrink ? 33 : 29);
        recovery_test_le32(item + 24, shrink ? 1 : 2);
        p = recovery_test_op(p, 1, 0, item, 32);
        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        recovery_test_record_sized(log, 512, ring, 65536, tail + start, tail,
            shrink ? 0 : UINT32_MAX, payload, (size_t)(p - payload), 4);
}

static void
test_xfs_resize_leaves(struct xfs_mount *xm)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned header_step = 0;

        xm->dev->bd_nsectors = 4096 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 4; n++) {
                int shrink = n != 0, no_space = n == 3;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_resize_leaves_image(shrink, no_space);
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == (no_space ? ENOSPC : 0));
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || no_space)
                        goto done;
                CHECK(count == (shrink ? 19u : 21u));
                if (n == 2) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (n == 2 ? EIO : 0));
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 48) ==
                    (shrink ? 1u : 2u));
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 2)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free,
                            &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);
                        unsigned char *bno = media + XFS_BLOCK_SIZE;
                        unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;

                        CHECK(count == (shrink ? 51u : 66u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be16(bno + 6) == (shrink ? 2u : 3u));
                        CHECK(xfs_be16(cnt + 6) == (shrink ? 2u : 3u));
                        CHECK(xfs_be32(agf + 52) == (shrink ? 766u : 1022u));
                        CHECK(xfs_be32(agf + 56) == (shrink ? 3u : 2u));
                        CHECK(xfs_be32(agf + 48) == (shrink ? 3u : 0u));
                        CHECK(xfs_be32(agf + 60) == (shrink ? 4u : 6u));
                        CHECK(xfs_be64(media + 144) == (shrink ? 773u : 1028u));
                        if (shrink) {
                                CHECK(xfs_be32(agf + 40) == 126 && xfs_be32(agf + 44) == 0);
                                CHECK(xfs_be32(agfl + 127 * 4) == 18 && xfs_be32(agfl) == 21);
                                CHECK(xfs_be32(bno + 2744) == 0 && xfs_be32(cnt + 2744) == 0);
                                CHECK(media[19 * XFS_BLOCK_SIZE - 1] == 0);
                                CHECK(xfs_be32(media + 17 * XFS_BLOCK_SIZE + 12) == UINT32_MAX);
                        } else {
                                CHECK(xfs_be32(agf + 40) == 1 && xfs_be32(agf + 44) == 0);
                                CHECK(xfs_be32(bno + 2744) == 24 && xfs_be32(cnt + 2744) == 25);
                                CHECK(xfs_be32(media + 17 * XFS_BLOCK_SIZE + 12) == 24);
                                CHECK(xfs_be32(media + 24 * XFS_BLOCK_SIZE + 8) == 17);
                                CHECK(xfs_be32(media + 25 * XFS_BLOCK_SIZE + 8) == 19);
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

static void
recovery_refill_image(int lazy, int split, int partial_reserve)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned char *bno = media + XFS_BLOCK_SIZE;
        unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;

        recovery_split_image(lazy, split ? "C" : "s");
        recovery_test_be32(agf + 40, 127);
        recovery_test_be32(agf + 44, partial_reserve ? 127 : 126);
        recovery_test_be32(agf + 48, partial_reserve ? 1 : 0);
        recovery_test_be32(agfl + 127 * 4, 12);
        if (!lazy)
                recovery_test_be32(media + 148, split ? 517 + partial_reserve : 510);
        if (!split)
                return;
        recovery_test_be32(agf + 52, 517);
        recovery_test_be32(agf + 56, 8);
        recovery_test_be32(bno + 16, 16);
        recovery_test_be32(bno + 20, 8);
        for (unsigned i = 0; i < 509; i++) {
                recovery_test_be32(bno + 24 + i * 8, 26 + i * 2);
                recovery_test_be32(cnt + 16 + i * 8, 26 + i * 2);
        }
        recovery_test_be32(cnt + 16 + 509 * 8, 16);
        recovery_test_be32(cnt + 20 + 509 * 8, 8);
}

static int
recovery_refill_pending_only(void)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        const uint64_t lsn = UINT64_C(1) << 32;
        const size_t bytes = 16 + 511 * 12;
        unsigned char *efi = kmem_zalloc(bytes, KM_SLEEP);
        const struct xfs_log_vector vector = { efi, bytes };
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = 8 * 8, .size = 32768, .alignment = 512
        };

        recovery_refill_image(0, 0, 0);
        memset(log, 0, 8 * XFS_BLOCK_SIZE);
        recovery_test_be32(media + 148, 0);
        recovery_test_be32(media + XFS_BLOCK_SIZE + 4, 0);
        recovery_test_be32(media + 2 * XFS_BLOCK_SIZE + 4, 0);
        recovery_test_be32(agf + 52, 0);
        recovery_test_be32(agf + 56, 0);
        recovery_test_le32(efi, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(efi + 4, 511);
        recovery_test_le32(efi + 8, 7);
        for (unsigned i = 0; i < 511; i++) {
                recovery_test_le32(efi + 16 + i * 12, 32 + i * 2);
                recovery_test_le32(efi + 24 + i * 12, 1);
        }
        int encoded = xfs_log_encode_checkpoint(log, 8 * XFS_BLOCK_SIZE, &emit, 1, &vector, 1);

        kmem_free(efi, bytes);
        return encoded;
}

static void
test_xfs_refill_agfl(struct xfs_mount *xm)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned header_step = 0;

        xm->dev->bd_nsectors = 2048 * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 5; n++) {
                int split = n != 0, lazy = n == 2 || n == 3, restart = n == 3;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                if (n == 4) {
                        int encoded = recovery_refill_pending_only();

                        CHECK(encoded > 0);
                        if (encoded <= 0)
                                continue;
                } else {
                        recovery_refill_image(lazy, split, n == 1);
                }
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == (n == 4 ? ENOSPC : 0));
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || n == 4)
                        goto done;
                CHECK(count == (split ? 19u : 11u) - (lazy ? 2u : 0u));
                if (restart) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (restart ? EIO : 0));
                if (n == 2 && error == 0)
                        header_step = recovery_disk.step - 1;
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 52) ==
                    (split ? 517u : 510u));
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (restart)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);
                        unsigned char *bno = media + XFS_BLOCK_SIZE;
                        unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;

                        CHECK(count == (split ? 51u : 19u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be64(media + 144) == (n == 0 ? 512u : n == 1 ? 520u : 519u));
                        CHECK(xfs_be32(agf + 52) == (n == 0 ? 511u : n == 1 ? 516u : 515u));
                        CHECK(xfs_be32(agf + 48) == (split ? 0u : 1u));
                        CHECK(xfs_be32(agf + 60) == (split ? 4u : 0u));
                        if (split) {
                                unsigned first = n == 1 ? 12 : 16;
                                const unsigned char *leaf = media + first * XFS_BLOCK_SIZE;

                                CHECK(xfs_be32(agf + 56) == (n == 1 ? 5u : 4u));
                                CHECK(xfs_be32(agf + 40) == 3 && xfs_be32(agf + 44) == 2);
                                CHECK(xfs_be32(bno + 2736) == first);
                                CHECK(xfs_be32(bno + 2740) == (n == 1 ? 16u : 17u));
                                CHECK(xfs_be32(cnt + 2736) == (n == 1 ? 17u : 18u));
                                CHECK(xfs_be32(cnt + 2740) == (n == 1 ? 18u : 19u));
                                CHECK(xfs_be64(leaf + 16) == (UINT64_C(13) << 32 | 1));
                                CHECK(xfs_be64(leaf + 24) == (UINT64_C(15) << 32 | 1));
                                CHECK(xfs_be32(leaf + 32) == (n == 1 ? 19u : 20u));
                        } else {
                                CHECK(xfs_be32(agf + 40) == 127 && xfs_be32(agf + 44) == 127);
                                CHECK(xfs_be32(agfl + 127 * 4) == 22);
                                CHECK(xfs_be32(bno + 4) == 510 && xfs_be32(cnt + 4) == 510);
                                CHECK(xfs_be64(bno + 16) == (UINT64_C(19) << 32 | 2));
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

#define RECOVERY_DEEP_LEAVES 340
#define RECOVERY_DEEP_RECORDS (RECOVERY_DEEP_LEAVES * 256)
#define RECOVERY_DEEP_DATA 24
#define RECOVERY_DEEP_BLOCKS (RECOVERY_DEEP_DATA + 2 * RECOVERY_DEEP_LEAVES)
#define RECOVERY_DEEP_VOLUME (1u << 18)

#define RECOVERY_PARENT_LEAVES 510
#define RECOVERY_PARENT_LOG (RECOVERY_DEEP_DATA + 2 * RECOVERY_PARENT_LEAVES)
#define RECOVERY_PARENT_LOG_BLOCKS 20
#define RECOVERY_REFILL_START (RECOVERY_PARENT_LOG + RECOVERY_PARENT_LOG_BLOCKS)
#define RECOVERY_REFILL_LEN 8

static unsigned
recovery_deep_start(unsigned leaf, unsigned rec, unsigned records, unsigned leaves)
{
        unsigned start = 2000 + 2 * (leaf * records + rec);

        /* Leave room for an isolated free in the right half of the full parent. */
        if ((leaves == RECOVERY_PARENT_LEAVES || records == 510) &&
            (leaf > 200 || (leaf == 200 && rec != 0)))
                start += 2;
        return start;
}

static uint64_t
recovery_deep_extent(unsigned leaf, unsigned record, unsigned records, unsigned leaves,
    int refill, unsigned index)
{
        if (refill && index != 0) {
                /* Move the long first BNO extent to the end of the CNT tree. */
                unsigned slot = (leaf * records + record + 1) % (leaves * records);

                leaf = slot / records;
                record = slot % records;
        }
        if (refill && leaf == 0 && record == 0)
                return (uint64_t)RECOVERY_REFILL_START << 32 | RECOVERY_REFILL_LEN;
        return (uint64_t)recovery_deep_start(leaf, record, records, leaves) << 32 | 1;
}

static void
recovery_deep_tree(unsigned char *media, unsigned index, int short_tree,
    unsigned records, unsigned leaves, unsigned left_children, int refill)
{
        unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        uint32_t magic = index == 0 ? 0x41425442u : 0x41425443u;
        unsigned first_node = 16 + 2 * index;
        unsigned first_leaf = RECOVERY_DEEP_DATA + index * leaves;

        memset(root, 0, XFS_BLOCK_SIZE);
        recovery_test_be32(root, magic);
        recovery_test_be32(root + 4, short_tree ? (1u << 16) | leaves :
            (2u << 16) | 2);
        recovery_test_be32(root + 8, UINT32_MAX);
        recovery_test_be32(root + 12, UINT32_MAX);
        if (!short_tree) {
                for (unsigned i = 0; i < 2; i++) {
                        unsigned char *node = media + (first_node + i) * XFS_BLOCK_SIZE;
                        unsigned leaf = i * left_children;

                        recovery_test_be64(root + 16 + i * 8,
                            recovery_deep_extent(leaf, 0, records, leaves, refill, index));
                        recovery_test_be32(root + 2736 + i * 4, first_node + i);
                        memset(node, 0, XFS_BLOCK_SIZE);
                        recovery_test_be32(node, magic);
                        recovery_test_be32(node + 4, (1u << 16) | (i == 0 ? left_children : leaves - left_children));
                        recovery_test_be32(node + 8, i == 0 ? UINT32_MAX : first_node);
                        recovery_test_be32(node + 12, i == 0 ? first_node + 1 : UINT32_MAX);
                }
        }
        for (unsigned i = 0; i < leaves; i++) {
                unsigned agb = first_leaf + i;
                unsigned char *leaf = media + agb * XFS_BLOCK_SIZE;
                unsigned char *parent = short_tree ? root : media +
                    (first_node + (i >= left_children)) * XFS_BLOCK_SIZE;
                unsigned slot = short_tree || i < left_children ? i : i - left_children;

                recovery_test_be64(parent + 16 + slot * 8,
                    recovery_deep_extent(i, 0, records, leaves, refill, index));
                recovery_test_be32(parent + 2736 + slot * 4, agb);
                recovery_test_be32(leaf, magic);
                recovery_test_be32(leaf + 4, records);
                recovery_test_be32(leaf + 8, i == 0 ? UINT32_MAX : agb - 1);
                recovery_test_be32(leaf + 12, i + 1 == leaves ? UINT32_MAX : agb + 1);
                for (unsigned j = 0; j < records; j++)
                        recovery_test_be64(leaf + 16 + j * 8,
                            recovery_deep_extent(i, j, records, leaves, refill, index));
        }
}

static void
recovery_deep_alloc_image(int lazy, unsigned shallow, unsigned records, unsigned leaves, int refill)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned volume = records == 510 ? RECOVERY_DEEP_VOLUME * 2 : RECOVERY_DEEP_VOLUME;
        unsigned free_blocks = leaves * records + (refill ? RECOVERY_REFILL_LEN - 1 : 0);
        unsigned tree_blocks = 2 * leaves + 4 - 2 * shallow;

        recovery_root_free_image("D");
        memset(media, 0, recovery_disk.large_size);
        memcpy(media, recovery_disk.volatile_data, sizeof(recovery_disk.volatile_data));
        recovery_test_be32(media + 12, volume);
        recovery_test_be32(media + 84, volume);
        recovery_test_be32(media + 96, 12);
        media[124] = records == 510 ? 19 : 18;
        if (lazy) {
                media[100] |= XFS_V4_MOREBITS >> 8;
                recovery_test_be32(media + 204, XFS_V4_LAZYSB);
        }
        recovery_test_be32(media + 148, lazy ? 5 : free_blocks + tree_blocks);
        recovery_test_be32(agf + 12, volume);
        recovery_test_be32(agf + 28, shallow == 2 ? 2 : 3);
        recovery_test_be32(agf + 32, shallow != 0 ? 2 : 3);
        recovery_test_be32(agf + 40, 0);
        recovery_test_be32(agf + 44, 127);
        recovery_test_be32(agf + 48, 0);
        recovery_test_be32(agf + 52, free_blocks);
        recovery_test_be32(agf + 56, refill ? RECOVERY_REFILL_LEN : 1);
        recovery_test_be32(agf + 60, tree_blocks);
        recovery_test_be32(media + 2 * XFS_LOG_BASIC + 12, volume);
        unsigned left_children = leaves - RECOVERY_DEEP_LEAVES / 2;

        recovery_deep_tree(media, 0, shallow == 2, records, leaves, left_children, refill);
        recovery_deep_tree(media, 1, shallow != 0, records, leaves, left_children, refill);
}

static void
test_xfs_free_deep(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        size_t bytes = RECOVERY_DEEP_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *bno = media + XFS_BLOCK_SIZE;
        unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;
        unsigned char *first_bno = media + RECOVERY_DEEP_DATA * XFS_BLOCK_SIZE;
        unsigned char *first_cnt = first_bno + RECOVERY_DEEP_LEAVES * XFS_BLOCK_SIZE;
        unsigned char *last_cnt = media + (RECOVERY_DEEP_BLOCKS - 1) * XFS_BLOCK_SIZE;
        unsigned header_step = 0;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 7; n++) {
                int lazy = n == 1 || n == 2, short_cnt = n == 3;
                int expected = n == 6 ? ENOSPC : n >= 4 ? EIO : 0;
                unsigned tree_blocks = 2 * RECOVERY_DEEP_LEAVES + (short_cnt ? 2 : 4);
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_deep_alloc_image(lazy, short_cnt, 256, RECOVERY_DEEP_LEAVES, 0);
                if (n == 4)
                        recovery_test_be32(cnt + 20, 2);
                else if (n == 5)
                        recovery_test_be32(media + 17 * XFS_BLOCK_SIZE + 8, 19);
                else if (n == 6)
                        recovery_test_be32(media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE + 320, 16384);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || expected != 0)
                        goto done;
                CHECK(count == (short_cnt || lazy ? 17u : 19u));
                if (n == 2) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (n == 2 ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 52) == RECOVERY_DEEP_RECORDS);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 2)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == (short_cnt ? 50u : 58u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 28) == 3);
                        CHECK(xfs_be32(agf + 32) == (short_cnt ? 2u : 3u));
                        CHECK(xfs_be32(agf + 52) == RECOVERY_DEEP_RECORDS + 1);
                        CHECK(xfs_be32(agf + 56) == 2 && xfs_be32(agf + 60) == tree_blocks);
                        CHECK(xfs_be64(media + 144) == RECOVERY_DEEP_RECORDS + tree_blocks + 1);
                        CHECK(xfs_be32(bno + 16) == 1999 && xfs_be32(cnt + 16) == 2002);
                        CHECK(xfs_be32(media + 16 * XFS_BLOCK_SIZE + 16) == 1999);
                        CHECK(xfs_be64(first_bno + 16) == (UINT64_C(1999) << 32 | 2));
                        CHECK(xfs_be16(first_cnt + 6) == 255 && xfs_be16(last_cnt + 6) == 257);
                        CHECK(xfs_be64(last_cnt + 16 + 256 * 8) == (UINT64_C(1999) << 32 | 2));
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

enum recovery_growth {
        RECOVERY_GROW_LEAF,
        RECOVERY_GROW_PARENT,
        RECOVERY_GROW_ROOT,
        RECOVERY_GROW_ROOTS
};

static void
recovery_deep_growth_image(int lazy, unsigned reserve, unsigned record_size,
    enum recovery_growth shape, int split_right, int refill)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned leaves = shape == RECOVERY_GROW_PARENT ? RECOVERY_PARENT_LEAVES : RECOVERY_DEEP_LEAVES;
        unsigned log_first = shape == RECOVERY_GROW_LEAF ? RECOVERY_LOG_FIRST : RECOVERY_PARENT_LOG;
        unsigned log_blocks = shape == RECOVERY_GROW_LEAF ? 12 : RECOVERY_PARENT_LOG_BLOCKS;
        unsigned char *log = media + log_first * XFS_BLOCK_SIZE;
        unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, item[32] = { 0 };
        unsigned char header[sizeof(recovery_test_checkpoint)], *p = payload;
        const uint64_t lsn = UINT64_C(1) << 32;

        unsigned shallow = 0;

        if (shape == RECOVERY_GROW_ROOTS)
                shallow = 2;
        else if (shape == RECOVERY_GROW_ROOT)
                shallow = 1;
        recovery_deep_alloc_image(lazy, shallow, 510, leaves, refill);
        recovery_test_be32(media + 52, log_first);
        recovery_test_be32(media + 96, log_blocks);
        unsigned first = shape == RECOVERY_GROW_LEAF ? 127 : 126;

        recovery_test_be32(agf + 40, first);
        recovery_test_be32(agf + 44, (first + reserve - 1) % 128);
        recovery_test_be32(agf + 48, reserve);
        unsigned reserve_start = shape == RECOVERY_GROW_ROOTS ? RECOVERY_REFILL_START : 20;

        for (unsigned i = 0; i < reserve; i++)
                recovery_test_be32(agfl + ((first + i) % 128) * 4, reserve_start + i);
        if (!lazy)
                recovery_test_be32(media + 148, xfs_be32(media + 148) + reserve);

        memset(log, 0, log_blocks * XFS_BLOCK_SIZE);
        memcpy(header, recovery_test_checkpoint, sizeof(header));
        header[12] = 1;
        recovery_test_le32(item, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(item + 4, 1);
        recovery_test_le32(item + 8, 7);
        recovery_test_le32(item + 16, split_right ? recovery_deep_start(200, 0, 510, leaves) + 2 : 1997);
        recovery_test_le32(item + 24, 1);
        p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
        p = recovery_test_op(p, 1, 0, header, sizeof(header));
        p = recovery_test_op(p, 1, 0, item, sizeof(item));
        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        recovery_test_record_sized(log, 512, log_blocks * 8, record_size, lsn, lsn, UINT32_MAX,
            payload, (size_t)(p - payload), 4);
}

static void
check_deep_leaf_growth(const unsigned char *media, unsigned index)
{
        const unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        const unsigned char *parent = media + (16 + 2 * index) * XFS_BLOCK_SIZE;
        unsigned agb = RECOVERY_DEEP_DATA + index * RECOVERY_DEEP_LEAVES;
        unsigned new_agb = 20 + index;
        const unsigned char *left = media + agb * XFS_BLOCK_SIZE;
        const unsigned char *right = media + (agb + 1) * XFS_BLOCK_SIZE;
        const unsigned char *added = media + new_agb * XFS_BLOCK_SIZE;
        const unsigned char *peer = media + (17 + 2 * index) * XFS_BLOCK_SIZE;

        CHECK(xfs_be32(root + 4) == 0x00020002);
        CHECK(xfs_be32(parent + 4) == 0x000100ab);
        CHECK(xfs_be32(peer + 4) == 0x000100aa);
        CHECK(xfs_be32(parent + 2736) == agb && xfs_be32(parent + 2740) == new_agb);
        CHECK(xfs_be32(parent + 2744) == agb + 1);
        CHECK(xfs_be32(parent + 16) == 1997 && xfs_be32(root + 16) == 1997);
        CHECK(xfs_be64(parent + 24) == (UINT64_C(2508) << 32 | 1));
        CHECK(xfs_be64(left + 16) == (UINT64_C(1997) << 32 | 1));
        CHECK(xfs_be32(left + 4) == 255 && xfs_be32(added + 4) == 256);
        CHECK(xfs_be32(left + 12) == new_agb && xfs_be32(right + 8) == new_agb);
        CHECK(xfs_be32(added + 8) == agb && xfs_be32(added + 12) == agb + 1);
        CHECK(xfs_be64(added + 16) == (UINT64_C(2508) << 32 | 1));
        CHECK(xfs_be64(added + 16 + 255 * 8) == (UINT64_C(3018) << 32 | 1));
}

static void
test_xfs_deep_growth(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        size_t bytes = RECOVERY_DEEP_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *agf = media + XFS_LOG_BASIC;
        const unsigned old_free = RECOVERY_DEEP_LEAVES * 510;
        const unsigned old_tree = 2 * RECOVERY_DEEP_LEAVES + 4;
        unsigned header_step = 0;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * 2 *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 5; n++) {
                int lazy = n == 1 || n == 2, expected = n == 4 ? ENOSPC : 0;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_deep_growth_image(lazy, n == 3 ? 1 : 2, n == 4 ? 32768 : 65536, RECOVERY_GROW_LEAF, 0, 0);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (error != 0 || expected != 0)
                        goto done;
                if (n != 3)
                        CHECK(count == (lazy ? 23u : 25u));
                if (n == 2) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (n == 2 ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 48) == (n == 3 ? 1u : 2u));
                CHECK(xfs_be32(durable + 20 * XFS_BLOCK_SIZE) == 0);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 2)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        if (n != 3)
                                CHECK(count == 82);
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 28) == 3 && xfs_be32(agf + 32) == 3);
                        if (n == 3) {
                                const unsigned char *agfl = media + 3 * XFS_LOG_BASIC;

                                CHECK(xfs_be32(agf + 40) == 127 && xfs_be32(agf + 44) == 0);
                                CHECK(xfs_be32(agf + 48) == 2 && xfs_be32(agf + 60) == old_tree);
                                CHECK(xfs_be32(agf + 52) == old_free);
                                CHECK(xfs_be64(media + 144) == old_free + old_tree + 2);
                                CHECK(xfs_be32(agfl + 127 * 4) == 20 && xfs_be32(agfl) == 2000);
                                CHECK(xfs_be32(media + XFS_BLOCK_SIZE + 16) == 1997);
                                CHECK(xfs_be32(media + 2 * XFS_BLOCK_SIZE + 16) == 1997);
                        } else {
                                CHECK(xfs_be32(agf + 40) == 1 && xfs_be32(agf + 44) == 0);
                                CHECK(xfs_be32(agf + 48) == 0 && xfs_be32(agf + 60) == old_tree + 2);
                                CHECK(xfs_be32(agf + 52) == old_free + 1);
                                CHECK(xfs_be64(media + 144) == old_free + old_tree + 3);
                                check_deep_leaf_growth(media, 0);
                                check_deep_leaf_growth(media, 1);
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
check_deep_parent_split(const unsigned char *media, unsigned index, int split_right)
{
        const unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        unsigned parent = 16 + 2 * index, added = 20 + 2 * index;
        unsigned initial = RECOVERY_DEEP_DATA + index * RECOVERY_PARENT_LEAVES;
        unsigned target = split_right ? 200 : 0;
        unsigned key = recovery_deep_start(target, 0, 510, RECOVERY_PARENT_LEAVES);
        unsigned separator = split_right ? key + 510 : 2508;
        uint32_t first = split_right ? key : 1997;
        const unsigned char *left_parent = media + parent * XFS_BLOCK_SIZE;
        const unsigned char *new_parent = media + added * XFS_BLOCK_SIZE;
        const unsigned char *peer = media + (parent + 1) * XFS_BLOCK_SIZE;
        const unsigned char *leaf = media + (initial + target) * XFS_BLOCK_SIZE;
        const unsigned char *new_leaf = media + (added + 1) * XFS_BLOCK_SIZE;
        const unsigned char *next = leaf + XFS_BLOCK_SIZE;
        const unsigned char *owner = split_right ? new_parent : left_parent;
        unsigned slot = split_right ? target - 170 : 0;

        CHECK(xfs_be32(root + 4) == 0x00020003);
        CHECK(xfs_be32(root + 2736) == parent && xfs_be32(root + 2740) == added);
        CHECK(xfs_be32(root + 2744) == parent + 1);
        CHECK(xfs_be32(root + 16) == (split_right ? 2000u : 1997u));
        CHECK(xfs_be32(root + 24) == recovery_deep_start(170, 0, 510, RECOVERY_PARENT_LEAVES));
        CHECK(xfs_be32(root + 32) == recovery_deep_start(340, 0, 510, RECOVERY_PARENT_LEAVES));
        CHECK(xfs_be32(left_parent + 4) == (split_right ? 0x000100aa : 0x000100ab));
        CHECK(xfs_be32(new_parent + 4) == (split_right ? 0x000100ab : 0x000100aa));
        CHECK(xfs_be32(peer + 4) == 0x000100aa);
        CHECK(xfs_be32(left_parent + 12) == added && xfs_be32(new_parent + 8) == parent);
        CHECK(xfs_be32(new_parent + 12) == parent + 1 && xfs_be32(peer + 8) == added);
        CHECK(xfs_be32(new_parent + 2736) == initial + 170);
        CHECK(xfs_be32(owner + 2736 + slot * 4) == initial + target);
        CHECK(xfs_be32(owner + 2736 + (slot + 1) * 4) == added + 1);
        CHECK(xfs_be32(owner + 2736 + (slot + 2) * 4) == initial + target + 1);
        CHECK(xfs_be32(owner + 16 + (slot + 1) * 8) == separator);
        CHECK(xfs_be16(leaf + 6) == 255 && xfs_be16(new_leaf + 6) == 256);
        CHECK(xfs_be32(leaf + 16) == first && xfs_be32(new_leaf + 16) == separator);
        CHECK(xfs_be32(leaf + 12) == added + 1 && xfs_be32(new_leaf + 8) == initial + target);
        CHECK(xfs_be32(new_leaf + 12) == initial + target + 1 && xfs_be32(next + 8) == added + 1);
}

static void
test_xfs_deep_parent_split(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        size_t bytes = (RECOVERY_REFILL_START + RECOVERY_REFILL_LEN) * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *agf = media + XFS_LOG_BASIC;
        const unsigned old_free = RECOVERY_PARENT_LEAVES * 510;
        const unsigned old_tree = 2 * RECOVERY_PARENT_LEAVES + 4;
        unsigned header_step[2] = { 0 };

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * 2 *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 6; n++) {
                int lazy = n == 1 || n == 2, split_right = lazy;
                int refill = n >= 3, retry = n == 2 || n == 5;
                unsigned reserve = refill ? 1 : 4;
                int expected = n == 4 ? ENOSPC : 0;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_deep_growth_image(lazy, reserve, n == 4 ? 32768 : 65536,
                    RECOVERY_GROW_PARENT, split_right, refill);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (expected != 0) {
                        CHECK(memcmp(media, durable, bytes) == 0);
                        goto done;
                }
                if (error != 0)
                        goto done;
                if (!refill)
                        CHECK(count == (lazy ? 31u : 33u));
                if (retry) {
                        CHECK(header_step[refill] != 0);
                        recovery_disk.fail = header_step[refill];
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (retry ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 48) == reserve);
                CHECK(xfs_be32(durable + 20 * XFS_BLOCK_SIZE) == 0);
                if ((n == 1 || n == 3) && error == 0)
                        header_step[refill] = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (retry)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        if (!refill)
                                CHECK(count == 114);
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 28) == 3 && xfs_be32(agf + 32) == 3);
                        CHECK(xfs_be32(agf + 40) == 2 && xfs_be32(agf + 44) == 1);
                        CHECK(xfs_be32(agf + 48) == 0 && xfs_be32(agf + 60) == old_tree + 4);
                        if (refill) {
                                unsigned start = RECOVERY_REFILL_START;
                                const unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
                                const unsigned char *bno = media + RECOVERY_DEEP_DATA * XFS_BLOCK_SIZE;
                                const unsigned char *last = media + (RECOVERY_PARENT_LOG - 1) * XFS_BLOCK_SIZE;
                                const unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;
                                const unsigned char *cnt_parent = media + (start + 1) * XFS_BLOCK_SIZE;
                                unsigned remaining = RECOVERY_REFILL_LEN - 3;
                                uint64_t extent = (uint64_t)(start + 3) << 32 | remaining;

                                CHECK(xfs_be32(agf + 52) == old_free + remaining);
                                CHECK(xfs_be32(agf + 56) == remaining);
                                CHECK(xfs_be64(media + 144) == old_free + RECOVERY_REFILL_LEN + old_tree + 1);
                                CHECK(xfs_be32(agfl + 127 * 4) == start);
                                CHECK(xfs_be32(agfl) == start + 1 && xfs_be32(agfl + 4) == start + 2);
                                CHECK(xfs_be32(media + 20 * XFS_BLOCK_SIZE + 4) == 0x000100aa);
                                CHECK(xfs_be32(bno + 12) == start);
                                CHECK(xfs_be16(media + start * XFS_BLOCK_SIZE + 6) == 256);
                                CHECK(xfs_be64(bno + 16) == extent);
                                CHECK(xfs_be64(last + 16 + (xfs_be16(last + 6) - 1) * 8) == extent);
                                CHECK(xfs_be32(cnt + 2740) == start + 1);
                                CHECK(xfs_be32(cnt_parent + 4) == 0x000100aa);
                                CHECK(xfs_be16(media + (start + 2) * XFS_BLOCK_SIZE + 6) == 256);
                        } else {
                                CHECK(xfs_be32(agf + 52) == old_free + 1);
                                CHECK(xfs_be64(media + 144) == old_free + old_tree + 5);
                                check_deep_parent_split(media, 0, split_right);
                                check_deep_parent_split(media, 1, split_right);
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
check_lifted_alloc_root(const unsigned char *media, unsigned index, unsigned first_parent,
    unsigned target, const unsigned *split_sizes, unsigned split_count)
{
        const unsigned first_leaf = RECOVERY_DEEP_DATA + index * RECOVERY_DEEP_LEAVES;
        const unsigned added = split_count - 1, end = target + split_count;
        const unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        unsigned visited = 0, previous = UINT32_MAX;

        CHECK(xfs_be32(root + 4) == 0x00020002);
        CHECK(xfs_be32(root + 8) == UINT32_MAX && xfs_be32(root + 12) == UINT32_MAX);
        CHECK(xfs_be32(root + 2736) == first_parent && xfs_be32(root + 2740) == first_parent + 1);
        CHECK(xfs_be32(root + 2744) == 0);
        for (unsigned j = 0; j < 2; j++) {
                const unsigned char *parent = media + (first_parent + j) * XFS_BLOCK_SIZE;
                unsigned children = RECOVERY_DEEP_LEAVES / 2;

                if (j == (target >= RECOVERY_DEEP_LEAVES / 2))
                        children += added;

                CHECK(xfs_be32(parent + 4) == (0x00010000 | children));
                CHECK(xfs_be32(parent + 8) == (j == 0 ? UINT32_MAX : first_parent));
                CHECK(xfs_be32(parent + 12) == (j == 0 ? first_parent + 1 : UINT32_MAX));
                CHECK(xfs_be64(root + 16 + j * 8) == xfs_be64(parent + 16));
                for (unsigned i = 0; i < children; i++, visited++) {
                        unsigned agb = first_leaf + visited - (visited >= end ? added : 0);

                        if (visited > target && visited < end)
                                agb = first_parent + 1 + visited - target;
                        const unsigned char *leaf = media + agb * XFS_BLOCK_SIZE;

                        CHECK(xfs_be32(parent + 2736 + i * 4) == agb);
                        CHECK(xfs_be64(parent + 16 + i * 8) == xfs_be64(leaf + 16));
                        CHECK(xfs_be32(leaf + 8) == previous);
                        if (previous != UINT32_MAX)
                                CHECK(xfs_be32(media + previous * XFS_BLOCK_SIZE + 12) == agb);
                        unsigned records = visited >= target && visited < end ?
                            split_sizes[visited - target] : 510;

                        CHECK(xfs_be16(leaf + 6) == records);
                        previous = agb;
                }
        }
        CHECK(visited == RECOVERY_DEEP_LEAVES + added);
        CHECK(xfs_be32(media + previous * XFS_BLOCK_SIZE + 12) == UINT32_MAX);
}

static void
test_xfs_deep_root_growth(struct xfs_mount *xm, int both)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        size_t bytes = (RECOVERY_REFILL_START + RECOVERY_REFILL_LEN) * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        const unsigned char *agf = media + XFS_LOG_BASIC;
        const unsigned old_tree = 2 * RECOVERY_DEEP_LEAVES + (both ? 0 : 2);
        const unsigned capacity = RECOVERY_DEEP_LEAVES * 510;
        const unsigned split_blocks = both ? 6 : 4;
        enum recovery_growth shape = both ? RECOVERY_GROW_ROOTS : RECOVERY_GROW_ROOT;
        unsigned header_step = 0;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * 2 *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < (both ? 5u : 4u); n++) {
                int retain = n == 4, refill = n != 0 && !retain, retry = n == 2;
                unsigned used = retain ? 0 : split_blocks;
                unsigned reserve = refill || retain ? (both ? 0 : 1) : split_blocks;
                unsigned moved = refill ? used - reserve : retain ? 1 : 0;
                unsigned old_free = capacity + (refill ? RECOVERY_REFILL_LEN - 1 : 0);
                unsigned cnt_parent = both ? RECOVERY_REFILL_START + 3 : refill ? RECOVERY_REFILL_START : 21;
                unsigned depth = retain ? 2 : 3;
                int expected = n == 3 ? ENOSPC : 0;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_deep_growth_image(refill, reserve, n == 3 ? 32768 : 65536,
                    shape, refill, refill);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                if (expected != 0) {
                        CHECK(memcmp(media, durable, bytes) == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        goto done;
                }
                if (error != 0)
                        goto done;
                if (retry) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (retry ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 32) == 2);
                CHECK(xfs_be32(durable + cnt_parent * XFS_BLOCK_SIZE) == 0);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (retry)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 16) == 1 && xfs_be32(agf + 20) == 2);
                        CHECK(xfs_be32(agf + 28) == depth && xfs_be32(agf + 32) == depth);
                        CHECK(xfs_be32(agf + 40) == (126 + used) % 128);
                        CHECK(xfs_be32(agf + 44) == (125 + reserve + moved) % 128);
                        CHECK(xfs_be32(agf + 48) == reserve + moved - used);
                        CHECK(xfs_be32(agf + 60) == old_tree + used);
                        CHECK(xfs_be32(agf + 52) == old_free + 1 - moved);
                        CHECK(xfs_be32(agf + 56) == (refill ? RECOVERY_REFILL_LEN - moved : 1));
                        CHECK(xfs_be64(media + 144) == old_free + old_tree + reserve + 1);
                        if (retain) {
                                const unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
                                const unsigned char *bno = media + XFS_BLOCK_SIZE;
                                const unsigned char *cnt = media + 2 * XFS_BLOCK_SIZE;

                                CHECK(xfs_be32(agfl + 126 * 4) == 2000);
                                CHECK(xfs_be32(bno + 4) == 0x00010154);
                                CHECK(xfs_be32(cnt + 4) == 0x00010154);
                                CHECK(xfs_be32(bno + 16) == 1997 && xfs_be32(cnt + 16) == 1997);
                        } else {
                                const unsigned split_sizes[] = { 255, 256 };

                                check_lifted_alloc_root(media, 1, cnt_parent, refill ? 199 : 0,
                                    split_sizes, 2);
                                if (both)
                                        check_lifted_alloc_root(media, 0, RECOVERY_REFILL_START,
                                            refill ? 200 : 0, split_sizes, 2);
                                else if (!refill)
                                        check_deep_leaf_growth(media, 0);
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

#define RECOVERY_BATCH_FIRST 900
#define RECOVERY_BATCH_EXTENTS 511
#define RECOVERY_BATCH_LOG_BLOCKS 40

static void
recovery_batch_growth_log(unsigned log_first, unsigned record_size, unsigned first)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *log = media + log_first * XFS_BLOCK_SIZE;
        const uint64_t lsn = UINT64_C(1) << 32;
        const size_t bytes = 16 + RECOVERY_BATCH_EXTENTS * 12;
        unsigned char *efi = kmem_zalloc(bytes, KM_SLEEP);
        const struct xfs_log_vector vector = { efi, bytes };
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = RECOVERY_BATCH_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                .size = record_size, .alignment = 512
        };

        recovery_test_be32(media + 52, log_first);
        recovery_test_be32(media + 96, RECOVERY_BATCH_LOG_BLOCKS);
        recovery_test_le32(efi, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(efi + 4, RECOVERY_BATCH_EXTENTS);
        recovery_test_le32(efi + 8, 7);
        for (unsigned i = 0; i < RECOVERY_BATCH_EXTENTS; i++) {
                recovery_test_le32(efi + 16 + i * 12, first + i * 2);
                recovery_test_le32(efi + 24 + i * 12, 1);
        }
        CHECK(xfs_log_encode_checkpoint(log, RECOVERY_BATCH_LOG_BLOCKS * XFS_BLOCK_SIZE,
            &emit, 1, &vector, 1) > 0);
        kmem_free(efi, bytes);
}

static void
recovery_batch_growth_image(int lazy, unsigned reserve, unsigned record_size, unsigned leaves)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;

        recovery_deep_alloc_image(lazy, 2, 510, leaves, 0);
        recovery_test_be32(agf + 40, 126);
        recovery_test_be32(agf + 44, (125 + reserve) % 128);
        recovery_test_be32(agf + 48, reserve);
        for (unsigned i = 0; i < reserve; i++)
                recovery_test_be32(agfl + ((126 + i) % 128) * 4, 16 + i);
        if (!lazy)
                recovery_test_be32(media + 148, xfs_be32(media + 148) + reserve);
        recovery_batch_growth_log(RECOVERY_DEEP_BLOCKS, record_size, RECOVERY_BATCH_FIRST);
}

static void
test_xfs_batch_leaf_growth(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const size_t bytes = (RECOVERY_DEEP_BLOCKS + RECOVERY_BATCH_LOG_BLOCKS) * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        const unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned header_step = 0;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * 2 *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 6; n++) {
                int lazy = n == 1 || n == 2, retry = n == 2;
                int refill = n == 4, partial = n == 5, expected = n == 3 ? ENOSPC : 0;
                unsigned leaves = RECOVERY_DEEP_LEAVES - partial;
                unsigned old_free = leaves * 510, old_tree = 2 * leaves;
                unsigned reserve = refill ? 7 : 8;
                unsigned used = refill ? 6 : 8;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_batch_growth_image(lazy, reserve, n == 3 ? 65536 : 131072, leaves);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                if (expected != 0) {
                        CHECK(memcmp(media, durable, bytes) == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        goto done;
                }
                if (error != 0)
                        goto done;
                if (retry) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (retry ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 28) == 2);
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 32) == 2);
                CHECK(xfs_be32(durable + 16 * XFS_BLOCK_SIZE) == 0);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (retry)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                        const unsigned split_sizes[] = { 510, refill ? 510 : 255, 256 };
                        const unsigned char *agfl = media + 3 * XFS_LOG_BASIC;

                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 16) == 1 && xfs_be32(agf + 20) == 2);
                        CHECK(xfs_be32(agf + 28) == 3 && xfs_be32(agf + 32) == 3);
                        CHECK(xfs_be32(agf + 40) == (126 + used) % 128);
                        CHECK(xfs_be32(agf + 44) == 5);
                        CHECK(xfs_be32(agf + 48) == reserve + refill - used);
                        CHECK(xfs_be32(agf + 60) == old_tree + used);
                        CHECK(xfs_be32(agf + 52) == old_free + RECOVERY_BATCH_EXTENTS - refill);
                        CHECK(xfs_be64(media + 144) == old_free + old_tree + reserve + RECOVERY_BATCH_EXTENTS);
                        if (refill)
                                CHECK(xfs_be32(agfl + 4 * 4) == 22 && xfs_be32(agfl + 5 * 4) == 2000);
                        for (unsigned i = 0; i < 2; i++) {
                                const unsigned char *root = media + (i + 1) * XFS_BLOCK_SIZE;

                                CHECK(xfs_be32(root + 16) == RECOVERY_BATCH_FIRST);
                                if (partial) {
                                        unsigned first = 16 + i * 4;
                                        const unsigned char *parent = media + (first + 1) * XFS_BLOCK_SIZE;
                                        unsigned leaf = RECOVERY_DEEP_DATA + i * leaves;

                                        CHECK(xfs_be32(root + 2736) == first + 1);
                                        CHECK(xfs_be32(root + 2740) == first + 2);
                                        CHECK(xfs_be32(parent + 4) == 0x000100ab);
                                        CHECK(xfs_be32(parent + 2736) == leaf);
                                        CHECK(xfs_be32(parent + 2740) == first);
                                        CHECK(xfs_be32(parent + 2744) == first + 3);
                                        CHECK(xfs_be32(parent + 2748) == leaf + 1);
                                } else {
                                        check_lifted_alloc_root(media, i, 16 + i * used / 2, 0,
                                            split_sizes, refill ? 2 : 3);
                                }
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

#define RECOVERY_LATE_LOG (RECOVERY_REFILL_START + RECOVERY_REFILL_LEN)
#define RECOVERY_LATE_RESERVE (RECOVERY_LATE_LOG + RECOVERY_BATCH_LOG_BLOCKS)
#define RECOVERY_LATE_LEAVES (RECOVERY_PARENT_LEAVES - 1)

static void
recovery_late_refill_image(int lazy, unsigned reserve, unsigned record_size, unsigned pending)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;

        recovery_deep_alloc_image(lazy, 0, 510, RECOVERY_LATE_LEAVES, 1);
        for (unsigned i = 0; i < 2; i++)
                recovery_deep_tree(media, i, 0, 510, RECOVERY_LATE_LEAVES, RECOVERY_DEEP_LEAVES / 2, 1);
        recovery_test_be32(agf + 40, 126);
        recovery_test_be32(agf + 44, (125 + reserve) % 128);
        recovery_test_be32(agf + 48, reserve);
        for (unsigned i = 0; i < reserve; i++)
                recovery_test_be32(agfl + ((126 + i) % 128) * 4, RECOVERY_LATE_RESERVE + i);
        if (!lazy)
                recovery_test_be32(media + 148, xfs_be32(media + 148) + reserve);
        recovery_batch_growth_log(RECOVERY_LATE_LOG, record_size, pending);
}

static void
check_late_refill_index(const unsigned char *media, unsigned index, unsigned pending, int refill)
{
        unsigned parent = 17 + 2 * index;
        unsigned first_add = RECOVERY_LATE_RESERVE + index * 3;
        unsigned new_parent = index != 0 && refill ? RECOVERY_REFILL_START : first_add + 1;
        unsigned last_add = new_parent + 1;
        unsigned old_leaf = RECOVERY_DEEP_DATA + (index + 1) * RECOVERY_LATE_LEAVES - 1;
        const unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        const unsigned char *first = media + first_add * XFS_BLOCK_SIZE;
        const unsigned char *second = media + last_add * XFS_BLOCK_SIZE;
        const unsigned char *right = media + new_parent * XFS_BLOCK_SIZE;
        const unsigned char *left = media + parent * XFS_BLOCK_SIZE;
        const unsigned char *old = media + old_leaf * XFS_BLOCK_SIZE;

        CHECK(xfs_be32(root + 4) == 0x00020003);
        CHECK(xfs_be32(root + 2736) == parent - 1 && xfs_be32(root + 2740) == parent);
        CHECK(xfs_be32(root + 2744) == new_parent);
        CHECK(xfs_be64(root + 32) == xfs_be64(right + 16));
        CHECK(xfs_be32(left + 12) == new_parent && xfs_be32(right + 8) == parent);
        CHECK(xfs_be32(right + 4) == 0x000100ab && xfs_be32(right + 12) == UINT32_MAX);
        CHECK(xfs_be32(right + 2736 + 168 * 4) == old_leaf);
        CHECK(xfs_be32(right + 2736 + 169 * 4) == first_add);
        CHECK(xfs_be32(right + 2736 + 170 * 4) == last_add);
        CHECK(xfs_be32(old + 12) == first_add);
        CHECK(xfs_be32(first + 8) == old_leaf && xfs_be32(first + 12) == last_add);
        CHECK(xfs_be32(second + 8) == first_add && xfs_be32(second + 12) == UINT32_MAX);
        CHECK(xfs_be16(first + 6) == 255 && xfs_be16(second + 6) == 256);
        CHECK(xfs_be32(first + 16) == pending + index * 2);
        CHECK(xfs_be32(second + 16) == pending + 510 + index * 2);
}

static void
test_xfs_late_refill(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const size_t bytes = (RECOVERY_LATE_RESERVE + 6) * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        const unsigned char *agf = media + XFS_LOG_BASIC;
        const unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        const unsigned old_free = RECOVERY_LATE_LEAVES * 510 + RECOVERY_REFILL_LEN - 1;
        const unsigned old_tree = 2 * RECOVERY_LATE_LEAVES + 4;
        const unsigned pending = recovery_deep_start(RECOVERY_LATE_LEAVES - 1, 509,
            510, RECOVERY_LATE_LEAVES) + 3;
        unsigned header_step = 0;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * 2 *
            (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 4; n++) {
                int refill = n != 0, retry = n == 2, expected = n == 3 ? ENOSPC : 0;
                unsigned reserve = refill ? 4 : 6;
                unsigned moved = 6 - reserve;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_late_refill_image(refill, reserve, n == 3 ? 65536 : 131072, pending);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                if (expected != 0) {
                        CHECK(memcmp(media, durable, bytes) == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        goto done;
                }
                if (error != 0)
                        goto done;
                if (retry) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (retry ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 48) == reserve);
                CHECK(xfs_be32(durable + RECOVERY_LATE_RESERVE * XFS_BLOCK_SIZE) == 0);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (retry)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);
                        const unsigned char *bno = media + RECOVERY_DEEP_DATA * XFS_BLOCK_SIZE;
                        unsigned last = refill ? RECOVERY_REFILL_START + 1 : RECOVERY_LATE_RESERVE + 5;
                        const unsigned char *cnt = media + last * XFS_BLOCK_SIZE;
                        uint64_t remaining = (uint64_t)(RECOVERY_REFILL_START + moved) << 32 |
                            (RECOVERY_REFILL_LEN - moved);

                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 40) == 4 && xfs_be32(agf + 44) == 3);
                        CHECK(xfs_be32(agf + 48) == 0 && xfs_be32(agf + 60) == old_tree + 6);
                        CHECK(xfs_be32(agf + 52) == old_free + RECOVERY_BATCH_EXTENTS - moved);
                        CHECK(xfs_be32(agf + 56) == RECOVERY_REFILL_LEN - moved);
                        CHECK(xfs_be64(media + 144) == old_free + old_tree + reserve + RECOVERY_BATCH_EXTENTS);
                        if (refill)
                                CHECK(xfs_be32(agfl + 8) == RECOVERY_REFILL_START &&
                                    xfs_be32(agfl + 12) == RECOVERY_REFILL_START + 1);
                        CHECK(xfs_be64(bno + 16) == remaining);
                        CHECK(xfs_be64(cnt + 16 + 255 * 8) == remaining);
                        check_late_refill_index(media, 0, pending, refill);
                        check_late_refill_index(media, 1, pending, refill);
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_deep_retire_log(unsigned log_first, unsigned log_blocks, unsigned retired, unsigned freed)
{
        unsigned char *log = recovery_disk.large + log_first * XFS_BLOCK_SIZE;
        unsigned char payload[RECOVERY_PAYLOAD] = { 0 }, item[XFS_BUF_CHUNK];
        unsigned char header[sizeof(recovery_test_checkpoint)], *p = payload;
        const uint64_t lsn = UINT64_C(1) << 32;

        memset(log, 0, log_blocks * XFS_BLOCK_SIZE);
        memcpy(header, recovery_test_checkpoint, sizeof(header));
        header[12] = 2;
        p = recovery_test_op(p, 1, XFS_LOG_START, NULL, 0);
        p = recovery_test_op(p, 1, 0, header, sizeof(header));
        p = recovery_test_buffer(p, 2, XFS_BLFT_BTREE << XFS_BLFT_SHIFT, 8,
            retired * 8, 1u << 31);
        memset(item, 0x6e, sizeof(item));
        p = recovery_test_op(p, 1, 0, item, sizeof(item));
        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        recovery_test_record_sized(log, 512, log_blocks * 8, 65536, lsn, lsn, UINT32_MAX,
            payload, (size_t)(p - payload), 5);

        memset(payload, 0, sizeof(payload));
        header[12] = 1;
        memset(item, 0, sizeof(item));
        recovery_test_le32(item, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(item + 4, 1);
        recovery_test_le32(item + 8, 7);
        recovery_test_le32(item + 16, freed);
        recovery_test_le32(item + 24, 1);
        p = recovery_test_op(payload, 1, XFS_LOG_START, NULL, 0);
        p = recovery_test_op(p, 1, 0, header, sizeof(header));
        p = recovery_test_op(p, 1, 0, item, 32);
        p = recovery_test_op(p, 1, XFS_LOG_COMMIT, NULL, 0);
        recovery_test_record_sized(log, 512, log_blocks * 8, 65536, lsn + 3, lsn, 0,
            payload, (size_t)(p - payload), 4);
}

static void
recovery_deep_retire_image(int lazy, unsigned leaves, int short_cnt, unsigned reserve)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;

        recovery_deep_alloc_image(lazy, short_cnt, 255, leaves, 0);
        recovery_test_be32(agf + 40, 127);
        recovery_test_be32(agf + 44, (126 + reserve) % 128);
        recovery_test_be32(agf + 48, reserve);
        for (unsigned i = 0; i < reserve; i++)
                recovery_test_be32(agfl + ((127 + i) % 128) * 4, 200000 + i);
        if (!lazy)
                recovery_test_be32(media + 148, xfs_be32(media + 148) + reserve);

        recovery_deep_retire_log(RECOVERY_LOG_FIRST, 12, leaves == RECOVERY_DEEP_LEAVES ? 16 : 25,
            2001);
}

static void
check_deep_leaf_retirement(const unsigned char *media, unsigned index, unsigned leaves,
    unsigned depth)
{
        const unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        const unsigned char *parent = depth == 2 ? root : media + (16 + 2 * index) * XFS_BLOCK_SIZE;
        unsigned agb = RECOVERY_DEEP_DATA + index * leaves;
        const unsigned char *left = media + agb * XFS_BLOCK_SIZE;
        const unsigned char *right = media + (agb + 2) * XFS_BLOCK_SIZE;
        uint64_t first = index == 0 ? (UINT64_C(2000) << 32 | 3) : (UINT64_C(2004) << 32 | 1);

        CHECK(xfs_be32(root + 4) == (depth == 2 ? (0x00010000 | (leaves - 1)) : 0x00020002));
        CHECK(xfs_be32(root + 8) == UINT32_MAX && xfs_be32(root + 12) == UINT32_MAX);
        if (depth == 2) {
                unsigned last_slot = leaves - 2;
                const unsigned char *last = media + (agb + leaves - 1) * XFS_BLOCK_SIZE;

                CHECK(xfs_be32(root + 2736 + last_slot * 4) == agb + leaves - 1);
                CHECK(xfs_be32(root + 2736 + (last_slot + 1) * 4) == 0);
                CHECK(xfs_be64(root + 16 + last_slot * 8) == xfs_be64(last + 16));
        } else {
                CHECK(xfs_be32(parent + 4) == 0x000100aa);
        }
        CHECK(xfs_be32(parent + 2736) == agb && xfs_be32(parent + 2740) == agb + 2);
        CHECK(xfs_be32(parent + 16) == (uint32_t)(first >> 32));
        CHECK(xfs_be32(root + 16) == (uint32_t)(first >> 32));
        CHECK(xfs_be64(left + 16) == first);
        CHECK(xfs_be16(left + 6) == (index == 0 ? 509u : 508u));
        CHECK(xfs_be32(left + 12) == agb + 2 && xfs_be32(right + 8) == agb);
}

static void
test_xfs_deep_retirement(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        size_t bytes = (RECOVERY_DEEP_BLOCKS + 2) * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned header_step[2] = { 0 };

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 8; n++) {
                int collapse = n >= 3 && n != 4;
                int short_cnt = n == 7;
                int lazy = n == 1 || n == 2 || n == 3 || n == 5;
                int retry = n == 2 || n == 5;
                unsigned reserve = n == 4 ? 127 : n == 6 ? 123 : 0;
                unsigned leaves = RECOVERY_DEEP_LEAVES + !collapse;
                unsigned old_free = leaves * 255;
                unsigned old_tree = 2 * leaves + (short_cnt ? 2 : 4);
                unsigned returned = collapse ? (short_cnt ? 4 : 6) : 2;
                unsigned depth = collapse ? 2 : 3;
                unsigned last_block = RECOVERY_DEEP_DATA + 2 * leaves - 1;
                const unsigned char *last_cnt = media + last_block * XFS_BLOCK_SIZE;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_deep_retire_image(lazy, leaves, short_cnt, reserve);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == (reserve == 0 ? 0 : ENOSPC));
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (reserve != 0) {
                        CHECK(memcmp(media, durable, bytes) == 0);
                        goto done;
                }
                if (error != 0)
                        goto done;
                CHECK(count == 27u - 2 * lazy - 2 * short_cnt);
                if (retry) {
                        CHECK(header_step[collapse] != 0);
                        recovery_disk.fail = header_step[collapse];
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (retry ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 48) == 0);
                if ((n == 1 || n == 3) && error == 0)
                        header_step[collapse] = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (retry)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == (collapse ? 59u : 75u));
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 16) == 1 && xfs_be32(agf + 20) == 2);
                        CHECK(xfs_be32(agf + 28) == depth && xfs_be32(agf + 32) == depth);
                        CHECK(xfs_be32(agf + 40) == 127 && xfs_be32(agf + 44) == returned - 2);
                        CHECK(xfs_be32(agf + 48) == returned && xfs_be32(agf + 60) == old_tree - returned);
                        CHECK(xfs_be32(agf + 52) == old_free + 1 && xfs_be32(agf + 56) == 3);
                        CHECK(xfs_be64(media + 144) == old_free + old_tree + 1);
                        CHECK(xfs_be32(agfl + 127 * 4) == 25);
                        unsigned cnt_leaf = RECOVERY_DEEP_DATA + leaves + 1;

                        if (collapse) {
                                CHECK(xfs_be32(agfl) == 16 && xfs_be32(agfl + 4) == 17);
                                CHECK(xfs_be32(agfl + 8) == cnt_leaf);
                                if (!short_cnt)
                                        CHECK(xfs_be32(agfl + 12) == 18 && xfs_be32(agfl + 16) == 19);
                                CHECK(media[17 * XFS_BLOCK_SIZE - 1] == 0);
                        } else {
                                CHECK(xfs_be32(agfl) == cnt_leaf);
                                CHECK(media[26 * XFS_BLOCK_SIZE - 1] == 0);
                        }
                        CHECK(xfs_be16(last_cnt + 6) == 256);
                        CHECK(xfs_be64(last_cnt + 16 + 255 * 8) == (UINT64_C(2000) << 32 | 3));
                        check_deep_leaf_retirement(media, 0, leaves, depth);
                        check_deep_leaf_retirement(media, 1, leaves, depth);
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

#define RECOVERY_BATCH_RETIRE_EXTENTS 509
#define RECOVERY_BATCH_RETIRE_LOG (RECOVERY_DEEP_BLOCKS + 2)
#define RECOVERY_BATCH_RETIRE_LOG_BLOCKS 20

static void
recovery_batch_retire_image(int lazy, unsigned leaves, unsigned reserve, unsigned stale)
{
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned char *log = media + RECOVERY_BATCH_RETIRE_LOG * XFS_BLOCK_SIZE;
        const uint64_t lsn = UINT64_C(1) << 32;
        const size_t bytes = 16 + RECOVERY_BATCH_RETIRE_EXTENTS * 12;
        unsigned char *efi = kmem_zalloc(bytes, KM_SLEEP);
        unsigned char *buffer = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        unsigned char format[24];
        int len = xfs_log_encode_full_buffer(format, sizeof(format), stale * 8, 8, XFS_BLFT_BTREE);
        const struct xfs_log_emit emit = {
                .uuid = media + 32, .lsn = lsn, .tail = lsn, .previous = UINT64_MAX,
                .ring_blocks = RECOVERY_BATCH_RETIRE_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC),
                .size = 65536, .alignment = 512
        };

        recovery_deep_alloc_image(lazy, 0, 255, leaves, 0);
        recovery_test_be32(media + 52, RECOVERY_BATCH_RETIRE_LOG);
        recovery_test_be32(media + 96, RECOVERY_BATCH_RETIRE_LOG_BLOCKS);
        recovery_test_be32(agf + 40, 127);
        recovery_test_be32(agf + 44, (126 + reserve) % 128);
        recovery_test_be32(agf + 48, reserve);
        for (unsigned i = 0; i < reserve; i++)
                recovery_test_be32(agfl + ((127 + i) % 128) * 4, 200000 + i);
        if (!lazy)
                recovery_test_be32(media + 148, xfs_be32(media + 148) + reserve);
        recovery_test_le32(efi, XFS_LI_EFI | (1u << 16));
        recovery_test_le32(efi + 4, RECOVERY_BATCH_RETIRE_EXTENTS);
        recovery_test_le32(efi + 8, 7);
        for (unsigned i = 0; i < RECOVERY_BATCH_RETIRE_EXTENTS; i++) {
                recovery_test_le32(efi + 16 + i * 12, 2001 + i * 2);
                recovery_test_le32(efi + 24 + i * 12, 1);
        }
        memcpy(buffer, media + stale * XFS_BLOCK_SIZE, XFS_BLOCK_SIZE);
        buffer[XFS_BLOCK_SIZE - 1] = 0x6e;
        CHECK(len > 0);
        if (len > 0) {
                const struct xfs_log_vector vectors[] = {
                        { format, (size_t)len }, { buffer, XFS_BLOCK_SIZE }, { efi, bytes }
                };

                CHECK(xfs_log_encode_checkpoint(log, RECOVERY_BATCH_RETIRE_LOG_BLOCKS * XFS_BLOCK_SIZE,
                    &emit, 1, vectors, 3) > 0);
        }
        kmem_free(buffer, XFS_BLOCK_SIZE);
        kmem_free(efi, bytes);
}

static void
check_batch_retired_index(const unsigned char *media, unsigned index, unsigned leaves)
{
        const unsigned first = RECOVERY_DEEP_DATA + index * leaves;
        const unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        const unsigned char *leaf = media + first * XFS_BLOCK_SIZE;
        const unsigned char *after = media + (first + 3) * XFS_BLOCK_SIZE;
        const unsigned char *last = media + (first + leaves - 1) * XFS_BLOCK_SIZE;
        const uint64_t joined = UINT64_C(2000) << 32 | (2 * RECOVERY_BATCH_RETIRE_EXTENTS + 1);

        CHECK(xfs_be32(root + 4) == (0x00010000 | (leaves - 2)));
        CHECK(xfs_be32(root + 8) == UINT32_MAX && xfs_be32(root + 12) == UINT32_MAX);
        CHECK(xfs_be32(root + 2736) == first && xfs_be32(root + 2740) == first + 3);
        CHECK(xfs_be32(root + 2736 + (leaves - 3) * 4) == first + leaves - 1);
        CHECK(xfs_be32(root + 16) == xfs_be32(leaf + 16));
        CHECK(xfs_be32(root + 24) == xfs_be32(after + 16));
        CHECK(xfs_be32(leaf + 12) == first + 3 && xfs_be32(after + 8) == first);
        CHECK(xfs_be16(leaf + 6) == (index == 0 ? 256 : 255));
        if (index == 0) {
                CHECK(xfs_be64(leaf + 16) == joined);
        } else {
                CHECK(xfs_be32(root + 20) == xfs_be32(leaf + 20));
                CHECK(xfs_be32(root + 28) == xfs_be32(after + 20));
                CHECK(xfs_be64(leaf + 16) == (UINT64_C(3020) << 32 | 1));
                CHECK(xfs_be16(last + 6) == 256);
                CHECK(xfs_be64(last + 16 + 255 * 8) == joined);
        }
}

static void
test_xfs_batch_leaf_retirement(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const size_t bytes = (RECOVERY_BATCH_RETIRE_LOG + RECOVERY_BATCH_RETIRE_LOG_BLOCKS) * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        const unsigned char *agf = media + XFS_LOG_BASIC;
        const unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        unsigned header_step = 0;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 4; n++) {
                int collapse_first = n == 0;
                int lazy = n == 1 || n == 2, retry = n == 2;
                unsigned leaves = RECOVERY_DEEP_LEAVES + !collapse_first;
                unsigned old_free = leaves * 255, old_tree = 2 * leaves + 4;
                unsigned reserve = n == 3 ? 121 : 0;
                unsigned stale = collapse_first ? RECOVERY_DEEP_DATA + 2 : 16;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_batch_retire_image(lazy, leaves, reserve, stale);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == (reserve != 0 ? ENOSPC : 0));
                CHECK(recovery_disk.step == 0);
                if (reserve != 0) {
                        CHECK(memcmp(media, durable, bytes) == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        goto done;
                }
                if (error != 0)
                        goto done;
                CHECK(count == (lazy ? 27u : 29u));
                if (retry) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (retry ? EIO : 0));
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 28) == 3);
                CHECK(xfs_be32(durable + XFS_LOG_BASIC + 32) == 3);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_end(r);
                r = NULL;
                xfs_recovery_free_extent_plan(plan);
                plan = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                if (retry)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free, &plan, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == 59);
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be32(agf + 16) == 1 && xfs_be32(agf + 20) == 2);
                        CHECK(xfs_be32(agf + 28) == 2 && xfs_be32(agf + 32) == 2);
                        CHECK(xfs_be32(agf + 40) == 127 && xfs_be32(agf + 44) == 6);
                        CHECK(xfs_be32(agf + 48) == 8 && xfs_be32(agf + 60) == old_tree - 8);
                        CHECK(xfs_be32(agf + 52) == old_free + RECOVERY_BATCH_RETIRE_EXTENTS);
                        CHECK(xfs_be32(agf + 56) == 2 * RECOVERY_BATCH_RETIRE_EXTENTS + 1);
                        CHECK(xfs_be64(media + 144) == old_free + old_tree + RECOVERY_BATCH_RETIRE_EXTENTS);
                        CHECK(media[(stale + 1) * XFS_BLOCK_SIZE - 1] == 0);
                        for (unsigned i = 0; i < 2; i++) {
                                unsigned first_leaf = RECOVERY_DEEP_DATA + i * leaves + 1;
                                unsigned first_parent = 16 + 2 * i;
                                unsigned second_leaf = collapse_first ? 3 : 1;
                                unsigned parent_slot = collapse_first ? 1 : 2;
                                unsigned slot = 127 + 4 * i;

                                CHECK(xfs_be32(agfl + (slot % 128) * 4) == first_leaf);
                                CHECK(xfs_be32(agfl + ((slot + second_leaf) % 128) * 4) == first_leaf + 1);
                                CHECK(xfs_be32(agfl + ((slot + parent_slot) % 128) * 4) == first_parent);
                                CHECK(xfs_be32(agfl + ((slot + parent_slot + 1) % 128) * 4) == first_parent + 1);
                                check_batch_retired_index(media, i, leaves);
                        }
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_parent_retire_image(int lazy, int merge_last, unsigned reserve)
{
        const unsigned children = RECOVERY_PARENT_LEAVES / 3;
        unsigned char *media = recovery_disk.large;
        unsigned char *agf = media + XFS_LOG_BASIC;
        unsigned char *agfl = media + 3 * XFS_LOG_BASIC;

        recovery_deep_alloc_image(lazy, 0, 255, RECOVERY_PARENT_LEAVES, 0);
        for (unsigned index = 0; index < 2; index++) {
                unsigned first = 16 + 2 * index, middle = 20 + index;
                unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
                unsigned char *left = media + first * XFS_BLOCK_SIZE;
                unsigned char *node = media + middle * XFS_BLOCK_SIZE;
                unsigned char *right = media + (first + 1) * XFS_BLOCK_SIZE;

                memcpy(node, left, 16);
                memcpy(node + 16, left + 16 + children * 8, children * 8);
                memcpy(node + 2736, left + 2736 + children * 4, children * 4);
                memset(left + 16 + children * 8, 0, children * 8);
                memset(left + 2736 + children * 4, 0, children * 4);
                recovery_test_be32(left + 4, (1u << 16) | children);
                recovery_test_be32(left + 12, middle);
                recovery_test_be32(node + 4, (1u << 16) | children);
                recovery_test_be32(node + 8, first);
                recovery_test_be32(node + 12, first + 1);
                recovery_test_be32(right + 8, middle);
                recovery_test_be32(root + 4, (2u << 16) | 3);
                memcpy(root + 32, root + 24, 8);
                memcpy(root + 24, node + 16, 8);
                recovery_test_be32(root + 2740, middle);
                recovery_test_be32(root + 2744, first + 1);
        }
        recovery_test_be32(agf + 40, 127);
        recovery_test_be32(agf + 44, (126 + reserve) % 128);
        recovery_test_be32(agf + 48, reserve);
        recovery_test_be32(agf + 60, xfs_be32(agf + 60) + 2);
        for (unsigned i = 0; i < reserve; i++)
                recovery_test_be32(agfl + ((127 + i) % 128) * 4, 1500 + i);
        if (!lazy)
                recovery_test_be32(media + 148, xfs_be32(media + 148) + 2 + reserve);
        recovery_test_be32(media + 52, RECOVERY_PARENT_LOG);
        recovery_test_be32(media + 96, RECOVERY_PARENT_LOG_BLOCKS);
        unsigned freed = merge_last ? recovery_deep_start(2 * children, 0, 255,
            RECOVERY_PARENT_LEAVES) + 1 : 2001;

        recovery_deep_retire_log(RECOVERY_PARENT_LOG, RECOVERY_PARENT_LOG_BLOCKS,
            merge_last ? 17 : 20, freed);
}

static void
check_parent_retirement(const unsigned char *media, unsigned index, int merge_last)
{
        unsigned first = 16 + 2 * index, middle = 20 + index;
        unsigned kept = merge_last ? middle : first;
        unsigned peer = merge_last ? first : first + 1;
        unsigned leaf_base = RECOVERY_DEEP_DATA + index * RECOVERY_PARENT_LEAVES;
        unsigned retired = leaf_base + (merge_last ? 340 : 1);
        const unsigned char *root = media + (index + 1) * XFS_BLOCK_SIZE;
        const unsigned char *parent = media + kept * XFS_BLOCK_SIZE;
        const unsigned char *neighbor = media + peer * XFS_BLOCK_SIZE;
        const unsigned char *before = media + (retired - 1) * XFS_BLOCK_SIZE;
        const unsigned char *after = media + (retired + 1) * XFS_BLOCK_SIZE;

        CHECK(xfs_be32(root + 4) == 0x00020002);
        CHECK(xfs_be32(root + 2736) == first);
        CHECK(xfs_be32(root + 2740) == (merge_last ? kept : peer));
        CHECK(xfs_be32(root + 2744) == 0);
        CHECK(xfs_be32(parent + 4) == 0x00010153);
        CHECK(xfs_be32(neighbor + 4) == 0x000100aa);
        CHECK(xfs_be32(parent + 8) == (merge_last ? peer : UINT32_MAX));
        CHECK(xfs_be32(parent + 12) == (merge_last ? UINT32_MAX : peer));
        CHECK(xfs_be32(neighbor + (merge_last ? 12 : 8)) == kept);
        CHECK(xfs_be64(root + (merge_last ? 24 : 16)) == xfs_be64(parent + 16));
        unsigned slot = merge_last ? 170 : 1;

        CHECK(xfs_be32(parent + 2736 + slot * 4) == retired + 1);
        CHECK(xfs_be64(parent + 16 + slot * 8) == xfs_be64(after + 16));
        CHECK(xfs_be32(before + 12) == retired + 1 && xfs_be32(after + 8) == retired - 1);
        CHECK(xfs_be16(before + 6) == (index == 0 ? 509 : 508));
}

static void
test_xfs_deep_parent_retirement(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        size_t bytes = (RECOVERY_PARENT_LOG + RECOVERY_PARENT_LOG_BLOCKS) * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        const unsigned char *agf = media + XFS_LOG_BASIC;
        const unsigned char *agfl = media + 3 * XFS_LOG_BASIC;
        const unsigned old_free = RECOVERY_PARENT_LEAVES * 255;
        const unsigned old_tree = 2 * RECOVERY_PARENT_LEAVES + 6;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        xm->dev->bd_nsectors = (uint64_t)RECOVERY_DEEP_VOLUME * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 3; n++) {
                int merge_last = n == 1, lazy = n == 1;
                unsigned reserve = n == 2 ? 125 : 0;
                unsigned retired = RECOVERY_DEEP_DATA + (merge_last ? 340 : 1);
                unsigned parent = merge_last ? 17 : 20;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *plan = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_parent_retire_image(lazy, merge_last, reserve);
                memcpy(durable, media, bytes);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                CHECK(error == (reserve == 0 ? 0 : ENOSPC));
                CHECK(recovery_disk.step == 0);
                if (reserve != 0) {
                        CHECK(memcmp(media, durable, bytes) == 0);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                        goto done;
                }
                if (error != 0)
                        goto done;
                CHECK(xfs_recovery_publish_checkpoint(r, vectors, count) == 0);
                xfs_recovery_end(r);
                r = NULL;
                memcpy(media, durable, bytes);
                recovery_disk.step = 0;
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo == NULL)
                        goto done;
                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                CHECK(xfs_recovery_write(r, writes, count) == 0);
                CHECK(xfs_clean_log(xm) == 0);
                CHECK(xfs_be32(agf + 28) == 3 && xfs_be32(agf + 32) == 3);
                CHECK(xfs_be32(agf + 40) == 127 && xfs_be32(agf + 44) == 2);
                CHECK(xfs_be32(agf + 48) == 4 && xfs_be32(agf + 60) == old_tree - 4);
                CHECK(xfs_be32(agf + 52) == old_free + 1 && xfs_be32(agf + 56) == 3);
                CHECK(xfs_be64(media + 144) == old_free + old_tree + 1);
                CHECK(xfs_be32(agfl + 127 * 4) == retired);
                CHECK(xfs_be32(agfl) == parent);
                CHECK(xfs_be32(agfl + 4) == retired + RECOVERY_PARENT_LEAVES);
                CHECK(xfs_be32(agfl + 8) == (merge_last ? 19u : 21u));
                CHECK(media[(parent + 1) * XFS_BLOCK_SIZE - 1] == 0);
                check_parent_retirement(media, 0, merge_last);
                check_parent_retirement(media, 1, merge_last);
done:
                if (redo != NULL)
                        xfs_recovery_free_buffers(redo);
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(plan);
        }
        xm->dev->bd_nsectors = sectors;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

static void
recovery_cross_group_image(int lazy, unsigned log_blocks, const char *records)
{
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *ag1 = media + RECOVERY_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *agf = ag1 + XFS_LOG_BASIC;

        recovery_root_free_image(records);
        recovery_test_lazy_image();
        if (!lazy) {
                media[100] &= ~(XFS_V4_MOREBITS >> 8);
                recovery_test_be32(media + 204, 0);
                recovery_test_be32(media + 132, 96);
                recovery_test_be32(media + 140, 3);
                recovery_test_be32(media + 148, 9);
        }
        recovery_test_be32(media + 96, log_blocks);
        recovery_test_be32(media + XFS_LOG_BASIC + 52, 3);
        recovery_test_be32(media + 3 * XFS_LOG_BASIC, 12);
        recovery_test_be32(agf + 16, 1);
        recovery_test_be32(agf + 20, 2);
        recovery_test_be32(agf + 28, 1);
        recovery_test_be32(agf + 32, 1);
        recovery_test_be32(agf + 52, 4);
        recovery_test_be32(agf + 60, 0);
        recovery_test_be32(ag1 + 2 * XFS_LOG_BASIC + 20, 3);
        recovery_test_be32(ag1 + 3 * XFS_LOG_BASIC, 10);
        for (unsigned block = 1; block <= 2; block++) {
                unsigned char *leaf = media + block * XFS_BLOCK_SIZE;
                unsigned char *other = ag1 + block * XFS_BLOCK_SIZE;

                recovery_test_be32(leaf + 4, 2);
                memmove(leaf + 16, leaf + 24, 16);
                memset(leaf + 32, 0, 8);
                memcpy(other, leaf, XFS_BLOCK_SIZE);
                recovery_test_be32(other + 16, 5);
                recovery_test_be32(other + 20, 2);
                recovery_test_be32(other + 24, 8);
        }
}

static void
test_xfs_cross_group_free(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *ag1 = media + RECOVERY_BLOCKS * XFS_BLOCK_SIZE;
        unsigned header_step = 0;

        xm->dev->bd_nsectors = RECOVERY_MULTI_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned n = 0; n < 7; n++) {
                int lazy = n == 1 || n == 2;
                int expected = n == 3 || n == 6 ? EIO : 0;
                struct xfs_recovery *r = NULL;
                struct xfs_replay_free *extent = NULL;
                struct xfs_replay_buffers *redo = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;

                recovery_cross_group_image(lazy, n == 5 ? 5 : 6, n == 6 ? "yz" : "yt");
                if (n == 3)
                        recovery_test_be32(ag1 + 2 * XFS_BLOCK_SIZE + 16, 7);
                if (n == 4 || n == 6) {
                        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;

                        for (unsigned i = 0; i < 2; i++)
                                recovery_test_be32(log + i * 2 * XFS_LOG_BASIC + 320, 16384);
                }
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                int error = xfs_recovery_prepare_free(r, &extent, &vectors, &count);

                CHECK(error == expected);
                CHECK(recovery_disk.step == 0);
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (n == 4 && error == 0) {
                        /*
                         * A 16 KiB record holds one group's buffers: intent 9 (one
                         * group) completes first, and intent 7 (two groups) waits.
                         */
                        struct xfs_log_extent_item efd;

                        CHECK(r->free_remaining == 1 && count == 9);
                        CHECK(xfs_log_extent_decode(vectors[count - 1].bytes,
                            vectors[count - 1].length, &efd) == 0);
                        CHECK(efd.id == UINT64_C(0x1234567800000009) && efd.count == 1);
                        CHECK(xfs_recovery_publish_checkpoint(r, vectors, count) == 0);
                        xfs_recovery_free_extent_plan(extent);
                        extent = NULL;
                        xfs_recovery_end(r);
                        r = NULL;
                        memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                        recovery_disk.step = 0;
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                goto done;
                        /* Intent 7 alone still needs two groups, so it never fits. */
                        CHECK(xfs_recovery_prepare_free(r, &extent, &vectors, &count) == ENOSPC);
                        CHECK(recovery_disk.step == 0 && r->free_remaining == 0);
                        CHECK(memcmp(media, recovery_disk.durable, sizeof(recovery_disk.durable)) == 0);
                        goto done;
                }
                if (error != 0 || expected != 0)
                        goto done;
                CHECK(count == (lazy ? 14u : 16u));
                if (count >= (lazy ? 14u : 16u)) {
                        size_t first = lazy ? 0 : 2;

                        CHECK(xfs_le64(vectors[first].bytes + 8) == 1);
                        CHECK(xfs_le64(vectors[first + 6].bytes + 8) ==
                            RECOVERY_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC) + 1);
                        unsigned cross = 0;

                        for (size_t i = first + 12; i < count; i++) {
                                struct xfs_log_extent_item efd;

                                error = xfs_log_extent_decode(vectors[i].bytes,
                                    vectors[i].length, &efd);
                                CHECK(error == 0);
                                if (error == 0 && efd.count == 2) {
                                        CHECK(efd.id == UINT64_C(0x1234567800000007));
                                        CHECK(xfs_le64(efd.extents) == RECOVERY_BLOCKS + 4);
                                        CHECK(xfs_le64(efd.extents + efd.stride) == RECOVERY_HOME);
                                        cross++;
                                }
                        }
                        CHECK(cross == 1);
                }
                if (n == 2) {
                        CHECK(header_step != 0);
                        recovery_disk.fail = header_step;
                }
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
                CHECK(error == (n == 2 ? EIO : n == 5 ? ENOSPC : 0));
                if (n == 5) {
                        CHECK(recovery_disk.step == 0);
                        goto done;
                }
                CHECK(xfs_be32(recovery_disk.durable + XFS_LOG_BASIC + 52) == 3);
                CHECK(xfs_be32(recovery_disk.durable + (ag1 - media) + XFS_LOG_BASIC + 52) == 4);
                if (n == 1 && error == 0)
                        header_step = recovery_disk.step - 1;
                xfs_recovery_free_extent_plan(extent);
                extent = NULL;
                xfs_recovery_end(r);
                r = NULL;
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                if (n == 2)
                        CHECK(xfs_recovery_resume_checkpoint(xm, rebuild_root_free,
                            &extent, &r) == 0);
                else
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        goto done;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        CHECK(xfs_be64(media + 144) == 12);
                        CHECK(xfs_be64(media + 128) == 96);
                        CHECK(xfs_be64(media + 136) == 3);
                        CHECK(xfs_be32(media + XFS_LOG_BASIC + 52) == 5);
                        CHECK(xfs_be32(ag1 + XFS_LOG_BASIC + 52) == 5);
                        CHECK(xfs_be32(media + XFS_LOG_BASIC + 56) == 3);
                        CHECK(xfs_be32(ag1 + XFS_LOG_BASIC + 56) == 3);
                        CHECK(xfs_be64(media + XFS_BLOCK_SIZE + 16) == (UINT64_C(10) << 32 | 2));
                        CHECK(xfs_be64(media + XFS_BLOCK_SIZE + 24) == (UINT64_C(13) << 32 | 3));
                        CHECK(xfs_be64(ag1 + XFS_BLOCK_SIZE + 16) == (UINT64_C(4) << 32 | 3));
                        CHECK(xfs_be64(ag1 + 2 * XFS_BLOCK_SIZE + 16) == (UINT64_C(8) << 32 | 2));
                        xfs_recovery_free_buffers(redo);
                }
done:
                if (r != NULL)
                        xfs_recovery_end(r);
                xfs_recovery_free_extent_plan(extent);
                recovery_disk.fail = 0;
        }
        xm->dev->bd_nsectors = sectors;
}

static void
test_xfs_lazy_counts(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *agf = media + RECOVERY_BLOCKS * XFS_BLOCK_SIZE + XFS_LOG_BASIC;

        xm->dev->bd_nsectors = RECOVERY_MULTI_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        for (unsigned scenario = 0; scenario < 3; scenario++) {
                struct xfs_recovery *r = NULL;
                struct xfs_replay_buffers *redo = NULL;
                unsigned visits = 0;

                recovery_root_free_image(scenario == 2 ? "ad" : "afn");
                recovery_test_lazy_image();
                if (scenario == 2)
                        recovery_test_be32(agf + 60, RECOVERY_LAST_AG);
                memcpy(recovery_disk.durable, media, sizeof(recovery_disk.durable));
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_walk(r, recovery_count_checkpoint, &visits) == 0);
                CHECK(visits == (scenario == 2 ? 2u : 3u));
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                int error = xfs_recovery_stage_buffers(r, &redo);

                CHECK(error == (scenario == 2 ? EIO : 0));
                CHECK(recovery_disk.step == 0);
                if (redo != NULL) {
                        size_t count;
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == 4);
                        CHECK(writes[0].sector == 0);
                        if (scenario == 1)
                                recovery_disk.fail = (unsigned)count + 3;
                        CHECK(xfs_recovery_write(r, writes, count) ==
                            (scenario == 1 ? EIO : 0));
                        CHECK((xfs_clean_log(xm) == 0) == (scenario == 0));
                        CHECK(xfs_be64(recovery_disk.durable + 128) == 96);
                        CHECK(xfs_be64(recovery_disk.durable + 136) == 7);
                        CHECK(xfs_be64(recovery_disk.durable + 144) == 11);
                        xfs_recovery_free_buffers(redo);
                }
                xfs_recovery_end(r);
                if (scenario != 1)
                        continue;

                /* The home counters reached disk, but the clean record did not. */
                memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_clean_log(xm) != 0);
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_stage_buffers(r, &redo) == 0);
                if (redo != NULL) {
                        size_t count;
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(redo, &count);

                        CHECK(count == 3);
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        xfs_recovery_free_buffers(redo);
                }
                xfs_recovery_end(r);
        }
        xm->dev->bd_nsectors = sectors;
}

static int
recovery_visit_generated(void *arg, uint32_t tid, const struct xfs_log_region *region)
{
        unsigned *visits = arg;

        (*visits)++;
        if (region == NULL || region->length < 4)
                return EIO;
        if (*visits == 1)
                return tid == 1 && xfs_le16(region->bytes) == XFS_LI_EFI ? 0 : EIO;
        return *visits == 2 && tid == 2 && xfs_le16(region->bytes) == XFS_LI_BUF ? 0 : EIO;
}

static int
recovery_rebuild_generated(struct xfs_recovery *r, void *arg,
    const struct xfs_log_vector **vectors, size_t *count)
{
        unsigned visits = 0;
        int error = xfs_recovery_walk(r, recovery_visit_generated, &visits);

        if (error != 0)
                return error;
        CHECK(visits == 1);
        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
        CHECK(xfs_recovery_publish_checkpoint(r, arg, 3) == EINVAL);
        *vectors = arg;
        *count = 3;
        return 0;
}

static void
test_xfs_generated_checkpoint(struct xfs_mount *xm)
{
        unsigned char *media = recovery_disk.volatile_data;
        const unsigned log_base = RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        const uint64_t cycle = UINT64_C(1) << 32;
        const unsigned slots = RECOVERY_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        unsigned char *record = kmem_alloc(2 * XFS_BLOCK_SIZE, KM_SLEEP);
        unsigned char *clean = record + XFS_BLOCK_SIZE;
        unsigned char home[XFS_LOG_BASIC], format[24], efd[32], extent[12] = { 0 };
        const struct xfs_log_extent_item intent = {
                .id = UINT64_C(0x1234567800000007), .count = 1, .stride = 12,
                .extents = extent
        };
        struct xfs_log_vector vectors[] = {
                { format, sizeof(format) }, { home, sizeof(home) }, { efd, sizeof(efd) }
        };
        struct xfs_log_recovery_records encoded;
        struct xfs_recovery *r;
        struct xfs_replay_buffers *plan;
        int error;

        /* TID 1 is live at the head, so the generated checkpoint must use 2. */
        recovery_test_intent_image("iu", 0, 0, 0);
        recovery_test_le32(extent, RECOVERY_HOME);
        recovery_test_le32(extent + 8, 1);
        memcpy(home, media + 2 * XFS_LOG_BASIC, sizeof(home));
        recovery_test_be32(home + 32, UINT32_MAX);
        CHECK(xfs_log_encode_full_buffer(format, sizeof(format), 2, 1,
            XFS_BLFT_AGI) == (int)sizeof(format));
        CHECK(xfs_log_encode_efd(efd, sizeof(efd), &intent) == (int)sizeof(efd));
        /* Fail each protocol step, then test reopening and publication across wrap. */
        for (unsigned scenario = 0; scenario <= 8; scenario++) {
                unsigned fail = scenario <= 5 ? scenario : scenario == 8 ? 3 : 0;
                int wraps = scenario >= 7;
                unsigned start = wraps ? slots - 6 : 0;
                unsigned head = start + 4;
                unsigned visits = 0;
                uint64_t order[] = {
                        UINT64_MAX, log_base + (head + 1) * XFS_LOG_BASIC,
                        UINT64_MAX, log_base + head * XFS_LOG_BASIC, UINT64_MAX, 0
                };
                unsigned steps = 5;
                const struct xfs_log_emit emit = {
                        .uuid = media + 32, .lsn = cycle | head, .tail = cycle | start,
                        .previous = cycle | (start + 2), .ring_blocks = slots,
                        .size = 32768, .alignment = 512
                };

                if (wraps) {
                        order[2] = log_base;
                        order[3] = UINT64_MAX;
                        order[4] = log_base + head * XFS_LOG_BASIC;
                        order[5] = UINT64_MAX;
                        steps = 6;
                }
                recovery_test_intent_image("iu", start, 0, 0);
                error = xfs_log_encode_recovery(record, XFS_BLOCK_SIZE, clean,
                    XFS_BLOCK_SIZE, &emit, 2, vectors, 3, &encoded);
                CHECK(error == 0);
                if (error != 0)
                        continue;
                recovery_disk.fail = fail;
                CHECK(xfs_recovery_begin(xm, &r) == 0);
                if (r == NULL)
                        continue;
                CHECK(xfs_recovery_publish_checkpoint(r, vectors, 3) == EINVAL);
                CHECK(xfs_recovery_walk(r, recovery_visit_generated, &visits) == 0);
                CHECK(visits == 1);
                CHECK(xfs_recovery_publish_checkpoint(r, NULL, 0) == EINVAL);
                CHECK(recovery_disk.step == 0);

                CHECK(xfs_recovery_publish_checkpoint(r, vectors, 3) == (fail ? EIO : 0));
                CHECK(recovery_disk.step == (fail ? fail : steps));
                CHECK(memcmp(order, recovery_disk.steps,
                    (fail ? fail : steps) * sizeof(order[0])) == 0);
                CHECK(xfs_be32(recovery_disk.durable + 2 * XFS_LOG_BASIC + 32) == 0);
                CHECK(xfs_clean_log(xm) != 0);
                if (fail != 0) {
                        CHECK(xfs_recovery_write(r, NULL, 0) == EALREADY);
                        xfs_recovery_end(r);
                        if (scenario == 8) {
                                /* The first half of the wrapped body reached media. */
                                memcpy(recovery_disk.durable + order[1], media + order[1],
                                    XFS_LOG_BASIC);
                        }
                        memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                        recovery_disk.fail = recovery_disk.step = 0;
                        if (fail < 4 && scenario != 8) {
                                CHECK(xfs_recovery_resume_checkpoint(xm,
                                    recovery_rebuild_generated, vectors, &r) == EALREADY);
                                CHECK(r == NULL && recovery_disk.step == 0);
                                CHECK(xfs_recovery_begin(xm, &r) == 0);
                                if (r != NULL) {
                                        CHECK(xfs_recovery_stage_buffers(r, &plan) == EOPNOTSUPP);
                                        CHECK(plan == NULL);
                                        xfs_recovery_end(r);
                                }
                                continue;
                        }
                        CHECK(xfs_recovery_begin(xm, &r) == EIO && r == NULL);

                        /* An altered body or different reconstruction must not publish. */
                        media[order[1] + 20] ^= 1;
                        CHECK(xfs_recovery_resume_checkpoint(xm,
                            recovery_rebuild_generated, vectors, &r) == EIO);
                        CHECK(r == NULL && recovery_disk.step == 0);
                        media[order[1] + 20] ^= 1;
                        home[32] ^= 1;
                        CHECK(xfs_recovery_resume_checkpoint(xm,
                            recovery_rebuild_generated, vectors, &r) == EIO);
                        CHECK(r == NULL && recovery_disk.step == 0);
                        home[32] ^= 1;

                        CHECK(xfs_recovery_resume_checkpoint(xm,
                            recovery_rebuild_generated, vectors, &r) == 0);
                        if (r == NULL)
                                continue;
                        CHECK(recovery_disk.step == steps);
                        CHECK(memcmp(order, recovery_disk.steps,
                            steps * sizeof(order[0])) == 0);
                        CHECK(xfs_be32(recovery_disk.durable + 2 * XFS_LOG_BASIC + 32) == 0);
                }
                for (unsigned n = 0; n < encoded.checkpoint_blocks; n++) {
                        unsigned offset = (head + n) % slots * XFS_LOG_BASIC;

                        CHECK(memcmp(recovery_disk.durable + log_base + offset,
                            record + n * XFS_LOG_BASIC, XFS_LOG_BASIC) == 0);
                }
                CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                if (scenario == 6) {
                        xfs_recovery_end(r);
                        memcpy(media, recovery_disk.durable, sizeof(recovery_disk.durable));
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                } else {
                        visits = 0;
                        CHECK(xfs_recovery_walk(r, recovery_visit_generated, &visits) == 0);
                        CHECK(visits == 2);
                        CHECK(xfs_recovery_publish_checkpoint(r, vectors, 3) == EINVAL);
                        CHECK(xfs_recovery_write(r, NULL, 0) == EINVAL);
                }
                CHECK(xfs_recovery_stage_buffers(r, &plan) == 0);
                if (plan != NULL) {
                        size_t count;
                        const struct xfs_recovery_write *writes =
                            xfs_recovery_buffer_writes(plan, &count);

                        CHECK(count == 1 && writes[0].sector == 2);
                        CHECK(xfs_recovery_write(r, writes, count) == 0);
                        CHECK(xfs_be32(recovery_disk.durable + 2 * XFS_LOG_BASIC + 32)
                            == UINT32_MAX);
                        CHECK(memcmp(recovery_disk.durable + log_base +
                            (uint32_t)encoded.clean_lsn * XFS_LOG_BASIC, clean,
                            encoded.clean_blocks * XFS_LOG_BASIC) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        xfs_recovery_free_buffers(plan);
                }
                xfs_recovery_end(r);
        }
        kmem_free(record, 2 * XFS_BLOCK_SIZE);
}

/*
 * Which step of the truncate sequence the image shows, or -1 if it is not
 * consistent: 0 untouched, 1 the shrink's size, 2 and 3 after each free,
 * 4 the grow. Free extents, the free list and the tree blocks must
 * account for exactly the blocks the inode gave up, in both trees, the AGF
 * and the superblock.
 */
static int
truncate_test_state(unsigned ss, const unsigned char *media, uint64_t fdblocks)
{
        const unsigned char *inode = media + 194 * 256, *agf = media + ss;
        const unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
        const unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;
        const unsigned char *data = media + 45 * XFS_BLOCK_SIZE;
        const uint64_t size = xfs_be64(inode + 56), nblocks = xfs_be64(inode + 64);
        const unsigned nextents = xfs_be32(inode + 76), records = xfs_be16(bno + 6);
        uint64_t freed = 0, mapped = 0, longest = 0, spare;
        struct xfs_extent ex[2];
        int state;

        if (nextents < 1 || nextents > 2 || xfs_be16(cnt + 6) != records)
                return -1;
        for (unsigned i = 0; i < nextents; i++) {
                xfs_decode_extent(inode + XFS_INODE_CORE + 16 * i, &ex[i]);
                mapped += ex[i].count;
        }
        if (mapped != nblocks || ex[0].start != 0 || ex[0].disk != 45)
                return -1;
        for (unsigned i = 0; i < records; i++) {
                uint32_t start = xfs_be32(bno + 16 + 8 * i);
                uint32_t length = xfs_be32(bno + 20 + 8 * i);
                int found = 0;

                for (unsigned j = 0; j < records; j++)
                        found |= xfs_be32(cnt + 16 + 8 * j) == start &&
                            xfs_be32(cnt + 20 + 8 * j) == length;
                if (!found || (i != 0 && start <= xfs_be32(bno + 8 + 8 * i) +
                    xfs_be32(bno + 12 + 8 * i)))
                        return -1;
                freed += length;
                if (length > longest)
                        longest = length;
        }
        spare = (uint64_t)xfs_be32(agf + 48) + xfs_be32(agf + 60);
        if (freed + spare + nblocks != 10 || xfs_be32(agf + 52) != freed ||
            xfs_be32(agf + 56) != longest ||
            xfs_be64(media + 144) != fdblocks + freed + spare - 5)
                return -1;
        if (size == 5 * XFS_BLOCK_SIZE - 100)
                state = 0;
        else if (size == 10 && nextents == 2)
                state = 1;
        else if (size == 10 && ex[0].count == 2)
                state = 2;
        else if (size == 10)
                state = 3;
        else if (size == 10000)
                state = 4;
        else
                return -1;
        if (state <= 1 && (nextents != 2 || ex[0].count != 2 || ex[1].start != 2 ||
            ex[1].disk != 53 || ex[1].count != 3))
                return -1;
        if (state >= 2 && nextents != 1)
                return -1;
        if (state == 4) {
                if (ex[0].count != 1 || data[9] != 0xaa)
                        return -1;
                for (unsigned i = 10; i < XFS_BLOCK_SIZE; i++)
                        if (data[i] != 0)
                                return -1;
        }
        return state;
}

/*
 * Truncate through the live journal: a shrink that frees a whole extent
 * and part of another, then a grow that zeroes the old last block's tail.
 * A crash at every write leaves, after recovery, one of the steps in
 * order, with free space that matches.
 */
static void
test_xfs_live_truncate(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = RECOVERY_MIXED_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *inode = base + 194 * 256;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                unsigned ss = sizes[i], total = 0;
                int last = 0;
                uint64_t fdblocks;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
                media[101] |= XFS_V4_ALIGN;
                memcpy(durable, media, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_recover(xm) == 0);
                memcpy(base, media, bytes);
                recovery_test_be64(inode + 56, 5 * XFS_BLOCK_SIZE - 100);
                recovery_test_be64(inode + 64, 5);
                recovery_test_be32(inode + 76, 2);
                recovery_test_extent_record(inode + XFS_INODE_CORE, 0, 45, 2, 0);
                recovery_test_extent_record(inode + XFS_INODE_CORE + 16, 2, 53, 3, 0);
                memset(base + 45 * XFS_BLOCK_SIZE, 0xaa, XFS_BLOCK_SIZE);
                fdblocks = xfs_be64(base + 144);
                CHECK(truncate_test_state(ss, base, fdblocks) == 0);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        static const off_t steps[] = { 10, 10000 };
                        struct xfs_inode *ip = NULL;
                        struct vattr va;
                        int error = 0, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        CHECK(xfs_read_inode(xm, 194, &ip) == 0);
                        if (ip == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        for (unsigned s = 0; s < 2 && error == 0; s++) {
                                memset(&va, 0, sizeof(va));
                                va.va_mask = AT_SIZE;
                                va.va_size = steps[s];
                                error = xfs_setattr_inode(ip, &va);
                                if (error == 0)
                                        CHECK(ip->attr.va_size == steps[s]);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        if (fail == 0) {
                                CHECK(error == 0);
                                CHECK(ip->nextents == 1 && ip->attr.va_nblocks == 8);
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(truncate_test_state(ss, media, fdblocks) == 4);
                                CHECK(xfs_be16(media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE +
                                    6) == 2);
                                xfs_free_inode(ip);
                                continue;
                        }
                        xfs_free_inode(ip);
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = truncate_test_state(ss, media, fdblocks);
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == 4);
                CHECK(total >= 20);
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * Free-space B+tree checks for the live allocator. The fixture is the
 * recovered mixed image grown to one AG of ALLOC_TEST_BLOCKS blocks, with
 * both trees rebuilt from a list of free extents.
 */
#define ALLOC_TEST_BLOCKS 1280
#define ALLOC_TEST_RECORDS 1024
#define ALLOC_TEST_TREE 64
#define ALLOC_TEST_NULL 0xffffffffu

struct alloc_test_walk {
        const unsigned char *media;
        int cnt;
        struct xfs_alloc_rec *recs;
        unsigned nrecs, blocks, levels;
        uint32_t tree[ALLOC_TEST_TREE];
        uint32_t last[8];
        int bad;
};

static int
alloc_test_before(int cnt, struct xfs_alloc_rec a, struct xfs_alloc_rec b)
{
        if (cnt && a.count != b.count)
                return a.count < b.count;
        return a.start < b.start;
}

static void
alloc_test_visit(struct alloc_test_walk *w, uint32_t agb, unsigned level, int root,
    const unsigned char *key)
{
        const unsigned char *b;
        unsigned n, max;

        if (w->bad || agb == 0 || agb >= ALLOC_TEST_BLOCKS || w->blocks == ALLOC_TEST_TREE) {
                w->bad = 1;
                return;
        }
        b = w->media + (size_t)agb * XFS_BLOCK_SIZE;
        w->tree[w->blocks++] = agb;
        n = xfs_be16(b + 6);
        max = level == 0 ? 510 : 340;
        if (memcmp(b, w->cnt ? "ABTC" : "ABTB", 4) != 0 || xfs_be16(b + 4) != level ||
            n > max || (!root && n < max / 2) || (root && level != 0 && n < 2) ||
            xfs_be32(b + 8) != w->last[level] ||
            (key != NULL && (n == 0 || memcmp(key, b + 16, 8) != 0))) {
                w->bad = 1;
                return;
        }
        if (w->last[level] != ALLOC_TEST_NULL && xfs_be32(w->media +
            (size_t)w->last[level] * XFS_BLOCK_SIZE + 12) != agb) {
                w->bad = 1;
                return;
        }
        w->last[level] = agb;
        for (unsigned i = 0; i < n && !w->bad; i++) {
                if (level != 0) {
                        alloc_test_visit(w, xfs_be32(b + 16 + 340 * 8 + 4 * i), level - 1, 0,
                            b + 16 + 8 * i);
                        continue;
                }
                struct xfs_alloc_rec r = { xfs_be32(b + 16 + 8 * i), xfs_be32(b + 20 + 8 * i) };

                if (r.count == 0 || r.start >= ALLOC_TEST_BLOCKS ||
                    r.count > ALLOC_TEST_BLOCKS - r.start || w->nrecs == ALLOC_TEST_RECORDS ||
                    (w->nrecs != 0 && !alloc_test_before(w->cnt, w->recs[w->nrecs - 1], r))) {
                        w->bad = 1;
                        return;
                }
                w->recs[w->nrecs++] = r;
        }
}

static int
alloc_test_walk(struct alloc_test_walk *w, const unsigned char *media, unsigned ss, int cnt)
{
        const unsigned char *agf = media + ss;

        memset(w, 0, sizeof(*w));
        w->media = media;
        w->cnt = cnt;
        w->recs = kmem_alloc(ALLOC_TEST_RECORDS * sizeof(w->recs[0]), KM_SLEEP);
        w->levels = xfs_be32(agf + 28 + 4 * cnt);
        for (unsigned i = 0; i < 8; i++)
                w->last[i] = ALLOC_TEST_NULL;
        if (w->levels < 1 || w->levels > 3)
                return -1;
        alloc_test_visit(w, xfs_be32(agf + 16 + 4 * cnt), w->levels - 1, 1, NULL);
        for (unsigned i = 0; i < w->levels && !w->bad; i++)
                if (xfs_be32(media + (size_t)w->last[i] * XFS_BLOCK_SIZE + 12) != ALLOC_TEST_NULL)
                        w->bad = 1;
        return w->bad ? -1 : 0;
}

static int
alloc_test_free(const struct alloc_test_walk *bno, uint32_t agb)
{
        unsigned lo = 0, hi = bno->nrecs;

        while (lo < hi) {
                unsigned mid = (lo + hi) / 2;

                if (bno->recs[mid].start + bno->recs[mid].count <= agb)
                        lo = mid + 1;
                else
                        hi = mid;
        }
        return lo < bno->nrecs && bno->recs[lo].start <= agb;
}

static int
alloc_test_used(const struct alloc_test_walk *w, uint32_t agb)
{
        for (unsigned i = 0; i < w->blocks; i++)
                if (w->tree[i] == agb)
                        return 1;
        return 0;
}

/*
 * Check the AG's free space: both trees well formed (order, keys, sibling
 * links and minimum fill), holding the same extents, none adjacent; the AGF
 * counters; a free list of distinct blocks in use by nothing else; and the
 * superblock's count. Returns the number of records, or -1. The by-block
 * walk is left in bno for the caller, who frees its records.
 */
static int
alloc_test_check(const unsigned char *media, unsigned ss, struct alloc_test_walk *bno)
{
        const unsigned char *agf = media + ss, *agfl = media + 3 * ss;
        const unsigned slots = ss / 4;
        struct alloc_test_walk cnt;
        uint64_t freed = 0, longest = 0;
        uint32_t first = xfs_be32(agf + 40), last = xfs_be32(agf + 44), count = xfs_be32(agf + 48);
        int bad = alloc_test_walk(bno, media, ss, 0) != 0;

        /* Walk both trees even if the first is bad: each holds an array to free. */
        if (alloc_test_walk(&cnt, media, ss, 1) != 0)
                bad = 1;
        bad |= bno->nrecs != cnt.nrecs;
        for (unsigned i = 0; !bad && i < bno->nrecs; i++) {
                struct xfs_alloc_rec r = bno->recs[i];
                unsigned lo = 0, hi = cnt.nrecs;

                if (i != 0 && bno->recs[i - 1].start + bno->recs[i - 1].count >= r.start)
                        bad = 1;
                while (lo < hi) {
                        unsigned mid = (lo + hi) / 2;

                        if (alloc_test_before(1, cnt.recs[mid], r))
                                lo = mid + 1;
                        else
                                hi = mid;
                }
                if (lo == cnt.nrecs || cnt.recs[lo].start != r.start ||
                    cnt.recs[lo].count != r.count)
                        bad = 1;
                freed += r.count;
                if (r.count > longest)
                        longest = r.count;
        }
        for (unsigned j = 0; !bad && j < bno->blocks; j++)
                bad |= alloc_test_free(bno, bno->tree[j]);
        for (unsigned j = 0; !bad && j < cnt.blocks; j++)
                bad |= alloc_test_free(bno, cnt.tree[j]) || alloc_test_used(bno, cnt.tree[j]);
        bad |= first >= slots || last >= slots || count > slots ||
            (count != 0 && (last + slots - first) % slots + 1 != count);
        for (uint32_t i = 0; !bad && i < count; i++) {
                uint32_t agb = xfs_be32(agfl + 4 * ((first + i) % slots));

                bad |= agb == 0 || agb >= ALLOC_TEST_BLOCKS || alloc_test_free(bno, agb) ||
                    alloc_test_used(bno, agb) || alloc_test_used(&cnt, agb);
                for (uint32_t j = 0; j < i; j++)
                        bad |= xfs_be32(agfl + 4 * ((first + j) % slots)) == agb;
        }
        bad |= xfs_be32(agf + 52) != freed || xfs_be32(agf + 56) != longest ||
            xfs_be32(agf + 60) != bno->blocks + cnt.blocks - 2 ||
            xfs_be64(media + 144) != freed + count + bno->blocks + cnt.blocks - 2;
        kmem_free(cnt.recs, ALLOC_TEST_RECORDS * sizeof(cnt.recs[0]));
        return bad ? -1 : (int)bno->nrecs;
}

/* Rebuild the grown AG's trees as one leaf each, holding recs. */
static void
alloc_test_image(unsigned char *media, unsigned ss, const struct xfs_alloc_rec *recs,
    unsigned n)
{
        unsigned char *agf = media + ss, *agi = agf + ss;
        unsigned char *bno = media + RECOVERY_MIXED_BNO * XFS_BLOCK_SIZE;
        unsigned char *cnt = media + RECOVERY_MIXED_CNT * XFS_BLOCK_SIZE;
        uint32_t freed = 0, longest = 0;
        unsigned order[510];

        recovery_test_be64(media + 8, ALLOC_TEST_BLOCKS);
        recovery_test_be32(media + 84, ALLOC_TEST_BLOCKS);
        media[124] = 11;
        recovery_test_be32(agf + 12, ALLOC_TEST_BLOCKS);
        recovery_test_be32(agi + 12, ALLOC_TEST_BLOCKS);
        recovery_test_be32(agf + 16, RECOVERY_MIXED_BNO);
        recovery_test_be32(agf + 20, RECOVERY_MIXED_CNT);
        recovery_test_be32(agf + 28, 1);
        recovery_test_be32(agf + 32, 1);
        recovery_test_be32(agf + 40, 0);
        recovery_test_be32(agf + 44, ss / 4 - 1);
        recovery_test_be32(agf + 48, 0);
        recovery_test_be32(agf + 60, 0);
        /* by-count order: insertion sort of the by-block list */
        for (unsigned i = 0; i < n; i++) {
                unsigned j = i;

                for (; j > 0 && alloc_test_before(1, recs[i], recs[order[j - 1]]); j--)
                        order[j] = order[j - 1];
                order[j] = i;
                freed += recs[i].count;
                if (recs[i].count > longest)
                        longest = recs[i].count;
        }
        for (unsigned t = 0; t < 2; t++) {
                unsigned char *leaf = t == 0 ? bno : cnt;

                memset(leaf, 0, XFS_BLOCK_SIZE);
                memcpy(leaf, t == 0 ? "ABTB" : "ABTC", 4);
                leaf[7] = (unsigned char)n;
                leaf[6] = (unsigned char)(n >> 8);
                memset(leaf + 8, 0xff, 8);
                for (unsigned i = 0; i < n; i++) {
                        const struct xfs_alloc_rec *r = &recs[t == 0 ? i : order[i]];

                        recovery_test_be32(leaf + 16 + 8 * i, r->start);
                        recovery_test_be32(leaf + 20 + 8 * i, r->count);
                }
        }
        recovery_test_be32(agf + 52, freed);
        recovery_test_be32(agf + 56, longest);
        recovery_test_be64(media + 144, freed);
}

/* A free of start and count, or an allocation at hint expected to get them. */
struct alloc_test_op {
        int alloc;
        uint32_t hint, minlen, maxlen, start, count;
};

/* How many of ops the image shows done, as a prefix, or -1. */
static int
alloc_test_state(const unsigned char *media, unsigned ss, const struct alloc_test_op *ops,
    unsigned nops, uint64_t fdblocks)
{
        struct alloc_test_walk bno;
        int done = 0;

        if (alloc_test_check(media, ss, &bno) < 0)
                done = -1;
        for (unsigned i = 0; done >= 0 && i < nops; i++) {
                /* A free shows at its last block; that may not go to the AGFL. */
                int shows = ops[i].alloc ? !alloc_test_free(&bno, ops[i].start) :
                    alloc_test_free(&bno, ops[i].start + ops[i].count - 1);

                if (!shows)
                        continue;
                if (done != (int)i) {
                        done = -1;
                        break;
                }
                done++;
                if (ops[i].alloc)
                        fdblocks -= ops[i].count;
                else
                        fdblocks += ops[i].count;
        }
        if (done >= 0 && xfs_be64(media + 144) != fdblocks)
                done = -1;
        kmem_free(bno.recs, ALLOC_TEST_RECORDS * sizeof(bno.recs[0]));
        return done;
}

/*
 * Free-space changes through the live journal, each its own transaction:
 * single-block frees that split both full root leaves, borrow records from
 * a sibling, join the leaves and collapse the roots; a free into an AG
 * with too little free space to refill its free list; and allocations at
 * a hint, of a whole extent, of the shortest extent that fits, and from
 * the middle of an extent, the first of which splits both roots. A crash
 * at every write leaves, after recovery, a consistent AG showing a prefix
 * of the changes, never fewer than before.
 */
static void
test_xfs_live_free_space(struct xfs_mount *xm)
{
        static const struct alloc_test_op split_ops[] = {
                { 0, 0, 0, 0, 1100, 1 }, { 0, 0, 0, 0, 1102, 1 }, { 0, 0, 0, 0, 65, 1 },
                { 0, 0, 0, 0, 67, 1 }, { 0, 0, 0, 0, 69, 1 }
        };
        static const struct alloc_test_op full_ops[] = { { 0, 0, 0, 0, 300, 10 } };
        static const struct alloc_test_op alloc_ops[] = {
                { 1, 1160, 1, 10, 1160, 10 }, { 1, 64, 1, 4, 64, 1 },
                { 1, 0, 3, 3, 1150, 3 }, { 1, 1200, 5, 5, 1200, 5 }
        };
        static const struct {
                const struct alloc_test_op *ops;
                unsigned nops, records, bno_levels, cnt_levels;
        } cases[] = {
                { split_ops, 5, 509, 1, 1 }, { full_ops, 1, 1, 1, 1 }, { alloc_ops, 4, 511, 2, 2 }
        };
        const unsigned ncases = sizeof(cases) / sizeof(cases[0]);
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);
        struct xfs_alloc_rec *recs = kmem_alloc(510 * sizeof(recs[0]), KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        recovery_disk.ndirty = 0;
        for (unsigned c = 0; c < ncases * sizeof(sizes) / sizeof(sizes[0]); c++) {
                unsigned ss = sizes[c / ncases], k = c % ncases, total = 0, nrecs;
                const struct alloc_test_op *ops = cases[k].ops;
                const unsigned nops = cases[k].nops;
                int last = 0;
                struct alloc_test_walk w;
                uint64_t fdblocks;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
                media[101] |= XFS_V4_ALIGN;
                memcpy(durable, media, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_recover(xm) == 0);
                memcpy(base, media, bytes);
                if (ops != full_ops) {
                        /* A full leaf: 509 single blocks and one long extent. */
                        for (nrecs = 0; nrecs < 509; nrecs++)
                                recs[nrecs] = (struct xfs_alloc_rec){ 64 + 2 * nrecs, 1 };
                        recs[nrecs++] = (struct xfs_alloc_rec){ 1150, 120 };
                } else {
                        recs[0] = (struct xfs_alloc_rec){ 100, 1 };
                        nrecs = 1;
                }
                alloc_test_image(base, ss, recs, nrecs);
                fdblocks = xfs_be64(base + 144);
                CHECK(alloc_test_state(base, ss, ops, nops, fdblocks) == 0);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        int error = 0, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        for (unsigned i = 0; i < nops && error == 0; i++) {
                                uint64_t got = 0;
                                uint32_t length = 0;

                                if (ops[i].alloc)
                                        error = xfs_alloc_extent(xm, ops[i].hint, ops[i].minlen,
                                            ops[i].maxlen, &got, &length);
                                else
                                        error = xfs_free_extent(xm, ops[i].start, ops[i].count);
                                if (fail != 0 || error != 0)
                                        continue;
                                if (ops[i].alloc)
                                        CHECK(got == ops[i].start && length == ops[i].count);
                                CHECK(alloc_test_state(media, ss, ops, nops, fdblocks) ==
                                    (int)i + 1);
                                if (ops != full_ops && i == 0)
                                        CHECK(xfs_be32(media + ss + 28) == 2 &&
                                            xfs_be32(media + ss + 32) == 2);
                        }
                        if (fail == 0 && error == 0 && ops == alloc_ops) {
                                uint64_t got;
                                uint32_t length;

                                /* Nothing that long is free; nothing changes. */
                                CHECK(xfs_alloc_extent(xm, 0, 200, 200, &got, &length) ==
                                    ENOSPC);
                                CHECK(recovery_disk.ndirty == 0);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        if (fail == 0) {
                                CHECK(error == 0);
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(alloc_test_state(media, ss, ops, nops, fdblocks) ==
                                    (int)nops);
                                CHECK(alloc_test_check(media, ss, &w) ==
                                    (int)cases[k].records);
                                kmem_free(w.recs, ALLOC_TEST_RECORDS * sizeof(w.recs[0]));
                                CHECK(xfs_be32(media + ss + 28) == cases[k].bno_levels &&
                                    xfs_be32(media + ss + 32) == cases[k].cnt_levels);
                                if (ops == full_ops)
                                        CHECK(xfs_be32(media + ss + 48) == 4 &&
                                            xfs_be32(media + ss + 52) == 7);
                                continue;
                        }
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = alloc_test_state(media, ss, ops, nops, fdblocks);
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == (int)nops);
                CHECK(total >= 4 * nops);
        }
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        kmem_free(recs, 510 * sizeof(recs[0]));
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * Writes through the live journal, on inode 194 of the grown fixture,
 * whose first two blocks are at 45. Each case is a base file and steps;
 * a crash at every write must leave, after recovery, the state after some
 * step, never an earlier one than before.
 */
#define WRITE_TEST_BYTES (21 * XFS_BLOCK_SIZE)
#define WRITE_TEST_MAXSTEPS 4

struct write_test_step {
        off_t offset;
        size_t length;
        unsigned char fill;
};

struct write_test_case {
        uint64_t size;                  /* the base file's */
        unsigned nsteps;
        struct write_test_step steps[WRITE_TEST_MAXSTEPS];
        unsigned counts[WRITE_TEST_MAXSTEPS + 1];
        struct xfs_extent maps[WRITE_TEST_MAXSTEPS + 1][5];
};

static const struct write_test_case write_test_cases[] = {
        /*
         * Overwrite mapped bytes, append across the last block into a new
         * block that continues the extent, write past a gap of holes into
         * a block of its own (a new record), and overwrite a mapped block
         * on into two holes that the first extent grows over.
         */
        { 4196, 4,
          { { 10, 20, 'A' }, { 4196, 5000, 'B' }, { 30000, 100, 'C' }, { 12000, 6000, 'D' } },
          { 1, 1, 1, 2, 2 },
          { { { 0, 45, 2, 0 } }, { { 0, 45, 2, 0 } }, { { 0, 45, 3, 0 } },
            { { 0, 45, 3, 0 }, { 7, 51, 1, 0 } }, { { 0, 45, 5, 0 }, { 7, 51, 1, 0 } } } },
        /*
         * A 64 KiB file with eight unwritten blocks at 60: write the first,
         * then two in the middle, then those between, which leaves one
         * written extent where the pieces meet.
         */
        { 65536, 3,
          { { 4 * 4096 + 100, 200, 'E' }, { 8 * 4096, 2 * 4096, 'F' },
            { 5 * 4096, 3 * 4096, 'G' } },
          { 2, 3, 5, 3 },
          { { { 0, 45, 2, 0 }, { 4, 60, 8, 1 } },
            { { 0, 45, 2, 0 }, { 4, 60, 1, 0 }, { 5, 61, 7, 1 } },
            { { 0, 45, 2, 0 }, { 4, 60, 1, 0 }, { 5, 61, 3, 1 }, { 8, 64, 2, 0 },
              { 10, 66, 2, 1 } },
            { { 0, 45, 2, 0 }, { 4, 60, 6, 0 }, { 10, 66, 2, 1 } } } },
        /* One allocation transaction spans two data requests. */
        { 2 * XFS_BLOCK_SIZE, 1,
          { { 4 * XFS_BLOCK_SIZE, 17 * XFS_BLOCK_SIZE, 'H' } },
          { 1, 2 },
          { { { 0, 45, 2, 0 } }, { { 0, 45, 2, 0 }, { 4, 200, 17, 0 } } } }
};

/* The file's bytes and size after the first k steps of case c. */
static uint64_t
write_test_expect(const struct write_test_case *c, unsigned k, unsigned char *data)
{
        uint64_t size = c->size;

        memset(data, 0, WRITE_TEST_BYTES);
        memset(data, 0xaa, XFS_BLOCK_SIZE);
        memset(data + XFS_BLOCK_SIZE, 0xbb, c->size < 2 * XFS_BLOCK_SIZE ?
            c->size - XFS_BLOCK_SIZE : XFS_BLOCK_SIZE);
        for (unsigned i = 0; i < k; i++) {
                memset(data + c->steps[i].offset, c->steps[i].fill, c->steps[i].length);
                if ((uint64_t)c->steps[i].offset + c->steps[i].length > size)
                        size = (uint64_t)c->steps[i].offset + c->steps[i].length;
        }
        return size;
}

/* Record i of the extent list after step k. */
static struct xfs_extent
write_test_map(const struct write_test_case *c, unsigned k, unsigned i)
{
        return c->maps[k][i];
}

static int
write_test_same_map(const struct write_test_case *c, unsigned j, unsigned k)
{
        if (c->counts[j] != c->counts[k])
                return 0;
        for (unsigned i = 0; i < c->counts[j]; i++) {
                struct xfs_extent a = write_test_map(c, j, i), b = write_test_map(c, k, i);

                if (a.start != b.start || a.disk != b.disk || a.count != b.count ||
                    a.unwritten != b.unwritten)
                        return 0;
        }
        return 1;
}

/*
 * Which step of case c the image shows, or -1: its size and extents (and,
 * between steps that leave the same extents, whether the base's zero
 * modification time changed) name a step; free space is consistent and
 * short by exactly the file's new blocks; and each byte is the step's, or
 * the next step's in a block that was mapped and written already
 * (overwrites are not journalled).
 */
static int
write_test_state(const struct write_test_case *c, const unsigned char *media, unsigned ss,
    uint64_t fdblocks, uint64_t base_blocks)
{
        const unsigned char *inode = media + 194 * 256;
        const uint64_t size = xfs_be64(inode + 56), nblocks = xfs_be64(inode + 64);
        const unsigned nextents = xfs_be32(inode + 76);
        const int touched = xfs_be32(inode + 40) != 0;
        unsigned char *now = kmem_alloc(WRITE_TEST_BYTES, KM_SLEEP);
        unsigned char *next = kmem_alloc(WRITE_TEST_BYTES, KM_SLEEP);
        struct alloc_test_walk w;
        int state = -1, walked = 0;

        for (unsigned k = 0; k <= c->nsteps && state < 0; k++) {
                uint64_t blocks = 0;
                int match = write_test_expect(c, k, now) == size && c->counts[k] == nextents;

                if (k > 0 && write_test_same_map(c, k - 1, k) && !touched)
                        match = 0;
                if (k < c->nsteps && write_test_same_map(c, k, k + 1) && touched)
                        match = 0;
                for (unsigned i = 0; match && i < nextents; i++) {
                        struct xfs_extent ex, want = write_test_map(c, k, i);

                        xfs_decode_extent(inode + XFS_INODE_CORE + 16 * i, &ex);
                        match = ex.start == want.start && ex.disk == want.disk &&
                            ex.count == want.count && ex.unwritten == want.unwritten;
                        blocks += ex.count;
                }
                if (match && blocks == nblocks)
                        state = (int)k;
        }
        if (state >= 0) {
                walked = 1;
                if (alloc_test_check(media, ss, &w) < 0 ||
                    xfs_be64(media + 144) != fdblocks - (nblocks - base_blocks))
                        state = -1;
        }
        if (state >= 0) {
                (void)write_test_expect(c, (unsigned)state, now);
                (void)write_test_expect(c, state < (int)c->nsteps ? (unsigned)state + 1 :
                    (unsigned)state, next);
        }
        for (uint64_t i = 0; state >= 0 && i < size; i++) {
                const uint64_t lbn = i / XFS_BLOCK_SIZE;
                unsigned char byte = 0;

                for (unsigned e = 0; e < nextents; e++) {
                        struct xfs_extent ex;

                        xfs_decode_extent(inode + XFS_INODE_CORE + 16 * e, &ex);
                        if (ex.start <= lbn && lbn - ex.start < ex.count && !ex.unwritten)
                                byte = media[(ex.disk + lbn - ex.start) * XFS_BLOCK_SIZE +
                                    i % XFS_BLOCK_SIZE];
                }
                if (byte != now[i] && byte != next[i])
                        state = -1;
        }
        if (walked)
                kmem_free(w.recs, ALLOC_TEST_RECORDS * sizeof(w.recs[0]));
        kmem_free(next, WRITE_TEST_BYTES);
        kmem_free(now, WRITE_TEST_BYTES);
        return state;
}

static void
test_xfs_live_write(struct xfs_mount *xm)
{
        static const struct xfs_alloc_rec recs[] = { { 47, 3 }, { 51, 1 }, { 200, 300 } };
        const unsigned ncases = sizeof(write_test_cases) / sizeof(write_test_cases[0]);
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const size_t maxio = xm->dev->bd_maxio;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *src = kmem_alloc(WRITE_TEST_BYTES, KM_SLEEP);
        unsigned char *inode = base + 194 * 256;

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        xm->dev->bd_maxio = 64 * 1024;
        recovery_disk.ndirty = 0;
        for (unsigned n = 0; n < ncases * sizeof(sizes) / sizeof(sizes[0]); n++) {
                const struct write_test_case *c = &write_test_cases[n % ncases];
                const unsigned ss = sizes[n / ncases], last_map = c->nsteps;
                unsigned total = 0;
                int last = 0;
                uint64_t fdblocks, base_blocks = 0, final_blocks = 0;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
                media[101] |= XFS_V4_ALIGN;
                memcpy(durable, media, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_recover(xm) == 0);
                memcpy(base, media, bytes);
                alloc_test_image(base, ss, recs, 3);
                memset(inode + XFS_INODE_CORE, 0, 16 * 5);
                for (unsigned i = 0; i < c->counts[0]; i++) {
                        struct xfs_extent ex = write_test_map(c, 0, i);

                        recovery_test_extent_record(inode + XFS_INODE_CORE + 16 * i, ex.start,
                            ex.disk, ex.count, (unsigned)ex.unwritten);
                        base_blocks += ex.count;
                        /* Unwritten blocks hold stale bytes that must never show. */
                        if (ex.unwritten)
                                memset(base + ex.disk * XFS_BLOCK_SIZE, 0xee,
                                    ex.count * XFS_BLOCK_SIZE);
                }
                for (unsigned i = 0; i < c->counts[last_map]; i++)
                        final_blocks += write_test_map(c, last_map, i).count;
                recovery_test_be64(inode + 56, c->size);
                recovery_test_be64(inode + 64, base_blocks);
                recovery_test_be32(inode + 76, c->counts[0]);
                recovery_test_be64(inode + 40, 0);
                memset(base + 45 * XFS_BLOCK_SIZE, 0xaa, XFS_BLOCK_SIZE);
                memset(base + 46 * XFS_BLOCK_SIZE, 0xbb, XFS_BLOCK_SIZE);
                fdblocks = xfs_be64(base + 144);
                CHECK(write_test_state(c, base, ss, fdblocks, base_blocks) == 0);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        struct xfs_inode *ip = NULL;
                        uint64_t header;
                        const unsigned before_header = ss == 512 ? 3 : 2;
                        int error = 0, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        CHECK(xfs_read_inode(xm, 194, &ip) == 0);
                        if (ip == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        header = xm->log->log_first * ss +
                            (xm->log->head % xm->log->ring) * XFS_LOG_BASIC;
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        for (unsigned s = 0; s < c->nsteps && error == 0; s++) {
                                struct iovec iov = { src, c->steps[s].length };
                                struct uio uio = {
                                        &iov, 1, c->steps[s].offset,
                                        (ssize_t)c->steps[s].length, UIO_NOLIMIT,
                                        UIO_SYSSPACE, UIO_WRITE
                                };

                                memset(src, c->steps[s].fill, c->steps[s].length);
                                error = xfs_write_inode(ip, &uio, 0, kcred);
                                if (c == &write_test_cases[2] && fail == 0) {
                                        CHECK(recovery_disk.steps[0] == 200 * XFS_BLOCK_SIZE);
                                        CHECK(recovery_disk.step_bytes[0] == 16 * XFS_BLOCK_SIZE);
                                        CHECK(recovery_disk.steps[1] == 216 * XFS_BLOCK_SIZE);
                                        CHECK(recovery_disk.step_bytes[1] == XFS_BLOCK_SIZE);
                                }
                                if (c == write_test_cases && s == 0 && fail == 0) {
                                        /*
                                         * The 512-byte record has a separate body;
                                         * the 4 KiB record fits in its header sector.
                                         * Both order data before publishing that header.
                                         */
                                        CHECK(recovery_disk.steps[0] ==
                                            45 * XFS_BLOCK_SIZE);
                                        if (ss == 512)
                                                CHECK(recovery_disk.steps[1] == header + ss);
                                        CHECK(recovery_disk.steps[before_header - 1] ==
                                            UINT64_MAX);
                                        CHECK(recovery_disk.steps[before_header] == header);
                                        CHECK(recovery_disk.steps[before_header + 1] ==
                                            UINT64_MAX);
                                }
                                if (c == write_test_cases && s == 0 &&
                                    (fail == before_header || fail == before_header + 1)) {
                                        CHECK(error == EIO);
                                        CHECK(durable[45 * XFS_BLOCK_SIZE + 10] ==
                                            (fail == before_header ? 0xaa : 'A'));
                                        CHECK(memcmp(durable + header, base + header,
                                            ss) == 0);
                                }
                                if (error == 0)
                                        CHECK(uio.uio_resid == 0);
                                if (fail == 0 && error == 0)
                                        CHECK(write_test_state(c, media, ss, fdblocks,
                                            base_blocks) == (int)s + 1);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        if (fail == 0) {
                                CHECK(error == 0);
                                CHECK(ip->nextents == c->counts[last_map] &&
                                    ip->attr.va_nblocks ==
                                    final_blocks * (XFS_BLOCK_SIZE / 512));
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(write_test_state(c, media, ss, fdblocks, base_blocks) ==
                                    (int)c->nsteps);
                                xfs_free_inode(ip);
                                continue;
                        }
                        xfs_free_inode(ip);
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = write_test_state(c, media, ss, fdblocks, base_blocks);
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == (int)c->nsteps);
                CHECK(total >= 3 * c->nsteps);
        }
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_maxio = maxio;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(src, WRITE_TEST_BYTES);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * B+tree data forks (xfs_bmap.c), on inode 194 of the grown fixture. In
 * the first case the file holds eight extent records, the last unwritten
 * over three blocks: a write into its middle block makes ten records,
 * which move into a new leaf under a root in the inode, and a truncation
 * that frees the last two blocks takes the records back into the inode
 * and frees the leaf. In the second case the file is a tree of two
 * leaves, the first full and the second at the minimum: a write into a
 * hole of the first splits it, and a truncation that frees the last
 * record joins the last two leaves. Every write of both cases, in both
 * sector sizes, is a crash point; after recovery the image shows one of
 * the steps, never one earlier than a crash at an earlier write showed.
 */
#define BMAP_TEST_INO 194
#define BMAP_TEST_LEAF 600              /* the second case's two leaves */
#define BMAP_TEST_SHARED 610            /* data the tests never free */
#define BMAP_TEST_LAST 611              /* the second case's last block */
#define BMAP_TEST_DATA 620              /* the first case's blocks */
#define BMAP_TEST_FILL 0x5a
#define BMAP_TEST_FULL 254
#define BMAP_TEST_MIN 127
#define BMAP_TEST_ROOT 9                /* root slots in a 256-byte inode */
#define BMAP_TEST_MAX (BMAP_TEST_FULL + BMAP_TEST_MIN + 4)

struct bmap_test_case {
        uint64_t write_lbn;             /* the block the write fills */
        uint64_t size, cut;             /* in blocks: at first, after truncation */
        unsigned states;
};

static const struct bmap_test_case bmap_test_cases[] = {
        { 15, 17, 15, 5 },
        { 1, 2 * (BMAP_TEST_FULL + BMAP_TEST_MIN) - 1, 2 * (BMAP_TEST_FULL + BMAP_TEST_MIN) - 2,
                4 },
};

/*
 * The records of state k of case c, and the leaves its tree has (0 for
 * an extent list). A record whose disk block is unknown, the one a write
 * allocates, has disk 0.
 */
static unsigned
bmap_test_expect(unsigned c, unsigned k, struct xfs_extent *v, unsigned *leaves,
    uint64_t *size)
{
        const struct bmap_test_case *t = &bmap_test_cases[c];
        unsigned n = 0;

        *size = (k >= 2 ? t->cut : t->size) * XFS_BLOCK_SIZE;
        if (c == 0) {
                for (unsigned i = 0; i < 7; i++)
                        v[n++] = (struct xfs_extent){ 2 * i, BMAP_TEST_DATA + i, 1, 0 };
                if (k == 0) {
                        v[n++] = (struct xfs_extent){ 14, BMAP_TEST_DATA + 7, 3, 1 };
                } else {
                        v[n++] = (struct xfs_extent){ 14, BMAP_TEST_DATA + 7, 1, 1 };
                        if (k < 4)
                                v[n++] = (struct xfs_extent){ 15, BMAP_TEST_DATA + 8, 1, 0 };
                        if (k < 3)
                                v[n++] = (struct xfs_extent){ 16, BMAP_TEST_DATA + 9, 1, 1 };
                }
                *leaves = n > BMAP_TEST_ROOT ? 1 : 0;
                return n;
        }
        for (unsigned i = 0; i < BMAP_TEST_FULL + BMAP_TEST_MIN; i++) {
                if (i == 1 && k >= 1)
                        v[n++] = (struct xfs_extent){ 1, 0, 1, 0 };
                if (i + 1 < BMAP_TEST_FULL + BMAP_TEST_MIN)
                        v[n++] = (struct xfs_extent){ 2 * i, BMAP_TEST_SHARED, 1, 0 };
                else if (k < 3)
                        v[n++] = (struct xfs_extent){ 2 * i, BMAP_TEST_LAST, 1, 0 };
        }
        *leaves = k == 0 ? 2 : k < 3 ? 3 : 2;
        return n;
}

/*
 * Read inode 194's records out of media, checking the tree's shape: one
 * level under the root, leaves linked in key order, the root's keys the
 * leaves' first offsets, and every leaf but an only one at least half
 * full. Returns the record count, or -1; the leaf blocks go in leaf.
 */
static int
bmap_test_records(const unsigned char *media, struct xfs_extent *v, uint64_t *leaf,
    unsigned *nleaves)
{
        const unsigned char *inode = media + BMAP_TEST_INO * 256;
        const unsigned char *fork = inode + XFS_INODE_CORE;
        const unsigned nextents = xfs_be32(inode + 76);
        uint64_t left = UINT64_MAX;
        unsigned n = 0;

        *nleaves = 0;
        if (nextents > BMAP_TEST_MAX)
                return -1;
        if (inode[5] == XFS_EXTENTS) {
                if (nextents > BMAP_TEST_ROOT)
                        return -1;
                for (unsigned i = 0; i < nextents; i++)
                        xfs_decode_extent(fork + 16 * i, &v[i]);
                return (int)nextents;
        }
        if (inode[5] != XFS_BTREE || xfs_be16(fork) != 1 || xfs_be16(fork + 2) == 0 ||
            xfs_be16(fork + 2) > BMAP_TEST_ROOT || nextents <= BMAP_TEST_ROOT)
                return -1;
        *nleaves = xfs_be16(fork + 2);
        for (unsigned i = 0; i < *nleaves; i++) {
                const uint64_t fsb = xfs_be64(fork + 4 + 8 * (BMAP_TEST_ROOT + i));
                const unsigned char *p = media + fsb * XFS_BLOCK_SIZE;
                const unsigned count = fsb < ALLOC_TEST_BLOCKS ? xfs_be16(p + 6) : 0;

                if (fsb >= ALLOC_TEST_BLOCKS || xfs_be32(p) != 0x424d4150 ||
                    xfs_be16(p + 4) != 0 || count == 0 || count > BMAP_TEST_FULL ||
                    (*nleaves > 1 && count < BMAP_TEST_MIN) || n + count > nextents ||
                    xfs_be64(p + 8) != left || xfs_be64(p + 16) != (i + 1 < *nleaves ?
                    xfs_be64(fork + 4 + 8 * (BMAP_TEST_ROOT + i + 1)) : UINT64_MAX))
                        return -1;
                for (unsigned j = 0; j < count; j++)
                        xfs_decode_extent(p + 24 + 16 * j, &v[n + j]);
                if (v[n].start != xfs_be64(fork + 4 + 8 * i))
                        return -1;
                leaf[i] = fsb;
                n += count;
                left = fsb;
        }
        return n == nextents ? (int)n : -1;
}

/*
 * Which state of case c media shows, or -1. The free space must be well
 * formed and short by exactly the data and leaf blocks the file gained,
 * none of which is free; a written block holds the fill.
 */
static int
bmap_test_state(unsigned c, const unsigned char *media, unsigned ss, uint64_t fdblocks,
    uint64_t base_blocks)
{
        const unsigned char *inode = media + BMAP_TEST_INO * 256;
        struct xfs_extent *have = kmem_alloc(2 * BMAP_TEST_MAX * sizeof(*have), KM_SLEEP);
        struct xfs_extent *want = have + BMAP_TEST_MAX;
        uint64_t leaf[BMAP_TEST_ROOT], size;
        unsigned nleaves, leaves;
        int n = bmap_test_records(media, have, leaf, &nleaves), state = -1;

        for (unsigned k = 0; n >= 0 && k < bmap_test_cases[c].states && state < 0; k++) {
                unsigned m = bmap_test_expect(c, k, want, &leaves, &size);
                uint64_t blocks = 0;
                int match = (unsigned)n == m && leaves == nleaves &&
                    xfs_be64(inode + 56) == size;

                for (unsigned i = 0; match && i < m; i++) {
                        match = have[i].start == want[i].start &&
                            have[i].count == want[i].count &&
                            have[i].unwritten == want[i].unwritten &&
                            (want[i].disk == 0 || have[i].disk == want[i].disk);
                        blocks += have[i].count;
                }
                if (match && xfs_be64(inode + 64) == blocks + nleaves)
                        state = (int)k;
        }
        if (state >= 0) {
                struct alloc_test_walk w;
                const uint64_t total = xfs_be64(inode + 64);

                if (alloc_test_check(media, ss, &w) < 0 ||
                    xfs_be64(media + 144) + total != fdblocks + base_blocks)
                        state = -1;
                for (unsigned i = 0; state >= 0 && i < nleaves; i++)
                        if (alloc_test_free(&w, (uint32_t)leaf[i]) ||
                            alloc_test_used(&w, (uint32_t)leaf[i]))
                                state = -1;
                for (int i = 0; state >= 0 && i < n; i++) {
                        const unsigned char *data = media + have[i].disk * XFS_BLOCK_SIZE;

                        if (have[i].start != bmap_test_cases[c].write_lbn)
                                continue;
                        if (have[i].disk >= ALLOC_TEST_BLOCKS ||
                            alloc_test_free(&w, (uint32_t)have[i].disk) ||
                            alloc_test_used(&w, (uint32_t)have[i].disk))
                                state = -1;
                        for (unsigned j = 0; state >= 0 && j < XFS_BLOCK_SIZE; j++)
                                if (data[j] != BMAP_TEST_FILL)
                                        state = -1;
                }
                kmem_free(w.recs, ALLOC_TEST_RECORDS * sizeof(w.recs[0]));
        }
        kmem_free(have, 2 * BMAP_TEST_MAX * sizeof(*have));
        return state;
}

/* Lay case c's first state out in base. */
static void
bmap_test_base(unsigned c, unsigned char *base)
{
        unsigned char *inode = base + BMAP_TEST_INO * 256, *fork = inode + XFS_INODE_CORE;
        struct xfs_extent *v = kmem_alloc(BMAP_TEST_MAX * sizeof(*v), KM_SLEEP);
        unsigned leaves;
        uint64_t size, blocks = 0;
        unsigned n = bmap_test_expect(c, 0, v, &leaves, &size);

        memset(fork, 0, 256 - XFS_INODE_CORE);
        inode[82] = 0;
        for (unsigned i = 0; i < n; i++)
                blocks += v[i].count;
        if (leaves == 0) {
                inode[5] = XFS_EXTENTS;
                for (unsigned i = 0; i < n; i++)
                        recovery_test_extent_record(fork + 16 * i, v[i].start, v[i].disk,
                            v[i].count, (unsigned)v[i].unwritten);
        } else {
                unsigned first = 0;

                inode[5] = XFS_BTREE;
                fork[1] = 1;
                fork[3] = (unsigned char)leaves;
                for (unsigned i = 0; i < leaves; i++) {
                        unsigned char *p = base + (size_t)(BMAP_TEST_LEAF + i) * XFS_BLOCK_SIZE;
                        unsigned count = i == 0 ? BMAP_TEST_FULL : n - first;

                        memset(p, 0, XFS_BLOCK_SIZE);
                        recovery_test_be32(p, 0x424d4150);
                        p[7] = (unsigned char)count;
                        recovery_test_be64(p + 8, i == 0 ? UINT64_MAX : BMAP_TEST_LEAF + i - 1);
                        recovery_test_be64(p + 16, i + 1 < leaves ? BMAP_TEST_LEAF + i + 1 :
                            UINT64_MAX);
                        for (unsigned j = 0; j < count; j++)
                                recovery_test_extent_record(p + 24 + 16 * j, v[first + j].start,
                                    v[first + j].disk, v[first + j].count,
                                    (unsigned)v[first + j].unwritten);
                        recovery_test_be64(fork + 4 + 8 * i, v[first].start);
                        recovery_test_be64(fork + 4 + 8 * (BMAP_TEST_ROOT + i),
                            BMAP_TEST_LEAF + i);
                        first += count;
                }
        }
        recovery_test_be64(inode + 56, size);
        recovery_test_be64(inode + 64, blocks + leaves);
        recovery_test_be32(inode + 76, n);
        kmem_free(v, BMAP_TEST_MAX * sizeof(*v));
}

static void
test_xfs_live_bmap(struct xfs_mount *xm)
{
        static const struct xfs_alloc_rec recs[] = { { 47, 3 }, { 51, 1 }, { 200, 300 } };
        const unsigned ncases = sizeof(bmap_test_cases) / sizeof(bmap_test_cases[0]);
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *src = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);

        memset(src, BMAP_TEST_FILL, XFS_BLOCK_SIZE);
        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        recovery_disk.ndirty = 0;
        for (unsigned n = 0; n < ncases * sizeof(sizes) / sizeof(sizes[0]); n++) {
                const unsigned c = n % ncases, ss = sizes[n / ncases];
                const struct bmap_test_case *t = &bmap_test_cases[c];
                const int final = (int)t->states - 1;
                unsigned total = 0;
                int last = 0;
                uint64_t fdblocks, base_blocks;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
                media[101] |= XFS_V4_ALIGN;
                memcpy(durable, media, bytes);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_recover(xm) == 0);
                memcpy(base, media, bytes);
                alloc_test_image(base, ss, recs, 3);
                bmap_test_base(c, base);
                fdblocks = xfs_be64(base + 144);
                base_blocks = xfs_be64(base + BMAP_TEST_INO * 256 + 64);
                CHECK(bmap_test_state(c, base, ss, fdblocks, base_blocks) == 0);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        struct iovec iov = { src, XFS_BLOCK_SIZE };
                        struct uio uio = {
                                &iov, 1, (off_t)(t->write_lbn * XFS_BLOCK_SIZE),
                                XFS_BLOCK_SIZE, UIO_NOLIMIT, UIO_SYSSPACE, UIO_WRITE
                        };
                        struct xfs_inode *ip = NULL;
                        struct vattr va;
                        int error, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        CHECK(xfs_read_inode(xm, BMAP_TEST_INO, &ip) == 0);
                        if (ip == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        error = xfs_write_inode(ip, &uio, 0, kcred);
                        if (error == 0) {
                                CHECK(uio.uio_resid == 0);
                                if (fail == 0)
                                        CHECK(bmap_test_state(c, media, ss, fdblocks,
                                            base_blocks) == 1);
                                memset(&va, 0, sizeof(va));
                                va.va_mask = AT_SIZE;
                                va.va_size = (off_t)(t->cut * XFS_BLOCK_SIZE);
                                error = xfs_setattr_inode(ip, &va);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        if (fail == 0) {
                                CHECK(error == 0);
                                CHECK(ip->format == (c == 0 ? XFS_EXTENTS : XFS_BTREE) &&
                                    ip->nextents == xfs_be32(media + BMAP_TEST_INO * 256 + 76));
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(bmap_test_state(c, media, ss, fdblocks, base_blocks) ==
                                    final);
                                xfs_free_inode(ip);
                                continue;
                        }
                        xfs_free_inode(ip);
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = bmap_test_state(c, media, ss, fdblocks, base_blocks);
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == final);
                CHECK(total >= 3 * (unsigned)final);
        }
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(src, XFS_BLOCK_SIZE);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * File creation in a short-form directory: inode 194 becomes a directory
 * that holds one entry, and three names are created in it, each with an
 * inode taken from the inode B+tree's free ones.
 */
#define CREATE_TEST_DIR 194
#define CREATE_TEST_STEPS 3

static const char *const create_test_names[CREATE_TEST_STEPS] = {
        "alpha", "b", "gamma-file"
};

/* Bit agino of the inode B+tree leaf's free masks (1: free), or -1. */
static int
create_test_free(const unsigned char *media, unsigned ss, uint32_t agino)
{
        const unsigned char *agi = media + 2 * ss;
        const unsigned char *leaf = media + (size_t)xfs_be32(agi + 20) * XFS_BLOCK_SIZE;

        for (unsigned i = 0; i < xfs_be16(leaf + 6); i++) {
                const unsigned char *r = leaf + 16 + 16 * i;
                uint32_t first = xfs_be32(r);

                if (agino >= first && agino - first < 64)
                        return (int)((xfs_be64(r + 8) >> (agino - first)) & 1);
        }
        return -1;
}

/*
 * How many creates the image shows, or -1: the directory lists the first
 * k names after its old entry, each naming a distinct inode that was free
 * and is now a new empty regular file; the leaf takes exactly those from
 * its free masks, and the AGI and superblock counts agree.
 */
static int
create_test_state(const unsigned char *media, const unsigned char *base, unsigned ss,
    unsigned ftype)
{
        const unsigned char *dir = media + CREATE_TEST_DIR * 256;
        const unsigned char *fork = dir + XFS_INODE_CORE;
        const unsigned char *agi = media + 2 * ss, *base_agi = base + 2 * ss;
        const unsigned char *leaf = media + (size_t)xfs_be32(agi + 20) * XFS_BLOCK_SIZE;
        const unsigned char *base_leaf = base + (size_t)xfs_be32(agi + 20) * XFS_BLOCK_SIZE;
        uint64_t size = xfs_be64(dir + 56), want = 6 + 3 + 3 + 4 + ftype;
        unsigned cursor = 6 + 3 + 3 + 4 + ftype, offset = 48 + ((11 + 3 + ftype + 7) & ~7u);
        uint32_t inos[CREATE_TEST_STEPS];
        unsigned taken = 0, free_count = 0;
        int k;

        if (fork[0] < 1 || fork[0] > 1 + CREATE_TEST_STEPS || fork[1] != 0 ||
            memcmp(fork + 9, "old", 3) != 0 || xfs_be16(leaf + 6) != xfs_be16(base_leaf + 6))
                return -1;
        k = fork[0] - 1;
        for (int i = 0; i < k; i++) {
                const char *name = create_test_names[i];
                const size_t len = strlen(name);
                const unsigned char *e = fork + cursor, *inode;

                if (e[0] != len || xfs_be16(e + 1) != offset || memcmp(e + 3, name, len) != 0 ||
                    (ftype && e[3 + len] != 1))
                        return -1;
                inos[i] = xfs_be32(e + 3 + len + ftype);
                for (int j = 0; j < i; j++)
                        if (inos[j] == inos[i])
                                return -1;
                if (inos[i] == 0 || inos[i] >= ALLOC_TEST_BLOCKS * 16 ||
                    create_test_free(base, ss, inos[i]) != 1 ||
                    create_test_free(media, ss, inos[i]) != 0)
                        return -1;
                inode = media + (size_t)inos[i] * 256;
                if (xfs_be16(inode) != XFS_INODE_MAGIC ||
                    xfs_be16(inode + 2) != (S_IFREG | 0640) || inode[4] != 2 ||
                    inode[5] != XFS_EXTENTS || xfs_be32(inode + 8) != 7 ||
                    xfs_be32(inode + 12) != 8 || xfs_be32(inode + 16) != 1 ||
                    xfs_be64(inode + 56) != 0 || xfs_be64(inode + 64) != 0 ||
                    xfs_be32(inode + 76) != 0 || xfs_be32(inode + 92) !=
                    xfs_be32(base + (size_t)inos[i] * 256 + 92) + 1)
                        return -1;
                cursor += 3 + (unsigned)len + ftype + 4;
                offset += (unsigned)(11 + len + ftype + 7) & ~7u;
                want += 3 + len + ftype + 4;
        }
        if (size != want || cursor != want)
                return -1;
        /* The leaf's masks lose exactly the new inodes' bits. */
        for (unsigned i = 0; i < xfs_be16(leaf + 6); i++) {
                const unsigned char *r = leaf + 16 + 16 * i, *b = base_leaf + 16 + 16 * i;
                const uint64_t mask = xfs_be64(r + 8), old = xfs_be64(b + 8);
                unsigned bits = 0;

                if (xfs_be32(r) != xfs_be32(b) || (mask & ~old) != 0)
                        return -1;
                for (uint64_t m = old & ~mask; m != 0; m &= m - 1)
                        bits++;
                for (uint64_t m = mask; m != 0; m &= m - 1)
                        free_count++;
                if (xfs_be32(r + 4) != xfs_be32(b + 4) - bits)
                        return -1;
                taken += bits;
        }
        if (taken != (unsigned)k || xfs_be32(agi + 28) != xfs_be32(base_agi + 28) - taken ||
            free_count != xfs_be32(agi + 28) || xfs_be32(agi + 16) != xfs_be32(base_agi + 16) ||
            xfs_be64(media + 136) != xfs_be64(base + 136) - taken ||
            xfs_be64(media + 128) != xfs_be64(base + 128) ||
            xfs_be64(media + 144) != xfs_be64(base + 144))
                return -1;
        return k;
}

/*
 * The create and remove tests image: the recovered mixed fixture grown
 * with free space, and inode 194 a short-form directory with one entry,
 * "old", for inode 128. Returns whether entries carry a file type.
 */
static const struct vattr create_test_va = {
        .va_type = VREG, .va_mode = 0640, .va_uid = 7, .va_gid = 8
};

static unsigned
create_test_base(struct xfs_mount *xm, unsigned ss, unsigned char *base)
{
        static const struct xfs_alloc_rec recs[] = { { 47, 3 }, { 51, 1 }, { 200, 300 } };
        unsigned char *media = recovery_disk.large, *dir = base + CREATE_TEST_DIR * 256;
        const size_t bytes = recovery_disk.large_size;
        unsigned ftype;

        recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
        media[101] |= XFS_V4_ALIGN;
        memcpy(recovery_disk.large_durable, media, bytes);
        recovery_disk.fail = recovery_disk.step = 0;
        CHECK(xfs_recover(xm) == 0);
        memcpy(base, media, bytes);
        alloc_test_image(base, ss, recs, 3);
        ftype = xm->ftype;
        recovery_test_be32(dir, XFS_INODE_MAGIC << 16 | S_IFDIR | 0755);
        dir[5] = XFS_LOCAL;
        memset(dir + 56, 0, 24);
        memset(dir + XFS_INODE_CORE, 0, 256 - XFS_INODE_CORE);
        recovery_test_be64(dir + 56, 6 + 3 + 3 + 4 + ftype);
        dir[XFS_INODE_CORE] = 1;
        recovery_test_be32(dir + XFS_INODE_CORE + 2, 128);
        dir[XFS_INODE_CORE + 6] = 3;
        dir[XFS_INODE_CORE + 8] = 48;
        memcpy(dir + XFS_INODE_CORE + 9, "old", 3);
        if (ftype)
                dir[XFS_INODE_CORE + 12] = 1;
        recovery_test_be32(dir + XFS_INODE_CORE + 12 + ftype, 128);
        return ftype;
}

static void
test_xfs_live_create(struct xfs_mount *xm)
{
        const struct vattr *va = &create_test_va;
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        recovery_disk.ndirty = 0;
        for (unsigned n = 0; n < sizeof(sizes) / sizeof(sizes[0]); n++) {
                const unsigned ss = sizes[n];
                unsigned total = 0, ftype;
                int last = 0;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                ftype = create_test_base(xm, ss, base);
                CHECK(create_test_state(base, base, ss, ftype) == 0);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        struct xfs_inode *dp = NULL;
                        int error = 0, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        CHECK(xfs_read_inode(xm, CREATE_TEST_DIR, &dp) == 0);
                        if (dp == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        if (fail == 0) {
                                static const char name[] = "SGI_ACL_DEFAULT";
                                const unsigned fork_size = dp->fork_size;
                                const unsigned format = dp->aformat;
                                unsigned char *attr = dp->fork + 64;
                                uint64_t ino = 0;

                                /* A local default ACL must stop an ordinary create. */
                                dp->fork_size = 64;
                                dp->afork_size = fork_size - dp->fork_size;
                                dp->aformat = XFS_LOCAL;
                                memset(attr, 0, 7 + sizeof(name));
                                attr[1] = 7 + sizeof(name);
                                attr[2] = 1;
                                attr[4] = sizeof(name) - 1;
                                attr[5] = 1;
                                attr[6] = XFS_ATTR_ROOT;
                                memcpy(attr + 7, name, sizeof(name) - 1);
                                CHECK(xfs_create_inode(dp, "acl", va, &ino) == EOPNOTSUPP);
                                CHECK(ino == 0 && recovery_disk.step == 0);
                                memset(attr, 0, 7 + sizeof(name));
                                dp->fork_size = fork_size;
                                dp->afork_size = 0;
                                dp->aformat = format;
                        }
                        for (unsigned s = 0; s < CREATE_TEST_STEPS && error == 0; s++) {
                                uint64_t ino = 0;

                                error = xfs_create_inode(dp, create_test_names[s], va, &ino);
                                if (fail != 0 || error != 0)
                                        continue;
                                CHECK(create_test_state(media, base, ss, ftype) == (int)s + 1);
                                CHECK(create_test_free(base, ss, (uint32_t)ino) == 1);
                                CHECK(xfs_create_inode(dp, create_test_names[s], va, &ino) ==
                                    EEXIST);
                                CHECK(xfs_create_inode(dp, "old", va, &ino) == EEXIST);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        if (fail == 0) {
                                CHECK(error == 0);
                                CHECK(dp->attr.va_size ==
                                    (off_t)xfs_be64(media + CREATE_TEST_DIR * 256 + 56));
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(create_test_state(media, base, ss, ftype) ==
                                    CREATE_TEST_STEPS);
                                xfs_free_inode(dp);
                                continue;
                        }
                        xfs_free_inode(dp);
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = create_test_state(media, base, ss, ftype);
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == CREATE_TEST_STEPS);
                CHECK(total >= 3 * CREATE_TEST_STEPS);
        }
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * New inode chunks: the create test's image with every inode in use, so
 * that the first create gives the group a new chunk in a transaction of
 * its own, and the creates take its first inodes, with a crash at every
 * write. The free space puts the chunk at block 200 (inode 3200), the
 * first aligned run of four free blocks.
 */
#define CHUNK_TEST_AGINO 3200

/*
 * What the image shows, or -1: 0 before the chunk; 1 + k with the chunk
 * and k creates. The chunk has its record (k inodes taken from the
 * bottom), the AGI and superblock count it, its blocks are no longer
 * free, its first k inodes are the new files the directory names in
 * order, and the rest are free inodes with no unlinked successor.
 */
static int
chunk_test_state(const unsigned char *media, const unsigned char *base, unsigned ss,
    unsigned ftype)
{
        const unsigned char *dir = media + CREATE_TEST_DIR * 256, *fork = dir + XFS_INODE_CORE;
        const unsigned char *agi = media + 2 * ss, *base_agi = base + 2 * ss;
        const uint32_t root_agb = xfs_be32(agi + 20), old_agb = xfs_be32(base_agi + 20);
        const unsigned levels = xfs_be32(agi + 24);
        const unsigned char *root, *leaf, *right = NULL, *added = NULL;
        const unsigned char *base_leaf = base + (size_t)xfs_be32(base_agi + 20) *
            XFS_BLOCK_SIZE;
        const unsigned base_n = xfs_be16(base_leaf + 6);
        unsigned n, left;
        uint32_t right_agb = 0;
        const uint32_t first = CHUNK_TEST_AGINO;
        unsigned cursor = 6 + 3 + 3 + 4 + ftype;
        struct alloc_test_walk w;
        int k = fork[0] - 1, ok;

        if (root_agb >= ALLOC_TEST_BLOCKS || k < 0 || k > CREATE_TEST_STEPS ||
            fork[1] != 0 || memcmp(fork + 9, "old", 3) != 0)
                return -1;
        root = media + (size_t)root_agb * XFS_BLOCK_SIZE;
        leaf = media + (size_t)old_agb * XFS_BLOCK_SIZE;
        left = xfs_be16(leaf + 6);
        n = left;
        if (levels == 2) {
                right_agb = xfs_be32(root + 16 + 4 * 510 + 4);
                if (base_n != 255 || root_agb == old_agb || right_agb >= ALLOC_TEST_BLOCKS ||
                    right_agb == root_agb || right_agb == old_agb)
                        return -1;
                right = media + (size_t)right_agb * XFS_BLOCK_SIZE;
                if (memcmp(root, "IABT", 4) != 0 || xfs_be16(root + 4) != 1 ||
                    xfs_be16(root + 6) != 2 || xfs_be64(root + 8) != UINT64_MAX ||
                    xfs_be32(root + 16 + 4 * 510) != old_agb ||
                    xfs_be32(root + 16) != xfs_be32(leaf + 16) ||
                    xfs_be32(root + 20) != xfs_be32(right + 16) ||
                    xfs_be32(leaf + 8) != UINT32_MAX || xfs_be32(leaf + 12) != right_agb ||
                    memcmp(right, "IABT", 4) != 0 || xfs_be16(right + 4) != 0 ||
                    xfs_be32(right + 8) != old_agb || xfs_be32(right + 12) != UINT32_MAX ||
                    left < 127 || left > 129 ||
                    xfs_be16(right + 6) < 127 || xfs_be16(right + 6) > 129)
                        return -1;
                n += xfs_be16(right + 6);
        } else if (levels != 1 || root_agb != old_agb) {
                return -1;
        }
        if (n == base_n) {
                if (k != 0 || memcmp(leaf, base_leaf, XFS_BLOCK_SIZE) != 0 ||
                    memcmp(agi, base_agi, 40) != 0 ||
                    xfs_be64(media + 128) != xfs_be64(base + 128) ||
                    xfs_be64(media + 136) != 0 || xfs_be64(dir + 56) != cursor)
                        return -1;
                return 0;
        }
        if (n != base_n + 1)
                return -1;
        for (unsigned i = 0, j = 0; i < n; i++) {
                const unsigned char *r = i < left ? leaf + 16 + 16 * i :
                    right + 16 + 16 * (i - left);

                if (xfs_be32(r) == first && added == NULL)
                        added = r;
                else if (j >= base_n || memcmp(r, base_leaf + 16 + 16 * j++, 16) != 0)
                        return -1;
        }
        if (added == NULL ||
            xfs_be32(added + 4) != 64u - (unsigned)k ||
            xfs_be64(added + 8) != UINT64_MAX << k ||
            xfs_be32(agi + 16) != xfs_be32(base_agi + 16) + 64 ||
            xfs_be32(agi + 28) != 64u - (unsigned)k || xfs_be32(agi + 32) != first ||
            xfs_be64(media + 128) != xfs_be64(base + 128) + 64 ||
            xfs_be64(media + 136) != 64u - (unsigned)k ||
            xfs_be64(media + 144) != xfs_be64(base + 144) - (levels == 2 ? 6 : 4))
                return -1;
        for (unsigned j = 0; j < 64; j++) {
                const unsigned char *inode = media + (size_t)(first + j) * 256;

                if (xfs_be16(inode) != XFS_INODE_MAGIC || inode[4] != 2)
                        return -1;
                if (j < (unsigned)k) {
                        const char *name = create_test_names[j];
                        const size_t len = strlen(name);
                        const unsigned char *e = fork + cursor;

                        if (e[0] != len || memcmp(e + 3, name, len) != 0 ||
                            xfs_be32(e + 3 + len + ftype) != first + j ||
                            xfs_be16(inode + 2) != (S_IFREG | 0640) ||
                            xfs_be32(inode + 16) != 1 || inode[5] != XFS_EXTENTS)
                                return -1;
                        cursor += 3 + (unsigned)len + ftype + 4;
                } else if (xfs_be16(inode + 2) != 0 || inode[5] != 0 ||
                    xfs_be32(inode + 16) != 0 || xfs_be64(inode + 56) != 0 ||
                    xfs_be32(inode + XFS_DINODE_CORE) != UINT32_MAX) {
                        return -1;
                }
        }
        if (xfs_be64(dir + 56) != cursor)
                return -1;
        ok = alloc_test_check(media, ss, &w) >= 0;
        for (unsigned r = 0; ok && r < w.nrecs; r++)
                if ((w.recs[r].start < first / 16 + 4 && first / 16 < w.recs[r].start +
                    w.recs[r].count) || (levels == 2 &&
                    ((root_agb >= w.recs[r].start && root_agb - w.recs[r].start < w.recs[r].count) ||
                    (right_agb >= w.recs[r].start && right_agb - w.recs[r].start < w.recs[r].count))))
                        ok = 0;
        kmem_free(w.recs, ALLOC_TEST_RECORDS * sizeof(w.recs[0]));
        return ok ? 1 + k : -1;
}

static void
test_xfs_live_chunk(struct xfs_mount *xm)
{
        const struct vattr *va = &create_test_va;
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        recovery_disk.ndirty = 0;
        for (unsigned n = 0; n < 2 * (sizeof(sizes) / sizeof(sizes[0])); n++) {
                const unsigned ss = sizes[n % 2];
                const int split = n >= 2;
                unsigned char *agi, *leaf;
                unsigned total = 0, ftype;
                int last = 0;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                ftype = create_test_base(xm, ss, base);
                /* Every inode in use, a two-block inode alignment, no inode cap. */
                agi = base + 2 * ss;
                leaf = base + (size_t)xfs_be32(agi + 20) * XFS_BLOCK_SIZE;
                if (split) {
                        static const struct xfs_alloc_rec recs[] = {
                                { 47, 3 }, { 51, 1 }, { 200, 24 }
                        };
                        const unsigned before = xfs_be16(leaf + 6);

                        /* Model full chunks beyond the free arena in the root leaf. */
                        alloc_test_image(base, ss, recs, sizeof(recs) / sizeof(recs[0]));
                        for (unsigned i = before; i < 255; i++)
                                recovery_test_be32(leaf + 16 + 16 * i, (224 + 4 * (i - before)) * 16);
                        leaf[7] = 255;
                        recovery_test_be32(agi + 16, 255 * 64);
                        recovery_test_be64(base + 128, 255 * 64);
                }
                for (unsigned i = 0; i < xfs_be16(leaf + 6); i++) {
                        recovery_test_be32(leaf + 16 + 16 * i + 4, 0);
                        recovery_test_be64(leaf + 16 + 16 * i + 8, 0);
                }
                recovery_test_be32(agi + 28, 0);
                recovery_test_be64(base + 136, 0);
                recovery_test_be32(base + 180, 2);
                base[127] = 0;
                CHECK(chunk_test_state(base, base, ss, ftype) == 0);

                if (split) {
                        static const struct xfs_alloc_rec fragments[] = {
                                { 47, 3 }, { 51, 1 }, { 200, 2 }, { 204, 1 }
                        };
                        struct xfs_inode *dp = NULL;
                        uint64_t ino = 0;

                        memcpy(media, base, bytes);
                        alloc_test_image(media, ss, fragments, sizeof(fragments) / sizeof(fragments[0]));
                        binval(xm->dev);
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log != NULL) {
                                CHECK(xfs_read_inode(xm, CREATE_TEST_DIR, &dp) == 0);
                                if (dp != NULL) {
                                        recovery_disk.step = 0;
                                        /* No aligned run holds the chunk, even before a split. */
                                        CHECK(xfs_create_inode(dp, "no-space", va, &ino) == ENOSPC);
                                        CHECK(ino == 0 && recovery_disk.step == 0);
                                        xfs_free_inode(dp);
                                }
                                CHECK(xfs_log_close(xm, 1) == 0);
                        }
                }

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        struct xfs_inode *dp = NULL;
                        int error = 0, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        CHECK(xfs_read_inode(xm, CREATE_TEST_DIR, &dp) == 0);
                        if (dp == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        for (unsigned s = 0; s < CREATE_TEST_STEPS && error == 0; s++) {
                                uint64_t ino = 0;

                                error = xfs_create_inode(dp, create_test_names[s], va, &ino);
                                if (fail != 0 || error != 0)
                                        continue;
                                CHECK(ino == CHUNK_TEST_AGINO + s);
                                CHECK(chunk_test_state(media, base, ss, ftype) == (int)s + 2);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        if (fail == 0) {
                                CHECK(error == 0);
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(chunk_test_state(media, base, ss, ftype) ==
                                    1 + CREATE_TEST_STEPS);
                                xfs_free_inode(dp);
                                continue;
                        }
                        xfs_free_inode(dp);
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = chunk_test_state(media, base, ss, ftype);
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == 1 + CREATE_TEST_STEPS);
                CHECK(total >= 3 * (CREATE_TEST_STEPS + 1));
        }
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * Removal: from the create test's image with its three files made and
 * gamma-file given three blocks and a bit, remove the names in the order
 * below and free each inode, with a crash at every write.
 */
static const unsigned remove_test_order[CREATE_TEST_STEPS] = { 0, 2, 1 };

struct remove_test {
        uint64_t inos[CREATE_TEST_STEPS];       /* by name */
        uint64_t blocks[CREATE_TEST_STEPS];
        unsigned ftype;
};

/*
 * How many names the image shows removed, or -1: the directory lists the
 * rest in order, each removed inode is free (a free core, its free bit
 * set) and on no unlinked list, the others are as made, and the AGI,
 * superblock and free-space counts have taken back exactly what the
 * removed files held.
 */
static int
remove_test_state(const unsigned char *media, const unsigned char *base, unsigned ss,
    const struct remove_test *rt)
{
        const unsigned char *dir = media + CREATE_TEST_DIR * 256, *fork = dir + XFS_INODE_CORE;
        const unsigned char *agi = media + 2 * ss, *base_agi = base + 2 * ss;
        const unsigned ftype = rt->ftype;
        unsigned cursor = 6 + 3 + 3 + 4 + ftype;
        uint64_t freed = 0;
        struct alloc_test_walk w;
        int k, removed[CREATE_TEST_STEPS] = { 0 }, ok;

        if (fork[0] < 1 || fork[0] > 1 + CREATE_TEST_STEPS || memcmp(fork + 9, "old", 3) != 0)
                return -1;
        k = 1 + CREATE_TEST_STEPS - fork[0];
        for (int s = 0; s < k; s++)
                removed[remove_test_order[s]] = 1;
        for (unsigned i = 0; i < CREATE_TEST_STEPS; i++) {
                const unsigned char *inode = media + rt->inos[i] * 256;
                const size_t len = strlen(create_test_names[i]);

                if (removed[i]) {
                        if (xfs_be16(inode) != XFS_INODE_MAGIC || xfs_be16(inode + 2) != 0 ||
                            xfs_be32(inode + 16) != 0 || xfs_be64(inode + 64) != 0 ||
                            xfs_be32(inode + 76) != 0 ||
                            create_test_free(media, ss, (uint32_t)rt->inos[i]) != 1)
                                return -1;
                        freed += rt->blocks[i];
                        continue;
                }
                if (fork[cursor] != len || memcmp(fork + cursor + 3, create_test_names[i], len) ||
                    xfs_be32(fork + cursor + 3 + len + ftype) != rt->inos[i] ||
                    xfs_be16(inode + 2) != (S_IFREG | 0640) || xfs_be32(inode + 16) != 1 ||
                    xfs_be64(inode + 64) != rt->blocks[i] ||
                    create_test_free(media, ss, (uint32_t)rt->inos[i]) != 0)
                        return -1;
                cursor += 3 + (unsigned)len + ftype + 4;
        }
        if (xfs_be64(dir + 56) != cursor)
                return -1;
        for (unsigned b = 0; b < 64; b++)
                if (xfs_be32(agi + XFS_AGI_UNLINK + 4 * b) != UINT32_MAX)
                        return -1;
        if (xfs_be32(agi + 28) != xfs_be32(base_agi + 28) + (uint32_t)k ||
            xfs_be64(media + 136) != xfs_be64(base + 136) + (uint64_t)k ||
            xfs_be64(media + 144) != xfs_be64(base + 144) + freed)
                return -1;
        ok = alloc_test_check(media, ss, &w) >= 0;
        kmem_free(w.recs, ALLOC_TEST_RECORDS * sizeof(w.recs[0]));
        return ok ? k : -1;
}

static void
test_xfs_live_remove(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        const size_t data = 3 * XFS_BLOCK_SIZE + 100;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *src = kmem_alloc(data, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        recovery_disk.ndirty = 0;
        memset(src, 'R', data);
        for (unsigned n = 0; n < sizeof(sizes) / sizeof(sizes[0]); n++) {
                const unsigned ss = sizes[n];
                struct remove_test rt = { { 0 }, { 0 }, 0 };
                struct xfs_inode *dp = NULL, *fp = NULL;
                unsigned total = 0;
                int last = 0;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                rt.ftype = create_test_base(xm, ss, base);

                /* Make the files, with no crash, and take that as the base. */
                memcpy(media, base, bytes);
                memcpy(durable, base, bytes);
                binval(xm->dev);
                recovery_disk.fail = recovery_disk.step = 0;
                CHECK(xfs_super(xm) == 0);
                CHECK(xfs_log_open(xm) == 0);
                if (xm->log == NULL)
                        break;
                CHECK(xfs_read_inode(xm, CREATE_TEST_DIR, &dp) == 0);
                for (unsigned s = 0; dp != NULL && s < CREATE_TEST_STEPS; s++)
                        CHECK(xfs_create_inode(dp, create_test_names[s], &create_test_va,
                            &rt.inos[s]) == 0);
                CHECK(xfs_read_inode(xm, rt.inos[2], &fp) == 0);
                if (fp != NULL) {
                        struct iovec iov = { src, data };
                        struct uio uio = {
                                &iov, 1, 0, (ssize_t)data, UIO_NOLIMIT, UIO_SYSSPACE, UIO_WRITE
                        };

                        CHECK(xfs_write_inode(fp, &uio, 0, kcred) == 0);
                        rt.blocks[2] = (uint64_t)fp->attr.va_nblocks / (XFS_BLOCK_SIZE / 512);
                        xfs_free_inode(fp);
                }
                if (dp != NULL)
                        xfs_free_inode(dp);
                CHECK(xfs_log_close(xm, 1) == 0);
                CHECK(xfs_clean_log(xm) == 0);
                CHECK(rt.blocks[2] == 4);
                memcpy(base, media, bytes);
                CHECK(remove_test_state(base, base, ss, &rt) == 0);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        int error = 0, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        dp = NULL;
                        CHECK(xfs_read_inode(xm, CREATE_TEST_DIR, &dp) == 0);
                        if (dp == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        for (unsigned s = 0; s < CREATE_TEST_STEPS && error == 0; s++) {
                                const unsigned i = remove_test_order[s];

                                fp = NULL;
                                error = xfs_read_inode(xm, rt.inos[i], &fp);
                                if (error != 0)
                                        break;
                                if (fail == 0 && s == 0)
                                        CHECK(xfs_remove_inode(dp, "missing", fp) == ENOENT);
                                error = xfs_remove_inode(dp, create_test_names[i], fp);
                                if (error == 0)
                                        error = xfs_free_unlinked(fp);
                                xfs_free_inode(fp);
                                if (fail == 0 && error == 0)
                                        CHECK(remove_test_state(media, base, ss, &rt) ==
                                            (int)s + 1);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        xfs_free_inode(dp);
                        if (fail == 0) {
                                CHECK(error == 0);
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(remove_test_state(media, base, ss, &rt) ==
                                    CREATE_TEST_STEPS);
                                continue;
                        }
                        CHECK(error == EIO);
                        /* The power failed: recovery reclaims what stays unlinked. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = remove_test_state(media, base, ss, &rt);
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == CREATE_TEST_STEPS);
                CHECK(total >= 3 * CREATE_TEST_STEPS);
        }
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(src, data);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}

/*
 * Block-form directory edits, on their own: a block made from short-form
 * data, filled until it has no room, every third name removed and added
 * again into the space that freed, then emptied. After each round the
 * block is checked whole against a model of the names it holds.
 */
#define DIRW_TEST_NAMES 300

static void
dirw_test_name(unsigned i, char *buf, unsigned *len)
{
        unsigned n = 0;

        buf[n++] = 'f';
        buf[n++] = (char)('0' + i / 100);
        buf[n++] = (char)('0' + i / 10 % 10);
        buf[n++] = (char)('0' + i % 10);
        for (unsigned k = 0; k < i % 13; k++)
                buf[n++] = 'x';
        *len = n;
}

/*
 * The block's index is in hash order with live addresses on entries of
 * that hash and a stale count that matches; the data tiles the space
 * before it; the best-free slots name the three longest unused regions;
 * and it holds ".", "..", "old" and exactly the live names of the model.
 */
static int
dirw_test_check(const unsigned char *p, unsigned ftype, const int *live)
{
        const unsigned size = XFS_BLOCK_SIZE;
        const unsigned count = xfs_be32(p + size - 8), stale = xfs_be32(p + size - 4);
        const unsigned end = size - 8 - count * 8;
        unsigned unused = 0, entries = 0, indexed = 0, want = 3, top[3] = { 0, 0, 0 }, at;
        uint32_t previous = 0;

        if (xfs_be32(p) != 0x58443242 || count > (size - 24) / 8)
                return -1;
        for (unsigned i = 0; i < count; i++) {
                const uint32_t hash = xfs_be32(p + end + 8 * i);
                const unsigned address = xfs_be32(p + end + 8 * i + 4) * 8;

                if (hash < previous)
                        return -1;
                previous = hash;
                if (address == 0) {
                        unused++;
                        continue;
                }
                if (address < 16 || address >= end || xfs_be16(p + address) == 0xffff ||
                    xfs_da_hash(p + address + 9, p[address + 8]) != hash)
                        return -1;
                indexed++;
        }
        if (unused != stale)
                return -1;
        for (at = 16; at < end;) {
                unsigned bytes;

                if (xfs_be16(p + at) == 0xffff) {
                        bytes = xfs_be16(p + at + 2);
                        for (unsigned i = 0; i < 3; i++) {
                                if (bytes <= top[i])
                                        continue;
                                for (unsigned j = 2; j > i; j--)
                                        top[j] = top[j - 1];
                                top[i] = bytes;
                                break;
                        }
                } else {
                        bytes = (11 + p[at + 8] + ftype + 7) & ~7u;
                        entries++;
                }
                if (bytes < 8 || bytes > end - at || xfs_be16(p + at + bytes - 2) != at)
                        return -1;
                at += bytes;
        }
        if (at != end || entries != indexed)
                return -1;
        for (unsigned i = 0; i < 3; i++) {
                const unsigned off = xfs_be16(p + 4 + 4 * i), len = xfs_be16(p + 6 + 4 * i);

                if (len != top[i] || (len != 0 && (xfs_be16(p + off) != 0xffff ||
                    xfs_be16(p + off + 2) != len)))
                        return -1;
        }
        for (unsigned i = 0; i < DIRW_TEST_NAMES; i++) {
                char name[20];
                unsigned len, where;
                uint64_t ino;
                int error;

                dirw_test_name(i, name, &len);
                error = xfs_dir_block_find(p, size, ftype, name, len, &where, &ino);
                if (live[i] ? error != 0 || ino != 1000 + i : error != ENOENT)
                        return -1;
                want += live[i] != 0;
        }
        return entries == want ? 0 : -1;
}

static void
test_xfs_dir_block_edits(void)
{
        static const unsigned char plain[] = {
                1, 0, 0, 0, 0, 128, 3, 0, 48, 'o', 'l', 'd', 0, 0, 0, 130
        };
        static const unsigned char typed[] = {
                1, 0, 0, 0, 0, 128, 3, 0, 48, 'o', 'l', 'd', 1, 0, 0, 0, 130
        };
        unsigned char *p = kmem_alloc(XFS_BLOCK_SIZE, KM_SLEEP);
        int *live = kmem_zalloc(DIRW_TEST_NAMES * sizeof(*live), KM_SLEEP);

        for (unsigned ftype = 0; ftype < 2; ftype++) {
                const unsigned char *sf = ftype ? typed : plain;
                unsigned added = 0, at;
                uint64_t ino = 0;
                char name[20];
                unsigned len;
                int error = 0;

                CHECK(xfs_dir_block_from_short(sf, ftype ? sizeof(typed) : sizeof(plain),
                    ftype, 99, p, XFS_BLOCK_SIZE) == 0);
                CHECK(xfs_dir_block_find(p, XFS_BLOCK_SIZE, ftype, ".", 1, &at, &ino) == 0 &&
                    ino == 99 && at == 16);
                CHECK(xfs_dir_block_find(p, XFS_BLOCK_SIZE, ftype, "..", 2, &at, &ino) == 0 &&
                    ino == 128);
                CHECK(xfs_dir_block_find(p, XFS_BLOCK_SIZE, ftype, "old", 3, &at, &ino) == 0 &&
                    ino == 130 && at == 48);
                CHECK(dirw_test_check(p, ftype, live) == 0);
                for (unsigned i = 0; i < DIRW_TEST_NAMES; i++) {
                        dirw_test_name(i, name, &len);
                        error = xfs_dir_block_add(p, XFS_BLOCK_SIZE, ftype, name, len, 1000 + i,
                            1, &at);
                        if (error != 0)
                                break;
                        live[i] = 1;
                        added++;
                }
                CHECK(error == ENOSPC && added > 50 && added < DIRW_TEST_NAMES);
                CHECK(dirw_test_check(p, ftype, live) == 0);
                for (unsigned i = 0; i < added; i += 3) {
                        dirw_test_name(i, name, &len);
                        CHECK(xfs_dir_block_remove(p, XFS_BLOCK_SIZE, ftype, name, len,
                            &ino) == 0 && ino == 1000 + i);
                        live[i] = 0;
                }
                CHECK(dirw_test_check(p, ftype, live) == 0);
                dirw_test_name(0, name, &len);
                CHECK(xfs_dir_block_remove(p, XFS_BLOCK_SIZE, ftype, name, len, &ino) ==
                    ENOENT);
                for (unsigned i = 0; i < added; i += 3) {
                        dirw_test_name(i, name, &len);
                        CHECK(xfs_dir_block_add(p, XFS_BLOCK_SIZE, ftype, name, len, 1000 + i,
                            1, &at) == 0);
                        live[i] = 1;
                }
                CHECK(dirw_test_check(p, ftype, live) == 0);
                for (unsigned i = 0; i < added; i++) {
                        dirw_test_name(i, name, &len);
                        CHECK(xfs_dir_block_remove(p, XFS_BLOCK_SIZE, ftype, name, len,
                            &ino) == 0);
                        live[i] = 0;
                }
                CHECK(dirw_test_check(p, ftype, live) == 0);
        }
        kmem_free(live, DIRW_TEST_NAMES * sizeof(*live));
        kmem_free(p, XFS_BLOCK_SIZE);
}

/*
 * Directories past short form, on the create test's image: six names of
 * 19 bytes outgrow inode 194, which becomes a block-form directory; then
 * a subdirectory, and a removal from the block. A crash at every write.
 */
#define DIR_TEST_STEPS 8
#define DIR_TEST_FILES 6

static const char *const dir_test_names[DIR_TEST_FILES] = {
        "entry-name-0001-pad", "entry-name-0002-pad", "entry-name-0003-pad",
        "entry-name-0004-pad", "entry-name-0005-pad", "entry-name-0006-pad"
};

struct dir_test {
        unsigned ftype;
        uint64_t inos[DIR_TEST_STEPS];  /* the files, then "sub" */
};

struct dir_test_entry {
        const unsigned char *name;
        unsigned len;
        uint64_t ino;
};

/*
 * The names in a leaf directory's data blocks, or -1: data blocks from
 * offset zero, then one leaf block whose live entries count every name.
 */
static int
dir_test_list_leaf(const unsigned char *media, const unsigned char *inode, unsigned ftype,
    struct dir_test_entry *out, unsigned max, uint64_t *parent)
{
        const unsigned nextents = xfs_be32(inode + 76);
        const uint64_t ndata = xfs_be64(inode + 56) / XFS_BLOCK_SIZE;
        unsigned n = 0, live = 0, total = 0;
        struct xfs_extent ex;
        const unsigned char *leaf;

        if (nextents < 2 || nextents > 9 || xfs_be64(inode + 56) % XFS_BLOCK_SIZE != 0)
                return -1;
        for (uint64_t lbn = 0; lbn < ndata; lbn++) {
                const unsigned char *p = NULL;

                for (unsigned i = 0; i + 1 < nextents; i++) {
                        xfs_decode_extent(inode + 100 + 16 * i, &ex);
                        if (lbn >= ex.start && lbn - ex.start < ex.count &&
                            ex.disk + (lbn - ex.start) < ALLOC_TEST_BLOCKS)
                                p = media + (ex.disk + (lbn - ex.start)) * XFS_BLOCK_SIZE;
                }
                if (p == NULL || xfs_be32(p) != 0x58443244)
                        return -1;
                for (unsigned at = 16; at < XFS_BLOCK_SIZE;) {
                        unsigned bytes;

                        if (xfs_be16(p + at) == 0xffff) {
                                bytes = xfs_be16(p + at + 2);
                        } else {
                                bytes = (11 + p[at + 8] + ftype + 7) & ~7u;
                                total++;
                                if (lbn == 0 && at == 32)
                                        *parent = xfs_be64(p + at);
                                if ((lbn != 0 || at >= 48) && n < max) {
                                        out[n].name = p + at + 9;
                                        out[n].len = p[at + 8];
                                        out[n].ino = xfs_be64(p + at);
                                        n++;
                                }
                        }
                        if (bytes < 8 || bytes > XFS_BLOCK_SIZE - at ||
                            xfs_be16(p + at + bytes - 2) != at)
                                return -1;
                        at += bytes;
                }
        }
        xfs_decode_extent(inode + 100 + 16 * (nextents - 1), &ex);
        if (ex.start != XFS_DIR_SPACE / XFS_BLOCK_SIZE || ex.count != 1 ||
            ex.disk >= ALLOC_TEST_BLOCKS)
                return -1;
        leaf = media + ex.disk * XFS_BLOCK_SIZE;
        if (xfs_be16(leaf + 8) != 0xd2f1 || xfs_be32(leaf + XFS_BLOCK_SIZE - 4) != ndata)
                return -1;
        for (unsigned i = 0; i < xfs_be16(leaf + 12); i++)
                if (xfs_be32(leaf + 16 + 8 * i + 4) != 0)
                        live++;
        return live == total ? (int)n : -1;
}

/*
 * The names in directory ino other than "." and "..", or -1, and its
 * parent.
 */
static int
dir_test_list_at(const unsigned char *media, uint64_t ino, unsigned ftype,
    struct dir_test_entry *out, unsigned max, uint64_t *parent)
{
        const unsigned char *inode = media + ino * 256, *fork = inode + 100;
        unsigned n = 0;

        *parent = 0;

        if (inode[5] == XFS_LOCAL) {
                const unsigned width = fork[1] != 0 ? 8 : 4;
                unsigned cursor = 2 + width;

                *parent = width == 8 ? xfs_be64(fork + 2) : xfs_be32(fork + 2);
                for (unsigned i = 0; i < fork[0] && n < max; i++, n++) {
                        const unsigned char *e = fork + cursor;
                        const unsigned char *q = e + 3 + e[0] + ftype;

                        out[n].name = e + 3;
                        out[n].len = e[0];
                        out[n].ino = width == 8 ? xfs_be64(q) : xfs_be32(q);
                        cursor += 3 + e[0] + ftype + width;
                }
                return xfs_be64(inode + 56) == cursor ? (int)n : -1;
        }
        if (inode[5] == XFS_EXTENTS && (xfs_be32(inode + 76) != 1 ||
            xfs_be64(inode + 56) != XFS_BLOCK_SIZE))
                return dir_test_list_leaf(media, inode, ftype, out, max, parent);
        if (inode[5] != XFS_EXTENTS || xfs_be32(inode + 76) != 1 ||
            xfs_be64(inode + 56) != XFS_BLOCK_SIZE)
                return -1;
        struct xfs_extent ex;

        xfs_decode_extent(fork, &ex);
        if (ex.start != 0 || ex.count != 1 || ex.disk >= ALLOC_TEST_BLOCKS)
                return -1;
        const unsigned char *p = media + ex.disk * XFS_BLOCK_SIZE;
        const unsigned end = XFS_BLOCK_SIZE - 8 - xfs_be32(p + XFS_BLOCK_SIZE - 8) * 8;

        if (xfs_be32(p) != 0x58443242 || end > XFS_BLOCK_SIZE)
                return -1;
        for (unsigned at = 16; at < end;) {
                unsigned bytes;

                if (xfs_be16(p + at) == 0xffff) {
                        bytes = xfs_be16(p + at + 2);
                } else {
                        bytes = (11 + p[at + 8] + ftype + 7) & ~7u;
                        if (at == 32)
                                *parent = xfs_be64(p + at);
                        if (at >= 48 && n < max) {
                                out[n].name = p + at + 9;
                                out[n].len = p[at + 8];
                                out[n].ino = xfs_be64(p + at);
                                n++;
                        }
                }
                if (bytes < 8 || bytes > end - at)
                        return -1;
                at += bytes;
        }
        return (int)n;
}

static int
dir_test_list(const unsigned char *media, unsigned ftype, struct dir_test_entry *out,
    unsigned max)
{
        uint64_t parent;

        return dir_test_list_at(media, CREATE_TEST_DIR, ftype, out, max, &parent);
}

static int
dir_test_has(const struct dir_test_entry *list, int n, const char *name, uint64_t *ino)
{
        const size_t len = strlen(name);

        for (int i = 0; i < n; i++) {
                if (list[i].len == len && memcmp(list[i].name, name, len) == 0) {
                        *ino = list[i].ino;
                        return 1;
                }
        }
        return 0;
}

/* Check the live reader against the fixture's uncached directory parser. */
static void
dir_test_cached(struct xfs_inode *dp, const unsigned char *media, unsigned ftype)
{
        struct dir_test_entry list[DIR_TEST_STEPS + 1];
        const int n = dir_test_list(media, ftype, list, DIR_TEST_STEPS + 1);
        const size_t bytes = (DIR_TEST_STEPS + 3) * DIRENT_RECLEN(255);
        unsigned char *buf = kmem_alloc(bytes, KM_SLEEP);
        struct vnode vp = { .v_type = VDIR, .v_data = dp };
        struct iovec iov = { buf, bytes };
        struct uio uio = {
                &iov, 1, 0, (ssize_t)bytes, UIO_NOLIMIT, UIO_SYSSPACE, UIO_READ
        };
        int eof, found = 0;

        CHECK(n >= 0);
        if (xfs_readdir(&vp, &uio, &eof, kcred) == 0 && eof) {
                size_t end = bytes - (size_t)uio.uio_resid;

                for (size_t off = 0; off + DIRENT_RECLEN(0) <= end; ) {
                        const struct dirent *de = (const struct dirent *)(buf + off);
                        uint64_t ino;

                        if (de->d_reclen < DIRENT_RECLEN(0) || de->d_reclen > end - off)
                                break;
                        off += de->d_reclen;
                        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                                continue;
                        if (found >= n || !dir_test_has(list, n, de->d_name, &ino) ||
                            ino != de->d_ino)
                                break;
                        found++;
                }
        } else {
                CHECK(0);
        }
        CHECK(n == found);
        kmem_free(buf, bytes);
}

/*
 * How many steps the image shows, or -1: the directory holds "old" and
 * the step's names, each a live inode of the right kind; the removed file
 * is free; the directory's links count the subdirectory; and the AGI,
 * superblock and free-space counts match, less one block once the
 * directory has its block.
 */
static int
dir_test_state(const unsigned char *media, const unsigned char *base, unsigned ss,
    const struct dir_test *dt)
{
        const unsigned char *dir = media + CREATE_TEST_DIR * 256;
        struct dir_test_entry list[DIR_TEST_STEPS + 1];
        const int n = dir_test_list(media, dt->ftype, list, DIR_TEST_STEPS + 1);
        const int block = dir[5] == XFS_EXTENTS;
        struct alloc_test_walk w;
        uint64_t ino;
        int k, ok;

        if (n < 0 || !dir_test_has(list, n, "old", &ino) || ino != 128)
                return -1;
        for (k = 0; k <= DIR_TEST_STEPS; k++) {
                const int files = k < DIR_TEST_FILES ? k : DIR_TEST_FILES;
                int want = 1 + files + (k >= 7) - (k >= 8), match = 1;

                for (int i = 0; i < files && match; i++) {
                        const int gone = k >= 8 && i == 1;

                        match = dir_test_has(list, n, dir_test_names[i], &ino) != gone;
                }
                if (match && (k >= 7) != dir_test_has(list, n, "sub", &ino))
                        match = 0;
                if (match && want == n)
                        break;
        }
        if (k > DIR_TEST_STEPS)
                return -1;
        for (int i = 0; i < n; i++) {
                const unsigned char *inode;
                const int sub = list[i].len == 3 && memcmp(list[i].name, "sub", 3) == 0;

                if (list[i].len == 3 && memcmp(list[i].name, "old", 3) == 0)
                        continue;
                if (list[i].ino >= ALLOC_TEST_BLOCKS * 16)
                        return -1;
                inode = media + list[i].ino * 256;
                if (create_test_free(media, ss, (uint32_t)list[i].ino) != 0 ||
                    xfs_be16(inode + 2) != (sub ? (S_IFDIR | 0750) : (S_IFREG | 0640)) ||
                    xfs_be32(inode + 16) != (sub ? 2u : 1u))
                        return -1;
                if (sub && (inode[5] != XFS_LOCAL || xfs_be64(inode + 56) != 6 ||
                    inode[100] != 0 || xfs_be32(inode + 102) != CREATE_TEST_DIR))
                        return -1;
        }
        if (k >= 8 && (xfs_be16(media + dt->inos[1] * 256 + 2) != 0 ||
            create_test_free(media, ss, (uint32_t)dt->inos[1]) != 1))
                return -1;
        const uint32_t live = (uint32_t)((k < DIR_TEST_FILES ? k : DIR_TEST_FILES) +
            (k >= 7) - (k >= 8));

        if (xfs_be32(dir + 16) != xfs_be32(base + CREATE_TEST_DIR * 256 + 16) + (k >= 7) ||
            xfs_be32(media + 2 * ss + 28) != xfs_be32(base + 2 * ss + 28) - live ||
            xfs_be64(media + 136) != xfs_be64(base + 136) - live ||
            xfs_be64(media + 144) != xfs_be64(base + 144) - (block ? 1 : 0))
                return -1;
        ok = alloc_test_check(media, ss, &w) >= 0;
        kmem_free(w.recs, ALLOC_TEST_RECORDS * sizeof(w.recs[0]));
        return ok ? k : -1;
}

static int
dir_test_step(struct xfs_mount *xm, struct xfs_inode *dp, struct dir_test *dt, unsigned s)
{
        static const struct vattr dir_va = {
                .va_type = VDIR, .va_mode = 0750, .va_uid = 7, .va_gid = 8
        };
        struct xfs_inode *fp = NULL;
        int error;

        if (s < DIR_TEST_FILES)
                return xfs_create_inode(dp, dir_test_names[s], &create_test_va, &dt->inos[s]);
        if (s == 6)
                return xfs_create_inode(dp, "sub", &dir_va, &dt->inos[6]);
        if ((error = xfs_read_inode(xm, dt->inos[1], &fp)) != 0)
                return error;
        error = xfs_remove_inode(dp, dir_test_names[1], fp);
        if (error == 0)
                error = xfs_free_unlinked(fp);
        xfs_free_inode(fp);
        return error;
}

static void
test_xfs_live_dirs(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        recovery_disk.ndirty = 0;
        for (unsigned n = 0; n < sizeof(sizes) / sizeof(sizes[0]); n++) {
                const unsigned ss = sizes[n];
                struct dir_test dt = { 0, { 0 } };
                unsigned total = 0;
                int last = 0;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                dt.ftype = create_test_base(xm, ss, base);
                CHECK(dir_test_state(base, base, ss, &dt) == 0);

                for (unsigned fail = 0; fail == 0 || fail <= total; fail++) {
                        struct xfs_inode *dp = NULL;
                        int error = 0, state;

                        memcpy(media, base, bytes);
                        memcpy(durable, base, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_super(xm) == 0);
                        CHECK(xfs_log_open(xm) == 0);
                        if (xm->log == NULL)
                                break;
                        CHECK(xfs_read_inode(xm, CREATE_TEST_DIR, &dp) == 0);
                        if (dp == NULL) {
                                xfs_log_close(xm, 0);
                                break;
                        }
                        recovery_disk.step = 0;
                        recovery_disk.fail = fail;
                        for (unsigned s = 0; s < DIR_TEST_STEPS && error == 0; s++) {
                                uint64_t ino;

                                error = dir_test_step(xm, dp, &dt, s);
                                if (fail != 0 || error != 0)
                                        continue;
                                CHECK(dir_test_state(media, base, ss, &dt) == (int)s + 1);
                                dir_test_cached(dp, media, dt.ftype);
                                CHECK(xfs_create_inode(dp, "old", &create_test_va, &ino) ==
                                    EEXIST);
                                if (s < DIR_TEST_FILES)
                                        CHECK(xfs_create_inode(dp, dir_test_names[s],
                                            &create_test_va, &ino) == EEXIST);
                        }
                        if (error == 0)
                                error = xfs_log_close(xm, 1);
                        else
                                (void)xfs_log_close(xm, 0);
                        if (fail == 0) {
                                CHECK(error == 0);
                                CHECK(dp->format == XFS_EXTENTS && dp->attr.va_nlink ==
                                    xfs_be32(base + CREATE_TEST_DIR * 256 + 16) + 1);
                                total = recovery_disk.step;
                                CHECK(xfs_clean_log(xm) == 0);
                                CHECK(dir_test_state(media, base, ss, &dt) == DIR_TEST_STEPS);
                                xfs_free_inode(dp);
                                continue;
                        }
                        xfs_free_inode(dp);
                        CHECK(error == EIO);
                        /* The power failed: only flushed writes remain. */
                        memcpy(media, durable, bytes);
                        binval(xm->dev);
                        recovery_disk.fail = recovery_disk.step = 0;
                        CHECK(xfs_recover(xm) == 0);
                        CHECK(xfs_clean_log(xm) == 0);
                        state = dir_test_state(media, base, ss, &dt);
                        dp = NULL;
                        CHECK(xfs_read_inode(xm, CREATE_TEST_DIR, &dp) == 0);
                        if (dp != NULL) {
                                dir_test_cached(dp, media, dt.ftype);
                                xfs_free_inode(dp);
                        }
                        CHECK(state >= last);
                        if (state >= last)
                                last = state;
                }
                CHECK(last == DIR_TEST_STEPS);
                CHECK(total >= 3 * DIR_TEST_STEPS);
        }
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}


/*
 * Namespace changes on the create test's image: directories made, filled
 * past short form, moved, replaced and removed; a file linked, renamed
 * over another and unlinked; every inode freed again at the end. Each
 * operation's image is summarised as its tree of names, link counts,
 * inode masks and counts; a crash at any write must recover to the
 * summary of a step no earlier than the last crash's.
 */
#define NAMES_TEST_SLOTS 17
#define NAMES_TEST_NONE 0xff
#define NAMES_TEST_PRINT 16384
#define NAMES_TEST_LONG 30
#define NAMES_TEST_MAXOPS 128
#define NAMES_TEST_REFS 32

enum { NT_CREATE, NT_MKDIR, NT_LINK, NT_RENAME, NT_REMOVE, NT_RMDIR, NT_SYMLINK };

struct names_test_op {
        unsigned char op, dir, dir2, src, victim, made;
        const char *name, *name2;
        int expect;                     /* the error it must fail with */
};

#define NT_MAKE(o, d, n, m) { o, d, 0, 0, NAMES_TEST_NONE, m, n, NULL, 0 }
#define NT_LINKTO(d, n, s) { NT_LINK, d, 0, s, NAMES_TEST_NONE, 0, n, NULL, 0 }
#define NT_MOVE(d, n, s, d2, n2, v) { NT_RENAME, d, d2, s, v, 0, n, n2, 0 }
#define NT_DROP(o, d, n, s) { o, d, 0, s, NAMES_TEST_NONE, 0, n, NULL, 0 }

/*
 * Slots: 0 the test directory, 1 a, 2 b (later a/c), 3 f, 4 x, 5 e, 6 w,
 * 7-12 names, 13 leafdir, 14 lf.
 */
static const struct names_test_op names_test_fixed[] = {
        NT_MAKE(NT_MKDIR, 0, "a", 1),
        NT_MAKE(NT_MKDIR, 0, "b", 2),
        NT_MAKE(NT_CREATE, 1, "f", 3),
        NT_LINKTO(2, "g", 3),
        NT_MOVE(2, "g", 3, 1, "h", NAMES_TEST_NONE),
        NT_MAKE(NT_CREATE, 2, "x", 4),
        NT_MOVE(1, "h", 3, 2, "x", 4),
        NT_DROP(NT_REMOVE, 1, "f", 3),
        NT_MOVE(0, "b", 2, 1, "c", NAMES_TEST_NONE),
        NT_MAKE(NT_MKDIR, 2, "e", 5),
        NT_MAKE(NT_MKDIR, 0, "w", 6),
        NT_MOVE(2, "e", 5, 0, "w", 6),
        NT_MOVE(0, "w", 5, 0, "v", NAMES_TEST_NONE),
        NT_MAKE(NT_CREATE, 5, "entry-name-0001-pad", 7),
        NT_MAKE(NT_CREATE, 5, "entry-name-0002-pad", 8),
        NT_MAKE(NT_CREATE, 5, "entry-name-0003-pad", 9),
        NT_MAKE(NT_CREATE, 5, "entry-name-0004-pad", 10),
        NT_MAKE(NT_CREATE, 5, "entry-name-0005-pad", 11),
        NT_MAKE(NT_CREATE, 5, "entry-name-0006-pad", 12),
        NT_MOVE(5, "entry-name-0001-pad", 7, 5, "renamed", NAMES_TEST_NONE),
        NT_MOVE(5, "entry-name-0002-pad", 8, 0, "out", NAMES_TEST_NONE),
        NT_MOVE(5, "entry-name-0003-pad", 9, 5, "entry-name-0004-pad", 10),
        NT_LINKTO(5, "entry-name-0007-pad", 11),
        NT_DROP(NT_REMOVE, 5, "renamed", 7),
        NT_DROP(NT_REMOVE, 0, "out", 8),
        NT_DROP(NT_REMOVE, 5, "entry-name-0004-pad", 9),
        NT_DROP(NT_REMOVE, 5, "entry-name-0005-pad", 11),
        NT_DROP(NT_REMOVE, 5, "entry-name-0007-pad", 11),
        NT_DROP(NT_REMOVE, 5, "entry-name-0006-pad", 12),
        NT_DROP(NT_RMDIR, 0, "v", 5),
        NT_DROP(NT_REMOVE, 2, "x", 3),
        NT_DROP(NT_RMDIR, 1, "c", 2),
        NT_DROP(NT_RMDIR, 0, "a", 1),
};
#define NAMES_TEST_FIXED (sizeof(names_test_fixed) / sizeof(names_test_fixed[0]))

static char names_test_long[NAMES_TEST_LONG][256];
static char names_test_target[256];
static struct names_test_op names_test_ops[NAMES_TEST_MAXOPS];
static unsigned char names_test_sweep[NAMES_TEST_MAXOPS];
static unsigned names_test_nops, names_test_leaf_full;
/*
 * Each phase starts from the clean image the one before it left, and is
 * swept with crashes if its first operation is.
 */
static unsigned names_test_phases[NAMES_TEST_MAXOPS], names_test_nphases;

static void
names_test_add(struct names_test_op op, int sweep)
{
        if (names_test_nops < NAMES_TEST_MAXOPS) {
                names_test_sweep[names_test_nops] = (unsigned char)sweep;
                names_test_ops[names_test_nops++] = op;
        }
}

/*
 * The operations: the fixed ones, then leafdir filled with 30 links to lf
 * under 255-byte names. The first link makes it a block, the 15th a leaf
 * directory with a second data block, and the 30th gives it a third.
 * Then renames in and out of it, a refused rmdir, the names removed odd
 * ones first, and leafdir and lf removed. Crashes are swept through the
 * operations that change a directory's form and a sample of the others;
 * the rest run once.
 */
static void
names_test_build(void)
{
        static const unsigned fixed_phases[] = { 0, 8, 13, 21, 29 };
        unsigned removes = 0;

        names_test_nops = names_test_nphases = 0;
        for (unsigned i = 0; i < NAMES_TEST_FIXED; i++)
                names_test_add(names_test_fixed[i], 1);
        for (unsigned i = 0; i < NAMES_TEST_LONG; i++) {
                char *name = names_test_long[i];

                for (unsigned k = 0; k < 252; k++)
                        name[k] = (char)('a' + (k + i) % 26);
                name[252] = (char)('0' + i / 100);
                name[253] = (char)('0' + i / 10 % 10);
                name[254] = (char)('0' + i % 10);
                name[255] = 0;
        }
        names_test_add((struct names_test_op)NT_MAKE(NT_MKDIR, 0, "leafdir", 13), 1);
        names_test_add((struct names_test_op)NT_MAKE(NT_CREATE, 0, "lf", 14), 1);
        for (unsigned i = 0; i < NAMES_TEST_LONG; i++)
                names_test_add((struct names_test_op)NT_LINKTO(13, names_test_long[i], 14),
                    i <= 1 || i == 14 || i == 15 || i == NAMES_TEST_LONG - 1);
        names_test_leaf_full = names_test_nops;
        names_test_add((struct names_test_op){ NT_RMDIR, 0, 0, 13, NAMES_TEST_NONE, 0,
            "leafdir", NULL, ENOTEMPTY }, 1);
        names_test_add((struct names_test_op)NT_MOVE(13, names_test_long[0], 14, 13,
            "renamed-in-leaf", NAMES_TEST_NONE), 1);
        names_test_add((struct names_test_op)NT_MOVE(13, names_test_long[20], 14, 0,
            "out-of-leaf", NAMES_TEST_NONE), 1);
        for (unsigned pass = 0; pass < 2; pass++)
                for (unsigned i = 1 + pass; i < NAMES_TEST_LONG; i += 2)
                        if (i != 20)
                                names_test_add((struct names_test_op)NT_DROP(NT_REMOVE, 13,
                                    names_test_long[i], 14), removes++ < 2);
        names_test_add((struct names_test_op)NT_DROP(NT_REMOVE, 13, "renamed-in-leaf", 14), 1);
        names_test_add((struct names_test_op)NT_DROP(NT_REMOVE, 0, "out-of-leaf", 14), 1);
        names_test_add((struct names_test_op)NT_DROP(NT_RMDIR, 0, "leafdir", 13), 1);
        names_test_add((struct names_test_op)NT_DROP(NT_REMOVE, 0, "lf", 14), 1);

        memset(names_test_target, 't', sizeof(names_test_target) - 1);
        names_test_add((struct names_test_op){ NT_SYMLINK, 0, 0, 0, NAMES_TEST_NONE,
            15, "inline", "old", 0 }, 1);
        names_test_add((struct names_test_op){ NT_SYMLINK, 0, 0, 0, NAMES_TEST_NONE,
            16, "remote", names_test_target, 0 }, 1);
        names_test_add((struct names_test_op)NT_DROP(NT_REMOVE, 0, "inline", 15), 1);
        names_test_add((struct names_test_op)NT_DROP(NT_REMOVE, 0, "remote", 16), 1);

        /* A new phase where sweeping starts or stops, or after ten. */
        for (unsigned i = 0; i < sizeof(fixed_phases) / sizeof(fixed_phases[0]); i++)
                names_test_phases[names_test_nphases++] = fixed_phases[i];
        for (unsigned s = NAMES_TEST_FIXED, start = s; s < names_test_nops; s++) {
                if (s == start || names_test_sweep[s] != names_test_sweep[start] ||
                    s - start == 10) {
                        names_test_phases[names_test_nphases++] = s;
                        start = s;
                }
        }
        names_test_phases[names_test_nphases++] = names_test_nops;
}
#define NAMES_TEST_OPS names_test_nops

static const struct vattr names_test_dir_va = {
        .va_type = VDIR, .va_mode = 0750, .va_uid = 7, .va_gid = 8
};

struct names_print {
        unsigned char *p;
        unsigned n;
        uint64_t tracked_blocks;
        unsigned nrefs;
        uint64_t ref_ino[NAMES_TEST_REFS];
        uint32_t refs[NAMES_TEST_REFS];
};

static int
names_put(struct names_print *f, const void *src, unsigned len)
{
        if (len > NAMES_TEST_PRINT - f->n)
                return -1;
        memcpy(f->p + f->n, src, len);
        f->n += len;
        return 0;
}

static int
names_put64(struct names_print *f, uint64_t v)
{
        return names_put(f, &v, sizeof(v));
}

static int
names_ref(struct names_print *f, uint64_t ino)
{
        unsigned i;

        for (i = 0; i < f->nrefs && f->ref_ino[i] != ino; i++)
                ;
        if (i == NAMES_TEST_REFS)
                return -1;
        if (i == f->nrefs) {
                f->ref_ino[f->nrefs++] = ino;
                f->refs[i] = 0;
        }
        f->refs[i]++;
        return 0;
}

static int
names_before(const struct dir_test_entry *a, const struct dir_test_entry *b)
{
        const unsigned n = a->len < b->len ? a->len : b->len;
        const int c = memcmp(a->name, b->name, n);

        return c < 0 || (c == 0 && a->len < b->len);
}

/* Summarise directory ino, whose parent is parent, and what lies below it. */
static int
names_walk(const unsigned char *media, unsigned ss, unsigned ftype, uint64_t ino,
    uint64_t parent, unsigned depth, struct names_print *f)
{
        struct dir_test_entry list[48];
        const unsigned char *dir = media + ino * 256;
        unsigned subdirs = 0;
        uint64_t up;
        int n;

        if (depth > 4 || ino >= ALLOC_TEST_BLOCKS * 16 ||
            (xfs_be16(dir + 2) & S_IFMT) != S_IFDIR)
                return -1;
        n = dir_test_list_at(media, ino, ftype, list, 48, &up);
        if (n < 0 || n >= 48 || (depth > 0 && up != parent))
                return -1;
        f->tracked_blocks += xfs_be64(dir + 64);
        for (int i = 1; i < n; i++) {
                const struct dir_test_entry e = list[i];
                int j = i;

                while (j > 0 && names_before(&e, &list[j - 1])) {
                        list[j] = list[j - 1];
                        j--;
                }
                list[j] = e;
        }
        for (int i = 0; i < n; i++) {
                const unsigned char *inode = media + list[i].ino * 256;
                const unsigned char len = (unsigned char)list[i].len;

                if (list[i].ino >= ALLOC_TEST_BLOCKS * 16 ||
                    create_test_free(media, ss, (uint32_t)list[i].ino) != 0 ||
                    xfs_be16(inode) != XFS_INODE_MAGIC ||
                    names_put(f, &len, 1) != 0 || names_put(f, list[i].name, len) != 0 ||
                    names_put64(f, list[i].ino) != 0 || names_put(f, inode + 2, 2) != 0 ||
                    names_put(f, inode + 16, 4) != 0)
                        return -1;
                if ((xfs_be16(inode + 2) & S_IFMT) == S_IFDIR) {
                        subdirs++;
                        if (names_walk(media, ss, ftype, list[i].ino, ino, depth + 1, f) != 0)
                                return -1;
                } else if (names_ref(f, list[i].ino) != 0 || names_put(f, inode + 56, 8) != 0) {
                        return -1;
                }
                if ((xfs_be16(inode + 2) & S_IFMT) == S_IFLNK) {
                        const unsigned char *target = inode + XFS_INODE_CORE;
                        uint64_t size = xfs_be64(inode + 56);

                        if (size == 0 || size > XFS_SYMLINK_MAX)
                                return -1;
                        if (inode[5] == XFS_EXTENTS) {
                                struct xfs_extent ex;

                                xfs_decode_extent(target, &ex);
                                if (ex.start != 0 || ex.count != 1 || ex.unwritten ||
                                    ex.disk >= ALLOC_TEST_BLOCKS)
                                        return -1;
                                f->tracked_blocks++;
                                target = media + ex.disk * XFS_BLOCK_SIZE;
                        } else if (inode[5] != XFS_LOCAL || size > 256 - XFS_INODE_CORE) {
                                return -1;
                        }
                        if (!xfs_valid_symlink_target(target, size) ||
                            names_put(f, target, (unsigned)size) != 0)
                                return -1;
                }
        }
        if (depth > 0 && xfs_be32(dir + 16) != 2 + subdirs)
                return -1;
        return names_put(f, "/", 1);
}

/*
 * The image's summary in p, or -1 if it is not consistent: every file's
 * links counted by its names, every directory's by its subdirectories, no
 * unlinked inodes, and free space that checks.
 */
static int
names_print(const unsigned char *media, unsigned ss, unsigned ftype, unsigned char *p)
{
        const unsigned char *agi = media + 2 * ss;
        const unsigned char *leaf = media + (size_t)xfs_be32(agi + 20) * XFS_BLOCK_SIZE;
        struct names_print *f = kmem_zalloc(sizeof(*f), KM_SLEEP);
        struct alloc_test_walk w;
        int ok;

        f->p = p;
        ok = names_walk(media, ss, ftype, CREATE_TEST_DIR, 0, 0, f) == 0;
        for (unsigned i = 0; ok && i < f->nrefs; i++)
                if (f->ref_ino[i] != 128 &&
                    xfs_be32(media + f->ref_ino[i] * 256 + 16) != f->refs[i])
                        ok = 0;
        for (unsigned i = 0; ok && i < 64; i++)
                if (xfs_be32(agi + 40 + 4 * i) != UINT32_MAX)
                        ok = 0;
        for (unsigned i = 0; ok && i < xfs_be16(leaf + 6); i++)
                ok = names_put(f, leaf + 16 + 16 * i, 16) == 0;
        ok = ok && names_put(f, agi + 16, 4) == 0 && names_put(f, agi + 28, 4) == 0 &&
            names_put(f, media + 128, 16) == 0 &&
            names_put64(f, xfs_be64(media + 144) + f->tracked_blocks) == 0;
        if (ok) {
                ok = alloc_test_check(media, ss, &w) >= 0;
                kmem_free(w.recs, ALLOC_TEST_RECORDS * sizeof(w.recs[0]));
        }
        ok = ok ? (int)f->n : -1;
        kmem_free(f, sizeof(*f));
        return ok;
}

static int
names_test_get(struct xfs_mount *xm, const uint64_t *slots, unsigned slot,
    struct xfs_inode **ipp)
{
        *ipp = NULL;
        return slot == NAMES_TEST_NONE ? 0 : xfs_read_inode(xm, slots[slot], ipp);
}

static void
names_test_put(struct xfs_inode *ip)
{
        if (ip != NULL)
                xfs_free_inode(ip);
}

/* Run op on fresh copies of the inodes, then free what lost its last link. */
static int
names_test_op(struct xfs_mount *xm, const struct names_test_op *op, uint64_t *slots)
{
        struct xfs_inode *dp, *tdp = NULL, *ip = NULL, *vp = NULL, *gone = NULL;
        int error;

        if ((error = names_test_get(xm, slots, op->dir, &dp)) != 0)
                return error;
        switch (op->op) {
        case NT_CREATE:
        case NT_MKDIR:
                error = xfs_create_inode(dp, op->name, op->op == NT_MKDIR ?
                    &names_test_dir_va : &create_test_va, &slots[op->made]);
                break;
        case NT_SYMLINK: {
                const struct vattr va = { .va_type = VLNK, .va_mode = 0777 };

                error = xfs_create_symlink(dp, op->name, &va, op->name2, &slots[op->made]);
                break;
        }
        case NT_LINK:
                if ((error = names_test_get(xm, slots, op->src, &ip)) == 0)
                        error = xfs_link_inode(dp, op->name, ip);
                break;
        case NT_REMOVE:
        case NT_RMDIR:
                if ((error = names_test_get(xm, slots, op->src, &ip)) == 0)
                        error = op->op == NT_RMDIR ? xfs_rmdir_inode(dp, op->name, ip) :
                            xfs_remove_inode(dp, op->name, ip);
                gone = ip;
                break;
        case NT_RENAME:
                if (op->dir2 != op->dir &&
                    (error = names_test_get(xm, slots, op->dir2, &tdp)) != 0)
                        break;
                if ((error = names_test_get(xm, slots, op->src, &ip)) == 0 &&
                    (error = names_test_get(xm, slots, op->victim, &vp)) == 0)
                        error = xfs_rename_inode(dp, op->name, ip, tdp != NULL ? tdp : dp,
                            op->name2, vp);
                gone = vp;
                break;
        }
        if (op->expect != 0)
                error = error == op->expect ? 0 : error == 0 ? EEXIST : error;
        else if (error == 0 && gone != NULL && gone->attr.va_nlink == 0)
                error = xfs_free_unlinked(gone);
        names_test_put(vp);
        names_test_put(ip);
        names_test_put(tdp);
        names_test_put(dp);
        return error;
}

/* Refused changes after the third step: a holds f, b is empty. */
static void
names_test_refusals(struct xfs_mount *xm, const uint64_t *slots)
{
        struct xfs_inode *d, *a, *b, *f;

        CHECK(xfs_read_inode(xm, slots[0], &d) == 0);
        CHECK(xfs_read_inode(xm, slots[1], &a) == 0);
        CHECK(xfs_read_inode(xm, slots[2], &b) == 0);
        CHECK(xfs_read_inode(xm, slots[3], &f) == 0);
        if (d == NULL || a == NULL || b == NULL || f == NULL)
                return;
        CHECK(xfs_link_inode(a, "f", f) == EEXIST);
        CHECK(xfs_link_inode(d, "dirlink", a) == EPERM);
        CHECK(xfs_rmdir_inode(d, "a", a) == ENOTEMPTY);
        CHECK(xfs_rmdir_inode(a, "f", f) == ENOTDIR);
        CHECK(xfs_remove_inode(d, "a", a) == EPERM);
        CHECK(xfs_remove_inode(d, "missing", f) == ENOENT);
        CHECK(xfs_rename_inode(d, "a", a, a, "z", NULL) == EINVAL);
        CHECK(xfs_rename_inode(d, "b", b, b, "z", NULL) == EINVAL);
        CHECK(xfs_rename_inode(a, "f", f, d, "b", b) == EISDIR);
        CHECK(xfs_rename_inode(d, "b", b, a, "f", f) == ENOTDIR);
        CHECK(xfs_rename_inode(d, "b", b, d, "a", a) == ENOTEMPTY);
        CHECK(xfs_rename_inode(a, "f", f, d, "b", NULL) == EEXIST);
        CHECK(xfs_rename_inode(d, "nothing", f, a, "f2", NULL) == ENOENT);
        CHECK(xfs_create_inode(d, "a", &names_test_dir_va, &(uint64_t){ 0 }) == EEXIST);
        xfs_free_inode(f);
        xfs_free_inode(b);
        xfs_free_inode(a);
        xfs_free_inode(d);
}

/* Copy the blocks written since the last clear from src to dst. */
static void
names_test_restore(unsigned char *dst, const unsigned char *src, unsigned char *touched,
    int clear)
{
        for (size_t b = 0; b < ALLOC_TEST_BLOCKS; b++) {
                if (touched[b] == 0)
                        continue;
                memcpy(dst + b * XFS_BLOCK_SIZE, src + b * XFS_BLOCK_SIZE, XFS_BLOCK_SIZE);
                if (clear)
                        touched[b] = 0;
        }
}

static void
test_xfs_live_names(struct xfs_mount *xm)
{
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const unsigned sizes[] = { 512, 4096 };
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        const size_t pbytes = (NAMES_TEST_MAXOPS + 1) * NAMES_TEST_PRINT;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *durable = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *base = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *next = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *touched = kmem_zalloc(ALLOC_TEST_BLOCKS, KM_SLEEP);
        unsigned char *prints = kmem_alloc(pbytes, KM_SLEEP);
        unsigned char *print = kmem_alloc(NAMES_TEST_PRINT, KM_SLEEP);
        int lens[NAMES_TEST_MAXOPS + 1];

        names_test_build();
        CHECK(names_test_nops < NAMES_TEST_MAXOPS);

        recovery_disk.large = media;
        recovery_disk.large_durable = durable;
        recovery_disk.touched = touched;
        recovery_disk.large_size = bytes;
        recovery_disk.track = 1;
        recovery_disk.ndirty = 0;
        for (unsigned n = 0; n < sizeof(sizes) / sizeof(sizes[0]); n++) {
                const unsigned ss = sizes[n];
                uint64_t slots[NAMES_TEST_SLOTS] = { CREATE_TEST_DIR };
                unsigned ftype;

                xm->dev->bd_secsize = ss;
                xm->dev->bd_nsectors = bytes / ss;
                ftype = create_test_base(xm, ss, base);
                lens[0] = names_print(base, ss, ftype, prints);
                CHECK(lens[0] > 0);
                CHECK(xfs_be32(base + 2 * ss + 28) >= 12);

                for (unsigned p = 0; p + 1 < names_test_nphases; p++) {
                        const unsigned start = names_test_phases[p];
                        const unsigned end = names_test_phases[p + 1];
                        const int sweep = names_test_sweep[start];
                        unsigned total = 0, last = start;
                        int unexpected = 0;

                        for (unsigned fail = 0; fail == 0 || (sweep && fail <= total);
                            fail++) {
                                uint64_t run[NAMES_TEST_SLOTS];
                                int error = 0, len;
                                unsigned s, j;

                                memcpy(run, slots, sizeof(run));
                                if (fail == 0) {
                                        memcpy(media, base, bytes);
                                        memcpy(durable, base, bytes);
                                        memset(touched, 0, ALLOC_TEST_BLOCKS);
                                } else {
                                        names_test_restore(media, base, touched, 0);
                                        names_test_restore(durable, base, touched, 1);
                                }
                                binval(xm->dev);
                                recovery_disk.fail = recovery_disk.step = 0;
                                CHECK(xfs_super(xm) == 0);
                                CHECK(xfs_log_open(xm) == 0);
                                if (xm->log == NULL)
                                        break;
                                recovery_disk.step = 0;
                                recovery_disk.fail = fail;
                                for (s = start; s < end && error == 0; s++) {
                                        error = names_test_op(xm, &names_test_ops[s], run);
                                        if (fail != 0)
                                                continue;
                                        if (error != 0) {
                                                printf("names test: step %u: error %d\n", s,
                                                    error);
                                                break;
                                        }
                                        lens[s + 1] = names_print(media, ss, ftype,
                                            prints + (s + 1) * NAMES_TEST_PRINT);
                                        CHECK(lens[s + 1] > 0);
                                        if (s + 1 == names_test_leaf_full) {
                                                const unsigned char *leafdir = media +
                                                    run[13] * 256;

                                                /* Three data blocks and the leaf. */
                                                CHECK(xfs_be64(leafdir + 56) ==
                                                    3 * XFS_BLOCK_SIZE &&
                                                    xfs_be64(leafdir + 64) == 4);
                                        }
                                        if (s == 2) {
                                                names_test_refusals(xm, run);
                                                CHECK(names_print(media, ss, ftype, print) ==
                                                    lens[3] && memcmp(print, prints +
                                                    3 * NAMES_TEST_PRINT, (size_t)lens[3]) == 0);
                                        }
                                }
                                if (error == 0)
                                        error = xfs_log_close(xm, 1);
                                else
                                        (void)xfs_log_close(xm, 0);
                                if (fail == 0) {
                                        CHECK(error == 0);
                                        if (error != 0)
                                                break;
                                        total = recovery_disk.step;
                                        CHECK(xfs_clean_log(xm) == 0);
                                        len = names_print(media, ss, ftype, print);
                                        CHECK(len == lens[end] && memcmp(print, prints +
                                            end * NAMES_TEST_PRINT, (size_t)len) == 0);
                                        /* The next phase starts from this image. */
                                        memcpy(next, media, bytes);
                                        memcpy(slots, run, sizeof(run));
                                        continue;
                                }
                                if (error != EIO && !unexpected) {
                                        printf("names test: ss %u phase %u-%u cut %u "
                                            "step %u error %d\n", ss, start, end, fail, s, error);
                                        unexpected = 1;
                                }
                                CHECK(error == EIO);
                                /* The power failed: only flushed writes remain. */
                                names_test_restore(media, durable, touched, 0);
                                binval(xm->dev);
                                recovery_disk.fail = recovery_disk.step = 0;
                                CHECK(xfs_recover(xm) == 0);
                                CHECK(xfs_clean_log(xm) == 0);
                                len = names_print(media, ss, ftype, print);
                                for (j = last; j <= end; j++)
                                        if (len == lens[j] && memcmp(print, prints +
                                            j * NAMES_TEST_PRINT, (size_t)len) == 0)
                                                break;
                                if (j > end)
                                        printf("names test: ss %u fail %u: no step matches "
                                            "(last %u)\n", ss, fail, last);
                                CHECK(j <= end);
                                if (j <= end)
                                        last = j;
                        }
                        CHECK(!sweep || last == end);
                        CHECK(total >= end - start);
                        memcpy(base, next, bytes);
                }
                /* Everything made was freed again. */
                CHECK(lens[NAMES_TEST_OPS] == lens[0] && memcmp(prints, prints +
                    NAMES_TEST_OPS * NAMES_TEST_PRINT, (size_t)lens[0]) == 0);
        }
        recovery_disk.track = 0;
        recovery_disk.ndirty = 0;
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        recovery_disk.fail = recovery_disk.step = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        binval(xm->dev);
        kmem_free(print, NAMES_TEST_PRINT);
        kmem_free(prints, pbytes);
        kmem_free(next, bytes);
        recovery_disk.touched = NULL;
        kmem_free(touched, ALLOC_TEST_BLOCKS);
        kmem_free(base, bytes);
        kmem_free(durable, bytes);
        kmem_free(media, bytes);
}
static void
test_xfs_native_reader(struct xfs_mount *xm)
{
        static const struct {
                int64_t sec, nsec;
                uint64_t raw;
        } times[] = {
                { INT32_MIN, 0, 0 },
                { -1, 999999999, UINT64_C(0x1dcd64ffffffffff) },
                { 0, 0, UINT64_C(0x1dcd650000000000) },
                { INT32_MAX, 999999999, UINT64_C(0x3b9ac9ffffffffff) },
                { INT64_C(2147483648), 0, UINT64_C(0x3b9aca0000000000) },
                { INT64_C(16299260425), 709551615, UINT64_MAX }
        };
        const unsigned sizes[] = { 512, 4096 };
        const uint32_t ring = RECOVERY_LOG_BLOCKS * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
        const uint64_t first = UINT64_C(1) << 32;
        unsigned char *media = recovery_disk.volatile_data;
        unsigned char *secondary = media + RECOVERY_BLOCKS * XFS_BLOCK_SIZE;
        unsigned char *log = media + RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        struct blkdev *dev = xm->dev;
        uint64_t saved_sectors = dev->bd_nsectors, raw = 0;
        unsigned saved_secsize = dev->bd_secsize;

        for (unsigned i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
                int64_t sec;
                uint32_t nsec;

                CHECK(xfs_native_time_pack(times[i].sec, times[i].nsec, &raw) == 0);
                CHECK(raw == times[i].raw);
                xfs_native_time_unpack(times[i].raw, &sec, &nsec);
                CHECK(sec == times[i].sec && nsec == times[i].nsec);
        }
        CHECK(xfs_native_time_pack((int64_t)INT32_MIN - 1, 999999999, &raw) != 0);
        CHECK(xfs_native_time_pack(INT64_C(16299260425), 709551616, &raw) != 0);
        CHECK(xfs_native_time_pack(INT64_MAX, 0, &raw) != 0);
        CHECK(xfs_native_time_pack(0, 1000000000, &raw) != 0);
        CHECK(xfs_native_time_pack(0, -1, &raw) != 0);

        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
                struct xfs_inode *ip = NULL;
                struct xfs_recovery *recovery = NULL;
                unsigned ss = sizes[i];
                unsigned char *agi = media + 2 * ss;
                unsigned char *tree = media + 9 * XFS_BLOCK_SIZE;
                unsigned char *inode;

                dev->bd_secsize = ss;
                dev->bd_nsectors = sizeof(recovery_disk.volatile_data) / ss;
                recovery_test_image(ss, 0, 0);
                recovery_test_be32(media, XFS_SB_BELKA);
                recovery_test_be64(media + 8, RECOVERY_MULTI_BLOCKS);
                recovery_test_be32(media + 88, 2);
                media[32] = 0x71;
                memcpy(secondary, media, ss);
                recovery_test_be32(agi + 20, 9);
                recovery_test_be32(agi + 24, 1);
                recovery_test_inode_tree(tree, 1);
                recovery_test_inode_record(tree + 16, 128, 62, UINT64_MAX - 3);
                inode = recovery_test_inode_core(media, 129, UINT32_MAX);
                recovery_test_be32(inode + 16, 1);
                recovery_test_be64(inode + 32, times[0].raw);
                recovery_test_be64(inode + 40, times[4].raw);
                recovery_test_be64(inode + 48, times[5].raw);

                memset(log, 0, RECOVERY_LOG_BLOCKS * XFS_BLOCK_SIZE);
                CHECK(xfs_log_encode_native_clean(log, XFS_BLOCK_SIZE, media + 32,
                    ss, ring, 32768) > 0);
                binval(dev);
                CHECK(xfs_super(xm) == 0 && xm->native);
                CHECK(xfs_clean_log(xm) == 0);
                CHECK(xfs_read_inode(xm, 129, &ip) == 0);
                if (ip != NULL) {
                        CHECK(ip->attr.va_atime.tv_sec == times[0].sec &&
                            ip->attr.va_atime.tv_nsec == times[0].nsec);
                        CHECK(ip->attr.va_mtime.tv_sec == times[4].sec &&
                            ip->attr.va_mtime.tv_nsec == times[4].nsec);
                        CHECK(ip->attr.va_ctime.tv_sec == times[5].sec &&
                            ip->attr.va_ctime.tv_nsec == times[5].nsec);
                        xfs_free_inode(ip);
                }
                CHECK(xfs_recovery_begin(xm, &recovery) == EALREADY && recovery == NULL);

                log[32] ^= 1;
                CHECK(xfs_clean_log(xm) == EIO);
                log[32] ^= 1;
                recovery_test_be32(secondary, XFS_SB_MAGIC);
                binval(dev);
                CHECK(xfs_super(xm) == EINVAL);
                recovery_test_be32(secondary, XFS_SB_BELKA);
                secondary[32] ^= 1;
                binval(dev);
                CHECK(xfs_super(xm) == EINVAL);
                secondary[32] ^= 1;
                recovery_test_be32(media, XFS_SB_MAGIC);
                binval(dev);
                CHECK(xfs_super(xm) == 0 && !xm->native);
                CHECK(xfs_clean_log(xm) == EOPNOTSUPP);

                recovery_test_be32(media, XFS_SB_BELKA);
                memset(log, 0, RECOVERY_LOG_BLOCKS * XFS_BLOCK_SIZE);
                CHECK(xfs_log_encode_clean(log, XFS_BLOCK_SIZE, media + 32, ss,
                    ring, 32768, first, first) > 0);
                binval(dev);
                CHECK(xfs_super(xm) == 0 && xm->native);
                CHECK(xfs_clean_log(xm) == EOPNOTSUPP);
                CHECK(xfs_recovery_begin(xm, &recovery) == EOPNOTSUPP && recovery == NULL);
                CHECK(recovery_disk.step == 0);
        }
        binval(dev);
        dev->bd_secsize = saved_secsize;
        dev->bd_nsectors = saved_sectors;
}

static int
cluster_test_read_page(struct vnode *vp, unsigned index, unsigned char *buf)
{
        struct iovec iov = { buf, XFS_BLOCK_SIZE };
        struct uio uio = {
                &iov, 1, (off_t)index * XFS_BLOCK_SIZE, XFS_BLOCK_SIZE,
                UIO_NOLIMIT, UIO_SYSSPACE, UIO_READ
        };
        int error = VOP_READ(vp, &uio, 0, kcred);

        CHECK(uio.uio_resid == (error == 0 ? 0 : XFS_BLOCK_SIZE));
        return error;
}

/*
 * Exercise ramp-up, read-ahead to the end of the written extent (file
 * pages 0-19; a hole follows), a seek, and a failure beyond the
 * demanded range.
 */
static void
test_xfs_read_ahead(struct vnode *vp, unsigned ss, unsigned char *buf)
{
        (void)pvn_trunc(vp, 0);
        recovery_disk.reads = 0;
        for (unsigned i = 0; i < 2; i++)
                CHECK(cluster_test_read_page(vp, i, buf) == 0 && buf[0] == 'a');
        CHECK(recovery_disk.reads == 2 && pvn_npages(vp) == 2);
        /* A two-page cluster, then pages 4-19 read ahead in one request. */
        CHECK(cluster_test_read_page(vp, 2, buf) == 0);
        CHECK(recovery_disk.reads == 4 && pvn_npages(vp) == 20);
        CHECK(cluster_test_read_page(vp, 3, buf) == 0);
        CHECK(cluster_test_read_page(vp, 4, buf) == 0 && buf[0] == 'a');
        CHECK(recovery_disk.reads == 4 && pvn_npages(vp) == 20);
        CHECK(cluster_test_read_page(vp, 19, buf) == 0 && buf[0] == 'a');
        CHECK(cluster_test_read_page(vp, 17, buf) == 0 && buf[0] == 'a');
        CHECK(recovery_disk.reads == 4 && pvn_npages(vp) == 20);

        /* The read-ahead fails; the demanded page is read alone. */
        (void)pvn_trunc(vp, 0);
        CHECK(cluster_test_read_page(vp, 0, buf) == 0);
        CHECK(cluster_test_read_page(vp, 1, buf) == 0);
        recovery_disk.fail_read = 67 * (XFS_BLOCK_SIZE / ss);
        CHECK(cluster_test_read_page(vp, 2, buf) == 0 && buf[0] == 'a');
        CHECK(cluster_test_read_page(vp, 3, buf) == EIO);
        CHECK(pvn_npages(vp) == 3);
}

/* Exercise the real vnode read and page cache with a faulting device. */
static void
test_xfs_cluster_read(struct xfs_mount *xm, unsigned ss)
{
        static const struct xfs_alloc_rec free_space[] = { { 200, 300 } };
        const uint64_t sectors = xm->dev->bd_nsectors;
        const unsigned secsize = xm->dev->bd_secsize;
        const size_t maxio = xm->dev->bd_maxio;
        const size_t bytes = ALLOC_TEST_BLOCKS * XFS_BLOCK_SIZE;
        const size_t request = 25 * XFS_BLOCK_SIZE;
        const off_t eof = 24 * XFS_BLOCK_SIZE + 37;
        struct vfs vfs = { .vfs_data = xm, .vfs_flag = VFS_RDONLY };
        struct vnode *vp = NULL;
        unsigned char *media = kmem_alloc(bytes, KM_SLEEP);
        unsigned char *inode = media + 194 * 256;
        unsigned char *buf = kmem_alloc(request, KM_SLEEP);

        recovery_disk.large = media;
        recovery_disk.large_durable = kmem_alloc(bytes, KM_SLEEP);
        recovery_disk.large_size = bytes;
        xm->dev->bd_secsize = ss;
        xm->dev->bd_nsectors = bytes / ss;
        xm->dev->bd_maxio = 64 * 1024;
        recovery_test_mixed_reclaim_image(ss, 0, 20, 0);
        media[101] |= XFS_V4_ALIGN;
        memcpy(recovery_disk.large_durable, media, bytes);
        recovery_disk.fail = recovery_disk.step = 0;
        CHECK(xfs_recover(xm) == 0);
        alloc_test_image(media, ss, free_space, 1);
        recovery_test_be64(inode + 56, (uint64_t)eof);
        recovery_test_be64(inode + 64, 24);
        recovery_test_be32(inode + 76, 3);
        recovery_test_extent_record(inode + XFS_INODE_CORE, 0, 64, 20, 0);
        recovery_test_extent_record(inode + XFS_INODE_CORE + 16, 21, 100, 2, 1);
        recovery_test_extent_record(inode + XFS_INODE_CORE + 32, 23, 110, 2, 0);
        memset(media + 64 * XFS_BLOCK_SIZE, 'a', 20 * XFS_BLOCK_SIZE);
        memset(media + 100 * XFS_BLOCK_SIZE, 0xee, 2 * XFS_BLOCK_SIZE);
        memset(media + 110 * XFS_BLOCK_SIZE, 'z', 2 * XFS_BLOCK_SIZE);
        binval(xm->dev);
        CHECK(xfs_super(xm) == 0);
        xm->vfs = &vfs;
        mutex_init(&xm->lock, "xfs read test");
        CHECK(xfs_vget(xm, 194, &vp) == 0);
        if (vp != NULL) {
                struct page *pp = NULL;
                const uint64_t bad = 65 * (XFS_BLOCK_SIZE / ss);
                struct iovec iov = { buf, request };
                struct uio uio = {
                        &iov, 1, 0, (ssize_t)request, UIO_NOLIMIT, UIO_SYSSPACE, UIO_READ
                };

                recovery_disk.trace_reads = 1;
                recovery_disk.fail_read = bad;
                recovery_disk.reads = 0;
                CHECK(VOP_READ(vp, &uio, 0, kcred) == EIO);
                CHECK(uio.uio_offset == XFS_BLOCK_SIZE && pvn_npages(vp) == 1);
                CHECK(recovery_disk.first_read_bytes == 16 * XFS_BLOCK_SIZE);
                (void)pvn_trunc(vp, 0);

                iov = (struct iovec){ buf, request };
                uio = (struct uio){
                        &iov, 1, 0, (ssize_t)request, UIO_NOLIMIT, UIO_SYSSPACE, UIO_READ
                };
                memset(buf, 0xff, request);
                recovery_disk.fail_read = UINT64_MAX;
                recovery_disk.reads = 0;
                CHECK(VOP_READ(vp, &uio, 0, kcred) == 0);
                CHECK(uio.uio_offset == eof && buf[eof] == 0xff);
                CHECK(recovery_disk.reads == 3 &&
                    recovery_disk.first_read_bytes == 16 * XFS_BLOCK_SIZE);
                for (size_t i = 0; i < (size_t)eof; i++) {
                        unsigned char want = i < 20 * XFS_BLOCK_SIZE ? 'a' :
                            i < 23 * XFS_BLOCK_SIZE ? 0 : 'z';

                        if (buf[i] != want) {
                                CHECK(0);
                                break;
                        }
                }
                CHECK(VOP_READ(vp, &uio, 0, kcred) == 0 && uio.uio_offset == eof);
                CHECK(VOP_GETPAGE(vp, eof, &pp, kcred) == EFAULT);
                CHECK(VOP_GETPAGE(vp, eof - 1, &pp, kcred) == 0);
                if (pp != NULL) {
                        const unsigned char *data = page_to_kva(pp);

                        CHECK(data[36] == 'z' && data[37] == 0 &&
                            data[XFS_BLOCK_SIZE - 1] == 0);
                        page_rele(pp);
                }
                CHECK(recovery_disk.reads == 3);
                test_xfs_read_ahead(vp, ss, buf);
                recovery_disk.trace_reads = 0;
                VN_RELE(vp);
                vn_purge_vfs(&vfs);
        }
        xm->vfs = NULL;
        binval(xm->dev);
        kmem_free(recovery_disk.large_durable, bytes);
        recovery_disk.large = recovery_disk.large_durable = NULL;
        recovery_disk.large_size = 0;
        xm->dev->bd_secsize = secsize;
        xm->dev->bd_nsectors = sectors;
        xm->dev->bd_maxio = maxio;
        kmem_free(buf, request);
        kmem_free(media, bytes);
}

static void
test_xfs_recovery_io(void)
{
        static const struct blkdev_ops ops = {
                recovery_test_read, recovery_test_write, recovery_test_flush,
                NULL
        };
        static struct blkdev testdev = {
                .bd_name = "xfsreplaytest", .bd_maxio = XFS_BLOCK_SIZE, .bd_ops = &ops
        };
        static const unsigned char data[XFS_BLOCK_SIZE] = { 0xa5 };
        const unsigned base = RECOVERY_LOG_FIRST * XFS_BLOCK_SIZE;
        struct xfs_mount *xm = kmem_zalloc(sizeof(*xm), KM_SLEEP);

        testdev.bd_secsize = 512;
        testdev.bd_nsectors = RECOVERY_BLOCKS * XFS_BLOCK_SIZE / 512;
        xm->dev = &testdev;
        CHECK(blkdev_register_name(&testdev) == 0);
        test_xfs_native_reader(xm);
        test_xfs_log_walk(xm);
        test_xfs_unpublished_head(xm);
        test_xfs_buffer_replay(xm);
        test_xfs_inode_replay(xm);
        test_xfs_deferred_replay(xm);
        test_xfs_unlinked_validation(xm);
        test_xfs_orphan_reclaim(xm);
        test_xfs_mixed_reclaim(xm);
        test_xfs_recover_driver(xm);
        test_xfs_live_commit(xm);
        test_xfs_live_truncate(xm);
        test_xfs_live_free_space(xm);
        test_xfs_live_write(xm);
        test_xfs_cluster_read(xm, 512);
        test_xfs_cluster_read(xm, 4096);
        test_xfs_live_bmap(xm);
        test_xfs_live_create(xm);
        test_xfs_live_chunk(xm);
        test_xfs_live_remove(xm);
        test_xfs_dir_block_edits();
        test_xfs_live_dirs(xm);
        test_xfs_live_names(xm);
        test_xfs_orphan_extent_reclaim(xm, 0);
        test_xfs_orphan_extent_reclaim(xm, 1);
        test_xfs_orphan_attr_reclaim(xm);
        test_xfs_orphan_symlink_reclaim(xm);
        test_xfs_orphan_dir_reclaim(xm);
        test_xfs_special_inode_replay(xm);
        test_xfs_special_orphan_reclaim(xm);
        test_xfs_logged_inode_free(xm);
        test_xfs_retire_orphan_chunk(xm);
        test_xfs_retire_nonroot_chunk(xm);
        test_xfs_generated_checkpoint(xm);
        test_xfs_root_free(xm);
        test_xfs_free_batch(xm);
        test_xfs_free_root_split(xm);
        test_xfs_free_two_level(xm);
        test_xfs_free_mixed_depth(xm);
        test_xfs_collapse_roots(xm);
        test_xfs_resize_leaves(xm);
        test_xfs_refill_agfl(xm);
        test_xfs_free_deep(xm);
        test_xfs_deep_growth(xm);
        test_xfs_deep_parent_split(xm);
        test_xfs_deep_root_growth(xm, 0);
        test_xfs_deep_root_growth(xm, 1);
        test_xfs_batch_leaf_growth(xm);
        test_xfs_late_refill(xm);
        test_xfs_deep_retirement(xm);
        test_xfs_batch_leaf_retirement(xm);
        test_xfs_deep_parent_retirement(xm);
        test_xfs_cross_group_free(xm);
        test_xfs_lazy_counts(xm);
        for (unsigned scenario = 0; scenario < 3; scenario++) {
                unsigned ss = scenario == 2 ? 4096 : 512;
                int wrap = scenario == 0;
                uint64_t order[] = { UINT64_MAX, RECOVERY_HOME * XFS_BLOCK_SIZE,
                    UINT64_MAX, base, UINT64_MAX,
                    base + RECOVERY_LOG_BLOCKS * XFS_BLOCK_SIZE - 512, UINT64_MAX };
                unsigned steps = 7;
                struct xfs_recovery *r;
                struct xfs_recovery_write write = {
                        RECOVERY_HOME * XFS_BLOCK_SIZE / ss, 1, data
                };

                testdev.bd_secsize = ss;
                testdev.bd_nsectors = RECOVERY_BLOCKS * XFS_BLOCK_SIZE / ss;
                if (ss == 4096) {
                        order[3] = base + (RECOVERY_LOG_BLOCKS - 1) * XFS_BLOCK_SIZE;
                        order[4] = UINT64_MAX;
                        steps = 5;
                } else if (wrap) {
                        recovery_test_image(ss, 1, wrap);
                        CHECK(xfs_recovery_begin(xm, &r) == ENOSPC);
                        CHECK(r == NULL && recovery_disk.step == 0);
                } else {
                        order[3] = base + RECOVERY_LOG_BLOCKS * XFS_BLOCK_SIZE - 1024;
                        order[5] = order[3] - 512;
                }
                for (unsigned fail = 0; fail <= steps; fail++) {
                        recovery_test_image(ss, 0, wrap);
                        recovery_disk.fail = fail;
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                break;
                        CHECK(blkdev_claim(&testdev, BLKDEV_RAW_READ) == EBUSY);
                        struct xfs_recovery_write bad = { base / ss, 1, data };
                        struct recovery_test_visits visits = { 0, 0 };

                        CHECK(xfs_recovery_write(r, &write, 1) == EINVAL);
                        CHECK(xfs_recovery_walk(r, recovery_test_visit, &visits) == 0);
                        CHECK(visits.count == 1);

                        CHECK(xfs_recovery_write(r, &bad, 1) == EINVAL);
                        CHECK(recovery_disk.step == 0);
                        CHECK(xfs_recovery_write(r, &write, 1) == (fail ? EIO : 0));
                        CHECK(recovery_disk.step == (fail ? fail : steps));
                        CHECK(memcmp(order, recovery_disk.steps,
                            (fail ? fail : steps) * sizeof(order[0])) == 0);
                        CHECK(xfs_recovery_write(r, &write, 1) == EALREADY);
                        xfs_recovery_end(r);
                        memcpy(recovery_disk.volatile_data, recovery_disk.durable,
                            sizeof(recovery_disk.durable));
                        CHECK(recovery_disk.durable[RECOVERY_HOME * XFS_BLOCK_SIZE] ==
                            (fail && fail <= 3 ? 0 : 0xa5));
                        CHECK((xfs_clean_log(xm) == 0) == (fail == 0));
                        if (ss != 512 || fail < 6)
                                continue;

                        /* Reject unrelated data with the same cycle stamps. */
                        unsigned char *body = recovery_disk.volatile_data + order[3];
                        unsigned char *header = recovery_disk.volatile_data + order[5];

                        body[20] ^= 1;
                        CHECK(xfs_recovery_begin(xm, &r) == EIO && r == NULL);
                        body[20] ^= 1;
                        header[3] = 1;
                        CHECK(xfs_recovery_begin(xm, &r) == EIO && r == NULL);
                        header[3] = 0;

                        recovery_disk.step = recovery_disk.fail = 0;
                        CHECK(xfs_recovery_begin(xm, &r) == 0);
                        if (r == NULL)
                                continue;
                        CHECK(xfs_recovery_walk(r, recovery_test_visit, &visits) == 0);
                        CHECK(visits.count == 2);
                        CHECK(xfs_recovery_write(r, &write, 1) == 0);
                        CHECK(recovery_disk.step == steps);
                        xfs_recovery_end(r);
                        CHECK(xfs_clean_log(xm) == 0);
                }
        }
        kmem_free(xm, sizeof(*xm));
}

int
selftest_dev(void)
{
        static const char *const disks[] = { "vd0", "nvd0", "sd0", "ud0",
            "ud1" };

        failures = 0;
        test_pci();
        test_random();
        test_siphash();
        test_crc32();
        failures += fbcons_selftest();
        failures += pckbd_selftest();
        failures += ukbd_selftest();
        failures += evdev_selftest();
        failures += ums_selftest();
        failures += uhid_selftest();
        test_usb();
        test_usb_audio();
        /* The same disk image on each kind of disk (Makefile, QEMU_FLAGS). */
        for (size_t i = 0; i < sizeof(disks) / sizeof(disks[0]); i++) {
                test_block_io(disks[i]);
                test_concurrent_reads();
        }
        test_partitions();
        test_xfs_recovery_io();
        test_recovery("nvd0");
        test_recovery("sd0");
        test_recovery_busy("nvd0");
        test_recovery_busy("sd0");
        test_ncq_error("sd0");
        return failures;
}

/* Network devices registered (not gone) now: e1000g, rtl8139, rge, vionet. */
static int
netdevs(char (*names)[16], int max)
{
        int n = 0;

        for (int i = 0; i < nstrdev; i++) {
                const struct strdev *d = &strdevsw[i];

                if (d->d_gone || (d->d_major != DEV_VIONET_MAJOR &&
                    d->d_major != DEV_E1000G_MAJOR &&
                    d->d_major != DEV_RTL8139_MAJOR &&
                    d->d_major != DEV_RGE_MAJOR))
                        continue;
                if (names != NULL && n < max)
                        memcpy(names[n], d->d_name, sizeof(names[n]));
                n++;
        }
        return n;
}

/*
 * Network drivers let go of their functions and take them again, as a
 * user claim has them do (pci_detach, pci_reattach): each e1000g,
 * rtl8139, rge and virtio-net function whose interface no stream has open.
 * Its interface goes while it is let go, and every one is back under
 * its name after. Run before the process tests, whose ethertest then
 * drives the drivers attached anew.
 */
int selftest_detach(void);

int
selftest_detach(void)
{
        char names[16][16];
        int cycled = 0, before = netdevs(names, 16);

        failures = 0;
        for (unsigned int i = 0; i < pci_ndevices(); i++) {
                struct pci_dev *pd = pci_device(i);

                if (pd->pd_driver == NULL ||
                    (strcmp(pd->pd_driver, "e1000g") != 0 &&
                    strcmp(pd->pd_driver, "rtl8139") != 0 &&
                    strcmp(pd->pd_driver, "rge") != 0 &&
                    !(strcmp(pd->pd_driver, "virtio") == 0 &&
                    pd->pd_device == 0x1041)))
                        continue;
                if (pci_detach(pd) != 0)
                        continue;               /* in use: plumbed */
                if (pd->pd_driver != NULL || pd->pd_softc != NULL ||
                    netdevs(NULL, 0) != before - 1) {
                        printf("selftest: %s:%d: %u:%02u.%u is not let go\n",
                            __FILE__, __LINE__, pd->pd_bus, pd->pd_dev,
                            pd->pd_fn);
                        failures++;
                }
                pci_reattach(pd);
                if (pd->pd_driver == NULL || pd->pd_softc == NULL ||
                    netdevs(NULL, 0) != before) {
                        printf("selftest: %s:%d: %u:%02u.%u did not come "
                            "back\n", __FILE__, __LINE__, pd->pd_bus,
                            pd->pd_dev, pd->pd_fn);
                        failures++;
                }
                cycled++;
        }
        for (int k = 0; k < before && k < 16; k++) {
                if (strdev_find(names[k]) == NULL) {
                        printf("selftest: %s:%d: %s is not back\n", __FILE__,
                            __LINE__, names[k]);
                        failures++;
                }
        }
        if (cycled < 3) {
                printf("selftest: %s:%d: only %d network functions let go\n",
                    __FILE__, __LINE__, cycled);
                failures++;
        }
        printf("selftest: %d network functions let go and taken again\n",
            cycled);
        return failures;
}
