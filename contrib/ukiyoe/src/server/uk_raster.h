/* SPDX-License-Identifier: MIT */
/*
 * uk_raster.h - software rasterizer. Replays validated display lists into
 * the desktop render buffer. Pixel-exact rules are documented in
 * ARCHITECTURE_PLAN.md under "Rasterization rules".
 */
#ifndef UKIYOE_UK_RASTER_H
#define UKIYOE_UK_RASTER_H

#include <stddef.h>
#include <stdint.h>

/* XRGB8888 render target. stride is in pixels. */
typedef struct uk_surface {
    uint32_t *px;
    int32_t   width;
    int32_t   height;
    int32_t   stride;
} uk_surface;

/* Half-open box [x0, x1) x [y0, y1) in surface coordinates. */
typedef struct uk_box {
    int32_t x0, y0, x1, y1;
} uk_box;

/* Server-owned bitmap resource. mask is optional (NULL = opaque): one bit
 * per pixel, MSB first, rows mask_stride bytes apart; 1 = draw. */
typedef struct uk_bitmap {
    int32_t         width;
    int32_t         height;
    int32_t         stride; /* pixels */
    const uint32_t *px;
    const uint8_t  *mask;
    int32_t         mask_stride;
} uk_bitmap;

typedef struct uk_raster_hooks {
    void *ud;
    /* Resolve a bitmap handle. NULL result skips the command. */
    const uk_bitmap *(*bitmap)(void *ud, uint32_t handle);
    /* Draw text at absolute x,y clipped to clip. NULL skips TEXT. */
    void (*text)(void *ud, const uk_surface *s, uk_box clip, int64_t x,
                 int64_t y, uint32_t color, const uint8_t *utf8,
                 uint32_t len);
    /* text's ud for TEXT in the bold face (after FONT 1); NULL uses ud. */
    void *bold_ud;
    /* text's ud for TEXT in a face at a size (after FONT_SIZE px; 0 is
     * the default size). Returning NULL skips the text. When this is
     * NULL, sizes are ignored and ud / bold_ud are used. */
    void *(*font)(void *ud, uint32_t face, uint32_t px);
} uk_raster_hooks;

/* Fill box (clipped to the surface) with a colour. */
void uk_raster_fill(const uk_surface *s, uk_box box, uint32_t color);

/* Fill box with a vertical gradient: row y0 is `top`, row y1-1 is
 * `bottom`, rows between interpolated per channel and rounded. Exact
 * integer arithmetic, so results are reproducible. Server drawing only;
 * not a display-list command. */
void uk_raster_vgradient(const uk_surface *s, uk_box box, uint32_t top,
                         uint32_t bottom);

/* Set every other pixel of box, in a checkerboard aligned to surface
 * coordinates: (x + y) even. Used for stippled shadows (no blending). */
void uk_raster_stipple(const uk_surface *s, uk_box box, uint32_t color);

/* Replay a list that has passed uk_dl_validate(). The client area is
 * first filled with bg, then every command is drawn clipped to the client
 * area (intersected with the surface). Coordinates in the list are
 * relative to (client.x0, client.y0). hooks may be NULL. */
void uk_raster_replay(const uk_surface *s, uk_box client, uint32_t bg,
                      const void *list, size_t len,
                      const uk_raster_hooks *hooks);

#endif /* UKIYOE_UK_RASTER_H */
