/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel ICH AC'97 link, primary codec and PCM-out bus master, playing
 * the audio device's ring (audio.h) at 48 kHz: a descriptor a period,
 * each with an interrupt at its end. The output level is the codec's
 * master volume.
 */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <machine/atomic.h>
#include <machine/cpufunc.h>
#include <machine/param.h>

#include <vm/page.h>

#include "dev/audio/audio.h"

#define AC97_RESET          0x00
#define AC97_MASTER         0x02
#define AC97_PCM            0x18
#define AC97_POWER          0x26
#define AC97_EXT_CTRL       0x2a
#define AC97_VENDOR1        0x7c
#define AC97_VENDOR2        0x7e

#define ICH_PI_CR           0x0b
#define ICH_PO_BDBAR        0x10
#define ICH_PO_CIV          0x14
#define ICH_PO_LVI          0x15
#define ICH_PO_SR           0x16
#define ICH_PO_PICB         0x18
#define ICH_PO_CR           0x1b
#define ICH_MC_CR           0x2b
#define ICH_GLOB_CNT        0x2c
#define ICH_GLOB_STA        0x30
#define ICH_CAS             0x34

#define ICH_COLD_RESET_N    (1u << 1)
#define ICH_PRIMARY_READY   (1u << 8)
#define ICH_RUN             (1u << 0)
#define ICH_RESET           (1u << 1)
#define ICH_LVBIE           (1u << 2)
#define ICH_IOCE            (1u << 4)
#define ICH_NBD             32          /* buffer descriptors */
#define AC97_STEP           150         /* 1.5 dB, in hundredths */
#define ICH_DCH             (1u << 0)
#define ICH_LVBCI           (1u << 2)
#define ICH_BCIS            (1u << 3)
#define ICH_FIFOE           (1u << 4)
#define ICH_BD_IOC          (1u << 31)

struct ac97 {
        struct audio_device ac_audio;
        struct pci_dev *ac_pci;
        uint16_t ac_mixer, ac_bus;
        struct page *ac_bdl;
        uint32_t *ac_bdlva;
        paddr_t ac_bdlpa;
        uint8_t ac_period[ICH_NBD];     /* each descriptor's; au_spin */
        unsigned int ac_civ;            /* the first not yet pointed on */
};

static int
ac97_codec_ready(const struct ac97 *sc)
{
        for (int i = 0; i < 1000; i++) {
                if ((inb(sc->ac_bus + ICH_CAS) & 1) == 0)
                        return 1;
                drv_usecwait(10);
        }
        return 0;
}

static uint16_t
ac97_read(const struct ac97 *sc, unsigned int reg)
{
        return ac97_codec_ready(sc) ? inw(sc->ac_mixer + reg) : UINT16_MAX;
}

static int
ac97_write(const struct ac97 *sc, unsigned int reg, uint16_t value)
{
        if (!ac97_codec_ready(sc))
                return ETIMEDOUT;
        outw(sc->ac_mixer + reg, value);
        return 0;
}

static int
ac97_pcm_reset(const struct ac97 *sc)
{
        int i;

        outb(sc->ac_bus + ICH_PO_CR, 0);
        for (i = 0; i < 1000; i++) {
                if ((inw(sc->ac_bus + ICH_PO_SR) & ICH_DCH) != 0)
                        break;
                drv_usecwait(10);
        }
        if (i == 1000)
                return ETIMEDOUT;
        outb(sc->ac_bus + ICH_PO_CR, ICH_RESET);
        for (i = 0; i < 1000; i++) {
                if ((inb(sc->ac_bus + ICH_PO_CR) & ICH_RESET) == 0)
                        return 0;
                drv_usecwait(10);
        }
        return ETIMEDOUT;
}

/*
 * The 32 descriptors go round whatever the ring's periods: each one,
 * once played, is pointed at the period it plays 32 descriptors on.
 * Under au_spin, as ao_pos reads them.
 */
static void
ac97_point(struct ac97 *sc, unsigned int entry, unsigned int period)
{
        struct audio_device *dev = &sc->ac_audio;

        sc->ac_period[entry] = (uint8_t)period;
        sc->ac_bdlva[2 * entry] = (uint32_t)(dev->au_ringpa +
            (paddr_t)period * dev->au_periodbytes);
        sc->ac_bdlva[2 * entry + 1] = (dev->au_periodbytes / 2) | ICH_BD_IOC;
}

static int
ac97_setvol(struct audio_device *dev)
{
        struct ac97 *sc = (struct ac97 *)dev;
        uint16_t att = (uint16_t)(-dev->au_vol.av_level / AC97_STEP);

        return ac97_write(sc, AC97_MASTER, (uint16_t)((dev->au_vol.av_mute ?
            0x8000 : 0) | att << 8 | att));
}

static int
ac97_start(struct audio_device *dev)
{
        struct ac97 *sc = (struct ac97 *)dev;
        unsigned int periods = dev->au_params.ap_periods;
        int error = ac97_pcm_reset(sc);

        if (error == 0)
                error = ac97_setvol(dev);
        if (error != 0)
                return error;
        for (unsigned int i = 0; i < ICH_NBD; i++)
                ac97_point(sc, i, i % periods);
        sc->ac_civ = 0;
        membar_producer();
        outl(sc->ac_bus + ICH_PO_BDBAR, (uint32_t)sc->ac_bdlpa);
        outb(sc->ac_bus + ICH_PO_LVI, ICH_NBD - 1);
        outw(sc->ac_bus + ICH_PO_SR, ICH_LVBCI | ICH_BCIS | ICH_FIFOE);
        audio_busmaster(sc->ac_pci, 1);
        outb(sc->ac_bus + ICH_PO_CR, ICH_RUN | ICH_IOCE | ICH_LVBIE);
        return 0;
}

static int
ac97_stop(struct audio_device *dev)
{
        struct ac97 *sc = (struct ac97 *)dev;
        int error = ac97_pcm_reset(sc);

        audio_busmaster(sc->ac_pci, 0);
        return error;
}

static uint32_t
ac97_pos(struct audio_device *dev, uint32_t *delay)
{
        struct ac97 *sc = (struct ac97 *)dev;
        unsigned int civ, again;
        uint16_t picb;

        /* The index and what is left of its buffer, read as one. */
        do {
                civ = inb(sc->ac_bus + ICH_PO_CIV) % ICH_NBD;
                picb = inw(sc->ac_bus + ICH_PO_PICB);
                again = inb(sc->ac_bus + ICH_PO_CIV) % ICH_NBD;
        } while (civ != again);
        *delay = 0;
        return sc->ac_period[civ] * dev->au_periodbytes +
            dev->au_periodbytes - (uint32_t)picb * 2;
}

static void
ac97_release(struct audio_device *dev __unused)
{
        /* Never: the controller is never taken away. */
}

static const struct audio_ops ac97_ops = {
        ac97_start, ac97_stop, ac97_pos, ac97_setvol, ac97_release
};

static int
ac97_intr(void *arg)
{
        struct ac97 *sc = arg;
        struct audio_device *dev = &sc->ac_audio;
        uint16_t status = inw(sc->ac_bus + ICH_PO_SR);
        unsigned int periods, civ;
        int s;

        status &= ICH_LVBCI | ICH_BCIS | ICH_FIFOE;
        if (status == 0)
                return 0;               /* the line's another's */
        outw(sc->ac_bus + ICH_PO_SR, status);
        s = spin_lock(&dev->au_spin);
        if (dev->au_started) {
                periods = dev->au_params.ap_periods;
                civ = inb(sc->ac_bus + ICH_PO_CIV) % ICH_NBD;
                for (; sc->ac_civ != civ; sc->ac_civ = (sc->ac_civ + 1) %
                    ICH_NBD)
                        ac97_point(sc, sc->ac_civ,
                            (sc->ac_period[sc->ac_civ] + ICH_NBD) % periods);
                membar_producer();
                outb(sc->ac_bus + ICH_PO_LVI, (uint8_t)((civ + ICH_NBD - 1) %
                    ICH_NBD));
                if ((inw(sc->ac_bus + ICH_PO_SR) & ICH_DCH) != 0)
                        outb(sc->ac_bus + ICH_PO_CR, ICH_RUN | ICH_IOCE |
                            ICH_LVBIE);         /* late: it ran dry */
        }
        spin_unlock(&dev->au_spin, s);
        if ((status & ICH_FIFOE) != 0)
                printf("ac97: PCM out FIFO error\n");
        if ((status & ICH_BCIS) != 0)
                audio_period(dev);
        return 1;
}

static int
ac97_match(const struct pci_dev *pd)
{
        static const uint16_t ids[] = {
                0x2415, 0x2425, 0x2445, 0x2485, 0x24c5, 0x24d5,
                0x25a6, 0x266e, 0x27de
        };

        if (pd->pd_vendor != 0x8086 || pd->pd_class != 0x04 ||
            pd->pd_subclass != 0x01)
                return 0;
        for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
                if (pd->pd_device == ids[i])
                        return 1;
        return 0;
}

/*
 * The ring and descriptors, the interrupt, and the audio device. The
 * master volume has five or six bits of 1.5 dB: a six-bit value that
 * reads back as written says six.
 */
static int
ac97_audio_init(struct ac97 *sc)
{
        struct audio_device *dev = &sc->ac_audio;
        struct pci_dev *pd = sc->ac_pci;
        int32_t steps;
        int error;

        dev->au_name = "ac97";
        dev->au_ops = &ac97_ops;
        dev->au_formats[0].af_encoding = AUDIO_S16LE;
        dev->au_formats[0].af_rate = 48000;
        dev->au_formats[0].af_channels = 2;
        dev->au_nformats = 1;
        dev->au_align = 16;
        dev->au_minperiods = 2;
        dev->au_maxperiods = ICH_NBD;
        if ((error = ac97_write(sc, AC97_MASTER, 0x2020)) != 0 ||
            (error = ac97_write(sc, AC97_PCM, 0x0808)) != 0)   /* 0 dB */
                return error;
        steps = (ac97_read(sc, AC97_MASTER) & 0x3f) == 0x20 ? 63 : 31;
        dev->au_flags = AUDIO_HASVOL | AUDIO_HASMUTE;
        dev->au_volmin = -steps * AC97_STEP;
        dev->au_volmax = 0;
        dev->au_volstep = AC97_STEP;
        if ((error = ac97_setvol(dev)) != 0)
                return error;
        if ((error = audio_ring_alloc(dev)) != 0)
                return error;
        sc->ac_bdl = page_alloc(0, PA_ZERO | PA_DMA32);
        if (sc->ac_bdl == NULL) {
                page_free(dev->au_ring, AUDIO_RING_ORDER);
                return ENOMEM;
        }
        sc->ac_bdlva = page_to_kva(sc->ac_bdl);
        sc->ac_bdlpa = page_to_pa(sc->ac_bdl);
        if ((error = pci_dma_load(pd, sc->ac_bdlpa, PAGESIZE)) == 0 &&
            (error = pci_dma_load(pd, dev->au_ringpa, AUDIO_RING_BYTES)) != 0)
                pci_dma_unload(pd, sc->ac_bdlpa, PAGESIZE);
        if (error != 0) {
                page_free(sc->ac_bdl, 0);
                page_free(dev->au_ring, AUDIO_RING_ORDER);
                return error;
        }
        if (pci_msi_establish(pd, 0, ac97_intr, sc, "ac97") == NULL &&
            pci_intx_establish(pd, 0, ac97_intr, sc, "ac97") == NULL) {
                printf("ac97: no interrupt\n");
                return ENXIO;           /* the DMA memory stays loaded */
        }
        return 0;
}

static int
ac97_attach(struct pci_dev *pd)
{
        struct ac97 *sc;
        uint32_t cmd, codec;
        int error = ETIMEDOUT;

        for (int i = 0; i < 2; i++)
                if (!pd->pd_bar[i].pb_io || pd->pd_bar[i].pb_addr == 0 ||
                    pd->pd_bar[i].pb_addr > UINT16_MAX - 0x7f ||
                    pd->pd_bar[i].pb_size < (i == 0 ? 0x80u : 0x38u))
                        return ENXIO;

        sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
        sc->ac_pci = pd;
        sc->ac_mixer = (uint16_t)pd->pd_bar[0].pb_addr;
        sc->ac_bus = (uint16_t)pd->pd_bar[1].pb_addr;
        cmd = pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2,
            (cmd | PCI_COMMAND_IO) & ~PCI_COMMAND_MASTER);
        outl(sc->ac_bus + ICH_GLOB_CNT, 0);
        drv_usecwait(20);
        outl(sc->ac_bus + ICH_GLOB_CNT, ICH_COLD_RESET_N);
        outb(sc->ac_bus + ICH_PI_CR, 0);
        outb(sc->ac_bus + ICH_MC_CR, 0);
        for (int i = 0; i < HZ / 5; i++) {
                if ((inl(sc->ac_bus + ICH_GLOB_STA) & ICH_PRIMARY_READY) != 0) {
                        error = 0;
                        break;
                }
                delay(1);
        }
        if (error == 0)
                error = ac97_write(sc, AC97_RESET, 0);
        if (error == 0)
                error = ac97_write(sc, AC97_POWER, 0);
        if (error != 0)
                goto fail;
        for (int i = 0; i < HZ / 5 && (ac97_read(sc, AC97_POWER) & 0x0e) !=
            0x0e; i++)
                delay(1);
        codec = (uint32_t)ac97_read(sc, AC97_VENDOR1) << 16 |
            ac97_read(sc, AC97_VENDOR2);
        if (codec == 0 || codec == UINT32_MAX ||
            (ac97_read(sc, AC97_POWER) & 0x0e) != 0x0e) {
                error = ENXIO;
                goto fail;
        }
        error = ac97_write(sc, AC97_EXT_CTRL, 0); /* fixed 48 kHz */
        if (error == 0)
                error = ac97_pcm_reset(sc);
        if (error != 0)
                goto fail;
        if ((error = ac97_audio_init(sc)) != 0)
                goto fail;
        pd->pd_softc = sc;
        printf("ac97: Intel ICH %04x, codec %08x, PCM out\n",
            pd->pd_device, codec);
        if (audio_register(&sc->ac_audio) != 0)
                printf("ac97: not registered\n");
        return 0;

fail:
        printf("ac97: codec or PCM-out initialization failed (%d)\n", error);
        outb(sc->ac_bus + ICH_PO_CR, 0);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2, cmd & ~PCI_COMMAND_MASTER);
        kmem_free(sc, sizeof(*sc));
        return error;
}

const struct pci_driver ac97_pci_driver = {
        "ac97", ac97_match, ac97_attach, NULL
};
