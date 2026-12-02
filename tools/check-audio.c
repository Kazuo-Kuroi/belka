/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/* Check QEMU's PCM capture and finalize the sizes left by debug-exit. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RATE            48000
#define TONE_HZ         1000
#define PERIOD          (RATE / TONE_HZ)
#define MIN_CYCLES      200             /* about 256 cycles were submitted */
#define MAX_FRAMES      (2 * RATE)
#define FRAME_SIZE      4

struct channel {
        int low;
        uint32_t last;
        unsigned int cycles;
        unsigned int total;
};

static void
observe(struct channel *ch, uint16_t sample, uint32_t frame)
{
        int value = sample >= 0x8000 ? (int)sample - 65536 : sample;

        /* Hysteresis excludes rounding noise and the zero-filled tail. */
        if (value < -80) {
                ch->low = 1;
        } else if (ch->low && value > 80) {
                uint32_t spacing = frame - ch->last;

                if (ch->total != 0 && spacing >= PERIOD - 3 &&
                    spacing <= PERIOD + 3)
                        ch->cycles++;
                ch->last = frame;
                ch->total++;
                ch->low = 0;
        }
}

static int
put_size(FILE *wav, long off, uint32_t size)
{
        unsigned char bytes[4] = {
                size & 0xff, (size >> 8) & 0xff,
                (size >> 16) & 0xff, size >> 24
        };

        return fseek(wav, off, SEEK_SET) == 0 &&
            fwrite(bytes, 1, sizeof(bytes), wav) == sizeof(bytes);
}

static int
check_wav(FILE *wav)
{
        /* The WAV backend writes one fixed PCM format chunk before data. */
        static const unsigned char format[] = {
                'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0,
                1, 0, 2, 0, 0x80, 0xbb, 0, 0, 0, 0xee, 2, 0,
                4, 0, 16, 0, 'd', 'a', 't', 'a'
        };
        unsigned char header[44], frame[FRAME_SIZE];
        struct channel ch[2] = { { 0 }, { 0 } };
        uint32_t frames = 0;
        size_t got;

        if (fread(header, 1, sizeof(header), wav) != sizeof(header) ||
            memcmp(header, "RIFF", 4) != 0 ||
            memcmp(header + 8, format, sizeof(format)) != 0)
                return 0;
        while ((got = fread(frame, 1, sizeof(frame), wav)) == sizeof(frame)) {
                if (frames == MAX_FRAMES)
                        return 0;
                for (unsigned int i = 0; i < 2; i++)
                        observe(&ch[i], frame[2 * i] | frame[2 * i + 1] << 8,
                            frames);
                frames++;
        }
        if (got != 0 || ferror(wav))
                return 0;
        for (unsigned int i = 0; i < 2; i++)
                if (ch[i].cycles < MIN_CYCLES ||
                    ch[i].cycles * 10 < ch[i].total * 9)
                        return 0;
        return put_size(wav, 4, 36 + frames * FRAME_SIZE) &&
            put_size(wav, 40, frames * FRAME_SIZE);
}

int
main(int argc, char **argv)
{
        if (argc < 2) {
                fprintf(stderr, "usage: check-audio capture.wav ...\n");
                return 1;
        }
        for (int i = 1; i < argc; i++) {
                FILE *wav = fopen(argv[i], "r+b");
                int ok;

                if (wav == NULL) {
                        perror(argv[i]);
                        return 1;
                }
                ok = check_wav(wav);
                if (fclose(wav) != 0 || !ok) {
                        fprintf(stderr, "%s: expected a 1 kHz stereo tone\n",
                            argv[i]);
                        return 1;
                }
                printf("%s: verified 1 kHz stereo tone\n", argv[i]);
        }
        return 0;
}
