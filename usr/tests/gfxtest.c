/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-01
 * SPDX-License-Identifier: MIT
 */

/*
 * gfxtest: libgfx, short of a GPU. An EDID made here is parsed (its
 * name, its preferred 1920 by 1080 timing, and its established and
 * standard ones among the DMT modes), and one with a bad checksum
 * refused; the DMT lookups; I2C by bit-banging against a simulated
 * EEPROM at DDC's address, read as DDC reads an EDID, and an address
 * no one answers. Then the device calls on QEMU's edu device: its
 * registers, DMA memory (contiguous and scattered, their pages, a
 * descriptor, the usage), its MSI and its line waited for, the line
 * unmasked, and the watchdog. Prints "gfxtest: N failures".
 *
 * gfxtest path claims the function at path instead, whatever it is (a
 * GPU on real hardware, where no QEMU device stands in), and checks
 * only what any claim should give: its DMA and interrupts remapped,
 * enabled, BAR 0 mapped, scattered DMA memory in one device range below
 * 4 GB, its MSI, and no IOMMU faults.
 */

#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE

#include <sys/ioctl.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../lib/libgfx/gfx.h"

static int failures;

#define CHECK(e)                                                        \
        do {                                                            \
                if (!(e)) {                                             \
                        printf("gfxtest: %d: %s\n", __LINE__, #e);      \
                        failures++;                                     \
                }                                                       \
        } while (0)

/* --- An EDID, made here. --- */

static uint8_t edid[GFX_EDID_LEN];

static void
make_edid(void)
{
        static const uint8_t header[8] = {
                0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00
        };
        /* 1920 by 1080 at 60 Hz: 148.5 MHz, blanking 280 and 45. */
        static const uint8_t dtd[18] = {
                0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40,
                0x58, 0x2c, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x1e
        };
        static const uint8_t name[18] = {
                0x00, 0x00, 0x00, 0xfc, 0x00, 'B', 'e', 'l', 'k', 'a',
                ' ', 't', 'e', 's', 't', 0x0a, 0x20, 0x20
        };
        uint16_t id = 2 << 10 | 12 << 5 | 11;          /* "BLK" */
        unsigned int sum = 0;

        memset(edid, 0, sizeof(edid));
        memcpy(edid, header, 8);
        edid[8] = (uint8_t)(id >> 8);
        edid[9] = (uint8_t)id;
        edid[10] = 0x34;
        edid[11] = 0x12;
        edid[12] = 42;
        edid[18] = 1;
        edid[19] = 4;
        edid[21] = 52;
        edid[22] = 29;
        edid[35] = 0x21;                /* 640x480@60, 800x600@60 */
        edid[36] = 0x08;                /* 1024x768@60 */
        edid[38] = (uint8_t)(1280 / 8 - 31);
        edid[39] = 0x80;                /* 5:4, 60 Hz: 1280x1024 */
        for (int i = 1; i < 8; i++)
                edid[38 + 2 * i] = edid[39 + 2 * i] = 0x01;
        memcpy(edid + 54, dtd, 18);
        memcpy(edid + 72, name, 18);
        edid[90 + 3] = 0x10;            /* dummy descriptors */
        edid[108 + 3] = 0x10;
        for (int i = 0; i < 127; i++)
                sum += edid[i];
        edid[127] = (uint8_t)(256 - (sum & 0xff));
}

static int
has_mode(const struct gfx_edid *e, unsigned int w, unsigned int h,
    unsigned int hz)
{
        const struct gfx_mode *m = gfx_dmt_find(w, h, hz);

        for (unsigned int i = 0; m != NULL && i < e->ge_nmodes; i++)
                if (memcmp(&e->ge_modes[i], m, sizeof(*m)) == 0)
                        return 1;
        return 0;
}

static void
edid_test(void)
{
        struct gfx_edid e;
        const struct gfx_mode *fhd = gfx_dmt_find(1920, 1080, 60);
        uint8_t bad[GFX_EDID_LEN];

        make_edid();
        CHECK(gfx_edid_parse(edid, sizeof(edid), &e) == 0);
        CHECK(strcmp(e.ge_vendor, "BLK") == 0 && e.ge_product == 0x1234 &&
            e.ge_serial == 42 && e.ge_version == 1 && e.ge_revision == 4 &&
            e.ge_width_cm == 52 && e.ge_height_cm == 29);
        CHECK(strcmp(e.ge_name, "Belka test") == 0);
        CHECK(e.ge_has_preferred && fhd != NULL &&
            memcmp(&e.ge_preferred, fhd, sizeof(*fhd)) == 0);
        CHECK(e.ge_nmodes == 5 && has_mode(&e, 640, 480, 60) &&
            has_mode(&e, 800, 600, 60) && has_mode(&e, 1024, 768, 60) &&
            has_mode(&e, 1280, 1024, 60) && has_mode(&e, 1920, 1080, 60));
        memcpy(bad, edid, sizeof(bad));
        bad[127]++;
        CHECK(gfx_edid_parse(bad, sizeof(bad), &e) < 0 && errno == EINVAL);
        bad[127]--;
        bad[0] = 1;
        CHECK(gfx_edid_parse(bad, sizeof(bad), &e) < 0 && errno == EINVAL);
}

static void
dmt_test(void)
{
        const struct gfx_mode *m;

        CHECK((m = gfx_dmt_find(640, 480, 72)) != NULL &&
            m->gm_clock == 31500 && m->gm_htotal == 832);
        CHECK((m = gfx_dmt_find(640, 480, 0)) != NULL &&
            m->gm_clock == 25175);
        CHECK((m = gfx_dmt_find(1024, 768, 60)) != NULL &&
            gfx_mode_refresh(m) / 100 == 600 &&
            (m->gm_flags & (GFX_MODE_PHSYNC | GFX_MODE_PVSYNC)) == 0);
        CHECK(gfx_dmt_find(1000, 1000, 60) == NULL);
        CHECK(gfx_dmt_find(800, 600, 61) != NULL);      /* 60.32 */
        CHECK(gfx_dmt_find(800, 600, 66) == NULL);
}

/* --- A simulated EEPROM on I2C, answering at 0x50. --- */

enum { S_IDLE, S_RX, S_RX_ACK, S_TX, S_TX_ACK };

static struct {
        int     scl, sda;               /* the master's */
        int     slave_sda;              /* the slave's: 0 pulls it low */
        int     state, nbits, addrphase, addressed, reading, acked;
        uint8_t byte;
        unsigned int offset;
} bus;

static int
bus_sda(void)
{
        return bus.sda && bus.slave_sda;
}

static void
slave_drive_bit(void)
{
        bus.slave_sda = (bus.byte >> (7 - bus.nbits)) & 1;
}

/* The clock fell: the slave changes what it drives. */
static void
slave_scl_fell(void)
{
        switch (bus.state) {
        case S_RX:
                if (bus.nbits < 8)
                        break;
                if (bus.addrphase) {
                        bus.addrphase = 0;
                        bus.addressed = (bus.byte >> 1) == 0x50;
                        bus.reading = bus.byte & 1;
                } else if (bus.addressed) {
                        bus.offset = bus.byte;
                }
                if (!bus.addressed) {
                        bus.state = S_IDLE;     /* no acknowledgment */
                        break;
                }
                bus.slave_sda = 0;
                bus.state = S_RX_ACK;
                break;
        case S_RX_ACK:
                bus.slave_sda = 1;
                bus.nbits = 0;
                bus.byte = 0;
                if (bus.reading) {
                        bus.byte = edid[bus.offset++ % GFX_EDID_LEN];
                        bus.state = S_TX;
                        slave_drive_bit();
                } else {
                        bus.state = S_RX;
                }
                break;
        case S_TX:
                if (++bus.nbits < 8) {
                        slave_drive_bit();
                } else {
                        bus.slave_sda = 1;
                        bus.state = S_TX_ACK;
                }
                break;
        case S_TX_ACK:
                if (!bus.acked) {
                        bus.state = S_IDLE;     /* the last byte */
                        break;
                }
                bus.byte = edid[bus.offset++ % GFX_EDID_LEN];
                bus.nbits = 0;
                bus.state = S_TX;
                slave_drive_bit();
                break;
        default:
                break;
        }
}

/* The clock rose: the slave samples what the master drives. */
static void
slave_scl_rose(void)
{
        if (bus.state == S_RX) {
                bus.byte = (uint8_t)(bus.byte << 1 | bus_sda());
                bus.nbits++;
        } else if (bus.state == S_TX_ACK) {
                bus.acked = !bus_sda();         /* acted on at the fall */
        }
}

static void
set_scl(void *arg, int v)
{
        (void)arg;
        if (v == bus.scl)
                return;
        bus.scl = v;
        if (v)
                slave_scl_rose();
        else
                slave_scl_fell();
}

static void
set_sda(void *arg, int v)
{
        int before = bus_sda();

        (void)arg;
        bus.sda = v;
        if (!bus.scl)
                return;
        if (before && !bus_sda()) {             /* a start */
                bus.state = S_RX;
                bus.nbits = 0;
                bus.byte = 0;
                bus.addrphase = 1;
                bus.addressed = 0;
                bus.slave_sda = 1;
        } else if (!before && bus_sda()) {      /* a stop */
                bus.state = S_IDLE;
                bus.slave_sda = 1;
        }
}

static int
get_scl(void *arg)
{
        (void)arg;
        return bus.scl;
}

static int
get_sda(void *arg)
{
        (void)arg;
        return bus_sda();
}

static void
no_delay(void *arg)
{
        (void)arg;
}

static void
i2c_test(void)
{
        const struct gfx_i2c i = {
                set_scl, set_sda, get_scl, get_sda, no_delay, NULL
        };
        uint8_t got[GFX_EDID_LEN], two[2], off = 126;

        bus.scl = bus.sda = bus.slave_sda = 1;
        bus.state = S_IDLE;
        memset(got, 0, sizeof(got));
        CHECK(gfx_ddc_read_edid(&i, got) == 0 &&
            memcmp(got, edid, sizeof(got)) == 0);
        CHECK(gfx_i2c_xfer(&i, 0x50, &off, 1, two, 2) == 0 &&
            two[0] == edid[126] && two[1] == edid[127]);
        CHECK(gfx_i2c_xfer(&i, 0x51, &off, 1, two, 2) < 0 && errno == EIO);
        CHECK(bus.scl == 1 && bus_sda() == 1);  /* left idle */
}

/* --- The device calls, on edu. --- */

#define EDU_ID          0x00
#define EDU_IRQRAISE    0x60
#define EDU_IRQACK      0x64

static void
dev_test(void)
{
        char path[64];
        struct gfx_dev *gd;
        struct gfx_dma *c, *s;
        uint64_t counts[1], pinned, limit;
        int fd;

        if (gfx_find(0x1234, 0x11e8, 0xff, path, sizeof(path)) != 0) {
                printf("gfxtest: no edu device\n");
                failures++;
                return;
        }
        CHECK((gd = gfx_open(path)) != NULL);
        if (gd == NULL)
                return;
        if ((gd->gd_info.pi_flags & PCI_INFO_REMAPPED) == 0 ||
            (gd->gd_info.pi_flags & PCI_INFO_INTREMAP) == 0) {
                CHECK(gfx_enable(gd) < 0 && errno == EPERM);
                gfx_close(gd);
                return;                 /* the rest needs the IOMMU */
        }
        CHECK(gfx_enable(gd) == 0);
        CHECK(gfx_cfg_read(gd, 0, 2) == 0x1234);
        CHECK(gfx_map(gd, 0, GFX_MAP_UC) != NULL &&
            (gfx_rd32(&gd->gd_bar[0], EDU_ID) & 0xff) == 0xed);

        CHECK((c = gfx_dma_alloc(gd, 65536, (1u << 28) - 1, 0)) != NULL &&
            c->gdm_npages == 16 && c->gdm_pages[1] == c->gdm_dva + 4096);
        CHECK((s = gfx_dma_alloc(gd, 1 << 20, 0, GFX_DMA_SG)) != NULL &&
            s->gdm_npages == 256 && s->gdm_pages[0] == s->gdm_dva);
        if (c != NULL && s != NULL) {
                c->gdm_va[65535] = 0x5a;
                s->gdm_va[(1 << 20) - 1] = 0xa5;
                CHECK(c->gdm_va[65535] == 0x5a &&
                    s->gdm_va[(1 << 20) - 1] == 0xa5);
                CHECK((fd = gfx_dma_export(gd, s)) >= 0);
                if (fd >= 0)
                        close(fd);
                CHECK(gfx_dma_usage(gd, &pinned, &limit) == 0 &&
                    pinned == 65536 + (1 << 20) && limit > pinned);
                gfx_dma_free(gd, c);
                gfx_dma_free(gd, s);
                CHECK(gfx_dma_usage(gd, &pinned, &limit) == 0 &&
                    pinned == 0);
        }

        CHECK(gfx_irq_open(gd, 1, 0) == 1 && !gd->gd_intx);
        CHECK(gfx_irq_wait(gd, 0, counts, 1) == 0);
        gfx_wr32(&gd->gd_bar[0], EDU_IRQRAISE, 1);
        CHECK(gfx_irq_wait(gd, 2000, counts, 1) == 1 && counts[0] >= 1);
        gfx_wr32(&gd->gd_bar[0], EDU_IRQACK, 1);
        CHECK(gfx_watchdog(gd, 5000) == 0 && gfx_pet(gd) == 0);
        gfx_close(gd);

        /* Its line, in a claim of its own. */
        CHECK((gd = gfx_open(path)) != NULL);
        if (gd == NULL)
                return;
        CHECK(gfx_enable(gd) == 0 && gfx_map(gd, 0, GFX_MAP_UC) != NULL);
        CHECK(gfx_irq_open(gd, 1, GFX_IRQ_INTX) == 1 && gd->gd_intx);
        gfx_wr32(&gd->gd_bar[0], EDU_IRQRAISE, 1);
        CHECK(gfx_irq_wait(gd, 2000, counts, 1) == 1 && counts[0] == 1);
        gfx_wr32(&gd->gd_bar[0], EDU_IRQACK, 1);
        CHECK(gfx_irq_unmask(gd) == 0);
        CHECK(gfx_irq_wait(gd, 300, counts, 1) == 0);
        gfx_close(gd);
}


/*
 * --- A claim of the function at path, whatever it is (gfxtest path):
 * for a device that has no test of its own here, a GPU on real
 * hardware above all. Its DMA and interrupts remapped, enabled, BAR 0
 * mapped, scattered DMA memory with a contiguous device range below
 * 4 GB, its MSI, and no IOMMU faults a second later. ---
 */
static void
claim_test(const char *path)
{
        struct gfx_dev *gd;
        struct gfx_dma *s;
        struct pci_ioinfo pi;
        uint64_t pinned, limit;
        int remapped;

        CHECK((gd = gfx_open(path)) != NULL);
        if (gd == NULL)
                return;
        printf("gfxtest: %s: %04x:%04x, flags %#x\n", path,
            gd->gd_info.pi_vendor, gd->gd_info.pi_device,
            gd->gd_info.pi_flags);
        remapped = (gd->gd_info.pi_flags & PCI_INFO_REMAPPED) != 0 &&
            (gd->gd_info.pi_flags & PCI_INFO_INTREMAP) != 0;
        CHECK(remapped);
        if (!remapped) {
                gfx_close(gd);
                return;
        }
        CHECK(gfx_enable(gd) == 0);
        CHECK(gfx_map(gd, 0, GFX_MAP_UC) != NULL);
        CHECK((s = gfx_dma_alloc(gd, 1 << 20, UINT32_MAX,
            GFX_DMA_SG | GFX_DMA_IOVA)) != NULL &&
            s->gdm_npages == 256 && s->gdm_dva + (1 << 20) - 1 <= UINT32_MAX);
        if (s != NULL) {
                for (size_t i = 1; i < s->gdm_npages; i++)
                        if (s->gdm_pages[i] != s->gdm_dva + i * 4096) {
                                CHECK(!"the device range is contiguous");
                                break;
                        }
                gfx_dma_free(gd, s);
        }
        CHECK(gfx_dma_usage(gd, &pinned, &limit) == 0 && pinned == 0);
        CHECK(gfx_irq_open(gd, 1, 0) == 1);
        sleep(1);
        CHECK(ioctl(gd->gd_fd, PCIIOC_INFO, &pi) == 0 && pi.pi_faults == 0);
        gfx_close(gd);
}

int
main(int argc, char **argv)
{
        if (argc == 2) {
                claim_test(argv[1]);
                printf("gfxtest: %d failures\n", failures);
                return failures;
        }
        edid_test();
        dmt_test();
        i2c_test();
        dev_test();
        printf("gfxtest: %d failures\n", failures);
        return failures;
}
