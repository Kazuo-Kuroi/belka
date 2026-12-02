/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/* Intel ICH AC'97 link, primary codec and PCM-out bus master. */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/param.h>
#include <sys/systm.h>

#include <machine/atomic.h>
#include <machine/cpufunc.h>
#include <machine/param.h>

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
#define ICH_PO_LVI          0x15
#define ICH_PO_SR           0x16
#define ICH_PO_CR           0x1b
#define ICH_MC_CR           0x2b
#define ICH_GLOB_CNT        0x2c
#define ICH_GLOB_STA        0x30
#define ICH_CAS             0x34

#define ICH_COLD_RESET_N    (1u << 1)
#define ICH_PRIMARY_READY   (1u << 8)
#define ICH_RUN             (1u << 0)
#define ICH_RESET           (1u << 1)
#define ICH_DCH             (1u << 0)
#define ICH_LVBCI           (1u << 2)
#define ICH_BCIS            (1u << 3)
#define ICH_FIFOE           (1u << 4)
#define ICH_BD_IOC          (1u << 31)

struct ac97 {
        struct audio_device ac_audio;
        struct pci_dev *ac_pci;
        uint16_t ac_mixer, ac_bus;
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

static int
ac97_tone(struct audio_device *dev)
{
        struct ac97 *sc = (struct ac97 *)dev;
        struct audio_dma dma;
        uint32_t *bd;
        int error;

        error = ac97_write(sc, AC97_MASTER, 0x0808);
        if (error == 0)
                error = ac97_write(sc, AC97_PCM, 0x0808);
        if (error == 0)
                error = ac97_pcm_reset(sc);
        if (error == 0)
                error = audio_dma_alloc(sc->ac_pci, &dma);
        if (error != 0)
                return error;
        bd = (uint32_t *)dma.ad_va;
        for (unsigned int i = 0; i < AUDIO_PERIODS; i++) {
                bd[2 * i] = (uint32_t)(dma.ad_pa + (i + 1) * PAGESIZE);
                bd[2 * i + 1] = PAGESIZE / 2;   /* 16-bit samples */
        }
        bd[2 * (AUDIO_PERIODS - 1) + 1] |= ICH_BD_IOC;
        membar_producer();
        outl(sc->ac_bus + ICH_PO_BDBAR, (uint32_t)dma.ad_pa);
        outb(sc->ac_bus + ICH_PO_LVI, AUDIO_PERIODS - 1);
        outw(sc->ac_bus + ICH_PO_SR, ICH_LVBCI | ICH_BCIS | ICH_FIFOE);
        audio_busmaster(sc->ac_pci, 1);
        outb(sc->ac_bus + ICH_PO_CR, ICH_RUN);

        error = ETIMEDOUT;
        for (int i = 0; i < 2 * HZ; i++) {
                uint16_t status = inw(sc->ac_bus + ICH_PO_SR);

                if ((status & ICH_FIFOE) != 0) {
                        error = EIO;
                        break;
                }
                if ((status & (ICH_DCH | ICH_LVBCI)) ==
                    (ICH_DCH | ICH_LVBCI)) {
                        error = 0;
                        break;
                }
                delay(1);
        }
        if (ac97_pcm_reset(sc) != 0) {
                /* Keep its DMA memory pinned until the failed test halts. */
                audio_busmaster(sc->ac_pci, 0);
                return EIO;
        }
        audio_dma_free(sc->ac_pci, &dma);
        return error;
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
        sc->ac_audio.au_name = "ac97";
        sc->ac_audio.au_tone = ac97_tone;
        audio_register(&sc->ac_audio);
        pd->pd_softc = sc;
        printf("ac97: Intel ICH %04x, codec %08x, PCM out\n",
            pd->pd_device, codec);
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
