/* SPDX-License-Identifier: MIT */
/*
 * display.h - on Linux, the part of Belka's libdisplay that ukdm's
 * greeter uses, over KMS (ukdm_kms.c): the same calls and structures, so
 * ukdm_greet.c draws the same on both.
 *
 * One output, the first connected connector of the card, on the CRTC
 * that drives it. Buffers are dumb buffers mapped into memory, XRGB8888.
 * A present flips to the buffer (the first sets the mode), and a
 * DSP_EV_PRESENTED event follows once it is shown. The cursor is the
 * CRTC's hardware cursor, 64 by 64 ARGB.
 *
 * ukdm must be the card's DRM master: dsp_open fails with EBUSY if
 * another program is. dsp_close lets the card go, so that the session's
 * display server can take it.
 */

#ifndef UKIYOE_UKDM_LINUX_DISPLAY_H
#define UKIYOE_UKDM_LINUX_DISPLAY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define DSP_MAXOUTPUTS          1
#define DSP_MAXMODES            64
#define DSP_CURSOR_SIZE         64

/* dsp_mode flags */
#define DSP_MODE_CURRENT        1u      /* the CRTC's mode now */
#define DSP_MODE_PREFERRED      2u

struct dsp;

struct dsp_mode {
    uint32_t        width, height;
    uint32_t        refresh;            /* Hz */
    uint32_t        flags;
};

struct dsp_output {
    char            name[32];           /* "HDMI-A-1" */
    uint32_t        nmodes;
};

struct dsp_size {
    uint32_t        width, height;
};

struct dsp_rect {
    int32_t         x, y;
    uint32_t        w, h;
};

struct dsp_buf {
    uint32_t        *pixels;            /* XRGB8888 */
    uint32_t        pitch;              /* bytes */
    uint32_t        width, height;
    uint32_t        handle, fb;         /* the dumb buffer, its framebuffer */
    size_t          size;
};

enum { DSP_EV_PRESENTED = 1 };

struct dsp_event {
    int             type;
};

struct dsp_state {
    int             presenting;         /* a present not yet shown */
};

/* The card (NULL: the first /dev/dri/cardN with a connected output),
 * opened and its DRM master taken. NULL with errno. */
struct dsp *dsp_open(const char *card);
/* Everything freed and the card let go. */
void dsp_close(struct dsp *);
/* In a child: the descriptors closed, nothing else done to the card
 * (the parent's buffers are its own). */
void dsp_detach(struct dsp *);
/* To poll for events: readable when dsp_event has one. */
int  dsp_fd(const struct dsp *);

/* The outputs (one) and their modes, output 0's first. Their number. */
int  dsp_outputs(struct dsp *, struct dsp_output *, struct dsp_mode *,
                 int max);
/* The mode to use (set at the first present); its size in *sz. */
int  dsp_setmode(struct dsp *, uint32_t out, uint32_t mode,
                 struct dsp_size *sz);
int  dsp_create(struct dsp *, uint32_t w, uint32_t h, struct dsp_buf *);
int  dsp_destroy(struct dsp *, struct dsp_buf *);
/* b shown at the next vertical blank. The damage (n rectangles, 0 for
 * all) is passed on to drivers that want it. */
int  dsp_present(struct dsp *, struct dsp_buf *b, const struct dsp_rect *r,
                 int n);
/* The next event: 1 and *ev, 0 if none came within timeout_ms (0: do not
 * wait), -1 if the card failed. */
int  dsp_event(struct dsp *, struct dsp_event *ev, int timeout_ms);
/* The events pending read and dropped. */
int  dsp_state(struct dsp *, struct dsp_state *);
/* DSP_CURSOR_SIZE squared ARGB pixels, and the hot spot. */
int  dsp_cursor_image(struct dsp *, const uint32_t *argb, int hx, int hy);
int  dsp_cursor_move(struct dsp *, int x, int y, int visible);

/* What dsp_open(card) would use, written to f; needs no DRM master.
 * 0, or -1 with errno. */
int  dsp_probe(const char *card, FILE *f);

#endif /* UKIYOE_UKDM_LINUX_DISPLAY_H */
