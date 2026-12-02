/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#ifndef _DEV_AUDIO_AUDIO_H_
#define _DEV_AUDIO_AUDIO_H_

#include "dev/pci/pcivar.h"

struct page;

#define AUDIO_RATE          48000
#define AUDIO_FRAME_BYTES   4           /* 16-bit stereo PCM */
#define AUDIO_PERIODS       16
#define AUDIO_TONE_PERIODS  12

/* The descriptor list is on the first page, PCM on the following pages. */
struct audio_dma {
        struct page *ad_pages;
        uint8_t *ad_va;
        paddr_t ad_pa;
};

struct audio_device {
        struct audio_device *au_next;
        const char *au_name;
        int (*au_tone)(struct audio_device *);
};

void audio_fill_tone(int16_t *, size_t);
int  audio_dma_alloc(struct pci_dev *, struct audio_dma *);
void audio_dma_free(struct pci_dev *, struct audio_dma *);
void audio_busmaster(const struct pci_dev *, int);
void audio_register(struct audio_device *);
void audio_test_result(const char *, int);
int  audio_test(void);

#endif /* _DEV_AUDIO_AUDIO_H_ */
