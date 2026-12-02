/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

/* Shared boot-tone PCM data and PCI DMA lifetime. */

#include <sys/errno.h>
#include <sys/systm.h>

#include <machine/param.h>

#include <vm/page.h>

#include "dev/audio/audio.h"

#define AUDIO_DMA_ORDER     5
#define AUDIO_TONE_HZ       1000

/* Registration and playback run serially during boot. */
static struct audio_device *audio_devices;

static unsigned int audio_tested;
static int audio_failures;

void
audio_fill_tone(int16_t *samples, size_t frames)
{
        const unsigned int cycle = AUDIO_RATE / AUDIO_TONE_HZ;
        const unsigned int fade = AUDIO_RATE / 100;

        for (size_t i = 0; i < frames; i++) {
                unsigned int phase = i % cycle;
                int sample = (int)(phase < cycle / 2 ? phase : cycle - phase) *
                    600 - 7200;
                size_t edge = i < frames - 1 - i ? i : frames - 1 - i;

                if (edge < fade)
                        sample = sample * (int)edge / (int)fade;
                samples[2 * i] = samples[2 * i + 1] = (int16_t)sample;
        }
}

int
audio_dma_alloc(struct pci_dev *pd, struct audio_dma *dma)
{
        const size_t size = (1 + AUDIO_PERIODS) * PAGESIZE;
        const size_t frames = AUDIO_TONE_PERIODS * PAGESIZE / AUDIO_FRAME_BYTES;
        struct page *pages;
        int16_t *samples;
        int error;

        pages = page_alloc(AUDIO_DMA_ORDER, PA_ZERO | PA_DMA32);
        if (pages == NULL)
                return ENOMEM;
        error = pci_dma_load(pd, page_to_pa(pages), size);
        if (error != 0) {
                page_free(pages, AUDIO_DMA_ORDER);
                return error;
        }
        dma->ad_pages = pages;
        dma->ad_pa = page_to_pa(pages);
        dma->ad_va = page_to_kva(pages);
        samples = (int16_t *)(dma->ad_va + PAGESIZE);
        audio_fill_tone(samples, frames);
        return 0;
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

void
audio_dma_free(struct pci_dev *pd, struct audio_dma *dma)
{
        audio_busmaster(pd, 0);
        pci_dma_unload(pd, dma->ad_pa, (1 + AUDIO_PERIODS) * PAGESIZE);
        page_free(dma->ad_pages, AUDIO_DMA_ORDER);
}

void
audio_register(struct audio_device *dev)
{
        dev->au_next = audio_devices;
        audio_devices = dev;
}

void
audio_test_result(const char *name, int error)
{
        audio_tested++;
        if (error != 0) {
                printf("%s: tone failed (%d)\n", name, error);
                audio_failures++;
        } else {
                printf("%s: tone complete\n", name);
        }
}

int
audio_test(void)
{
        for (struct audio_device *dev = audio_devices; dev != NULL;
            dev = dev->au_next)
                audio_test_result(dev->au_name, dev->au_tone(dev));
        if (audio_tested == 0) {
                printf("audio: no playback device\n");
                return 1;
        }
        return audio_failures;
}
