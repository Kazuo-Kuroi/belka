/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/*
 * Audio devices: the units, their rings and positions, and the owner's
 * calls (<sys/audioio.h>; the drivers' side in audio.h). Then the boot
 * tone, which plays through the same calls.
 */

#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/time.h>

#include <machine/atomic.h>
#include <machine/bootinfo.h>
#include <machine/param.h>

#include <vm/page.h>
#include <vm/seg_dev.h>

#include "dev/audio/audio.h"

static struct mutex audio_tablock;
static struct audio_device *audio_tab[AUDIO_MAX];
static int audio_ready;

static void
audio_setup(void)
{
        /* The first registration comes from boot's serial attaches. */
        if (!audio_ready) {
                mutex_init(&audio_tablock, "audio_tab");
                audio_ready = 1;
        }
}

/* --- The drivers' calls. --- */

int
audio_ring_alloc(struct audio_device *dev)
{
        struct page *pg = page_alloc(AUDIO_RING_ORDER, PA_ZERO | PA_DMA32);

        if (pg == NULL)
                return ENOMEM;
        dev->au_ring = pg;
        dev->au_ringva = page_to_kva(pg);
        dev->au_ringpa = page_to_pa(pg);
        return 0;
}

int
audio_register(struct audio_device *dev)
{
        int unit = -1;

        audio_setup();
        mutex_init(&dev->au_lock, "audio");
        spinlock_init(&dev->au_spin, "audio_pos");
        pollhead_init(&dev->au_ph);
        dev->au_refs = 1;               /* the registration's */
        mutex_lock(&audio_tablock);
        for (int i = 0; i < AUDIO_MAX && unit < 0; i++)
                if (audio_tab[i] == NULL)
                        unit = i;
        if (unit >= 0) {
                dev->au_unit = (unsigned int)unit;
                audio_tab[unit] = dev;
        }
        mutex_unlock(&audio_tablock);
        if (unit < 0) {
                printf("%s: no free audio unit\n", dev->au_name);
                return ENOSPC;
        }
        printf("%s: /dev/audio/%d\n", dev->au_name, unit);
        return 0;
}

static void
audio_rele(struct audio_device *dev)
{
        if (atomic_dec_32_nv(&dev->au_refs) != 0)
                return;
        /* Gone and closed: the ring, unless a stop failed and it is in use. */
        if (!dev->au_broken)
                page_free(dev->au_ring, AUDIO_RING_ORDER);
        dev->au_ops->ao_release(dev);
}

/* Stopped, and the mapping taken back. au_lock held. */
static void
audio_halt(struct audio_device *dev)
{
        if (dev->au_started) {
                if (dev->au_ops->ao_stop(dev) != 0) {
                        printf("%s: did not stop; its ring stays\n",
                            dev->au_name);
                        dev->au_broken = 1;
                }
                dev->au_started = 0;
        }
        if (dev->au_dm != NULL)
                devmap_revoke(dev->au_dm);
}

void
audio_unregister(struct audio_device *dev)
{
        mutex_lock(&audio_tablock);
        if (audio_tab[dev->au_unit] == dev)
                audio_tab[dev->au_unit] = NULL;
        mutex_unlock(&audio_tablock);
        mutex_lock(&dev->au_lock);
        dev->au_gone = 1;
        audio_halt(dev);
        mutex_unlock(&dev->au_lock);
        printf("%s: /dev/audio/%u gone\n", dev->au_name, dev->au_unit);
        pollwakeup(&dev->au_ph);
        audio_rele(dev);
}

/* The position, brought up to date. au_spin held. */
static void
audio_update(struct audio_device *dev)
{
        uint32_t delay = 0;
        uint32_t off = dev->au_ops->ao_pos(dev, &delay);

        if (off >= dev->au_ringbytes)
                off %= dev->au_ringbytes;
        dev->au_bytes += (off + dev->au_ringbytes - dev->au_hwoff) %
            dev->au_ringbytes;
        dev->au_hwoff = off;
        dev->au_delay = delay;
        dev->au_time = (int64_t)gethrtime();
}

/* A period has ended: from the driver's interrupt. */
void
audio_period(struct audio_device *dev)
{
        int s = spin_lock(&dev->au_spin);

        if (dev->au_started) {
                audio_update(dev);
                dev->au_periods++;
        }
        spin_unlock(&dev->au_spin, s);
        pollwakeup(&dev->au_ph);
}

void
audio_busmaster(const struct pci_dev *pd, int on)
{
        uint32_t cmd = pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);

        if (on)
                cmd |= PCI_COMMAND_MASTER;
        else
                cmd &= ~PCI_COMMAND_MASTER;
        pci_conf_write(pd, PCI_COMMAND_STATUS_REG, 2, cmd);
        (void)pci_conf_read(pd, PCI_COMMAND_STATUS_REG, 2);
}

/* A level within the device's range, on its nearest step. */
int32_t
audio_snap(const struct audio_device *dev, int32_t level)
{
        int32_t step = dev->au_volstep > 0 ? dev->au_volstep : 1;
        int32_t from = level - dev->au_volmin;

        if (level <= dev->au_volmin)
                return dev->au_volmin;
        if (level >= dev->au_volmax)
                return dev->au_volmax;
        return dev->au_volmin + (from + step / 2) / step * step;
}

/* --- The units. --- */

struct audio_device *
audio_unit(unsigned int n)
{
        struct audio_device *dev = NULL;

        audio_setup();
        mutex_lock(&audio_tablock);
        if (n < AUDIO_MAX)
                dev = audio_tab[n];
        mutex_unlock(&audio_tablock);
        return dev;
}

int
audio_open(unsigned int n, struct audio_device **devp)
{
        struct audio_device *dev = NULL;
        int error = 0;

        audio_setup();
        mutex_lock(&audio_tablock);
        if (n < AUDIO_MAX && (dev = audio_tab[n]) != NULL)
                (void)atomic_inc_32_nv(&dev->au_refs);
        mutex_unlock(&audio_tablock);
        if (dev == NULL)
                return ENXIO;
        mutex_lock(&dev->au_lock);
        if (dev->au_gone || dev->au_broken)
                error = ENXIO;
        else if (dev->au_open)
                error = EBUSY;
        else {
                dev->au_open = 1;
                dev->au_set = 0;
                dev->au_dm = devmap_alloc();
                /* Nothing of the last owner's is left to the next. */
                memset(dev->au_ringva, 0, AUDIO_RING_BYTES);
        }
        mutex_unlock(&dev->au_lock);
        if (error != 0) {
                audio_rele(dev);
                return error;
        }
        *devp = dev;
        return 0;
}

void
audio_close(struct audio_device *dev)
{
        mutex_lock(&dev->au_lock);
        audio_halt(dev);
        if (dev->au_dm != NULL) {
                devmap_rele(dev->au_dm);
                dev->au_dm = NULL;
        }
        dev->au_open = 0;
        mutex_unlock(&dev->au_lock);
        audio_rele(dev);
}

/* --- The owner's calls. --- */

int
audio_getinfo(struct audio_device *dev, struct audio_info *ai)
{
        memset(ai, 0, sizeof(*ai));
        snprintf(ai->ai_name, sizeof(ai->ai_name), "%s", dev->au_name);
        ai->ai_nformats = dev->au_nformats;
        memcpy(ai->ai_formats, dev->au_formats,
            dev->au_nformats * sizeof(dev->au_formats[0]));
        ai->ai_align = dev->au_align;
        ai->ai_minperiods = dev->au_minperiods;
        ai->ai_maxperiods = dev->au_maxperiods;
        ai->ai_maxring = (uint32_t)AUDIO_RING_BYTES;
        ai->ai_flags = dev->au_flags;
        ai->ai_volmin = dev->au_volmin;
        ai->ai_volmax = dev->au_volmax;
        ai->ai_volstep = dev->au_volstep;
        return dev->au_gone ? ENODEV : 0;
}

static uint32_t
audio_samplebytes(uint32_t encoding)
{
        switch (encoding) {
        case AUDIO_S16LE:
                return 2;
        case AUDIO_S32LE:
                return 4;
        default:
                return 0;
        }
}

int
audio_setparams(struct audio_device *dev, struct audio_params *ap)
{
        const struct audio_format *f = &ap->ap_format;
        uint64_t period, ring;
        uint32_t frame;
        int error = EINVAL;

        mutex_lock(&dev->au_lock);
        if (dev->au_gone) {
                error = ENODEV;
                goto out;
        }
        if (dev->au_started) {
                error = EBUSY;
                goto out;
        }
        for (unsigned int i = 0; i < dev->au_nformats; i++) {
                const struct audio_format *g = &dev->au_formats[i];

                if (g->af_encoding == f->af_encoding &&
                    g->af_rate == f->af_rate &&
                    g->af_channels == f->af_channels)
                        error = 0;
        }
        frame = audio_samplebytes(f->af_encoding) * f->af_channels;
        if (error != 0 || frame == 0 || ap->ap_period == 0 ||
            ap->ap_periods < dev->au_minperiods ||
            ap->ap_periods > dev->au_maxperiods) {
                error = EINVAL;
                goto out;
        }
        period = ((uint64_t)ap->ap_period + dev->au_align - 1) /
            dev->au_align * dev->au_align;
        ring = period * frame * ap->ap_periods;
        if (ring > AUDIO_RING_BYTES) {
                error = EINVAL;
                goto out;
        }
        ap->ap_period = (uint32_t)period;
        dev->au_params = *ap;
        dev->au_framebytes = frame;
        dev->au_periodbytes = (uint32_t)period * frame;
        dev->au_ringbytes = (uint32_t)ring;
        dev->au_set = 1;
        memset(dev->au_ringva, 0, AUDIO_RING_BYTES);
out:
        mutex_unlock(&dev->au_lock);
        return error;
}

int
audio_start(struct audio_device *dev)
{
        int error = 0, s;

        mutex_lock(&dev->au_lock);
        if (dev->au_gone)
                error = ENODEV;
        else if (!dev->au_set)
                error = EINVAL;
        else if (dev->au_started)
                error = EBUSY;
        if (error == 0) {
                s = spin_lock(&dev->au_spin);
                dev->au_hwoff = 0;
                dev->au_bytes = 0;
                dev->au_delay = 0;
                dev->au_periods = dev->au_seen = 0;
                dev->au_time = (int64_t)gethrtime();
                dev->au_started = 1;    /* before: audio_period() counts */
                spin_unlock(&dev->au_spin, s);
                /* A driver whose start fails leaves the device stopped. */
                if ((error = dev->au_ops->ao_start(dev)) != 0) {
                        s = spin_lock(&dev->au_spin);
                        dev->au_started = 0;
                        spin_unlock(&dev->au_spin, s);
                }
        }
        mutex_unlock(&dev->au_lock);
        return error;
}

int
audio_stop(struct audio_device *dev)
{
        int error = 0;

        mutex_lock(&dev->au_lock);
        if (dev->au_gone)
                error = ENODEV;
        else if (dev->au_started) {
                int s = spin_lock(&dev->au_spin);

                audio_update(dev);      /* where it stopped */
                spin_unlock(&dev->au_spin, s);
                error = dev->au_ops->ao_stop(dev);
                if (error != 0)
                        dev->au_broken = 1;
                dev->au_started = 0;
        }
        mutex_unlock(&dev->au_lock);
        return error;
}

int
audio_getpos(struct audio_device *dev, struct audio_pos *pos)
{
        int s;

        memset(pos, 0, sizeof(*pos));
        if (dev->au_gone)
                return ENODEV;
        s = spin_lock(&dev->au_spin);
        if (dev->au_started)
                audio_update(dev);
        pos->ap_frames = dev->au_framebytes != 0 ?
            dev->au_bytes / dev->au_framebytes : 0;
        pos->ap_time = dev->au_time;
        pos->ap_delay = dev->au_delay;
        dev->au_seen = dev->au_periods;
        spin_unlock(&dev->au_spin, s);
        return 0;
}

int
audio_setvol(struct audio_device *dev, const struct audio_volume *av)
{
        struct audio_volume was;
        int error;

        if ((dev->au_flags & AUDIO_HASVOL) == 0)
                return ENOTSUP;
        mutex_lock(&dev->au_lock);
        if (dev->au_gone) {
                mutex_unlock(&dev->au_lock);
                return ENODEV;
        }
        was = dev->au_vol;
        dev->au_vol.av_level = audio_snap(dev, av->av_level);
        dev->au_vol.av_mute = (dev->au_flags & AUDIO_HASMUTE) != 0 &&
            av->av_mute != 0;
        error = dev->au_ops->ao_setvol(dev);
        if (error != 0)
                dev->au_vol = was;
        mutex_unlock(&dev->au_lock);
        return error;
}

int
audio_ioctl(struct audio_device *dev, unsigned long cmd, uint64_t arg)
{
        void *uaddr = (void *)(uintptr_t)arg;
        union {
                struct audio_info ai;
                struct audio_params ap;
                struct audio_pos pos;
                struct audio_volume av;
        } u;
        int error;

        switch (cmd) {
        case AUDIO_GETINFO:
                if ((error = audio_getinfo(dev, &u.ai)) == 0)
                        error = copyout(&u.ai, uaddr, sizeof(u.ai));
                return error;
        case AUDIO_SETPARAMS:
                if ((error = copyin(uaddr, &u.ap, sizeof(u.ap))) != 0)
                        return error;
                if ((error = audio_setparams(dev, &u.ap)) == 0)
                        error = copyout(&u.ap, uaddr, sizeof(u.ap));
                return error;
        case AUDIO_START:
                return audio_start(dev);
        case AUDIO_STOP:
                return audio_stop(dev);
        case AUDIO_GETPOS:
                if ((error = audio_getpos(dev, &u.pos)) == 0)
                        error = copyout(&u.pos, uaddr, sizeof(u.pos));
                return error;
        case AUDIO_GETVOL:
                if ((dev->au_flags & AUDIO_HASVOL) == 0)
                        return ENOTSUP;
                if (dev->au_gone)
                        return ENODEV;
                mutex_lock(&dev->au_lock);
                u.av = dev->au_vol;
                mutex_unlock(&dev->au_lock);
                return copyout(&u.av, uaddr, sizeof(u.av));
        case AUDIO_SETVOL:
                if ((error = copyin(uaddr, &u.av, sizeof(u.av))) != 0)
                        return error;
                return audio_setvol(dev, &u.av);
        default:
                return dev->au_gone ? ENODEV : ENOTTY;
        }
}

int
audio_poll(struct audio_device *dev, short events, short *reventsp,
    struct pollhead **phpp)
{
        int s = spin_lock(&dev->au_spin);

        if (dev->au_gone)
                *reventsp = POLLHUP;
        else if (dev->au_started && dev->au_periods != dev->au_seen)
                *reventsp = events & ((dev->au_flags & AUDIO_CAPTURE) != 0 ?
                    POLLIN | POLLRDNORM : POLLOUT | POLLWRNORM);
        else
                *reventsp = 0;
        spin_unlock(&dev->au_spin, s);
        *phpp = &dev->au_ph;
        return 0;
}

int
audio_map(struct audio_device *dev, int64_t off, size_t len,
    unsigned int prot, struct segdev_crargs *a)
{
        int error = 0;

        if ((prot & PROT_EXEC) != 0)
                return EACCES;
        if (off < 0 || (uint64_t)off >= AUDIO_RING_BYTES ||
            len > AUDIO_RING_BYTES - (size_t)off)
                return EINVAL;
        mutex_lock(&dev->au_lock);
        if (dev->au_gone || dev->au_dm == NULL || dev->au_dm->dm_revoked)
                error = ENODEV;
        else {
                a->dm = dev->au_dm;
                a->pa = dev->au_ringpa + (paddr_t)off;
                a->attr = 0;
                a->prot = prot;
                devmap_hold(a->dm);     /* the caller's, until it maps */
        }
        mutex_unlock(&dev->au_lock);
        return error;
}

/* --- The boot tone. --- */

#define TONE_HZ         1000
#define TONE_FRAMES     (AUDIO_RATE / 4)        /* a quarter second */
#define TONE_SILENCE    (AUDIO_RATE / 20)       /* then the FIFOs drain */
#define TONE_PERIOD     960                     /* 20 ms */
#define TONE_PERIODS    4                       /* a ring of 80 ms */

static unsigned int audio_tested;
static int audio_failures;

/* Frame i of a frames-long 1 kHz triangle, faded in and out. */
int16_t
audio_tone_sample(size_t i, size_t frames)
{
        const unsigned int cycle = AUDIO_RATE / TONE_HZ;
        const unsigned int fade = AUDIO_RATE / 100;
        unsigned int phase = i % cycle;
        int sample = (int)(phase < cycle / 2 ? phase : cycle - phase) * 600 -
            7200;
        size_t edge = i < frames - 1 - i ? i : frames - 1 - i;

        if (i >= frames)
                return 0;
        if (edge < fade)
                sample = sample * (int)edge / (int)fade;
        return (int16_t)sample;
}

#define TCHECK(c, what)                                                 \
        do {                                                            \
                if (!(c)) {                                             \
                        printf("%s: %s\n", name, what);                 \
                        failures++;                                     \
                }                                                       \
        } while (0)

/*
 * Play the tone through the ring, which is far shorter than it, writing
 * ahead of the position as the periods end. Then check the position and
 * the volume calls.
 */
static int
audio_test_one(unsigned int unit)
{
        struct audio_device *dev, *again;
        struct audio_params ap;
        struct audio_info ai;
        struct audio_pos pos, last;
        struct audio_volume av;
        const char *name = "audio";
        const size_t total = TONE_FRAMES + TONE_SILENCE;
        size_t written = 0;
        uint32_t ringframes;
        int16_t *ring;
        int failures = 0, error;
        int64_t t0;

        if ((error = audio_open(unit, &dev)) != 0)
                return error;
        name = dev->au_name;
        TCHECK(audio_open(unit, &again) == EBUSY, "a second open");
        TCHECK(audio_getinfo(dev, &ai) == 0 && ai.ai_nformats > 0,
            "no formats");
        memset(&ap, 0, sizeof(ap));
        ap.ap_format.af_encoding = AUDIO_S16LE;
        ap.ap_format.af_rate = AUDIO_RATE;
        ap.ap_format.af_channels = 2;
        ap.ap_period = TONE_PERIOD;
        ap.ap_periods = 1;
        TCHECK(audio_setparams(dev, &ap) == EINVAL, "one period taken");
        TCHECK(audio_start(dev) == EINVAL, "started unset");
        ap.ap_periods = TONE_PERIODS;
        if ((error = audio_setparams(dev, &ap)) != 0) {
                audio_close(dev);
                return error;
        }
        TCHECK(ap.ap_period == TONE_PERIOD, "the period was changed");
        ringframes = ap.ap_period * ap.ap_periods;
        ring = (int16_t *)(void *)dev->au_ringva;
        for (; written < ringframes; written++)
                ring[2 * written] = ring[2 * written + 1] =
                    audio_tone_sample(written, TONE_FRAMES);
        membar_producer();
        t0 = (int64_t)gethrtime();
        if ((error = audio_start(dev)) != 0) {
                audio_close(dev);
                return error;
        }
        TCHECK(audio_start(dev) == EBUSY, "started twice");
        TCHECK(audio_setparams(dev, &ap) == EBUSY, "set while started");
        memset(&last, 0, sizeof(last));
        for (int ticks = 0; ; ticks++) {
                short rev;
                struct pollhead *ph;

                (void)audio_poll(dev, POLLOUT, &rev, &ph);
                (void)audio_getpos(dev, &pos);
                TCHECK(pos.ap_frames >= last.ap_frames &&
                    pos.ap_time >= last.ap_time, "the position went back");
                last = pos;
                if (pos.ap_frames >= total || ticks > 3 * HZ)
                        break;
                /* Write up to a period short of what it is reading. */
                while (written < total &&
                    written + ap.ap_period < pos.ap_frames + ringframes) {
                        size_t at = written % ringframes;

                        ring[2 * at] = ring[2 * at + 1] =
                            audio_tone_sample(written, TONE_FRAMES);
                        written++;
                }
                membar_producer();
                delay(1);
        }
        TCHECK(last.ap_frames >= total, "the ring did not go round");
        {
                int s = spin_lock(&dev->au_spin);
                uint64_t periods = dev->au_periods;

                spin_unlock(&dev->au_spin, s);
                TCHECK(periods + 2 >= last.ap_frames / ap.ap_period &&
                    periods <= last.ap_frames / ap.ap_period + 1,
                    "the periods' interrupts did not keep up");
        }
        /* About real time: the frames over the time they took. */
        if (last.ap_time > t0 && last.ap_frames > 0) {
                uint64_t rate = last.ap_frames * 1000000000ULL /
                    (uint64_t)(last.ap_time - t0);

                if (rate < AUDIO_RATE / 2 || rate > AUDIO_RATE * 2) {
                        printf("%s: %ju frames a second\n", name,
                            (uintmax_t)rate);
                        failures++;
                }
        }
        TCHECK(audio_stop(dev) == 0, "it did not stop");
        (void)audio_getpos(dev, &last);
        delay(HZ / 20);
        (void)audio_getpos(dev, &pos);
        TCHECK(pos.ap_frames == last.ap_frames, "it went on after a stop");

        if ((dev->au_flags & AUDIO_HASVOL) != 0) {
                struct audio_volume full = { 0, 0 };

                av.av_level = ai.ai_volmin - 100000;
                av.av_mute = 1;
                TCHECK(audio_setvol(dev, &av) == 0 &&
                    dev->au_vol.av_level == ai.ai_volmin &&
                    dev->au_vol.av_mute ==
                    ((ai.ai_flags & AUDIO_HASMUTE) != 0), "the lowest level");
                av.av_level = ai.ai_volmax + ai.ai_volstep / 3;
                av.av_mute = 0;
                TCHECK(audio_setvol(dev, &av) == 0 &&
                    dev->au_vol.av_level == ai.ai_volmax, "the highest level");
                TCHECK(audio_setvol(dev, &full) == 0 &&
                    dev->au_vol.av_level == audio_snap(dev, 0),
                    "back to full");
        }
        audio_close(dev);
        error = audio_open(unit, &again);
        TCHECK(error == 0, "opened again");
        if (error == 0)
                audio_close(again);
        return failures != 0 ? EIO : 0;
}

/*
 * A capture device for a quarter of a second: its position moving on,
 * at about real time, with its periods' interrupts, and still once it
 * is stopped.
 */
static int
audio_capture_one(unsigned int unit)
{
        struct audio_device *dev, *again;
        struct audio_params ap;
        struct audio_pos pos, last;
        const char *name = "audio";
        int failures = 0, error;
        int64_t t0;

        if ((error = audio_open(unit, &dev)) != 0)
                return error;
        name = dev->au_name;
        TCHECK(audio_open(unit, &again) == EBUSY, "a second open");
        memset(&ap, 0, sizeof(ap));
        ap.ap_format.af_encoding = AUDIO_S16LE;
        ap.ap_format.af_rate = AUDIO_RATE;
        ap.ap_format.af_channels = 2;
        ap.ap_period = TONE_PERIOD;
        ap.ap_periods = TONE_PERIODS;
        if ((error = audio_setparams(dev, &ap)) != 0 ||
            (error = audio_start(dev)) != 0) {
                audio_close(dev);
                return error;
        }
        t0 = (int64_t)gethrtime();
        memset(&last, 0, sizeof(last));
        for (int ticks = 0; ticks <= 3 * HZ; ticks++) {
                short rev;
                struct pollhead *ph;

                (void)audio_poll(dev, POLLIN, &rev, &ph);
                (void)audio_getpos(dev, &pos);
                TCHECK(pos.ap_frames >= last.ap_frames &&
                    pos.ap_time >= last.ap_time, "the position went back");
                last = pos;
                if (pos.ap_frames >= TONE_FRAMES)
                        break;
                delay(1);
        }
        TCHECK(last.ap_frames >= TONE_FRAMES, "the ring did not go round");
        {
                int s = spin_lock(&dev->au_spin);
                uint64_t periods = dev->au_periods;

                spin_unlock(&dev->au_spin, s);
                TCHECK(periods + 2 >= last.ap_frames / ap.ap_period,
                    "the periods' interrupts did not keep up");
        }
        if (last.ap_time > t0 && last.ap_frames > 0) {
                uint64_t rate = last.ap_frames * 1000000000ULL /
                    (uint64_t)(last.ap_time - t0);

                if (rate < AUDIO_RATE / 2 || rate > AUDIO_RATE * 2) {
                        printf("%s: %ju frames a second\n", name,
                            (uintmax_t)rate);
                        failures++;
                }
        }
        TCHECK(audio_stop(dev) == 0, "it did not stop");
        (void)audio_getpos(dev, &last);
        delay(HZ / 20);
        (void)audio_getpos(dev, &pos);
        TCHECK(pos.ap_frames == last.ap_frames, "it went on after a stop");
        audio_close(dev);
        return failures != 0 ? EIO : 0;
}

/*
 * Each device's check. audionorec=NAME passes over the recording
 * device of that name: one whose host has nothing to record from.
 */
int
audio_test(void)
{
        char norec[16];

        if (!boot_option_value("audionorec", norec, sizeof(norec)))
                norec[0] = '\0';
        for (unsigned int n = 0; n < AUDIO_MAX; n++) {
                struct audio_device *dev = audio_unit(n);
                int error, capture;

                if (dev == NULL)
                        continue;
                capture = (dev->au_flags & AUDIO_CAPTURE) != 0;
                if (capture && strcmp(dev->au_name, norec) == 0) {
                        printf("%s: capture not checked\n", dev->au_name);
                        continue;
                }
                if (!capture)
                        audio_tested++;
                error = capture ? audio_capture_one(n) : audio_test_one(n);
                if (error != 0) {
                        printf("%s: %s failed (%d)\n", dev->au_name,
                            capture ? "capture" : "tone", error);
                        audio_failures++;
                } else {
                        printf("%s: %s complete\n", dev->au_name,
                            capture ? "capture" : "tone");
                }
        }
        if (audio_tested == 0) {
                printf("audio: no playback device\n");
                return 1;
        }
        return audio_failures;
}
