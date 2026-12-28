/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * Audio devices, /dev/audio/N: a playback or capture device's DMA ring
 * and its position, for one owner (the sound server). The kernel does
 * no mixing or conversion: the owner writes (or reads) the device's own
 * format. A capture device has AUDIO_CAPTURE in ai_flags; a card that
 * both plays and records has a unit for each.
 *
 * One open at a time (EBUSY otherwise). The owner:
 *
 *   AUDIO_GETINFO       the device's name, native formats, the ring's
 *                       limits and the output level's range.
 *   AUDIO_SETPARAMS     a native format, the period (frames between
 *                       wakeups, rounded up to ai_align) and the number
 *                       of periods in the ring; stopped only. The
 *                       ring's contents are silence after it.
 *   mmap                the ring, offset 0, up to ai_maxring bytes; it
 *                       is taken back when the open ends or the device
 *                       goes (a touch then faults).
 *   AUDIO_START, _STOP  the device plays (or fills) the ring over and
 *                       over, from its start; the position starts from 0.
 *   AUDIO_GETPOS        ap_frames, how many frames the device has taken
 *                       from the ring since the start (the next is at
 *                       ap_frames % ring frames), at ap_time (gethrtime,
 *                       nanoseconds), and ap_delay of those not yet
 *                       heard: frame ap_frames - ap_delay is playing at
 *                       ap_time. The owner writes ahead of ap_frames.
 *                       Capturing, ap_frames is how many the device has
 *                       put in the ring, which the owner reads behind,
 *                       and ap_delay how many more it has taken in but
 *                       not yet put there.
 *   AUDIO_GETVOL, _SETVOL the output (or input) level, in hundredths of a dB
 *                       (0: full), between ai_volmin and ai_volmax in
 *                       steps of ai_volstep, and mute; if AUDIO_HASVOL.
 *
 * poll gives POLLOUT (POLLIN, capturing) once a period has ended since
 * the last AUDIO_GETPOS (while started), and POLLHUP once the device has
 * gone; then everything but close is ENODEV.
 */

#ifndef _SYS_AUDIOIO_H_
#define _SYS_AUDIOIO_H_

#include <stdint.h>

#define AUDIO_MAXFMT    8

/* Encodings: little-endian, channels interleaved. */
#define AUDIO_S16LE     1               /* 16-bit signed */
#define AUDIO_S32LE     2               /* 32-bit signed (24 or more bits) */

struct audio_format {
        uint32_t        af_encoding;    /* AUDIO_S16LE, ... */
        uint32_t        af_rate;        /* frames a second */
        uint32_t        af_channels;
};

/* ai_flags */
#define AUDIO_HASVOL    0x0001          /* an output level */
#define AUDIO_HASMUTE   0x0002
#define AUDIO_CAPTURE   0x0004          /* it records */

struct audio_info {
        char            ai_name[32];    /* "hda", "ac97", "uaudio" */
        uint32_t        ai_nformats;
        struct audio_format ai_formats[AUDIO_MAXFMT];
        uint32_t        ai_align;       /* a period is a multiple, frames */
        uint32_t        ai_minperiods;
        uint32_t        ai_maxperiods;
        uint32_t        ai_maxring;     /* bytes */
        uint32_t        ai_flags;
        int32_t         ai_volmin;      /* hundredths of a dB */
        int32_t         ai_volmax;
        int32_t         ai_volstep;
};

struct audio_params {
        struct audio_format ap_format;
        uint32_t        ap_period;      /* frames; rounded up to ai_align */
        uint32_t        ap_periods;
};

struct audio_pos {
        uint64_t        ap_frames;
        int64_t         ap_time;        /* gethrtime, nanoseconds */
        uint32_t        ap_delay;       /* frames taken, not yet heard */
        uint32_t        ap_pad;
};

struct audio_volume {
        int32_t         av_level;       /* hundredths of a dB */
        int32_t         av_mute;
};

#define AUDIOIOC        ('a' << 8)
#define AUDIO_GETINFO   (AUDIOIOC | 1)  /* struct audio_info */
#define AUDIO_SETPARAMS (AUDIOIOC | 2)  /* struct audio_params, in and out */
#define AUDIO_START     (AUDIOIOC | 3)
#define AUDIO_STOP      (AUDIOIOC | 4)
#define AUDIO_GETPOS    (AUDIOIOC | 5)  /* struct audio_pos */
#define AUDIO_GETVOL    (AUDIOIOC | 6)  /* struct audio_volume */
#define AUDIO_SETVOL    (AUDIOIOC | 7)  /* struct audio_volume */

#endif /* _SYS_AUDIOIO_H_ */
