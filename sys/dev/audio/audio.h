/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/*
 * Audio devices (<sys/audioio.h>, /dev/audio/N): the drivers' side.
 *
 * A driver fills in an audio_device (its name, operations, formats and
 * limits), has the core allocate its ring (audio_ring_alloc), loads the
 * ring into its DMA domain if the device reads it itself, and registers
 * it. The ring is AUDIO_RING_BYTES of physically contiguous memory below
 * 4 GB, the device's for as long as it is registered.
 *
 * The core calls the operations with the device's au_lock held (they
 * may sleep), except ao_pos, which it calls with au_spin held (from any
 * context, the drivers' interrupts included):
 *
 *   ao_start    play the ring as au_params says (au_ringbytes, in
 *               au_periodbytes periods), from its start, with a call of
 *               audio_period() at the end of each period; the output
 *               level as au_vol says. A capture device (AUDIO_CAPTURE in
 *               au_flags) fills the ring instead, and the level is its
 *               input's.
 *   ao_stop     stop; 0 once the device no longer reads the ring, or an
 *               error, after which the ring is never freed.
 *   ao_pos      the byte offset in the ring the device reads next, and
 *               (*delay) the frames it has read but not yet played; or,
 *               capturing, writes next, and the frames it holds yet.
 *   ao_setvol   the output level and mute (AUDIO_HASVOL), started or not.
 *   ao_release  the device has gone and the last open has closed: let go
 *               of the ring's DMA and free the softc.
 *
 * audio_unregister() takes a device away (USB's unplug): its unit is
 * free at once, an open is stopped, its mapping taken back and its
 * poll given POLLHUP, and ao_release comes at the last close.
 *
 * Locks: au_lock (a mutex) serializes the owner's calls, the start and
 * stop, and the device's going; au_spin covers the position. Taken in
 * that order; audio_tablock (the units) before either.
 */

#ifndef _DEV_AUDIO_AUDIO_H_
#define _DEV_AUDIO_AUDIO_H_

#include <stddef.h>
#include <stdint.h>

#include <sys/audioio.h>
#include <sys/poll.h>
#include <sys/spinlock.h>
#include <sys/synch.h>

#include <machine/param.h>

#include "dev/pci/pcivar.h"

struct page;
struct devmap;
struct segdev_crargs;
struct audio_device;

#define AUDIO_MAX           8           /* units */
#define AUDIO_RING_ORDER    5
#define AUDIO_RING_BYTES    ((size_t)PAGESIZE << AUDIO_RING_ORDER)
#define AUDIO_RATE          48000       /* the boot tone's */

struct audio_ops {
        int             (*ao_start)(struct audio_device *);
        int             (*ao_stop)(struct audio_device *);
        uint32_t        (*ao_pos)(struct audio_device *, uint32_t *);
        int             (*ao_setvol)(struct audio_device *);
        void            (*ao_release)(struct audio_device *);
};

struct audio_device {
        /* The driver's, before audio_register(). */
        const char      *au_name;
        const struct audio_ops *au_ops;
        struct audio_format au_formats[AUDIO_MAXFMT];
        unsigned int    au_nformats;
        uint32_t        au_align;
        uint32_t        au_minperiods, au_maxperiods;
        uint32_t        au_flags;
        int32_t         au_volmin, au_volmax, au_volstep;
        struct audio_volume au_vol;     /* the level now; au_lock */

        /* The ring: audio_ring_alloc(). */
        struct page     *au_ring;
        uint8_t         *au_ringva;
        paddr_t         au_ringpa;

        /* As set (AUDIO_SETPARAMS); au_lock. */
        struct audio_params au_params;
        uint32_t        au_framebytes;
        uint32_t        au_periodbytes;
        uint32_t        au_ringbytes;

        /* The core's. */
        unsigned int    au_unit;
        struct mutex    au_lock;
        int             au_open;
        int             au_set;         /* parameters given */
        int             au_started;
        int             au_gone;
        int             au_broken;      /* a stop failed: the ring stays */
        volatile uint32_t au_refs;
        struct devmap   *au_dm;         /* the open's mapping */
        struct pollhead au_ph;

        struct spinlock au_spin;        /* the position: */
        uint32_t        au_hwoff;       /* the device's offset, last seen */
        uint64_t        au_bytes;       /* taken since the start */
        uint32_t        au_delay;
        int64_t         au_time;        /* when, gethrtime() */
        uint64_t        au_periods;     /* ended since the start */
        uint64_t        au_seen;        /* au_periods at AUDIO_GETPOS */
};

/* Drivers. */
int  audio_ring_alloc(struct audio_device *);
int  audio_register(struct audio_device *);
void audio_unregister(struct audio_device *);
void audio_period(struct audio_device *);
void audio_busmaster(const struct pci_dev *, int);
int32_t audio_snap(const struct audio_device *, int32_t);

/* The units, for devfs (each held by an open, audio_rele()). */
struct audio_device *audio_unit(unsigned int);
int  audio_open(unsigned int, struct audio_device **);
void audio_close(struct audio_device *);
int  audio_ioctl(struct audio_device *, unsigned long, uint64_t);
int  audio_poll(struct audio_device *, short, short *, struct pollhead **);
int  audio_map(struct audio_device *, int64_t, size_t, unsigned int,
    struct segdev_crargs *);

/* The owner's calls, from the kernel as from ioctl. */
int  audio_getinfo(struct audio_device *, struct audio_info *);
int  audio_setparams(struct audio_device *, struct audio_params *);
int  audio_start(struct audio_device *);
int  audio_stop(struct audio_device *);
int  audio_getpos(struct audio_device *, struct audio_pos *);
int  audio_setvol(struct audio_device *, const struct audio_volume *);

/* The boot tone (boot option audiotest): each device, through the above. */
int16_t audio_tone_sample(size_t, size_t);
int  audio_test(void);

#endif /* _DEV_AUDIO_AUDIO_H_ */
