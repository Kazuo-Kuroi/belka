/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel ICH AC'97 link, primary codec, and two bus masters, each an
 * audio device (audio.h) at 48 kHz: PCM out playing its ring, and PCM
 * in (ac97-in) recording into its own, from the codec's microphone
 * input. Each has a descriptor a period, with an interrupt at its end.
 * The output level is the codec's master volume; the input's, its
 * record gain.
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
#define AC97_MIC            0x0e
#define AC97_PCM            0x18
#define AC97_RECSEL         0x1a
#define AC97_RECGAIN        0x1c
#define AC97_POWER          0x26
#define AC97_EXT_CTRL       0x2a
#define AC97_VENDOR1        0x7c
#define AC97_VENDOR2        0x7e

#define ICH_PI              0x00        /* a bus master's registers */
#define ICH_PO              0x10
#define ICH_BDBAR           0x00
#define ICH_CIV             0x04
#define ICH_LVI             0x05
#define ICH_SR              0x06
#define ICH_PICB            0x08
#define ICH_CR              0x0b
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
#define AC97_GAINMAX        15          /* record gain: +22.5 dB */
#define AC97_ADC_READY      (1u << 0)   /* AC97_POWER */
#define ICH_DCH             (1u << 0)
#define ICH_LVBCI           (1u << 2)
#define ICH_BCIS            (1u << 3)
#define ICH_FIFOE           (1u << 4)
#define ICH_BD_IOC          (1u << 31)

struct ac97;

/* A bus master and its audio device. */
struct ac97_chan {
        struct audio_device ch_audio;   /* first */
        struct ac97     *ch_sc;
        uint16_t        ch_regs;        /* its registers' I/O port */
        uint8_t         ch_bit;         /* in ac_running */
        const char      *ch_what;       /* "out", "in" */
        struct page     *ch_bdl;
        uint32_t        *ch_bdlva;
        paddr_t         ch_bdlpa;
        uint8_t         ch_period[ICH_NBD]; /* each descriptor's; au_spin */
        unsigned int    ch_civ;         /* the first not yet pointed on */
        int             ch_ready;       /* attached, its interrupt wanted */
};

struct ac97 {
        struct ac97_chan ac_out, ac_in;
        struct pci_dev  *ac_pci;
        uint16_t        ac_mixer, ac_bus;
        struct mutex    ac_lock;        /* ac_running */
        unsigned int    ac_running;     /* the channels started */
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
ac97_pcm_reset(uint16_t regs)
{
        int i;

        outb(regs + ICH_CR, 0);
        for (i = 0; i < 1000; i++) {
                if ((inw(regs + ICH_SR) & ICH_DCH) != 0)
                        break;
                drv_usecwait(10);
        }
        if (i == 1000)
                return ETIMEDOUT;
        outb(regs + ICH_CR, ICH_RESET);
        for (i = 0; i < 1000; i++) {
                if ((inb(regs + ICH_CR) & ICH_RESET) == 0)
                        return 0;
                drv_usecwait(10);
        }
        return ETIMEDOUT;
}

/* Bus mastering while either channel runs. */
static void
ac97_run(struct ac97 *sc, unsigned int bit, int on)
{
        mutex_lock(&sc->ac_lock);
        if (on)
                sc->ac_running |= bit;
        else
                sc->ac_running &= ~bit;
        audio_busmaster(sc->ac_pci, sc->ac_running != 0);
        mutex_unlock(&sc->ac_lock);
}

/*
 * The 32 descriptors go round whatever the ring's periods: each one,
 * once played, is pointed at the period it plays 32 descriptors on.
 * Under au_spin, as ao_pos reads them.
 */
static void
ac97_point(struct ac97_chan *ch, unsigned int entry, unsigned int period)
{
        struct audio_device *dev = &ch->ch_audio;

        ch->ch_period[entry] = (uint8_t)period;
        ch->ch_bdlva[2 * entry] = (uint32_t)(dev->au_ringpa +
            (paddr_t)period * dev->au_periodbytes);
        ch->ch_bdlva[2 * entry + 1] = (dev->au_periodbytes / 2) | ICH_BD_IOC;
}

/* Playing, the master volume's attenuation; recording, the gain. */
static int
ac97_setvol(struct audio_device *dev)
{
        struct ac97_chan *ch = (struct ac97_chan *)dev;
        uint16_t mute = dev->au_vol.av_mute ? 0x8000 : 0, v;

        if (ch == &ch->ch_sc->ac_in) {
                v = (uint16_t)(dev->au_vol.av_level / AC97_STEP);
                return ac97_write(ch->ch_sc, AC97_RECGAIN,
                    (uint16_t)(mute | v << 8 | v));
        }
        v = (uint16_t)(-dev->au_vol.av_level / AC97_STEP);
        return ac97_write(ch->ch_sc, AC97_MASTER,
            (uint16_t)(mute | v << 8 | v));
}

static int
ac97_start(struct audio_device *dev)
{
        struct ac97_chan *ch = (struct ac97_chan *)dev;
        unsigned int periods = dev->au_params.ap_periods;
        int error = ac97_pcm_reset(ch->ch_regs);

        if (error == 0)
                error = ac97_setvol(dev);
        if (error != 0)
                return error;
        for (unsigned int i = 0; i < ICH_NBD; i++)
                ac97_point(ch, i, i % periods);
        ch->ch_civ = 0;
        membar_producer();
        outl(ch->ch_regs + ICH_BDBAR, (uint32_t)ch->ch_bdlpa);
        outb(ch->ch_regs + ICH_LVI, ICH_NBD - 1);
        outw(ch->ch_regs + ICH_SR, ICH_LVBCI | ICH_BCIS | ICH_FIFOE);
        ac97_run(ch->ch_sc, ch->ch_bit, 1);
        outb(ch->ch_regs + ICH_CR, ICH_RUN | ICH_IOCE | ICH_LVBIE);
        return 0;
}

static int
ac97_stop(struct audio_device *dev)
{
        struct ac97_chan *ch = (struct ac97_chan *)dev;
        int error = ac97_pcm_reset(ch->ch_regs);

        ac97_run(ch->ch_sc, ch->ch_bit, 0);
        return error;
}

/* Played or recorded: the same, where the bus master has reached. */
static uint32_t
ac97_pos(struct audio_device *dev, uint32_t *delay)
{
        struct ac97_chan *ch = (struct ac97_chan *)dev;
        unsigned int civ, again;
        uint16_t picb;

        /* The index and what is left of its buffer, read as one. */
        do {
                civ = inb(ch->ch_regs + ICH_CIV) % ICH_NBD;
                picb = inw(ch->ch_regs + ICH_PICB);
                again = inb(ch->ch_regs + ICH_CIV) % ICH_NBD;
        } while (civ != again);
        *delay = 0;
        return ch->ch_period[civ] * dev->au_periodbytes +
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

/* A channel's interrupt: its descriptors pointed on; 0 if not its. */
static int
ac97_chan_intr(struct ac97_chan *ch)
{
        struct audio_device *dev = &ch->ch_audio;
        uint16_t status = inw(ch->ch_regs + ICH_SR);
        unsigned int periods, civ;
        int s;

        status &= ICH_LVBCI | ICH_BCIS | ICH_FIFOE;
        if (status == 0)
                return 0;
        outw(ch->ch_regs + ICH_SR, status);
        s = spin_lock(&dev->au_spin);
        if (dev->au_started) {
                periods = dev->au_params.ap_periods;
                civ = inb(ch->ch_regs + ICH_CIV) % ICH_NBD;
                for (; ch->ch_civ != civ; ch->ch_civ = (ch->ch_civ + 1) %
                    ICH_NBD)
                        ac97_point(ch, ch->ch_civ,
                            (ch->ch_period[ch->ch_civ] + ICH_NBD) % periods);
                membar_producer();
                outb(ch->ch_regs + ICH_LVI, (uint8_t)((civ + ICH_NBD - 1) %
                    ICH_NBD));
                /* Late: it ran dry (playing) or full (recording). */
                if ((inw(ch->ch_regs + ICH_SR) & ICH_DCH) != 0)
                        outb(ch->ch_regs + ICH_CR, ICH_RUN | ICH_IOCE |
                            ICH_LVBIE);
        }
        spin_unlock(&dev->au_spin, s);
        if ((status & ICH_FIFOE) != 0)
                printf("ac97: PCM %s FIFO error\n", ch->ch_what);
        if ((status & ICH_BCIS) != 0 && ch->ch_ready)
                audio_period(dev);
        return 1;
}

static int
ac97_intr(void *arg)
{
        struct ac97 *sc = arg;
        int out = ac97_chan_intr(&sc->ac_out);

        return ac97_chan_intr(&sc->ac_in) | out;   /* 0: another's line */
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

/* A channel's ring and descriptors, loaded for the device's DMA. */
static int
ac97_chan_init(struct ac97_chan *ch)
{
        struct audio_device *dev = &ch->ch_audio;
        struct pci_dev *pd = ch->ch_sc->ac_pci;
        int error;

        dev->au_ops = &ac97_ops;
        dev->au_formats[0].af_encoding = AUDIO_S16LE;
        dev->au_formats[0].af_rate = 48000;
        dev->au_formats[0].af_channels = 2;
        dev->au_nformats = 1;
        dev->au_align = 16;
        dev->au_minperiods = 2;
        dev->au_maxperiods = ICH_NBD;
        if ((error = audio_ring_alloc(dev)) != 0)
                return error;
        ch->ch_bdl = page_alloc(0, PA_ZERO | PA_DMA32);
        if (ch->ch_bdl == NULL) {
                page_free(dev->au_ring, AUDIO_RING_ORDER);
                return ENOMEM;
        }
        ch->ch_bdlva = page_to_kva(ch->ch_bdl);
        ch->ch_bdlpa = page_to_pa(ch->ch_bdl);
        if ((error = pci_dma_load(pd, ch->ch_bdlpa, PAGESIZE)) == 0 &&
            (error = pci_dma_load(pd, dev->au_ringpa, AUDIO_RING_BYTES)) != 0)
                pci_dma_unload(pd, ch->ch_bdlpa, PAGESIZE);
        if (error != 0) {
                page_free(ch->ch_bdl, 0);
                page_free(dev->au_ring, AUDIO_RING_ORDER);
        }
        return error;
}

/*
 * Recording: from the microphone (its 20 dB boost on, its own path to
 * the output muted), at the record gain, 0 to 22.5 dB. Not attached,
 * 0, if the codec's converter never says it is ready.
 */
static int
ac97_in_init(struct ac97 *sc)
{
        struct ac97_chan *ch = &sc->ac_in;
        struct audio_device *dev = &ch->ch_audio;
        int error;

        for (int i = 0; i < HZ / 5 && (ac97_read(sc, AC97_POWER) &
            AC97_ADC_READY) == 0; i++)
                delay(1);
        if ((ac97_read(sc, AC97_POWER) & AC97_ADC_READY) == 0)
                return ENXIO;
        if ((error = ac97_write(sc, AC97_RECSEL, 0)) != 0 ||
            (error = ac97_write(sc, AC97_MIC, 0x8048)) != 0)
                return error;
        ch->ch_regs = sc->ac_bus + ICH_PI;
        ch->ch_bit = 1u << 1;
        ch->ch_what = "in";
        dev->au_name = "ac97-in";
        dev->au_flags = AUDIO_CAPTURE | AUDIO_HASVOL | AUDIO_HASMUTE;
        dev->au_volmin = 0;
        dev->au_volmax = AC97_GAINMAX * AC97_STEP;
        dev->au_volstep = AC97_STEP;
        if ((error = ac97_setvol(dev)) != 0)
                return error;
        return ac97_chan_init(ch);
}

/*
 * The playing channel, the interrupt, and the recording channel. The
 * master volume has five or six bits of 1.5 dB: a six-bit value that
 * reads back as written says six.
 */
static int
ac97_audio_init(struct ac97 *sc)
{
        struct ac97_chan *ch = &sc->ac_out;
        struct audio_device *dev = &ch->ch_audio;
        struct pci_dev *pd = sc->ac_pci;
        int32_t steps;
        int error;

        sc->ac_out.ch_sc = sc->ac_in.ch_sc = sc;
        ch->ch_regs = sc->ac_bus + ICH_PO;
        ch->ch_bit = 1u << 0;
        ch->ch_what = "out";
        dev->au_name = "ac97";
        if ((error = ac97_write(sc, AC97_MASTER, 0x2020)) != 0 ||
            (error = ac97_write(sc, AC97_PCM, 0x0808)) != 0)   /* 0 dB */
                return error;
        steps = (ac97_read(sc, AC97_MASTER) & 0x3f) == 0x20 ? 63 : 31;
        dev->au_flags = AUDIO_HASVOL | AUDIO_HASMUTE;
        dev->au_volmin = -steps * AC97_STEP;
        dev->au_volmax = 0;
        dev->au_volstep = AC97_STEP;
        if ((error = ac97_setvol(dev)) != 0 ||
            (error = ac97_chan_init(ch)) != 0)
                return error;
        if (pci_msi_establish(pd, 0, ac97_intr, sc, "ac97") == NULL &&
            pci_intx_establish(pd, 0, ac97_intr, sc, "ac97") == NULL) {
                printf("ac97: no interrupt\n");
                return ENXIO;           /* the DMA memory stays loaded */
        }
        sc->ac_out.ch_ready = 1;
        if ((error = ac97_in_init(sc)) != 0)
                printf("ac97: no recording (%d)\n", error);
        else
                sc->ac_in.ch_ready = 1;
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
        mutex_init(&sc->ac_lock, "ac97");
        sc->ac_pci = pd;
        sc->ac_mixer = (uint16_t)pd->pd_bar[0].pb_addr;
        sc->ac_bus = (uint16_t)pd->pd_bar[1].pb_addr;
        cmd = pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2,
            (cmd | PCI_COMMAND_IO) & ~PCI_COMMAND_MASTER);
        outl(sc->ac_bus + ICH_GLOB_CNT, 0);
        drv_usecwait(20);
        outl(sc->ac_bus + ICH_GLOB_CNT, ICH_COLD_RESET_N);
        outb(sc->ac_bus + ICH_PI + ICH_CR, 0);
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
                error = ac97_pcm_reset(sc->ac_bus + ICH_PO);
        if (error == 0)
                error = ac97_pcm_reset(sc->ac_bus + ICH_PI);
        if (error != 0)
                goto fail;
        if ((error = ac97_audio_init(sc)) != 0)
                goto fail;
        pd->pd_softc = sc;
        printf("ac97: Intel ICH %04x, codec %08x, PCM out%s\n",
            pd->pd_device, codec, sc->ac_in.ch_ready ? " and in" : "");
        if (audio_register(&sc->ac_out.ch_audio) != 0)
                printf("ac97: not registered\n");
        if (sc->ac_in.ch_ready && audio_register(&sc->ac_in.ch_audio) != 0)
                printf("ac97-in: not registered\n");
        return 0;

fail:
        printf("ac97: codec or PCM-out initialization failed (%d)\n", error);
        outb(sc->ac_bus + ICH_PO + ICH_CR, 0);
        outb(sc->ac_bus + ICH_PI + ICH_CR, 0);
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2, cmd & ~PCI_COMMAND_MASTER);
        kmem_free(sc, sizeof(*sc));
        return error;
}

const struct pci_driver ac97_pci_driver = {
        "ac97", ac97_match, ac97_attach, NULL
};
