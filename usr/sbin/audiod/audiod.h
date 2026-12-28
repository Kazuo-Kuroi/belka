/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/* audiod's parts: the mixing and conversion (mix.c). */

#ifndef _AUDIOD_H_
#define _AUDIOD_H_

#include <stddef.h>
#include <stdint.h>

#define MIX_RATE        48000           /* the devices' and the mix's */

/*
 * 44.1 kHz to 48 kHz: a polyphase FIR, 160 phases (48000/44100 is
 * 160/147) of RS_TAPS taps each, from a Kaiser-windowed sinc passing
 * to 18 kHz and stopping by 22.05 kHz.
 */
#define RS_L            160
#define RS_M            147
#define RS_TAPS         48

struct rs {
        float           hist[2][2 * RS_TAPS];   /* each sample twice */
        unsigned int    newest;         /* hist[c][newest + RS_TAPS] */
        unsigned int    phase;          /* 0 to RS_L - 1 */
        unsigned int    need;           /* inputs to take before the next */
};

/*
 * A source's next frame, as floats between -1 and 1: 1, or 0 if it has
 * none (it is silence then).
 */
typedef int (*mix_fetch)(void *, float *, float *);

/*
 * 48 kHz to 44.1 kHz, for recording: the same filter at the same rate
 * (48000 x 147 is 44100 x 160), split into 147 phases of RD_TAPS taps,
 * pushed a frame at a time.
 */
#define RD_L            147
#define RD_M            160
#define RD_TAPS         52

struct rd {
        float           hist[2][2 * RD_TAPS];
        unsigned int    newest;
        unsigned int    phase;
        unsigned int    need;
};

void    rs_setup(void);
void    rs_reset(struct rs *);
/* The input frames rs_run takes for n output frames. */
uint32_t rs_inputs(const struct rs *, uint32_t);
/* n frames at 48 kHz from a 44.1 kHz source, added to out times gain. */
void    rs_run(struct rs *, float *, uint32_t, float, mix_fetch, void *);

void    rd_reset(struct rd *);
/*
 * n stereo frames at 48 kHz into rd, and the frames at 44.1 kHz they
 * finish into out (at most n * RD_L / RD_M + 1): how many.
 */
uint32_t rd_run(struct rd *, const float *, uint32_t, float *);

/* One frame of a client's encoding as floats (mono to both). */
void    mix_decode(const uint8_t *, uint32_t, uint32_t, float *, float *);

/* n frames of the mix into a device's S16 or S32 stereo frames. */
void    mix_encode_s16(const float *, int16_t *, uint32_t, float);
void    mix_encode_s32(const float *, int32_t *, uint32_t, float);

/* A frame of floats into a client's encoding (stereo to mono: the mean). */
void    mix_put(uint8_t *, uint32_t, uint32_t, float, float);

/* A level in hundredths of a dB as a gain; muted, 0. */
float   mix_gain(int32_t, int32_t);

#endif /* _AUDIOD_H_ */
